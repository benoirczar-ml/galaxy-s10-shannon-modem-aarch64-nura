// SPDX-License-Identifier: GPL-2.0-only
/*
 * Sekwencja startowa CP dla Samsung S5000AP — kazdy krok osobno i recznie.
 *
 * Vendorowy modem_ctrl_s5000ap robi wszystko w jednym `modem_on()`, razem z
 * zapisem AP2CP_CFG. Tutaj jest to rozbite na cztery niezalezne kroki w
 * debugfs, bo to wlasnie przedwczesny AP2CP_CFG zawiesil kiedys caly SoC:
 *
 *   1. cp_init   - sekwencja pmucal_cp_init: CP_CTRL_S bit3 przez TrustZone,
 *                  CP_CONFIGURATION bit0, czekanie na CP_STATUS i CP_IN.
 *                  Zasila blok CP, ale NIE uruchamia na nim kodu.
 *   2. verify    - SMC security_request: sprawdzenie podpisu firmware.
 *   3. status    - odczyt PMU, CP_CTRL przez SMC i bitow statusu z ISSR.
 *   4. release   - zapis AP2CP_CFG=1, czyli faktyczny start CP.
 *                  ZABLOKOWANY: wymaga udanego verify oraz jawnego tokenu.
 *
 * Firmware trafia do regionu boot osobno, przez /dev/umts_boot0.
 */

#include <linux/arm-smccc.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/seq_file.h>

#include "s5000ap-cpif.h"
#include "s5000ap-link.h"

/* PMU CP */
#define PMU_CP_CONFIGURATION	0x3000
#define PMU_CP_STATUS		0x3004
#define PMU_CP_CTRL_NS		0x3010
#define PMU_CP_CTRL_S		0x3014
#define PMU_CP_OUT		0x3020
#define PMU_CP_IN		0x3024

#define CP_STATUS_BIT		BIT(0)
#define CP_IN_READY_BIT		BIT(4)
#define CP_CTRL_S_INIT_BIT	BIT(3)

/* TrustZone */
#define SMC_ID			0x82000700
#define SMC_ID_CLK		0x82001011
#define SSS_CLK_ENABLE		0
#define SSS_CLK_DISABLE		1
#define SMC_READ_CTRL		0x3
#define SMC_WRITE_CTRL		0x4
#define SMC_CP_CTRL_S		0
#define SMC_CP_CTRL_NS		1
#define MODE_CP_CHECK_CONTINUE	0x8
#define CP_CHECK_SIGN_NOT_FINISH 0x100
#define CP_NO_ERROR		0
#define MAX_SIGN_TRY		0x1000

/* Baza fizyczna modem_if; wchodzi do pola mode, bo S5000AP uzywa CP memory map. */
#define CP_PHYS_BASE		0xf0000000

/* Bitfieldy statusu z DT Samsunga (mbx_cp2ap_united_status = ISSR[3]) */
#define MBX_CP2AP_STATUS	3
#define MBX_AP2CP_STATUS	2
#define SBI_CP_STATUS_MASK	0xf
#define SBI_CP_STATUS_POS	1
#define SBI_LTE_ACTIVE_MASK	0x1
#define SBI_LTE_ACTIVE_POS	5
#define SBI_PDA_ACTIVE_MASK	0x1
#define SBI_PDA_ACTIVE_POS	5
#define SBI_SYS_REV_MASK	0xff
#define SBI_SYS_REV_POS		6
#define SBI_DS_DET_MASK		0x3
#define SBI_DS_DET_POS		14
#define SBI_EXT_BACKTRACE_MASK	0x1
#define SBI_EXT_BACKTRACE_POS	17
#define SBI_AP_STATUS_MASK	0xf
#define SBI_AP_STATUS_POS	1
#define MEM_BOOT_MAGIC		0x424F4F54	/* "BOOT" */
#define MEM_DUMP_MAGIC		0x44554D50	/* "DUMP" */

static const char * const smc_err_name[] = {
	"CP_NO_ERROR", "CP_NOT_ALIGN_64KB", "CP_MEM_TOO_BIG",
	"CP_FLAG_OUT_RANGE", "CP_WRONG_TZASC_REGION_NUM", "CP_WRONG_BL_SIZE",
	"CP_MEM_OUT_OF_RANGE", "CP_NOT_ALIGN_16B", "CP_MEM_IN_SECURE_DRAM",
	"CP_ASP_ENABLE_FAIL", "CP_ASP_DISABLE_FAIL", "CP_NOT_WORKING",
	"CP_ALREADY_WORKING", "CP_ALREADY_DUMP_MODE", "CP_NOT_VALID_MAGIC",
	"CP_SHOULD_BE_DISABLE", "CP_ALREADY_ENABLE_CPMEM_ON",
	"CP_ALREADY_SET_WND", "CP_FAIL_TO_SET_WND", "CP_INVALID_CP_BASE",
	"CP_CORRUPTED_CP_MEM_INFO", "CP_WHILE_CHECKING_SIGN",
	"CP_NOT_WHILE_CHECKING_SIGN", "CP_IS_IN_INVALID_STATE",
	"CP_IS_IN_INVALID_STATE2", "CP_ERR_WHILE_CP_SIGN_CHECK",
};

struct ctrl_state {
	struct s5000ap_cpif *cpif;
	void __iomem *pmu;
	struct dentry *debugfs;

	bool cp_init_done;
	bool verify_done;
	bool verify_ok;
	u32 verify_result;
	u32 verify_bl_size;
	u32 verify_main_size;
	bool released;
	u32 sys_rev;
	u32 ds_det;
	u32 cplog;
};

static struct ctrl_state ctrl;

static unsigned long ctrl_smc(unsigned long a0, unsigned long a1,
			      unsigned long a2, unsigned long a3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(a0, a1, a2, a3, 0, 0, 0, 0, &res);
	return res.a0;
}

/* CP_CTRL_* sa rejestrami bezpiecznymi: 32 bity w dwoch polowkach po 16. */
static int ctrl_read_cp_ctrl(u32 reg, u32 *val)
{
	unsigned long lo, hi;

	lo = ctrl_smc(SMC_ID, SMC_READ_CTRL, 0, reg);
	if (lo & 0xffff)
		return -EIO;
	hi = ctrl_smc(SMC_ID, SMC_READ_CTRL, 1, reg);
	if (hi & 0xffff)
		return -EIO;
	*val = ((u32)(hi >> 16) << 16) | (u32)((lo >> 16) & 0xffff);
	return 0;
}

static int ctrl_update_cp_ctrl(u32 reg, u32 mask, u32 value)
{
	unsigned long ret;
	u32 cur;
	int err;

	err = ctrl_read_cp_ctrl(reg, &cur);
	if (err)
		return err;

	value = (cur & ~mask) | (value & mask);
	ret = ctrl_smc(SMC_ID, SMC_WRITE_CTRL, value, reg);
	if ((long)ret > 0)
		return -EIO;
	return 0;
}

static int ctrl_wait_bit(void __iomem *reg, u32 bit, unsigned int ms)
{
	unsigned int i;

	for (i = 0; i < ms * 10; i++) {
		if (readl(reg) & bit)
			return 0;
		usleep_range(100, 200);
	}
	return -ETIMEDOUT;
}

/* --- krok 1: pmucal_cp_init --- */

static int ctrl_do_cp_init(void)
{
	int ret;

	if (readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT) {
		pr_info("s5000ap-ctrl: CP juz zainicjalizowany\n");
		ctrl.cp_init_done = true;
		return 0;
	}

	/* 1/4: CP_CTRL_S |= BIT(3), przez TrustZone */
	ret = ctrl_update_cp_ctrl(SMC_CP_CTRL_S, CP_CTRL_S_INIT_BIT,
				  CP_CTRL_S_INIT_BIT);
	if (ret) {
		pr_err("s5000ap-ctrl: zapis CP_CTRL_S nieudany\n");
		return ret;
	}

	/* 2/4: CP_CONFIGURATION |= BIT(0) — zasilenie bloku CP */
	writel(readl(ctrl.pmu + PMU_CP_CONFIGURATION) | CP_STATUS_BIT,
	       ctrl.pmu + PMU_CP_CONFIGURATION);

	/* 3/4: czekaj na CP_STATUS bit0 */
	ret = ctrl_wait_bit(ctrl.pmu + PMU_CP_STATUS, CP_STATUS_BIT, 100);
	if (ret) {
		pr_err("s5000ap-ctrl: CP_STATUS nie wstal (0x%08x)\n",
		       readl(ctrl.pmu + PMU_CP_STATUS));
		return ret;
	}

	/* 4/4: czekaj na CP_IN bit4 */
	ret = ctrl_wait_bit(ctrl.pmu + PMU_CP_IN, CP_IN_READY_BIT, 100);
	if (ret) {
		pr_err("s5000ap-ctrl: CP_IN nie zglosil gotowosci (0x%08x)\n",
		       readl(ctrl.pmu + PMU_CP_IN));
		return ret;
	}

	ctrl.cp_init_done = true;
	pr_info("s5000ap-ctrl: cp_init OK; blok CP zasilony, kod jeszcze nie startuje\n");
	return 0;
}

/* --- krok 2: weryfikacja podpisu firmware --- */

static int ctrl_do_verify(u32 bl_size, u32 main_size)
{
	unsigned long mode = CP_PHYS_BASE;	/* mode 0 | baza CP memory map */
	unsigned long err;
	unsigned int try = 0;

	if (!ctrl.cp_init_done) {
		pr_err("s5000ap-ctrl: najpierw cp_init\n");
		return -EPERM;
	}

	ctrl_smc(SMC_ID_CLK, SSS_CLK_ENABLE, 0, 0);
	err = ctrl_smc(SMC_ID, mode, bl_size, main_size);
	while (err == CP_CHECK_SIGN_NOT_FINISH && try < MAX_SIGN_TRY) {
		try++;
		err = ctrl_smc(SMC_ID, MODE_CP_CHECK_CONTINUE, 0, 0);
	}
	ctrl_smc(SMC_ID_CLK, SSS_CLK_DISABLE, 0, 0);

	ctrl.verify_done = true;
	ctrl.verify_result = (u32)err;
	ctrl.verify_ok = (err == CP_NO_ERROR);
	ctrl.verify_bl_size = bl_size;
	ctrl.verify_main_size = main_size;

	pr_info("s5000ap-ctrl: verify mode=0x%lx bl=0x%x main=0x%x -> 0x%lx (%s), prob=%u\n",
		mode, bl_size, main_size, err,
		err < ARRAY_SIZE(smc_err_name) ? smc_err_name[err] : "?", try);

	return ctrl.verify_ok ? 0 : -EIO;
}

/* --- reset CP: pozwala powtorzyc start bez restartu telefonu --- */

static int ctrl_do_reset(void)
{
	int ret;

	/* pmucal cp_reset_assert: CP_CONFIGURATION bit0 = 0, czekaj na status */
	writel(readl(ctrl.pmu + PMU_CP_CONFIGURATION) & ~CP_STATUS_BIT,
	       ctrl.pmu + PMU_CP_CONFIGURATION);

	ret = 0;
	if (readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT) {
		unsigned int i;

		for (i = 0; i < 1000; i++) {
			if (!(readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT))
				break;
			usleep_range(100, 200);
		}
		if (readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT)
			ret = -ETIMEDOUT;
	}

	ctrl.released = false;
	ctrl.cp_init_done = false;
	ctrl.verify_done = false;
	ctrl.verify_ok = false;

	pr_info("s5000ap-ctrl: reset CP: CP_STATUS=0x%08x (%d)\n",
		readl(ctrl.pmu + PMU_CP_STATUS), ret);
	return ret;
}

/*
 * Pola statusu AP w ISSR[2], ktore vendorowe init_mailbox_regs() ustawia
 * PRZED zwolnieniem CP. CP czyta je przy starcie, wiec zmiana po release
 * nie ma skutku — trzeba zrobic reset i przejsc sekwencje od nowa.
 */
static void ctrl_set_ap_status(u32 sys_rev, u32 ds_det, u32 cplog)
{
	ctrl.sys_rev = sys_rev;
	ctrl.ds_det = ds_det;
	ctrl.cplog = cplog;

	s5000ap_cpif_update(ctrl.cpif, MBX_AP2CP_STATUS, sys_rev,
			    SBI_SYS_REV_MASK, SBI_SYS_REV_POS);
	s5000ap_cpif_update(ctrl.cpif, MBX_AP2CP_STATUS, ds_det,
			    SBI_DS_DET_MASK, SBI_DS_DET_POS);
	s5000ap_cpif_update(ctrl.cpif, MBX_AP2CP_STATUS, cplog,
			    SBI_EXT_BACKTRACE_MASK, SBI_EXT_BACKTRACE_POS);

	pr_info("s5000ap-ctrl: ap_status sys_rev=0x%x ds_det=%u cplog=%u -> ISSR[2]=0x%08x\n",
		sys_rev, ds_det, cplog,
		s5000ap_cpif_read_issr(ctrl.cpif, MBX_AP2CP_STATUS));
}

/* --- krok 4: release (zablokowany) --- */

#define RELEASE_TOKEN	"WYPUSC-CP"

static int ctrl_do_release(void)
{
	void __iomem *cfg = s5000ap_cpif_mmio(ctrl.cpif,
					      S5000AP_CPIF_MMIO_AP2CP_CFG);

	if (!ctrl.cp_init_done) {
		pr_err("s5000ap-ctrl: release bez cp_init — odmowa\n");
		return -EPERM;
	}
	if (!ctrl.verify_ok) {
		pr_err("s5000ap-ctrl: release bez udanego verify — odmowa\n");
		return -EPERM;
	}
	if (!cfg)
		return -ENODEV;

	/* PDA active: AP zglasza sie CP zanim ten wystartuje */
	s5000ap_cpif_update(ctrl.cpif, MBX_AP2CP_STATUS, 1,
			    SBI_PDA_ACTIVE_MASK, SBI_PDA_ACTIVE_POS);

	/* Zapis bez odczytu zwrotnego — patrz komentarz w ctrl_status_show(). */
	pr_info("s5000ap-ctrl: AP2CP_CFG <- 1\n");
	ctrl.released = true;
	writel(1, cfg);
	pr_info("s5000ap-ctrl: AP2CP_CFG zapisane; stan czytaj z CP_STATUS i ISSR\n");
	return 0;
}

/* --- debugfs --- */

static int ctrl_status_show(struct seq_file *s, void *unused)
{
	u32 v;

	seq_printf(s, "CP_CONFIGURATION=0x%08x\n",
		   readl(ctrl.pmu + PMU_CP_CONFIGURATION));
	seq_printf(s, "CP_STATUS=0x%08x (zasilony=%u)\n",
		   readl(ctrl.pmu + PMU_CP_STATUS),
		   !!(readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT));
	seq_printf(s, "CP_OUT=0x%08x\n", readl(ctrl.pmu + PMU_CP_OUT));
	seq_printf(s, "CP_IN=0x%08x (gotowy=%u)\n",
		   readl(ctrl.pmu + PMU_CP_IN),
		   !!(readl(ctrl.pmu + PMU_CP_IN) & CP_IN_READY_BIT));

	if (!ctrl_read_cp_ctrl(SMC_CP_CTRL_S, &v))
		seq_printf(s, "CP_CTRL_S=0x%08x (bit3=%u)\n", v,
			   !!(v & CP_CTRL_S_INIT_BIT));
	else
		seq_puts(s, "CP_CTRL_S=<SMC nieudany>\n");
	if (!ctrl_read_cp_ctrl(SMC_CP_CTRL_NS, &v))
		seq_printf(s, "CP_CTRL_NS=0x%08x\n", v);
	else
		seq_puts(s, "CP_CTRL_NS=<SMC nieudany>\n");

	seq_printf(s, "cp_status=0x%x lte_active=%u pda_active=%u\n",
		   s5000ap_cpif_extract(ctrl.cpif, MBX_CP2AP_STATUS,
					SBI_CP_STATUS_MASK, SBI_CP_STATUS_POS),
		   s5000ap_cpif_extract(ctrl.cpif, MBX_CP2AP_STATUS,
					SBI_LTE_ACTIVE_MASK, SBI_LTE_ACTIVE_POS),
		   s5000ap_cpif_extract(ctrl.cpif, MBX_AP2CP_STATUS,
					SBI_PDA_ACTIVE_MASK, SBI_PDA_ACTIVE_POS));

	/*
	 * AP2CP_CFG jest TYLKO DO ZAPISU ze strony niezabezpieczonej.
	 * readl() na nim konczy sie synchronous external abort i zabija SoC
	 * (sprawdzone na zywo). Dlatego trzymamy ostatnio zapisana wartosc
	 * w software i nigdy tego rejestru nie czytamy.
	 */
	seq_printf(s, "AP2CP_CFG: zapisane=%s (rejestr tylko do zapisu)\n",
		   ctrl.released ? "1" : "nic");

	seq_printf(s, "ap_status ISSR[2]=0x%08x sys_rev=0x%x ds_det=%u cplog=%u\n",
		   s5000ap_cpif_read_issr(ctrl.cpif, MBX_AP2CP_STATUS),
		   ctrl.sys_rev, ctrl.ds_det, ctrl.cplog);
	seq_printf(s, "krok cp_init=%u verify=%u verify_ok=%u release=%u\n",
		   ctrl.cp_init_done, ctrl.verify_done, ctrl.verify_ok,
		   ctrl.released);
	if (ctrl.verify_done)
		seq_printf(s, "verify: bl=0x%x main=0x%x wynik=0x%x (%s)\n",
			   ctrl.verify_bl_size, ctrl.verify_main_size,
			   ctrl.verify_result,
			   ctrl.verify_result < ARRAY_SIZE(smc_err_name) ?
			   smc_err_name[ctrl.verify_result] : "?");
	if (!ctrl.verify_ok)
		seq_puts(s, "release zablokowany: potrzebny udany verify i token\n");
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ctrl_status);

static ssize_t ctrl_cp_init_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	int ret = ctrl_do_cp_init();

	return ret ? ret : len;
}

static const struct file_operations ctrl_cp_init_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_cp_init_write,
};

/* "bl_size main_size" szesnastkowo, np. "1ff0 262cd40" */
static ssize_t ctrl_verify_write(struct file *f, const char __user *b,
				 size_t len, loff_t *pos)
{
	u32 bl, main_sz;
	char buf[64];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';

	if (sscanf(buf, "%x %x", &bl, &main_sz) != 2) {
		pr_err("s5000ap-ctrl: podaj \"bl_size main_size\" hex\n");
		return -EINVAL;
	}

	ret = ctrl_do_verify(bl, main_sz);
	return ret ? ret : len;
}

static const struct file_operations ctrl_verify_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_verify_write,
};

static ssize_t ctrl_reset_write(struct file *f, const char __user *b,
				size_t len, loff_t *pos)
{
	int ret = ctrl_do_reset();

	return ret ? ret : len;
}

static const struct file_operations ctrl_reset_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_reset_write,
};

/* "sys_rev ds_det cplog", sys_rev szesnastkowo */
static ssize_t ctrl_ap_status_write(struct file *f, const char __user *b,
				    size_t len, loff_t *pos)
{
	u32 sys_rev, ds_det, cplog;
	char buf[64];

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';

	if (sscanf(buf, "%x %u %u", &sys_rev, &ds_det, &cplog) != 3) {
		pr_err("s5000ap-ctrl: podaj \"sys_rev ds_det cplog\"\n");
		return -EINVAL;
	}
	if (sys_rev > SBI_SYS_REV_MASK || ds_det > SBI_DS_DET_MASK || cplog > 1)
		return -ERANGE;

	ctrl_set_ap_status(sys_rev, ds_det, cplog);
	return len;
}

static const struct file_operations ctrl_ap_status_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_ap_status_write,
};

static ssize_t ctrl_release_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	char buf[32];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	strim(buf);

	if (strcmp(buf, RELEASE_TOKEN)) {
		pr_err("s5000ap-ctrl: zly token; wymagane \"%s\"\n",
		       RELEASE_TOKEN);
		return -EACCES;
	}

	ret = ctrl_do_release();
	return ret ? ret : len;
}

static const struct file_operations ctrl_release_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_release_write,
};

/*
 * NV write — zapis danych NV (nv_data.bin) do CP fizycznej pamięci NV.
 *
 * MEM tabela: NV ma CP addr = 0x45600000, AP offset = 0x5600000.
 *   → NV jest w regionie modem_if (jak BOOT/MAIN), nie w modem_spare.
 *   → AP fizyczna: modem_if base 0xf0000000 + 0x5600000 = 0xf5600000
 *   → CP fizyczna: 0x45600000 (0x40000000 + 0x5600000)
 *
 * Użycie: cat nv_data.bin > /sys/kernel/debug/s5000ap_ctrl/nv_write
 *
 * NV musi być wgrywane PO cp_init (CP zasilony, jeszcze nie resetowany)
 * i PRZED verify (przed TZASC lock).
 */
/*
 * --- dump_reset (vendor s5000ap_reset przed DUMP_START, cbd "Start CP BOOT
 * for CRASH DUMP"): wake CP (mailbox ch 1 = int_ap2cp_wakeup),
 * cal_cp_enable_dump_pc_no_pg (CP_OUT |= BIT(16)), cp_reset_assert,
 * 5-10 ms, cp_reset_release (CONFIG bit0=1, STATUS, CP_IN bit4).
 * Bootloader startuje po DUMP_START (magic DUMP + AP2CP_CFG=1) i czyta
 * zachowana pamiec po crashu.
 */
static int ctrl_do_dump_reset(void)
{
	int ret;

	s5000ap_cpif_raise_channel(ctrl.cpif, 1);
	usleep_range(5000, 10000);

	writel(readl(ctrl.pmu + PMU_CP_OUT) | BIT(16), ctrl.pmu + PMU_CP_OUT);

	writel(readl(ctrl.pmu + PMU_CP_CONFIGURATION) & ~CP_STATUS_BIT,
	       ctrl.pmu + PMU_CP_CONFIGURATION);
	ret = 0;
	{
		unsigned int i;

		for (i = 0; i < 1000 && (readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT); i++)
			usleep_range(100, 200);
		if (readl(ctrl.pmu + PMU_CP_STATUS) & CP_STATUS_BIT)
			ret = -ETIMEDOUT;
	}
	pr_info("s5000ap-ctrl: dump_reset assert: STATUS=0x%08x (%d)\n",
		readl(ctrl.pmu + PMU_CP_STATUS), ret);
	if (ret)
		return ret;
	usleep_range(5000, 10000);

	writel(readl(ctrl.pmu + PMU_CP_CONFIGURATION) | CP_STATUS_BIT,
	       ctrl.pmu + PMU_CP_CONFIGURATION);
	ret = ctrl_wait_bit(ctrl.pmu + PMU_CP_STATUS, CP_STATUS_BIT, 100);
	if (!ret)
		ret = ctrl_wait_bit(ctrl.pmu + PMU_CP_IN, CP_IN_READY_BIT, 100);
	pr_info("s5000ap-ctrl: dump_reset release: STATUS=0x%08x CP_IN=0x%08x CP_OUT=0x%08x (%d)\n",
		readl(ctrl.pmu + PMU_CP_STATUS), readl(ctrl.pmu + PMU_CP_IN),
		readl(ctrl.pmu + PMU_CP_OUT), ret);
	return ret;
}

static ssize_t ctrl_dump_reset_write(struct file *f, const char __user *b,
				     size_t len, loff_t *pos)
{
	int ret = ctrl_do_dump_reset();

	return ret ? ret : len;
}

static const struct file_operations ctrl_dump_reset_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_dump_reset_write,
};

/* vendor mbox_sw_reset: MCUCTLR |= BIT(MSWRST=0), udelay(5) */
static ssize_t ctrl_mbox_reset_write(struct file *f, const char __user *b,
				     size_t len, loff_t *pos)
{
	void __iomem *mb = s5000ap_cpif_mmio(ctrl.cpif, S5000AP_CPIF_MMIO_ISSR);

	if (!mb)
		return -ENODEV;
	pr_info("s5000ap-ctrl: mbox_sw_reset: MCUCTLR=0x%08x\n", readl(mb + 0x0));
	writel(readl(mb + 0x0) | BIT(0), mb + 0x0);
	udelay(5);
	pr_info("s5000ap-ctrl: mbox_sw_reset: po resecie ISSR[2]=0x%08x\n",
		s5000ap_cpif_read_issr(ctrl.cpif, MBX_AP2CP_STATUS));
	return len;
}

static const struct file_operations ctrl_mbox_reset_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_mbox_reset_write,
};

/*
 * dump_sec: cbd start_shannon310_dump "Request Security : dump mode":
 * SMC(SMC_ID, CP_BOOT_MODE_DUMP=1, bl_size, p_addr + ipc_off) - shm_ipc.c
 * shm_get_security_param2/3 (bez CP_NONSECURE_BOOT). Zapis: "bl_size" hex.
 */
#define CP_IPC_PHYS	(CP_PHYS_BASE + 0x0b200000)

static ssize_t ctrl_dump_sec_write(struct file *f, const char __user *b,
				   size_t len, loff_t *pos)
{
	unsigned long err;
	unsigned int try = 0;
	char buf[32];
	u32 bl;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%x", &bl) != 1)
		return -EINVAL;

	ctrl_smc(SMC_ID_CLK, SSS_CLK_ENABLE, 0, 0);
	err = ctrl_smc(SMC_ID, 1, bl, CP_IPC_PHYS);
	while (err == CP_CHECK_SIGN_NOT_FINISH && try < MAX_SIGN_TRY) {
		try++;
		err = ctrl_smc(SMC_ID, MODE_CP_CHECK_CONTINUE, 0, 0);
	}
	ctrl_smc(SMC_ID_CLK, SSS_CLK_DISABLE, 0, 0);
	pr_info("s5000ap-ctrl: dump_sec mode=1 bl=0x%x ipc=0x%lx -> 0x%lx (%s), prob=%u\n",
		bl, (unsigned long)CP_IPC_PHYS, err,
		err < ARRAY_SIZE(smc_err_name) ? smc_err_name[err] : "?", try);
	return err == CP_NO_ERROR ? len : -EIO;
}

static const struct file_operations ctrl_dump_sec_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_dump_sec_write,
};

/*
 * smc_req: surowe shmem_security_request: "mode p2 p3" (hex).
 * mode 2 = CP_BOOT_RE_INIT (cbd: "Request Security : non-secure mode", 0, 0)
 * mode 1 = CP_BOOT_MODE_DUMP (bl_size, IPC phys), mode 0 -> uzyj "verify".
 */
static ssize_t ctrl_smc_req_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	unsigned long err;
	unsigned int try = 0;
	char buf[64];
	u32 mode, p2, p3;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%x %x %x", &mode, &p2, &p3) != 3)
		return -EINVAL;
	if (mode != 1 && mode != 2)
		return -EINVAL;

	ctrl_smc(SMC_ID_CLK, SSS_CLK_ENABLE, 0, 0);
	err = ctrl_smc(SMC_ID, mode, p2, p3);
	while (err == CP_CHECK_SIGN_NOT_FINISH && try < MAX_SIGN_TRY) {
		try++;
		err = ctrl_smc(SMC_ID, MODE_CP_CHECK_CONTINUE, 0, 0);
	}
	ctrl_smc(SMC_ID_CLK, SSS_CLK_DISABLE, 0, 0);
	pr_info("s5000ap-ctrl: smc_req mode=%u p2=0x%x p3=0x%x -> 0x%lx (%s), prob=%u\n",
		mode, p2, p3, err,
		err < ARRAY_SIZE(smc_err_name) ? smc_err_name[err] : "?", try);
	return err == CP_NO_ERROR ? len : -EIO;
}

static const struct file_operations ctrl_smc_req_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_smc_req_write,
};

/*
 * --- krok 5: dl_start (vendor: IOCTL_MODEM_DL_START) ---
 * shmem_start_download(): reset_ipc_map (head/tail wszystkich kolejek = 0)
 * + magic = MEM_BOOT_MAGIC (link_attrs ma DPRAM_MAGIC), potem
 * s5000ap_modem_boot_confirm(): ap_status = 1 w ISSR[2] (mask 0xf, pos 1).
 * Bramka jak w s5000ap_boot_on(): CP musi sam zglosic cp_status != 0.
 */
#define DL_START_TOKEN	"BOOT"

static int ctrl_do_dl_start(u32 want_magic, bool cfg_write)
{
	struct s5000ap_shm *shm = s5000ap_shm_get_default();
	u32 __iomem *ipc;
	u32 size = 0, cp_status, magic;
	int i;

	cp_status = s5000ap_cpif_extract(ctrl.cpif, MBX_CP2AP_STATUS,
					 SBI_CP_STATUS_MASK, SBI_CP_STATUS_POS);
	if (!cp_status && want_magic != MEM_DUMP_MAGIC) {
		pr_err("s5000ap-ctrl: dl_start: CP nie zglosil cp_status — odmowa\n");
		return -EPERM;
	}
	if (!shm)
		return -ENODEV;
	ipc = (u32 __iomem *)s5000ap_shm_region(shm, S5000AP_SHM_IPC, &size);
	if (!ipc || size < 40)
		return -ENODEV;

	/* reset_ipc_map: fmt_tx, fmt_rx, raw_tx, raw_rx head/tail (slowa 2..9) */
	for (i = 2; i < 10; i++)
		writel(0, ipc + i);
	wmb();
	writel(want_magic, ipc + 0);
	wmb();
	magic = readl(ipc + 0);
	if (magic != want_magic) {
		pr_err("s5000ap-ctrl: dl_start: magic 0x%08x != 0x%08x\n", magic, want_magic);
		return -EFAULT;
	}

	if (want_magic == MEM_DUMP_MAGIC && cfg_write) {
		/* vendor s5000ap_dump_start: AP2CP_CFG = 1 (tylko zapis!) */
		void __iomem *cfg = s5000ap_cpif_mmio(ctrl.cpif, S5000AP_CPIF_MMIO_AP2CP_CFG);

		if (cfg) {
			writel(1, cfg);
			pr_info("s5000ap-ctrl: dl_start DUMP: AP2CP_CFG <- 1\n");
		}
	}
	s5000ap_cpif_update(ctrl.cpif, MBX_AP2CP_STATUS, 1,
			    SBI_AP_STATUS_MASK, SBI_AP_STATUS_POS);
	pr_info("s5000ap-ctrl: dl_start: cp_status=%u magic=0x%08x ap_status=1 -> ISSR[2]=0x%08x\n",
		cp_status, want_magic, s5000ap_cpif_read_issr(ctrl.cpif, MBX_AP2CP_STATUS));
	return 0;
}

static ssize_t ctrl_dl_start_write(struct file *f, const char __user *b,
				   size_t len, loff_t *pos)
{
	char buf[16];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	if (!strncmp(buf, "BOOT", 4))
		ret = ctrl_do_dl_start(MEM_BOOT_MAGIC, false);
	else if (!strncmp(buf, "DUMPCFG", 7))
		ret = ctrl_do_dl_start(MEM_DUMP_MAGIC, true);	/* + AP2CP_CFG=1: po resecie wieszalo SoC */
	else if (!strncmp(buf, "DUMP", 4))
		ret = ctrl_do_dl_start(MEM_DUMP_MAGIC, false);	/* vendor shmem_start_upload */
	else
		return -EINVAL;
	return ret ? ret : len;
}

static const struct file_operations ctrl_dl_start_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_dl_start_write,
};

/*
 * --- krok 6: UDL na kanale BOOT (cbd: std_udl_req_resp) ---
 * cbd robi write(umts_boot0, &u32, 4); jadro vendora (misc_write ->
 * shmem_send IPC_BOOT -> xmit_udl -> udl_write) pakuje to w ramke SIPC5
 * {cfg=0xFC (START|PADDING, BOOT_ALIGNED), ch=215, len=8} + u32 LE i wstawia
 * do RAW TX bez przerwania. Odpowiedz CP pojawia sie w RAW RX.
 * "udl_req": "<hex> [irq]"  "udl_rx": podglad RAW RX  "udl_rx_ack": tail=head
 */
static struct s5000ap_shm_4mb *ctrl_ipc_map(void)
{
	struct s5000ap_shm *shm = s5000ap_shm_get_default();
	u32 size = 0;
	void *p;

	if (!shm)
		return NULL;
	p = s5000ap_shm_region(shm, S5000AP_SHM_IPC, &size);
	if (!p || size < sizeof(struct s5000ap_shm_4mb))
		return NULL;
	return p;
}

static ssize_t ctrl_udl_req_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	struct s5000ap_shm_4mb *m = ctrl_ipc_map();
	const u32 qs = S5000AP_SHM_4M_RAW_TX_SZ;
	u8 fr[8];
	char buf[32];
	u32 cmd, in, out, i, ch;
	bool irq;

	if (!m)
		return -ENODEV;
	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	if (sscanf(buf, "%x", &cmd) != 1)
		return -EINVAL;
	irq = strstr(buf, "irq") != NULL;
	ch = strstr(buf, "dump") ? 225 : SIPC5_CH_ID_BOOT_0;	/* DUMP_0 / BOOT_0 */

	if (READ_ONCE(m->magic) != (ch == 225 ? MEM_DUMP_MAGIC : S5000AP_BOOT_MAGIC)) {
		pr_err("s5000ap-ctrl: udl_req: zly magic dla kanalu %u — odmowa\n", ch);
		return -EPERM;
	}

	in = READ_ONCE(m->raw_tx_head);
	out = READ_ONCE(m->raw_tx_tail);
	dma_rmb();
	if (in >= qs || out >= qs)
		return -EIO;
	if (((out + qs - in - 1) % qs) < sizeof(fr))
		return -EBUSY;

	fr[0] = SIPC5_START_MASK | SIPC5_PADDING_EXIST;
	fr[1] = ch;
	fr[2] = sizeof(fr);
	fr[3] = 0;
	put_unaligned_le32(cmd, &fr[4]);
	for (i = 0; i < sizeof(fr); i++)
		m->raw_tx_buff[(in + i) % qs] = fr[i];
	dma_wmb();
	WRITE_ONCE(m->raw_tx_head, (in + sizeof(fr)) % qs);
	dma_wmb();

	if (irq) {
		s5000ap_cpif_write_issr(ctrl.cpif, 0,
			S5000AP_MASK_SEND_RAW | S5000AP_MASK_INT_VALID);
		s5000ap_cpif_raise_channel(ctrl.cpif, 0);
	}
	pr_info("s5000ap-ctrl: udl_req 0x%08x -> RAW TX head %u->%u%s\n",
		cmd, in, (u32)((in + sizeof(fr)) % qs), irq ? " +irq" : "");
	return len;
}

static const struct file_operations ctrl_udl_req_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_udl_req_write,
};

static int ctrl_udl_rx_show(struct seq_file *s, void *unused)
{
	struct s5000ap_shm_4mb *m = ctrl_ipc_map();
	const u32 qs = S5000AP_SHM_4M_RAW_RX_SZ;
	u32 in, out, n, i;

	if (!m)
		return -ENODEV;
	in = READ_ONCE(m->raw_rx_head);
	out = READ_ONCE(m->raw_rx_tail);
	dma_rmb();
	seq_printf(s, "magic=0x%08x access=0x%08x\n",
		   READ_ONCE(m->magic), READ_ONCE(m->access));
	seq_printf(s, "raw_tx head=%u tail=%u\n",
		   READ_ONCE(m->raw_tx_head), READ_ONCE(m->raw_tx_tail));
	seq_printf(s, "raw_rx head=%u tail=%u\n", in, out);
	seq_printf(s, "fmt_tx head=%u tail=%u fmt_rx head=%u tail=%u\n",
		   READ_ONCE(m->fmt_tx_head), READ_ONCE(m->fmt_tx_tail),
		   READ_ONCE(m->fmt_rx_head), READ_ONCE(m->fmt_rx_tail));
	if (in >= qs || out >= qs)
		return 0;
	n = (in + qs - out) % qs;
	seq_printf(s, "raw_rx nieprzeczytane=%u B:", n);
	for (i = 0; i < min(n, 64u); i++)
		seq_printf(s, "%s%02x", (i % 16) ? " " : "\n  ",
			   (u8)m->raw_rx_buff[(out + i) % qs]);
	seq_puts(s, "\n");
	return 0;
}

static int ctrl_udl_rx_open(struct inode *inode, struct file *file)
{
	return single_open(file, ctrl_udl_rx_show, NULL);
}

static const struct file_operations ctrl_udl_rx_fops = {
	.owner = THIS_MODULE,
	.open = ctrl_udl_rx_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

static ssize_t ctrl_udl_rx_ack_write(struct file *f, const char __user *b,
				     size_t len, loff_t *pos)
{
	struct s5000ap_shm_4mb *m = ctrl_ipc_map();
	u32 in;

	if (!m)
		return -ENODEV;
	in = READ_ONCE(m->raw_rx_head);
	if (in >= S5000AP_SHM_4M_RAW_RX_SZ)
		return -EIO;
	dma_mb();
	WRITE_ONCE(m->raw_rx_tail, in);
	dma_wmb();
	pr_info("s5000ap-ctrl: udl_rx_ack tail=%u\n", in);
	return len;
}

static const struct file_operations ctrl_udl_rx_ack_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_udl_rx_ack_write,
};

/*
 * --- krok 7: SBD (vendor: cmd_init_start_handler -> init_sbd_link) ---
 * Wierna kopia link_device_memory_sbd.c dla DT beyond1lte EUR OPEN
 * (dtbo z telefonu): 10 kanalow link, kolejnosc init_ctrl_tables().
 * Baza SBD = poczatek regionu IPC (ten sam co mapa legacy 4 MiB).
 *   CTRL 0..1K (magic/access legacy zostaja), CMD 1K..2K,
 *   DESC 2K..64K (zerowany), BUFF od 64K.
 * multipdp (zerocopy): bufory DL nie sa podsuwane (allocate_data_in_advance
 * pominiete) - dane pakietowe pozniej.
 */
#define SBD_CTRL_RGN		0x0
#define SBD_DESC_RGN		0x800
#define SBD_DESC_END		0x10000
#define SBD_BUFF_RGN		0x10000
#define SBD_MAX_CH		32
#define SBD_UL			0
#define SBD_DL			1
#define CMD_INIT_START		0x0001
#define CMD_INIT_END		0x0002
#define CMD_PHONE_START		0x0008
#define CMD_PIF_INIT_DONE	0x000D
#define MASK_CMD_VALID_		0x0040
#define MASK_INT_VALID_		0x0080
#define MEM_IPC_MAGIC_		0xAA

struct sbd_rb_desc_ {
	u16 ch, reserved, direction, signaling;
	u32 sig_mask;
	u16 length, id, buff_size, payload_offset;
} __packed;

struct sbd_rb_channel_ {
	u32 ul_rbd_offset, ul_sbdv_offset, dl_rbd_offset, dl_sbdv_offset;
} __packed;

struct sbd_global_desc_ {
	u32 version, num_channels, rbps_offset;
	struct sbd_rb_channel_ rb_ch[SBD_MAX_CH];
	struct sbd_rb_desc_ rb_desc[SBD_MAX_CH][2];
} __packed;

struct sbd_ch_cfg {
	u16 ch;
	u16 len[2];
	u16 bsz[2];
};

static const struct sbd_ch_cfg sbd_cfg[] = {
	{  35, { 16,  16 }, { 2048, 2048 } },	/* umts_cass */
	{ 235, { 16,  32 }, { 4096, 4096 } },	/* umts_ipc0 */
	{ 236, { 16,  32 }, { 4096, 4096 } },	/* umts_ipc1 */
	{ 245, { 16, 512 }, { 2048, 2048 } },	/* umts_rfs0 */
	{   1, { 32,  64 }, { 2048, 2048 } },	/* umts_csd */
	{  25, { 16,  16 }, { 2048, 2048 } },	/* umts_router */
	{  28, { 16, 128 }, { 2048, 2048 } },	/* umts_dm0 */
	{ 244, { 16,  32 }, { 2048, 2048 } },	/* ipc_loopback0 */
	{  10, { 256, 256 }, { 2048, 2048 } },	/* multipdp_hiprio (QOS_HIPRIO) */
	{  11, { 512, 1024 }, { 2048, 8 } },	/* multipdp (QOS_NORMAL, zerocopy) */
};
#define SBD_NUM_CH	ARRAY_SIZE(sbd_cfg)

static struct {
	bool done;
	bool clk_done;
	u32 rbps_off, desc_end, buff_end;
} sbd;

/*
 * Tablica zegarow (vendor write_clk_table_to_shmem, przed INIT_END):
 * struct clock_table pod map->reserved = IPC+0x28. Blob buduje
 * userspace z ECT bootloadera (cbd-re/tools/mkclk.py). Limit: przed
 * etdac (IPC+0x7F8).
 */
#define CLK_TABLE_OFF	0x28
#define CLK_TABLE_MAX	(0x7F8 - CLK_TABLE_OFF)

static ssize_t ctrl_clk_table_write(struct file *f, const char __user *b,
				    size_t len, loff_t *pos)
{
	u8 *base = (u8 *)ctrl_ipc_map();
	void *buf;

	if (!base)
		return -ENODEV;
	if (*pos != 0 || len < 8 || len > CLK_TABLE_MAX)
		return -EINVAL;
	buf = memdup_user(b, len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (memcmp(buf, "CT0", 4)) {
		kfree(buf);
		return -EINVAL;
	}
	memcpy(base + CLK_TABLE_OFF, buf, len);
	wmb();
	kfree(buf);
	sbd.clk_done = true;
	*pos = len;
	pr_info("s5000ap-ctrl: clk_table %zu B -> IPC+0x%x\n", len, CLK_TABLE_OFF);
	return len;
}

static const struct file_operations ctrl_clk_table_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_clk_table_write,
};

static void ctrl_send_cmd(u16 cmd)
{
	u16 v = cmd | MASK_CMD_VALID_ | MASK_INT_VALID_;

	s5000ap_cpif_write_issr(ctrl.cpif, 0, v);
	s5000ap_cpif_raise_channel(ctrl.cpif, 0);
	pr_info("s5000ap-ctrl: AP->CP komenda 0x%04x (ISSR[0]=0x%04x)\n", cmd, v);
}

static int ctrl_do_sbd_init(void)
{
	u8 *base = (u8 *)ctrl_ipc_map();
	struct sbd_global_desc_ *g;
	u32 desc = SBD_DESC_RGN, buff = SBD_BUFF_RGN, ipc_size = 0;
	unsigned int i, dir, k;

	if (!base)
		return -ENODEV;
	s5000ap_shm_region(s5000ap_shm_get_default(), S5000AP_SHM_IPC, &ipc_size);
	if (!s5000ap_cpif_extract(ctrl.cpif, MBX_CP2AP_STATUS,
				  SBI_LTE_ACTIVE_MASK, SBI_LTE_ACTIVE_POS)) {
		pr_err("s5000ap-ctrl: sbd_init: CP nie jest aktywny (lte_active=0)\n");
		return -EPERM;
	}

	memset(base + SBD_DESC_RGN, 0, SBD_DESC_END - SBD_DESC_RGN);

	g = (struct sbd_global_desc_ *)(base + desc);
	desc += sizeof(*g);
	sbd.rbps_off = desc;
	desc += sizeof(u16) * 2 * 2 * SBD_NUM_CH;	/* ULDL * RDWR */

	g->version = 1;
	g->num_channels = SBD_NUM_CH;
	g->rbps_offset = sbd.rbps_off;

	for (i = 0; i < SBD_NUM_CH; i++) {
		for (dir = SBD_UL; dir <= SBD_DL; dir++) {
			const struct sbd_ch_cfg *c = &sbd_cfg[i];
			struct sbd_rb_desc_ *rd = &g->rb_desc[i][dir];
			u32 len = c->len[dir], bsz = c->bsz[dir];
			u32 brgn = buff, addr_off, size_off;
			u32 *addr_v, *size_v;

			buff += len * bsz;
			addr_off = desc;
			desc += len * sizeof(u32);
			size_off = desc;
			desc += len * sizeof(u32);
			if (desc > SBD_DESC_END || buff > ipc_size) {
				pr_err("s5000ap-ctrl: sbd_init: brak miejsca (desc 0x%x buff 0x%x)\n",
				       desc, buff);
				return -ENOSPC;
			}
			addr_v = (u32 *)(base + addr_off);
			size_v = (u32 *)(base + size_off);
			for (k = 0; k < len; k++) {
				addr_v[k] = brgn + k * bsz;
				size_v[k] = 0;
			}

			rd->ch = c->ch;
			rd->direction = dir;
			rd->signaling = 1;
			rd->sig_mask = MASK_INT_VALID_ | 0x0001;	/* SEND_DATA */
			rd->length = len;
			rd->id = i;
			rd->buff_size = bsz;
			rd->payload_offset = 0;

			if (dir == SBD_UL) {
				g->rb_ch[i].ul_rbd_offset = (u8 *)rd - base;
				g->rb_ch[i].ul_sbdv_offset = addr_off;
			} else {
				g->rb_ch[i].dl_rbd_offset = (u8 *)rd - base;
				g->rb_ch[i].dl_sbdv_offset = addr_off;
			}
		}
	}
	/*
	 * Zerocopy (vendor setup_zerocopy_adaptor -> allocate_data_in_advance):
	 * w DL rb kanalu multipdp kazdy 8-bajtowy bufor dostaje u64 offset
	 * komorki ZMB liczony od bazy IPC w przestrzeni CP:
	 *   data - v_zmb + shmem_size, shmem_size = IPC 0x500000 + 0x4900000
	 * (CP_LINEAR_WA), data = komorka + NET_HEADROOM. AP przesuwa DL rp
	 * (zdptr->wp = rb->rp) o liczbe podsunietych buforow (len - 1).
	 */
	{
		const unsigned int zid = SBD_NUM_CH - 1;
		const u32 cell = 2048 + 512, headroom = NET_SKB_PAD + NET_IP_ALIGN;
		/*
		 * CONFIG_CP_PKTPROC + CP_LINEAR_WA (shm_ipc.c): spare =
		 * [pktproc desc 1M][pktproc data][ZMB legacy 5M na koncu].
		 * sl->shmem_size = IPC + 0x4900000 + desc + data, wiec offset
		 * zerocopy liczy sie od poczatku ZMB legacy (CP 0x50000000 + spare - 5M).
		 */
		u32 spare_size = 0, n = sbd_cfg[zid].len[SBD_DL] - 1;
		u8 *spare = s5000ap_shm_region(s5000ap_shm_get_default(), S5000AP_SHM_ZMC, &spare_size);
		const u32 desc_sz = 0x100000, legacy_sz = 0x500000;
		u64 zmb_base;
		u32 *addr_v = (u32 *)(base + g->rb_ch[zid].dl_sbdv_offset);
		u16 *rbps = (u16 *)(base + sbd.rbps_off);
		u32 *gd;

		if (!spare || spare_size < desc_sz + legacy_sz || (u64)n * cell > legacy_sz) {
			pr_err("s5000ap-ctrl: sbd_init: spare/ZMB za maly\n");
			return -ENOSPC;
		}
		zmb_base = (u64)ipc_size + 0x4900000 + desc_sz + (spare_size - legacy_sz - desc_sz);

		/* vendor setup_pktproc (przy INIT_START, przed init_sbd_link) */
		memset(spare, 0, desc_sz);
		gd = (u32 *)spare;
		gd[0] = 0x50000000 | 0x00000100;	/* desc_base_addr */
		gd[1] = 8192;				/* num_of_desc */
		gd[2] = 0x50000000 | 0x00100000;	/* data_base_addr */
		gd[3] = 0;				/* fore_ptr */
		gd[4] = 0;				/* rear_ptr */
		wmb();
		pr_info("s5000ap-ctrl: pktproc gdesc @spare+0: desc 0x%08x num %u data 0x%08x\n",
			gd[0], gd[1], gd[2]);
		for (k = 0; k < n; k++) {
			u64 off = zmb_base + (u64)k * cell + headroom;

			memcpy(base + addr_v[k], &off, sizeof(off));
		}
		wmb();
		rbps[2 * SBD_NUM_CH + zid] = n;	/* DL rp */
		pr_info("s5000ap-ctrl: SBD zerocopy: %u buforow ZMB, offset0=0x%llx\n",
			n, zmb_base + headroom);
	}
	wmb();
	sbd.desc_end = desc;
	sbd.buff_end = buff;
	sbd.done = true;
	pr_info("s5000ap-ctrl: SBD: %zu kanalow, g_desc@0x%x rbps@0x%x desc_end=0x%x buff_end=0x%x\n",
		SBD_NUM_CH, SBD_DESC_RGN, sbd.rbps_off, desc, buff);

	ctrl_send_cmd(CMD_PIF_INIT_DONE);
	return 0;
}

/* vendor cmd_phone_start_handler: shmem_reset_ipc_link + INIT_END */
static int ctrl_do_ipc_start(void)
{
	struct s5000ap_shm_4mb *m = ctrl_ipc_map();

	if (!m)
		return -ENODEV;
	if (!sbd.done) {
		pr_err("s5000ap-ctrl: ipc_start bez sbd_init - odmowa\n");
		return -EPERM;
	}
	if (!sbd.clk_done) {
		pr_err("s5000ap-ctrl: ipc_start bez clk_table - odmowa\n");
		return -EPERM;
	}
	WRITE_ONCE(m->access, 0);
	WRITE_ONCE(m->magic, 0);
	WRITE_ONCE(m->fmt_tx_head, 0); WRITE_ONCE(m->fmt_tx_tail, 0);
	WRITE_ONCE(m->fmt_rx_head, 0); WRITE_ONCE(m->fmt_rx_tail, 0);
	WRITE_ONCE(m->raw_tx_head, 0); WRITE_ONCE(m->raw_tx_tail, 0);
	WRITE_ONCE(m->raw_rx_head, 0); WRITE_ONCE(m->raw_rx_tail, 0);
	wmb();
	WRITE_ONCE(m->magic, MEM_IPC_MAGIC_);
	WRITE_ONCE(m->access, 1);
	wmb();
	if (READ_ONCE(m->magic) != MEM_IPC_MAGIC_ || READ_ONCE(m->access) != 1)
		return -EACCES;
	ctrl_send_cmd(CMD_INIT_END);
	return 0;
}

static ssize_t ctrl_sbd_cmd_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	char buf[16];
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, b, len))
		return -EFAULT;
	buf[len] = '\0';
	if (!strncmp(buf, "SBD", 3))
		ret = ctrl_do_sbd_init();
	else if (!strncmp(buf, "IPC", 3))
		ret = ctrl_do_ipc_start();
	else
		return -EINVAL;
	return ret ? ret : len;
}

static const struct file_operations ctrl_sbd_cmd_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_sbd_cmd_write,
};

static int ctrl_sbd_status_show(struct seq_file *s, void *unused)
{
	u8 *base = (u8 *)ctrl_ipc_map();
	struct sbd_global_desc_ *g;
	u16 *rbps;
	unsigned int i;

	if (!base)
		return -ENODEV;
	g = (struct sbd_global_desc_ *)(base + SBD_DESC_RGN);
	seq_printf(s, "sbd_done=%d version=%u num_channels=%u rbps_offset=0x%x\n",
		   sbd.done, g->version, g->num_channels, g->rbps_offset);
	seq_printf(s, "magic=0x%08x access=%u\n",
		   READ_ONCE(*(u32 *)base), READ_ONCE(*(u32 *)(base + 4)));
	if (!sbd.done || g->num_channels != SBD_NUM_CH)
		return 0;
	rbps = (u16 *)(base + g->rbps_offset);
	seq_puts(s, "id ch   UL rp/wp     DL rp/wp\n");
	for (i = 0; i < SBD_NUM_CH; i++)
		seq_printf(s, "%2u %3u  %4u/%-4u    %4u/%-4u\n", i, sbd_cfg[i].ch,
			   READ_ONCE(rbps[i]), READ_ONCE(rbps[SBD_NUM_CH + i]),
			   READ_ONCE(rbps[2 * SBD_NUM_CH + i]),
			   READ_ONCE(rbps[3 * SBD_NUM_CH + i]));
	return 0;
}

static int ctrl_sbd_status_open(struct inode *inode, struct file *file)
{
	return single_open(file, ctrl_sbd_status_show, NULL);
}

static const struct file_operations ctrl_sbd_status_fops = {
	.owner = THIS_MODULE,
	.open = ctrl_sbd_status_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

/* --- podglad regionow (tylko odczyt): ipc_mem (IPC), log_mem (cp-ram-log) --- */
static ssize_t ctrl_region_read(enum s5000ap_shm_id id, char __user *b,
				size_t len, loff_t *pos)
{
	struct s5000ap_shm *shm = s5000ap_shm_get_default();
	u32 size = 0;
	u8 *p;
	void *tmp;

	if (!shm)
		return -ENODEV;
	p = s5000ap_shm_region(shm, id, &size);
	if (!p)
		return -ENODEV;
	if (*pos < 0 || *pos >= size)
		return 0;
	len = min_t(size_t, len, size - *pos);
	len = min_t(size_t, len, SZ_64K);
	tmp = kmalloc(len, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	memcpy(tmp, p + *pos, len);
	if (copy_to_user(b, tmp, len)) {
		kfree(tmp);
		return -EFAULT;
	}
	kfree(tmp);
	*pos += len;
	return len;
}

static ssize_t ctrl_ipc_mem_read(struct file *f, char __user *b, size_t len, loff_t *pos)
{
	return ctrl_region_read(S5000AP_SHM_IPC, b, len, pos);
}

static ssize_t ctrl_log_mem_read(struct file *f, char __user *b, size_t len, loff_t *pos)
{
	return ctrl_region_read(S5000AP_SHM_LOG, b, len, pos);
}

/* zapis do regionu IPC (vendor shmem_xmit_boot mf.mode=1: BL do mld->base) */
static ssize_t ctrl_ipc_mem_write(struct file *f, const char __user *b,
				  size_t len, loff_t *pos)
{
	struct s5000ap_shm *shm = s5000ap_shm_get_default();
	u32 size = 0;
	u8 *p;
	void *tmp;

	if (!shm)
		return -ENODEV;
	p = s5000ap_shm_region(shm, S5000AP_SHM_IPC, &size);
	if (!p)
		return -ENODEV;
	if (*pos < 0 || *pos >= size)
		return -ENOSPC;
	len = min_t(size_t, len, size - *pos);
	len = min_t(size_t, len, SZ_64K);
	tmp = memdup_user(b, len);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);
	memcpy(p + *pos, tmp, len);
	wmb();
	kfree(tmp);
	pr_info("s5000ap-ctrl: ipc_mem zapis 0x%zx B @IPC+0x%llx\n", len, *pos);
	*pos += len;
	return len;
}

static const struct file_operations ctrl_ipc_mem_fops = {
	.owner = THIS_MODULE, .open = simple_open, .read = ctrl_ipc_mem_read,
	.write = ctrl_ipc_mem_write, .llseek = default_llseek,
};

static const struct file_operations ctrl_log_mem_fops = {
	.owner = THIS_MODULE, .open = simple_open, .read = ctrl_log_mem_read,
	.llseek = default_llseek,
};

/*
 * ETDAC OTP (vendor write_cp_etdac_otp_to_shmem, CONFIG_CP_ETDAC_OTP_WA,
 * przed INIT_END): odczyt CHIPID/OTP 0x10000000+0xA038/0xA03C,
 * zapis {u16 0xEDAC, u16 0, u32 data} pod IPC + DESC_RGN_OFFSET - 8 = 0x7F8.
 */
static struct {
	bool done;
	u32 raw0, raw1, data;
} etdac;

static ssize_t ctrl_etdac_write(struct file *f, const char __user *b,
				size_t len, loff_t *pos)
{
	u8 *base = (u8 *)ctrl_ipc_map();
	void __iomem *io;
	u32 r0, r1, data;
	u16 magic = 0xEDAC, rsv = 0;

	if (!base)
		return -ENODEV;
	io = ioremap(0x10000000, SZ_64K);
	if (!io)
		return -ENOMEM;
	pr_info("s5000ap-ctrl: etdac: czytam OTP 0x1000a038/0x1000a03c\n");
	r0 = readl(io + 0xA038);
	r1 = readl(io + 0xA03C);
	iounmap(io);
	data = (((r1 >> 8) & 0x0F) << 24) + (((r1 >> 0) & 0xFF) << 16) +
	       (((r0 >> 24) & 0xFF) << 8) + ((r0 >> 16) & 0xFF);
	memcpy(base + 0x7F8, &magic, 2);
	memcpy(base + 0x7FA, &rsv, 2);
	memcpy(base + 0x7FC, &data, 4);
	wmb();
	etdac.raw0 = r0; etdac.raw1 = r1; etdac.data = data; etdac.done = true;
	pr_info("s5000ap-ctrl: etdac raw 0x%08x 0x%08x -> 0x%04x 0x%08x @IPC+0x7f8\n",
		r1, r0, magic, data);
	return len;
}

static const struct file_operations ctrl_etdac_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_etdac_write,
};

#define NV_AP_PHYS	0xf5600000UL	/* modem_if 0xf0000000 + 0x5600000 */
#define NV_SIZE		0x100000UL

/*
 * Zapis z uwzglednieniem *pos: cat/dd wysylaja plik w kawalkach,
 * kazdy kawalek musi trafic pod swoj offset, inaczej zostaje tylko
 * ostatni. Limit NV_SIZE, kopiowanie przez bufor + memcpy_toio
 * (nie copy_from_user wprost do __iomem).
 */
static ssize_t ctrl_nv_write(struct file *f, const char __user *b,
			     size_t len, loff_t *pos)
{
	void __iomem *vc;
	void *buf;
	loff_t off = *pos;

	if (len == 0)
		return 0;
	if (off < 0 || off >= NV_SIZE)
		return -ENOSPC;
	if (len > NV_SIZE - off)
		len = NV_SIZE - off;

	buf = memdup_user(b, len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	vc = ioremap(NV_AP_PHYS + off, len);
	if (!vc) {
		kfree(buf);
		return -ENOMEM;
	}
	memcpy_toio(vc, buf, len);
	wmb();
	iounmap(vc);
	kfree(buf);

	*pos = off + len;
	if (*pos == NV_SIZE)
		pr_info("s5000ap-ctrl: nv_write komplet 0x%lx B -> AP 0x%lx / CP 0x45600000\n",
			NV_SIZE, NV_AP_PHYS);
	return len;
}

static const struct file_operations ctrl_nv_write_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_nv_write,
};

static int __init s5000ap_ctrl_init(void)
{
	ctrl.cpif = s5000ap_cpif_get_default();
	if (!ctrl.cpif) {
		pr_err("s5000ap-ctrl: brak CPIF\n");
		return -ENODEV;
	}
	ctrl.pmu = s5000ap_cpif_mmio(ctrl.cpif, S5000AP_CPIF_MMIO_PMU);
	if (!ctrl.pmu)
		return -ENODEV;

	ctrl.debugfs = debugfs_create_dir("s5000ap_ctrl", NULL);
	debugfs_create_file("status", 0400, ctrl.debugfs, NULL,
			    &ctrl_status_fops);
	debugfs_create_file("cp_init", 0200, ctrl.debugfs, NULL,
			    &ctrl_cp_init_fops);
	debugfs_create_file("verify", 0200, ctrl.debugfs, NULL,
			    &ctrl_verify_fops);
	debugfs_create_file("ap_status", 0200, ctrl.debugfs, NULL,
			    &ctrl_ap_status_fops);
	debugfs_create_file("cp_reset", 0200, ctrl.debugfs, NULL,
				 &ctrl_reset_fops);
	debugfs_create_file("release", 0200, ctrl.debugfs, NULL,
				 &ctrl_release_fops);
	debugfs_create_file("nv_write", 0200, ctrl.debugfs, NULL,
				 &ctrl_nv_write_fops);
	debugfs_create_file("dl_start", 0200, ctrl.debugfs, NULL,
				 &ctrl_dl_start_fops);
	debugfs_create_file("dump_reset", 0200, ctrl.debugfs, NULL,
				 &ctrl_dump_reset_fops);
	debugfs_create_file("mbox_reset", 0200, ctrl.debugfs, NULL,
				 &ctrl_mbox_reset_fops);
	debugfs_create_file("dump_sec", 0200, ctrl.debugfs, NULL,
				 &ctrl_dump_sec_fops);
	debugfs_create_file("smc_req", 0200, ctrl.debugfs, NULL,
				 &ctrl_smc_req_fops);
	debugfs_create_file("udl_req", 0200, ctrl.debugfs, NULL,
				 &ctrl_udl_req_fops);
	debugfs_create_file("udl_rx", 0400, ctrl.debugfs, NULL,
				 &ctrl_udl_rx_fops);
	debugfs_create_file("udl_rx_ack", 0200, ctrl.debugfs, NULL,
				 &ctrl_udl_rx_ack_fops);
	debugfs_create_file("sbd_cmd", 0200, ctrl.debugfs, NULL,
				 &ctrl_sbd_cmd_fops);
	debugfs_create_file("sbd_status", 0400, ctrl.debugfs, NULL,
				 &ctrl_sbd_status_fops);
	debugfs_create_file("clk_table", 0200, ctrl.debugfs, NULL,
				 &ctrl_clk_table_fops);
	debugfs_create_file("etdac", 0200, ctrl.debugfs, NULL,
				 &ctrl_etdac_fops);
	debugfs_create_file("ipc_mem", 0600, ctrl.debugfs, NULL,
				 &ctrl_ipc_mem_fops);
	debugfs_create_file("log_mem", 0400, ctrl.debugfs, NULL,
				 &ctrl_log_mem_fops);

	pr_info("s5000ap-ctrl: kroki startowe gotowe; release wymaga verify i tokenu\n");
	return 0;
}

static void __exit s5000ap_ctrl_exit(void)
{
	debugfs_remove_recursive(ctrl.debugfs);
}

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Reczna sekwencja startowa CP dla S5000AP");

module_init(s5000ap_ctrl_init);
module_exit(s5000ap_ctrl_exit);

MODULE_DESCRIPTION("Reczna sekwencja startowa CP dla S5000AP");
MODULE_LICENSE("GPL");
