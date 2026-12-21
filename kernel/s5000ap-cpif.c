// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stagingowy adapter CP dla Samsung S5000AP na Exynos 9820.
 *
 * Sterownik celowo zatrzymuje sie przed zapisem AP2CP_CFG i przed secure
 * bootem. Daje warstwom wyzszym (SHM, link_device) to, czego potrzebuja:
 *   - mapowanie PMU CP, ISSR, AP2CP_CFG oraz trzech obszarow pamieci CP,
 *   - API ISSR zgodne z konwencja maska/pozycja z DT Samsunga,
 *   - rozsylanie 16 kanalow mailboxa z jednego nadrzednego IRQ,
 *   - parser TOC i tabeli MEM z firmware modemu.
 *
 * CP pozostaje w resecie. Nic tutaj go nie uruchamia.
 */

#include <linux/arm-smccc.h>
#include <linux/bitops.h>
#include <linux/debugfs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>

#include "s5000ap-cpif.h"

/* --- PMU CP --- */
#define PMU_CP_CONFIGURATION	0x3000
#define PMU_CP_STATUS		0x3004
#define PMU_CP_OUT		0x3020
#define PMU_CP_IN		0x3024

/*
 * CP_CTRL_S (0x3014) i CP_CTRL_NS (0x3010) sa rejestrami bezpiecznymi:
 * kernel Samsunga (pmucal_is_cp_smc_regs) czyta je wylacznie przez SMC.
 * Bezposredni readl() ze swiata niezabezpieczonego konczy sie external abort.
 */
#define SMC_ID			0x82000700
#define SMC_READ_CTRL		0x3
#define SMC_CP_CTRL_S		0
#define SMC_CP_CTRL_NS		1

/* --- MCU IPC (mailbox CP), offsety z regs-mcu_ipc.h --- */
#define MCU_INTGR1		0x1c	/* AP -> CP, bity 0..15 */
#define MCU_INTCR0		0x0c	/* kasowanie CP -> AP, bity 16..31 */
#define MCU_INTMR0		0x10	/* maska CP -> AP, bity 16..31 */
#define MCU_INTSR0		0x14	/* status CP -> AP, bity 16..31 */
#define MCU_ISSR0		0x80
#define MCU_CP2AP_MASK		0xffff0000u

/* --- firmware modemu --- */
struct s5000ap_toc {
	char name[12];
	__le32 file_offset;
	__le32 memory_offset;
	__le32 size;
	__le32 crc;
	__le32 reserved;
} __packed;

struct s5000ap_bin {
	char tag[4];
	__le32 offset;
	__le32 size;
} __packed;

struct s5000ap_mem_map {
	char tag[4];
	__le32 dram_size;
	__le32 external_size;
	__le32 bin_count;
	struct s5000ap_bin bins[10];
} __packed;

struct cpif_channel {
	void (*handler)(void *data);
	void *data;
};

struct cpif_mem {
	void *base;
	resource_size_t size;
};

struct s5000ap_cpif {
	struct device *dev;
	void __iomem *mmio[S5000AP_CPIF_MMIO_COUNT];
	struct cpif_mem mem[S5000AP_CPIF_MEM_COUNT];
	struct dentry *debugfs;
	spinlock_t lock;		/* ISSR i rejestry przerwan mailboxa */
	struct cpif_channel ch[S5000AP_CPIF_MBOX_CHANNELS];
	u32 registered;
	int mbox_irq;
	bool mailbox_prepared;
	struct s5000ap_mem_map map;
	bool map_valid;
};

static struct s5000ap_cpif *cpif_default;

/* --- TrustZone --- */

static unsigned long cpif_smc(unsigned long a0, unsigned long a1,
			      unsigned long a2, unsigned long a3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(a0, a1, a2, a3, 0, 0, 0, 0, &res);
	return res.a0;
}

/* Odczyt 32-bitowego CP_CTRL_* przez TrustZone: dwie polowki po 16 bitow. */
static int cpif_smc_ctrl_read(u32 reg, u32 *val)
{
	unsigned long lo, hi;

	lo = cpif_smc(SMC_ID, SMC_READ_CTRL, 0, reg);
	if (lo & 0xffff)
		return -EIO;
	hi = cpif_smc(SMC_ID, SMC_READ_CTRL, 1, reg);
	if (hi & 0xffff)
		return -EIO;
	*val = ((u32)(hi >> 16) << 16) | (u32)((lo >> 16) & 0xffff);
	return 0;
}

/* --- ISSR --- */

struct s5000ap_cpif *s5000ap_cpif_get_default(void)
{
	return cpif_default;
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_get_default);

void __iomem *s5000ap_cpif_mmio(struct s5000ap_cpif *cpif,
				enum s5000ap_cpif_mmio which)
{
	if (!cpif || which >= S5000AP_CPIF_MMIO_COUNT)
		return NULL;
	return cpif->mmio[which];
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_mmio);

void *s5000ap_cpif_memory(struct s5000ap_cpif *cpif, enum s5000ap_cpif_mem which,
			  resource_size_t *size)
{
	if (!cpif || which >= S5000AP_CPIF_MEM_COUNT)
		return NULL;
	if (size)
		*size = cpif->mem[which].size;
	return cpif->mem[which].base;
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_memory);

u32 s5000ap_cpif_read_issr(struct s5000ap_cpif *cpif, unsigned int id)
{
	if (!cpif || id >= S5000AP_CPIF_ISSR_COUNT)
		return 0;
	return readl(cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_ISSR0 + 4 * id);
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_read_issr);

void s5000ap_cpif_write_issr(struct s5000ap_cpif *cpif, unsigned int id,
			     u32 value)
{
	if (!cpif || id >= S5000AP_CPIF_ISSR_COUNT)
		return;
	writel(value, cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_ISSR0 + 4 * id);
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_write_issr);

u32 s5000ap_cpif_extract(struct s5000ap_cpif *cpif, unsigned int id,
			 u32 mask, unsigned int pos)
{
	return (s5000ap_cpif_read_issr(cpif, id) >> pos) & mask;
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_extract);

void s5000ap_cpif_update(struct s5000ap_cpif *cpif, unsigned int id,
			 u32 value, u32 mask, unsigned int pos)
{
	unsigned long flags;
	u32 reg;

	if (!cpif || id >= S5000AP_CPIF_ISSR_COUNT)
		return;

	spin_lock_irqsave(&cpif->lock, flags);
	reg = s5000ap_cpif_read_issr(cpif, id);
	reg &= ~(mask << pos);
	reg |= (value & mask) << pos;
	s5000ap_cpif_write_issr(cpif, id, reg);
	spin_unlock_irqrestore(&cpif->lock, flags);
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_update);

/* --- kanaly mailboxa --- */

static void cpif_mask_channel(struct s5000ap_cpif *cpif, unsigned int ch,
			      bool mask)
{
	void __iomem *issr = cpif->mmio[S5000AP_CPIF_MMIO_ISSR];
	u32 val = readl(issr + MCU_INTMR0);

	if (mask)
		val |= BIT(ch + 16);
	else
		val &= ~BIT(ch + 16);
	writel(val, issr + MCU_INTMR0);
}

int s5000ap_cpif_request_channel(struct s5000ap_cpif *cpif, unsigned int ch,
				 void (*handler)(void *), void *data)
{
	unsigned long flags;

	if (!cpif || !handler || ch >= S5000AP_CPIF_MBOX_CHANNELS)
		return -EINVAL;

	spin_lock_irqsave(&cpif->lock, flags);
	cpif->ch[ch].handler = handler;
	cpif->ch[ch].data = data;
	cpif->registered |= BIT(ch);
	/* skasuj zalegly stan, dopiero potem odmaskuj */
	writel(BIT(ch + 16), cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_INTCR0);
	cpif_mask_channel(cpif, ch, false);
	spin_unlock_irqrestore(&cpif->lock, flags);

	dev_dbg(cpif->dev, "kanal mailboxa %u zarejestrowany\n", ch);
	return 0;
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_request_channel);

void s5000ap_cpif_free_channel(struct s5000ap_cpif *cpif, unsigned int ch)
{
	unsigned long flags;

	if (!cpif || ch >= S5000AP_CPIF_MBOX_CHANNELS)
		return;

	spin_lock_irqsave(&cpif->lock, flags);
	cpif_mask_channel(cpif, ch, true);
	cpif->registered &= ~BIT(ch);
	cpif->ch[ch].handler = NULL;
	cpif->ch[ch].data = NULL;
	spin_unlock_irqrestore(&cpif->lock, flags);
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_free_channel);

void s5000ap_cpif_raise_channel(struct s5000ap_cpif *cpif, unsigned int ch)
{
	if (!cpif || ch >= S5000AP_CPIF_MBOX_CHANNELS)
		return;
	writel(BIT(ch), cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_INTGR1);
}
EXPORT_SYMBOL_GPL(s5000ap_cpif_raise_channel);

static irqreturn_t cpif_mbox_irq(int irq, void *data)
{
	struct s5000ap_cpif *cpif = data;
	void __iomem *issr = cpif->mmio[S5000AP_CPIF_MMIO_ISSR];
	u32 pending;
	unsigned int ch;

	spin_lock(&cpif->lock);
	pending = readl(issr + MCU_INTSR0) & MCU_CP2AP_MASK;
	pending &= ~readl(issr + MCU_INTMR0);	/* tylko odmaskowane */
	if (pending)
		writel(pending, issr + MCU_INTCR0);
	spin_unlock(&cpif->lock);

	if (!pending)
		return IRQ_NONE;

	for (ch = 0; ch < S5000AP_CPIF_MBOX_CHANNELS; ch++) {
		if (!(pending & BIT(ch + 16)))
			continue;
		if (cpif->registered & BIT(ch))
			cpif->ch[ch].handler(cpif->ch[ch].data);
		else
			dev_warn_ratelimited(cpif->dev,
				"kanal %u bez obslugi\n", ch);
	}
	return IRQ_HANDLED;
}

static irqreturn_t cpif_wakeup_irq(int irq, void *data)
{
	struct s5000ap_cpif *cpif = data;

	dev_info_ratelimited(cpif->dev, "CP2AP_WAKEUP\n");
	return IRQ_HANDLED;
}

/* --- parser mapy pamieci z firmware --- */

static int cpif_parse_mem_map(struct s5000ap_cpif *cpif)
{
	void *cp_mem = cpif->mem[S5000AP_CPIF_MEM_MODEM_IF].base;
	resource_size_t cp_size = cpif->mem[S5000AP_CPIF_MEM_MODEM_IF].size;
	struct s5000ap_toc boot;
	struct s5000ap_mem_map map;
	u32 boot_offset, bin_count;
	unsigned int i;

	if (!cp_mem)
		return -ENODEV;

	memcpy(&boot, cp_mem + sizeof(struct s5000ap_toc), sizeof(boot));
	boot_offset = le32_to_cpu(boot.file_offset);
	if (boot_offset > cp_size - 0xa0 - sizeof(map))
		return -EINVAL;

	memcpy(&map, cp_mem + boot_offset + 0xa0, sizeof(map));
	if (map.tag[1] != 'M' || map.tag[2] != 'E' || map.tag[3] != 'M')
		return -EINVAL;

	bin_count = le32_to_cpu(map.bin_count);
	if (!bin_count || bin_count > ARRAY_SIZE(map.bins))
		return -EINVAL;

	cpif->map = map;
	cpif->map_valid = true;
	dev_info(cpif->dev, "mapa MEM: dram=0x%x external=0x%x binow=%u\n",
		 le32_to_cpu(map.dram_size), le32_to_cpu(map.external_size),
		 bin_count);
	for (i = 0; i < bin_count; i++)
		dev_info(cpif->dev, "MEM %.4s offset=0x%x rozmiar=0x%x\n",
			 map.bins[i].tag, le32_to_cpu(map.bins[i].offset),
			 le32_to_cpu(map.bins[i].size));
	return 0;
}

/* --- debugfs --- */

static int cpif_status_show(struct seq_file *s, void *unused)
{
	struct s5000ap_cpif *cpif = s->private;
	static const char * const mem_name[] = {
		"modem-if", "modem-spare", "cp-ram-log",
	};
	unsigned int i;
	u32 ctrl;

	seq_printf(s, "mailbox_prepared=%u\n", cpif->mailbox_prepared);
	seq_printf(s, "CP_CONFIGURATION=0x%08x\n",
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_PMU] + PMU_CP_CONFIGURATION));
	seq_printf(s, "CP_STATUS=0x%08x\n",
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_PMU] + PMU_CP_STATUS));
	seq_printf(s, "CP_OUT=0x%08x\n",
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_PMU] + PMU_CP_OUT));
	seq_printf(s, "CP_IN=0x%08x\n",
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_PMU] + PMU_CP_IN));
	if (!cpif_smc_ctrl_read(SMC_CP_CTRL_S, &ctrl))
		seq_printf(s, "CP_CTRL_S=0x%08x\n", ctrl);
	else
		seq_puts(s, "CP_CTRL_S=<odczyt SMC nieudany>\n");
	if (!cpif_smc_ctrl_read(SMC_CP_CTRL_NS, &ctrl))
		seq_printf(s, "CP_CTRL_NS=0x%08x\n", ctrl);
	else
		seq_puts(s, "CP_CTRL_NS=<odczyt SMC nieudany>\n");

	seq_printf(s, "mbox_irq=%d INTMR0=0x%08x INTSR0=0x%08x registered=0x%04x\n",
		   cpif->mbox_irq,
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_INTMR0),
		   readl(cpif->mmio[S5000AP_CPIF_MMIO_ISSR] + MCU_INTSR0),
		   cpif->registered);

	for (i = 0; i < S5000AP_CPIF_ISSR_COUNT; i++) {
		u32 v = s5000ap_cpif_read_issr(cpif, i);

		if (v || i < 8)
			seq_printf(s, "ISSR[%u]=0x%08x\n", i, v);
	}

	for (i = 0; i < S5000AP_CPIF_MEM_COUNT; i++)
		seq_printf(s, "mem[%s]=%s rozmiar=0x%llx\n", mem_name[i],
			   cpif->mem[i].base ? "zmapowany" : "brak",
			   (unsigned long long)cpif->mem[i].size);

	seq_printf(s, "mem_map_valid=%u\n", cpif->map_valid);
	if (cpif->map_valid) {
		unsigned int count = min_t(unsigned int,
					   le32_to_cpu(cpif->map.bin_count),
					   ARRAY_SIZE(cpif->map.bins));

		seq_printf(s, "mem_dram_size=0x%x\n",
			   le32_to_cpu(cpif->map.dram_size));
		seq_printf(s, "mem_external_size=0x%x\n",
			   le32_to_cpu(cpif->map.external_size));
		for (i = 0; i < count; i++)
			seq_printf(s, "mem_bin[%u]=%.4s offset=0x%x rozmiar=0x%x\n",
				   i, cpif->map.bins[i].tag,
				   le32_to_cpu(cpif->map.bins[i].offset),
				   le32_to_cpu(cpif->map.bins[i].size));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(cpif_status);

/*
 * Przygotowanie mailboxa: zerowanie ISSR i ustawienie bitu PDA active.
 * To jest to, co vendorowy init_mailbox_regs() robi przed startem CP.
 * Nie uruchamia CP.
 */
#define AP_STATUS_ISSR		2
#define PDA_ACTIVE_MASK		0x1
#define PDA_ACTIVE_POS		5

static ssize_t cpif_prepare_write(struct file *file, const char __user *buf,
				  size_t len, loff_t *ppos)
{
	struct s5000ap_cpif *cpif = file->private_data;
	unsigned int i;

	if (*ppos)
		return -EINVAL;

	for (i = 0; i < S5000AP_CPIF_ISSR_COUNT; i++)
		s5000ap_cpif_write_issr(cpif, i, 0);
	s5000ap_cpif_update(cpif, AP_STATUS_ISSR, 1, PDA_ACTIVE_MASK,
			    PDA_ACTIVE_POS);
	cpif->mailbox_prepared = true;
	dev_info(cpif->dev, "mailbox przygotowany, CP nadal w resecie\n");
	return len;
}

static const struct file_operations cpif_prepare_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = cpif_prepare_write,
};

/* --- probe --- */

static void __iomem *cpif_map_mmio(struct platform_device *pdev,
				   const char *name)
{
	struct resource *res;
	void __iomem *base;

	/*
	 * Nie uzywamy devm_ioremap_resource(): PMU (0x15860000) i sysreg sa
	 * wspoldzielone z innymi sterownikami, wiec wylaczne zajecie regionu
	 * konczy sie bledem -EBUSY.
	 */
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res) {
		dev_err(&pdev->dev, "brak zasobu %s\n", name);
		return IOMEM_ERR_PTR(-EINVAL);
	}
	base = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	if (!base) {
		dev_err(&pdev->dev, "nie udalo sie zmapowac %s\n", name);
		return IOMEM_ERR_PTR(-ENOMEM);
	}
	return base;
}

static int cpif_map_mem(struct platform_device *pdev, struct cpif_mem *slot,
			const char *name, bool required)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res) {
		if (required) {
			dev_err(&pdev->dev, "brak zasobu %s\n", name);
			return -EINVAL;
		}
		dev_info(&pdev->dev, "zasob %s nieobecny w DT\n", name);
		return 0;
	}
	/* Zarezerwowany DRAM (no-map) - write-combine, jak vendorowe vmap(). */
	slot->base = devm_memremap(&pdev->dev, res->start, resource_size(res),
				   MEMREMAP_WC);
	if (IS_ERR(slot->base)) {
		int ret = PTR_ERR(slot->base);

		slot->base = NULL;
		dev_err(&pdev->dev, "memremap %s nieudany: %d\n", name, ret);
		return required ? ret : 0;
	}
	slot->size = resource_size(res);
	return 0;
}

static int s5000ap_cpif_probe(struct platform_device *pdev)
{
	struct s5000ap_cpif *cpif;
	void __iomem *issr;
	int irq, ret;
	u32 val;

	cpif = devm_kzalloc(&pdev->dev, sizeof(*cpif), GFP_KERNEL);
	if (!cpif)
		return -ENOMEM;
	cpif->dev = &pdev->dev;
	cpif->mbox_irq = -1;
	spin_lock_init(&cpif->lock);

	cpif->mmio[S5000AP_CPIF_MMIO_PMU] = cpif_map_mmio(pdev, "pmu");
	if (IS_ERR(cpif->mmio[S5000AP_CPIF_MMIO_PMU]))
		return PTR_ERR(cpif->mmio[S5000AP_CPIF_MMIO_PMU]);
	cpif->mmio[S5000AP_CPIF_MMIO_ISSR] = cpif_map_mmio(pdev, "issr");
	if (IS_ERR(cpif->mmio[S5000AP_CPIF_MMIO_ISSR]))
		return PTR_ERR(cpif->mmio[S5000AP_CPIF_MMIO_ISSR]);
	cpif->mmio[S5000AP_CPIF_MMIO_AP2CP_CFG] = cpif_map_mmio(pdev, "ap2cp-cfg");
	if (IS_ERR(cpif->mmio[S5000AP_CPIF_MMIO_AP2CP_CFG]))
		return PTR_ERR(cpif->mmio[S5000AP_CPIF_MMIO_AP2CP_CFG]);

	ret = cpif_map_mem(pdev, &cpif->mem[S5000AP_CPIF_MEM_MODEM_IF],
			   "modem-if", true);
	if (ret)
		return ret;
	cpif_map_mem(pdev, &cpif->mem[S5000AP_CPIF_MEM_SPARE],
		     "modem-spare", false);
	cpif_map_mem(pdev, &cpif->mem[S5000AP_CPIF_MEM_RAM_LOG],
		     "cp-ram-log", false);

	ret = cpif_parse_mem_map(cpif);
	if (ret)
		dev_warn(&pdev->dev, "mapa MEM niepoprawna: %d\n", ret);

	/* Zamaskuj i skasuj wszystkie kanaly CP->AP zanim wezmiemy IRQ. */
	issr = cpif->mmio[S5000AP_CPIF_MMIO_ISSR];
	val = readl(issr + MCU_INTMR0) | MCU_CP2AP_MASK;
	writel(val, issr + MCU_INTMR0);
	writel(MCU_CP2AP_MASK, issr + MCU_INTCR0);

	irq = platform_get_irq_byname_optional(pdev, "MAILBOX_CP");
	if (irq > 0) {
		ret = devm_request_irq(&pdev->dev, irq, cpif_mbox_irq,
				       IRQF_SHARED, "s5000ap-mbox", cpif);
		if (ret)
			return dev_err_probe(&pdev->dev, ret,
					     "nie udalo sie wziac IRQ mailboxa\n");
		cpif->mbox_irq = irq;
	} else {
		dev_warn(&pdev->dev,
			 "brak IRQ \"MAILBOX_CP\": kanaly CP->AP nie beda rozsylane\n");
	}

	irq = platform_get_irq_byname_optional(pdev, "CP2AP_WAKEUP");
	if (irq > 0) {
		ret = devm_request_irq(&pdev->dev, irq, cpif_wakeup_irq, 0,
				       "s5000ap-wakeup", cpif);
		if (ret)
			dev_warn(&pdev->dev, "CP2AP_WAKEUP niedostepne: %d\n",
				 ret);
	}

	platform_set_drvdata(pdev, cpif);
	cpif_default = cpif;

	cpif->debugfs = debugfs_create_dir("s5000ap_cpif", NULL);
	debugfs_create_file("status", 0400, cpif->debugfs, cpif,
			    &cpif_status_fops);
	debugfs_create_file("prepare_mailbox", 0200, cpif->debugfs, cpif,
			    &cpif_prepare_fops);

	dev_info(&pdev->dev,
		 "CPIF gotowy (ISSR %u slow, %u kanalow); CP pozostaje w resecie\n",
		 S5000AP_CPIF_ISSR_COUNT, S5000AP_CPIF_MBOX_CHANNELS);

	/* Dzieci (np. shared-memory) dopiero gdy CPIF jest w pelni gotowy. */
	ret = devm_of_platform_populate(&pdev->dev);
	if (ret)
		dev_warn(&pdev->dev, "nie udalo sie utworzyc dzieci: %d\n", ret);
	return 0;
}

static void s5000ap_cpif_remove(struct platform_device *pdev)
{
	struct s5000ap_cpif *cpif = platform_get_drvdata(pdev);
	void __iomem *issr = cpif->mmio[S5000AP_CPIF_MMIO_ISSR];
	unsigned long flags;

	spin_lock_irqsave(&cpif->lock, flags);
	writel(readl(issr + MCU_INTMR0) | MCU_CP2AP_MASK, issr + MCU_INTMR0);
	cpif->registered = 0;
	spin_unlock_irqrestore(&cpif->lock, flags);

	debugfs_remove_recursive(cpif->debugfs);
	cpif->debugfs = NULL;
	cpif_default = NULL;
}

static const struct of_device_id s5000ap_cpif_of_match[] = {
	{ .compatible = "samsung,exynos9820-s5000ap-cpif" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5000ap_cpif_of_match);

static struct platform_driver s5000ap_cpif_driver = {
	.probe = s5000ap_cpif_probe,
	.remove = s5000ap_cpif_remove,
	.driver = {
		.name = "s5000ap-cpif",
		.of_match_table = s5000ap_cpif_of_match,
	},
};
module_platform_driver(s5000ap_cpif_driver);

MODULE_DESCRIPTION("Stagingowy interfejs CP S5000AP dla Exynos 9820");
MODULE_LICENSE("GPL");
