/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Kontrakt stagingowego adaptera CP dla Samsung S5000AP (Exynos 9820).
 *
 * Zastepuje vendorowy <linux/mcu_ipc.h>. Wlascicielem rejestrow PMU CP,
 * ISSR i AP2CP_CFG oraz zarezerwowanych obszarow pamieci jest wylacznie
 * sterownik CPIF; warstwy wyzsze (SHM, link_device) uzywaja tego API.
 */
#ifndef __S5000AP_CPIF_H
#define __S5000AP_CPIF_H

#include <linux/types.h>

struct device;
struct s5000ap_cpif;
struct s5000ap_shm;

/* ISSR: 64 slowa 32-bitowe od offsetu 0x80 (kontrakt vendorowego mcu_ipc). */
#define S5000AP_CPIF_ISSR_COUNT		64
/* Kontroler MCU IPC rozsyla 16 kanalow z bitow 16..31 rejestru INTSR0. */
#define S5000AP_CPIF_MBOX_CHANNELS	16

enum s5000ap_cpif_mmio {
	S5000AP_CPIF_MMIO_PMU,
	S5000AP_CPIF_MMIO_ISSR,
	S5000AP_CPIF_MMIO_AP2CP_CFG,
	S5000AP_CPIF_MMIO_COUNT,
};

enum s5000ap_cpif_mem {
	S5000AP_CPIF_MEM_MODEM_IF,	/* CP/VSS/L2B/IPC/VPARAM */
	S5000AP_CPIF_MEM_SPARE,		/* ZMC (CP_LINEAR_WA) */
	S5000AP_CPIF_MEM_RAM_LOG,	/* log CP */
	S5000AP_CPIF_MEM_COUNT,
};

struct s5000ap_cpif *s5000ap_cpif_get_default(void);

/*
 * Rejestry ISSR.
 * Konwencja pol jest taka sama jak w DT Samsunga: maska jest NIEPRZESUNIETA,
 * a pos to pozycja najmlodszego bitu pola.
 *   extract: (reg >> pos) & mask
 *   update:  reg = (reg & ~(mask << pos)) | ((value & mask) << pos)
 */
u32 s5000ap_cpif_read_issr(struct s5000ap_cpif *cpif, unsigned int id);
void s5000ap_cpif_write_issr(struct s5000ap_cpif *cpif, unsigned int id,
			     u32 value);
u32 s5000ap_cpif_extract(struct s5000ap_cpif *cpif, unsigned int id,
			 u32 mask, unsigned int pos);
void s5000ap_cpif_update(struct s5000ap_cpif *cpif, unsigned int id,
			 u32 value, u32 mask, unsigned int pos);

/*
 * Kanaly mailboxa 0..15. To NIE sa numery IRQ Linuksa: kanaly sa rozsylane
 * przez jeden nadrzedny IRQ kontrolera MCU IPC (w DT: "MAILBOX_CP").
 */
int s5000ap_cpif_request_channel(struct s5000ap_cpif *cpif, unsigned int ch,
				 void (*handler)(void *), void *data);
void s5000ap_cpif_free_channel(struct s5000ap_cpif *cpif, unsigned int ch);
void s5000ap_cpif_raise_channel(struct s5000ap_cpif *cpif, unsigned int ch);

/* Rejestry sterujace. */
void __iomem *s5000ap_cpif_mmio(struct s5000ap_cpif *cpif,
				enum s5000ap_cpif_mmio which);

/* Obszary pamieci. Zwraca NULL, gdy obszar nie jest dostepny. */
void *s5000ap_cpif_memory(struct s5000ap_cpif *cpif, enum s5000ap_cpif_mem which,
			  resource_size_t *size);

/* --- warstwa SHM --- */

enum s5000ap_shm_id {
	S5000AP_SHM_BOOT,	/* CP + VSS, tak jak shm_get_boot_region() */
	S5000AP_SHM_CP,
	S5000AP_SHM_VSS,
	S5000AP_SHM_L2B,
	S5000AP_SHM_IPC,
	S5000AP_SHM_VPARAM,
	S5000AP_SHM_ZMC,	/* z modem_spare, nie z modem_if */
	S5000AP_SHM_LOG,	/* z cp_ram_logging, nie z modem_if */
	S5000AP_SHM_COUNT,
};

struct s5000ap_shm *s5000ap_shm_get_default(void);
void *s5000ap_shm_region(struct s5000ap_shm *shm, enum s5000ap_shm_id id,
			 u32 *size);

#endif /* __S5000AP_CPIF_H */
