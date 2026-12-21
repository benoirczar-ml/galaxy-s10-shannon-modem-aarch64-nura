/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimalny profil SIPC5 i mapa IPC 4 MiB dla Samsung S5000AP.
 *
 * Profil jest ZAMROZONY: bez CONFIG_MODEM_IF_LEGACY_QOS, bez PCIe, bez SBD.
 * Kazda inna kombinacja przesuwa offsety buforow, wiec struktura ponizej
 * obowiazuje tylko dla tego jednego profilu i jest pilnowana przez
 * BUILD_BUG_ON na calkowitym rozmiarze.
 */
#ifndef __S5000AP_LINK_H
#define __S5000AP_LINK_H

#include <linux/types.h>
#include <linux/unaligned.h>

struct s5000ap_link;

struct sk_buff;

struct s5000ap_link *s5000ap_link_get_default(void);
int s5000ap_link_send_ipc_irq(struct s5000ap_link *link, u16 mask);

/* Nadanie jednej ramki SIPC5 na wlasciwy ring. Odrzuca, gdy CP nie jest ONLINE. */
int s5000ap_link_send(struct s5000ap_link *link, u8 ch,
		      const u8 *data, unsigned int len);

/*
 * Odbior: jeden konsument. Callback jest wolany z kontekstu przerwania
 * kanalu mailboxa i przejmuje wlasnosc skb.
 */
void s5000ap_link_set_recv(struct s5000ap_link *link,
			   void (*recv)(void *ctx, u8 ch, struct sk_buff *skb),
			   void *ctx);

/* --- mapa IPC 4 MiB (shmem_4mb_phys_map bez legacy QoS) --- */

#define S5000AP_SHM_4M_RESERVED_SZ	4056
#define S5000AP_SHM_4M_FMT_TX_SZ	4096
#define S5000AP_SHM_4M_FMT_RX_SZ	4096
#define S5000AP_SHM_4M_RAW_TX_SZ	2084864
#define S5000AP_SHM_4M_RAW_RX_SZ	2097152

struct __packed s5000ap_shm_4mb {
	u32 magic;
	u32 access;

	u32 fmt_tx_head;
	u32 fmt_tx_tail;
	u32 fmt_rx_head;
	u32 fmt_rx_tail;

	u32 raw_tx_head;
	u32 raw_tx_tail;
	u32 raw_rx_head;
	u32 raw_rx_tail;

	char reserved[S5000AP_SHM_4M_RESERVED_SZ];

	char fmt_tx_buff[S5000AP_SHM_4M_FMT_TX_SZ];
	char fmt_rx_buff[S5000AP_SHM_4M_FMT_RX_SZ];
	char raw_tx_buff[S5000AP_SHM_4M_RAW_TX_SZ];
	char raw_rx_buff[S5000AP_SHM_4M_RAW_RX_SZ];
};

#define S5000AP_IPC_MAGIC	0xaa
#define S5000AP_CRASH_MAGIC	0xdeaddead
#define S5000AP_BOOT_MAGIC	0x424f4f54
#define S5000AP_DUMP_MAGIC	0x44554d50

/* --- maski komend i przerwan IPC --- */

#define S5000AP_MASK_INT_VALID		0x0080
#define S5000AP_MASK_CMD_VALID		0x0040
#define S5000AP_MASK_CMD_FIELD		0x003f
#define S5000AP_MASK_REQ_ACK_FMT	0x0020
#define S5000AP_MASK_RES_ACK_FMT	0x0008
#define S5000AP_MASK_SEND_FMT		0x0002
#define S5000AP_MASK_SEND_RAW		0x0001

#define S5000AP_CMD_INIT_START		0x0001
#define S5000AP_CMD_INIT_END		0x0002
#define S5000AP_CMD_PHONE_START		0x0008

/* --- SIPC5 --- */

#define SIPC5_START_MASK		0xf8
#define SIPC5_PADDING_EXIST		0x04
#define SIPC5_EXT_FIELD_EXIST		0x02
#define SIPC5_CTL_FIELD_EXIST		0x01

#define SIPC5_MULTI_FRAME_CFG		0x03
#define SIPC5_EXT_LENGTH_CFG		0x02

#define SIPC5_CONFIG_OFFSET		0
#define SIPC5_CH_ID_OFFSET		1
#define SIPC5_LEN_OFFSET		2
#define SIPC5_CTRL_OFFSET		4

#define SIPC5_MIN_HEADER_SIZE		4
#define SIPC5_HEADER_SIZE_WITH_CTL_FLD	5
#define SIPC5_HEADER_SIZE_WITH_EXT_LEN	6
#define SIPC5_MAX_HEADER_SIZE		SIPC5_HEADER_SIZE_WITH_EXT_LEN

/* Kanaly minimalnego profilu. Reszta (rmnet, multipdp, dump) poza zakresem. */
#define SIPC5_CH_ID_BOOT_0		215
#define SIPC5_CH_ID_DUMP_9		234
#define SIPC5_CH_ID_FMT_0		235
#define SIPC5_CH_ID_FMT_1		236
#define SIPC5_CH_ID_RFS_0		245

static inline bool sipc5_start_valid(const u8 *frm)
{
	return (frm[SIPC5_CONFIG_OFFSET] & SIPC5_START_MASK) == SIPC5_START_MASK;
}

static inline bool sipc5_padding_exist(const u8 *frm)
{
	return !!(frm[SIPC5_CONFIG_OFFSET] & SIPC5_PADDING_EXIST);
}

static inline bool sipc5_multi_frame(const u8 *frm)
{
	return (frm[SIPC5_CONFIG_OFFSET] & SIPC5_MULTI_FRAME_CFG) ==
		SIPC5_MULTI_FRAME_CFG;
}

static inline bool sipc5_ext_len(const u8 *frm)
{
	return (frm[SIPC5_CONFIG_OFFSET] & SIPC5_MULTI_FRAME_CFG) ==
		SIPC5_EXT_LENGTH_CFG;
}

static inline u8 sipc5_get_ch(const u8 *frm)
{
	return frm[SIPC5_CH_ID_OFFSET];
}

/* Padding do 8 bajtow: vendorowe BITS_PER_LONG / 8 na arm64. */
static inline unsigned int sipc5_calc_padding_size(unsigned int len)
{
	unsigned int residue = len & 0x7;

	return residue ? (8 - residue) : 0;
}

static inline unsigned int sipc5_get_hdr_len(const u8 *frm)
{
	if (frm[SIPC5_CONFIG_OFFSET] & SIPC5_EXT_FIELD_EXIST) {
		if (sipc5_multi_frame(frm))
			return SIPC5_HEADER_SIZE_WITH_CTL_FLD;
		return SIPC5_HEADER_SIZE_WITH_EXT_LEN;
	}
	return SIPC5_MIN_HEADER_SIZE;
}

static inline unsigned int sipc5_get_frame_len(const u8 *frm)
{
	if (frm[SIPC5_CONFIG_OFFSET] & SIPC5_EXT_FIELD_EXIST) {
		if (sipc5_multi_frame(frm))
			return get_unaligned_le16(frm + SIPC5_LEN_OFFSET);
		return get_unaligned_le32(frm + SIPC5_LEN_OFFSET);
	}
	return get_unaligned_le16(frm + SIPC5_LEN_OFFSET);
}

static inline unsigned int sipc5_get_total_len(const u8 *frm)
{
	unsigned int len = sipc5_get_frame_len(frm);

	return len + (sipc5_padding_exist(frm) ?
		      sipc5_calc_padding_size(len) : 0);
}

static inline bool sipc5_ipc_ch(u8 ch)
{
	return ch > 0 && (ch < SIPC5_CH_ID_BOOT_0 || ch > SIPC5_CH_ID_DUMP_9);
}

/*
 * Budowa naglowka. cfg musi miec juz ustawione SIPC5_START_MASK oraz flagi
 * ext/ctl; dlugosc pola to hdr_len + payload, tak jak w vendorowym
 * sipc5_build_header().
 */
static inline unsigned int sipc5_build_header(u8 *buff, u8 cfg, u8 ch,
					      unsigned int payload, u8 ctrl)
{
	unsigned int hdr_len = sipc5_get_hdr_len(&cfg);

	buff[SIPC5_CONFIG_OFFSET] = cfg;
	buff[SIPC5_CH_ID_OFFSET] = ch;

	if (sipc5_ext_len(buff))
		put_unaligned_le32(hdr_len + payload, buff + SIPC5_LEN_OFFSET);
	else
		put_unaligned_le16(hdr_len + payload, buff + SIPC5_LEN_OFFSET);

	if (sipc5_multi_frame(buff))
		buff[SIPC5_CTRL_OFFSET] = ctrl;

	return hdr_len;
}

#endif /* __S5000AP_LINK_H */
