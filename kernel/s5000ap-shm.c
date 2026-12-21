// SPDX-License-Identifier: GPL-2.0-only
/*
 * Warstwa pamieci wspoldzielonej CP (SHM) dla Samsung S5000AP.
 *
 * Odpowiednik vendorowego shm_ipc.c, ale bez wlasnych ioremapow: baza i
 * rozmiar kazdego zrodla pochodza z CPIF. Sterownik tylko opisuje i
 * weryfikuje regiony; niczego w pamieci CP nie zapisuje, w szczegolnosci
 * nie dotyka pol magic/access ani head/tail w regionie IPC.
 *
 * Trzy zrodla pamieci sa rozlaczne i tak musza zostac:
 *   modem_if       -> CP, VSS, L2B, IPC, VPARAM (offsety z tabeli MEM)
 *   modem_spare    -> ZMC (wyjatek CP_LINEAR_WA, adres CP 0x50000000)
 *   cp_ram_logging -> LOG (log_offset rowna sie koncowi modem_if, wiec
 *                     LOG nie jest fragmentem modem_if)
 */

#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>

#include "s5000ap-cpif.h"

struct shm_region {
	void *base;		/* wskaznik AP albo NULL, gdy niedostepny */
	u32 offset;		/* offset wzgledem zrodla */
	u32 size;
	enum s5000ap_cpif_mem src;
	bool valid;
};

struct s5000ap_shm {
	struct device *dev;
	struct s5000ap_cpif *cpif;
	struct dentry *debugfs;
	struct shm_region rgn[S5000AP_SHM_COUNT];
	u32 zmc_cp_addr;
};

static struct s5000ap_shm *shm_default;

static const char * const shm_name[S5000AP_SHM_COUNT] = {
	"boot", "cp", "vss", "l2b", "ipc", "vparam", "zmc", "log",
};

static const char * const src_name[S5000AP_CPIF_MEM_COUNT] = {
	"modem-if", "modem-spare", "cp-ram-log",
};

struct s5000ap_shm *s5000ap_shm_get_default(void)
{
	return shm_default;
}
EXPORT_SYMBOL_GPL(s5000ap_shm_get_default);

void *s5000ap_shm_region(struct s5000ap_shm *shm, enum s5000ap_shm_id id,
			 u32 *size)
{
	if (!shm || id >= S5000AP_SHM_COUNT || !shm->rgn[id].valid)
		return NULL;
	if (size)
		*size = shm->rgn[id].size;
	return shm->rgn[id].base;
}
EXPORT_SYMBOL_GPL(s5000ap_shm_region);

/*
 * Umieszcza region w obrebie wskazanego zrodla.
 * Odrzuca przepelnienie offset + size oraz wyjscie poza rozmiar zrodla.
 */
static int shm_place(struct s5000ap_shm *shm, enum s5000ap_shm_id id,
		     enum s5000ap_cpif_mem src, u32 offset, u32 size)
{
	struct shm_region *r = &shm->rgn[id];
	resource_size_t src_size = 0;
	void *src_base;
	u32 end;

	r->src = src;
	r->offset = offset;
	r->size = size;
	r->valid = false;
	r->base = NULL;

	if (!size) {
		dev_warn(shm->dev, "region %s ma zerowy rozmiar\n",
			 shm_name[id]);
		return -EINVAL;
	}
	if (check_add_overflow(offset, size, &end)) {
		dev_err(shm->dev, "region %s: przepelnienie 0x%x + 0x%x\n",
			shm_name[id], offset, size);
		return -ERANGE;
	}

	src_base = s5000ap_cpif_memory(shm->cpif, src, &src_size);
	if (!src_base) {
		dev_warn(shm->dev, "region %s: zrodlo %s niedostepne\n",
			 shm_name[id], src_name[src]);
		return -ENODEV;
	}
	if (end > src_size) {
		dev_err(shm->dev,
			"region %s: 0x%x poza %s (rozmiar 0x%llx)\n",
			shm_name[id], end, src_name[src],
			(unsigned long long)src_size);
		return -ERANGE;
	}

	r->base = src_base + offset;
	r->valid = true;
	return 0;
}

static int shm_read_pair(struct device_node *np, const char *base_name,
			 u32 *offset, u32 *size)
{
	char prop[48];
	int ret;

	snprintf(prop, sizeof(prop), "shmem,%s-offset", base_name);
	ret = of_property_read_u32(np, prop, offset);
	if (ret)
		return ret;
	snprintf(prop, sizeof(prop), "shmem,%s-size", base_name);
	return of_property_read_u32(np, prop, size);
}

static int shm_status_show(struct seq_file *s, void *unused)
{
	struct s5000ap_shm *shm = s->private;
	unsigned int i;

	for (i = 0; i < S5000AP_CPIF_MEM_COUNT; i++) {
		resource_size_t size = 0;
		void *base = s5000ap_cpif_memory(shm->cpif, i, &size);

		seq_printf(s, "zrodlo %-12s %-9s rozmiar=0x%llx\n", src_name[i],
			   base ? "zmapowane" : "brak",
			   (unsigned long long)size);
	}
	seq_printf(s, "zmc_cp_addr=0x%08x\n", shm->zmc_cp_addr);

	for (i = 0; i < S5000AP_SHM_COUNT; i++) {
		struct shm_region *r = &shm->rgn[i];

		seq_printf(s,
			   "region %-7s %-7s zrodlo=%-12s offset=0x%08x rozmiar=0x%08x\n",
			   shm_name[i], r->valid ? "gotowy" : "brak",
			   src_name[r->src], r->offset, r->size);
	}
	seq_puts(s, "CP w resecie; zadne pole IPC nie zostalo zapisane\n");
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(shm_status);

static int s5000ap_shm_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct s5000ap_shm *shm;
	u32 cp_size, vss_off, vss_size, l2b_off, l2b_size;
	u32 ipc_off, ipc_size, vpa_off, vpa_size, log_off, log_size;
	resource_size_t spare_size = 0, log_region_size = 0;
	unsigned int i, ready = 0;
	int ret;

	shm = devm_kzalloc(&pdev->dev, sizeof(*shm), GFP_KERNEL);
	if (!shm)
		return -ENOMEM;
	shm->dev = &pdev->dev;

	shm->cpif = s5000ap_cpif_get_default();
	if (!shm->cpif)
		return dev_err_probe(&pdev->dev, -EPROBE_DEFER,
				     "CPIF jeszcze niegotowy\n");

	ret = of_property_read_u32(np, "shmem,cp-size", &cp_size);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "brak shmem,cp-size\n");
	if (shm_read_pair(np, "vss", &vss_off, &vss_size) ||
	    shm_read_pair(np, "l2b", &l2b_off, &l2b_size) ||
	    shm_read_pair(np, "ipc", &ipc_off, &ipc_size) ||
	    shm_read_pair(np, "vparam", &vpa_off, &vpa_size) ||
	    shm_read_pair(np, "log", &log_off, &log_size))
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "niekompletny opis regionow w DT\n");

	if (of_property_read_u32(np, "shmem,zmc-cp-address", &shm->zmc_cp_addr))
		shm->zmc_cp_addr = 0x50000000;

	/* modem_if: CP, VSS, L2B, IPC, VPARAM */
	shm_place(shm, S5000AP_SHM_CP, S5000AP_CPIF_MEM_MODEM_IF, 0, cp_size);
	shm_place(shm, S5000AP_SHM_VSS, S5000AP_CPIF_MEM_MODEM_IF,
		  vss_off, vss_size);
	shm_place(shm, S5000AP_SHM_L2B, S5000AP_CPIF_MEM_MODEM_IF,
		  l2b_off, l2b_size);
	shm_place(shm, S5000AP_SHM_IPC, S5000AP_CPIF_MEM_MODEM_IF,
		  ipc_off, ipc_size);
	shm_place(shm, S5000AP_SHM_VPARAM, S5000AP_CPIF_MEM_MODEM_IF,
		  vpa_off, vpa_size);
	/* boot obejmuje CP + VSS, tak jak vendorowe shm_get_boot_region() */
	shm_place(shm, S5000AP_SHM_BOOT, S5000AP_CPIF_MEM_MODEM_IF, 0,
		  cp_size + vss_size);

	/* ZMC: cale modem_spare, adres CP wedlug CP_LINEAR_WA */
	if (s5000ap_cpif_memory(shm->cpif, S5000AP_CPIF_MEM_SPARE, &spare_size))
		shm_place(shm, S5000AP_SHM_ZMC, S5000AP_CPIF_MEM_SPARE, 0,
			  (u32)spare_size);
	else
		shm->rgn[S5000AP_SHM_ZMC].src = S5000AP_CPIF_MEM_SPARE;

	/*
	 * LOG: osobny reserved-memory. log_offset z tabeli MEM jest rowny
	 * rozmiarowi modem_if, wiec celowo go tu nie uzywamy jako offsetu.
	 */
	if (s5000ap_cpif_memory(shm->cpif, S5000AP_CPIF_MEM_RAM_LOG,
				&log_region_size)) {
		if (log_size != log_region_size)
			dev_warn(&pdev->dev,
				 "log: DT 0x%x, reserved-memory 0x%llx\n",
				 log_size, (unsigned long long)log_region_size);
		shm_place(shm, S5000AP_SHM_LOG, S5000AP_CPIF_MEM_RAM_LOG, 0,
			  (u32)min_t(resource_size_t, log_size,
				     log_region_size));
	} else {
		shm->rgn[S5000AP_SHM_LOG].src = S5000AP_CPIF_MEM_RAM_LOG;
		shm->rgn[S5000AP_SHM_LOG].size = log_size;
		dev_warn(&pdev->dev,
			 "log: brak obszaru cp_ram_logging; log niedostepny\n");
	}

	for (i = 0; i < S5000AP_SHM_COUNT; i++)
		if (shm->rgn[i].valid)
			ready++;

	platform_set_drvdata(pdev, shm);
	shm_default = shm;

	shm->debugfs = debugfs_create_dir("s5000ap_shm", NULL);
	debugfs_create_file("status", 0400, shm->debugfs, shm, &shm_status_fops);

	dev_info(&pdev->dev,
		 "SHM gotowe: %u/%u regionow; CP nietkniety\n",
		 ready, S5000AP_SHM_COUNT);
	return 0;
}

static void s5000ap_shm_remove(struct platform_device *pdev)
{
	struct s5000ap_shm *shm = platform_get_drvdata(pdev);

	debugfs_remove_recursive(shm->debugfs);
	shm->debugfs = NULL;
	shm_default = NULL;
}

static const struct of_device_id s5000ap_shm_of_match[] = {
	{ .compatible = "samsung,exynos9820-s5000ap-shm" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5000ap_shm_of_match);

static struct platform_driver s5000ap_shm_driver = {
	.probe = s5000ap_shm_probe,
	.remove = s5000ap_shm_remove,
	.driver = {
		.name = "s5000ap-shm",
		.of_match_table = s5000ap_shm_of_match,
	},
};
module_platform_driver(s5000ap_shm_driver);

MODULE_DESCRIPTION("Pamiec wspoldzielona CP S5000AP (Exynos 9820)");
MODULE_LICENSE("GPL");
