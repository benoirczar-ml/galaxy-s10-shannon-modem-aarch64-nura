// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimalny link SHMEM/SIPC5 dla Samsung S5000AP (Exynos 9820) — etap 1.
 *
 * Co robi:
 *   - bierze region IPC z warstwy SHM i sprawdza, czy miesci mape 4 MiB,
 *   - czyta konfiguracje mailboxa z DT (indeksy ISSR, kanaly, bitfieldy),
 *   - rejestruje JEDEN kanal CP->AP (irq_cp2ap_msg) i tylko liczy zdarzenia,
 *   - robi migawke head/tail obu kolejek FMT oraz magic/access,
 *   - udostepnia pomocniki SIPC5 i sprawdza ich arytmetyke przy probe.
 *
 * Czego nie robi, celowo: nie zapisuje magic ani access, nie zeruje head/tail,
 * nie tworzy io-devices, nie startuje CP. Dopoki CP jest OFFLINE, nadawanie
 * jest odrzucane, tak jak vendorowe ipc_active().
 */

#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/if_arp.h>
#include <linux/ip.h>

#include "s5000ap-cpif.h"
#include "s5000ap-link.h"

struct link_bitfield {
	u32 mask;
	u32 pos;
};

struct s5000ap_link {
	struct device *dev;
	struct s5000ap_cpif *cpif;
	struct s5000ap_shm *shm;
	struct s5000ap_shm_4mb *map;	/* write-combine, pamiec wspoldzielona */
	u32 ipc_size;
	struct dentry *debugfs;
	struct debugfs_blob_wrapper ipc_blob;
	struct debugfs_blob_wrapper ramlog_blob;

	/* konfiguracja z DT */
	u32 int_ap2cp_msg;		/* kanal AP->CP */
	u32 irq_cp2ap_msg;		/* kanal CP->AP */
	u32 mbx_ap2cp_msg;		/* indeks ISSR */
	u32 mbx_cp2ap_msg;
	u32 mbx_ap2cp_status;
	u32 mbx_cp2ap_status;
	struct link_bitfield sbi_cp_status;
	struct link_bitfield sbi_ap_status;

	/* konsument ramek */
	void (*recv)(void *ctx, u8 ch, struct sk_buff *skb);
	void *recv_ctx;

	spinlock_t lock;		/* liczniki i ring TX */
	u64 cp2ap_msg_count;
	u32 cp2ap_msg_last;
	u64 tx_frames;
	u64 rx_frames;
	u64 rx_dropped;
	u64 rx_bad;

	/* SBD (link_attrs SBD_IPC): uklad czytany z g_desc w pamieci IPC */
	spinlock_t sbd_lock;
	u64 sbd_rx_frames;
	u64 sbd_tx_frames;
	u64 sbd_bad;
	u32 sbd_rx_per_ch[256];

	/* dane pakietowe: obszar spare (pktproc desc + dane + ZMB) */
	u8 *spare;
	u32 spare_size;
	u64 ps_tx_frames;
	u64 ps_rx_frames;
	u8 ps_last[96];
	u32 ps_last_len;
	u8 ps_last_ch;

	/* rmnet0..7 = SIPC ch 10..17 (ATTR_NO_LINK_HEADER: surowe IP) */
	struct net_device *rmnet[8];
	u64 pp_rx;
	u64 pp_bad;
};

#define PS_CH_FIRST		10
#define PS_NUM			8
#define PS_QOS_NORMAL_CH	11	/* ring UL dla danych (vendor QOS_NORMAL) */
#define PKTPROC_CP_BASE		0x50000000
#define PKTPROC_DESC_OFF	0x100
#define PKTPROC_DATA_OFF	0x100000
#define PKTPROC_ZMB_LEGACY	0x500000
#define PS_MAX_PKT		2048

struct pktproc_desc_l {
	u32 data_addr;
	u32 information;
	u32 reserve1;
	u16 reserve2;
	u16 filter_result;
	u16 length;
	u8 channel_id;
	u8 reserve3;
	u32 reserve4;
} __packed;

struct rmnet_priv {
	struct s5000ap_link *link;
	u8 ch;
};

static void ps_deliver(struct s5000ap_link *link, u8 ch, const u8 *src, u32 len);
static unsigned int link_pktproc_rx(struct s5000ap_link *link);

/* Jeden z dwoch ringow legacy: FMT dla kanalow FMT, RAW dla calej reszty. */
enum link_ring {
	LINK_RING_FMT,
	LINK_RING_RAW,
};

struct link_ring_desc {
	u8 *buff;
	u32 size;
	u32 *tx_head;
	u32 *tx_tail;
	u32 *rx_head;
	u32 *rx_tail;
	u16 send_mask;
};

/* Odpowiednik vendorowego get_mmap_idx(): tylko kanaly FMT ida na ring FMT. */
static enum link_ring link_ring_of_ch(u8 ch)
{
	return (ch >= SIPC5_CH_ID_FMT_0 && ch <= SIPC5_CH_ID_FMT_0 + 9) ?
		LINK_RING_FMT : LINK_RING_RAW;
}

static void link_ring_desc(struct s5000ap_link *link, enum link_ring r,
			   struct link_ring_desc *d)
{
	struct s5000ap_shm_4mb *m = link->map;

	if (r == LINK_RING_FMT) {
		d->buff = m->fmt_tx_buff;
		d->size = S5000AP_SHM_4M_FMT_TX_SZ;
		d->tx_head = &m->fmt_tx_head;
		d->tx_tail = &m->fmt_tx_tail;
		d->rx_head = &m->fmt_rx_head;
		d->rx_tail = &m->fmt_rx_tail;
		d->send_mask = S5000AP_MASK_SEND_FMT;
	} else {
		d->buff = m->raw_tx_buff;
		d->size = S5000AP_SHM_4M_RAW_TX_SZ;
		d->tx_head = &m->raw_tx_head;
		d->tx_tail = &m->raw_tx_tail;
		d->rx_head = &m->raw_rx_head;
		d->rx_tail = &m->raw_rx_tail;
		d->send_mask = S5000AP_MASK_SEND_RAW;
	}
}

static u8 *link_rx_buff(struct s5000ap_link *link, enum link_ring r, u32 *size)
{
	struct s5000ap_shm_4mb *m = link->map;

	if (r == LINK_RING_FMT) {
		*size = S5000AP_SHM_4M_FMT_RX_SZ;
		return m->fmt_rx_buff;
	}
	*size = S5000AP_SHM_4M_RAW_RX_SZ;
	return m->raw_rx_buff;
}

/* Kolejka cykliczna, dokladnie jak vendorowe circ_queue.h. */
static unsigned int circ_usage(unsigned int qsize, unsigned int in,
			       unsigned int out)
{
	return (in >= out) ? (in - out) : (qsize - out + in);
}

static unsigned int circ_space(unsigned int qsize, unsigned int in,
			       unsigned int out)
{
	return (in < out) ? (out - in - 1) : (qsize + out - in - 1);
}

static void circ_put(u8 *dst, const u8 *src, unsigned int qsize,
		     unsigned int in, unsigned int len)
{
	unsigned int space;

	if (in + len < qsize) {
		memcpy(dst + in, src, len);
		return;
	}
	space = qsize - in;
	memcpy(dst + in, src, min(len, space));
	if (len > space)
		memcpy(dst, src + space, len - space);
}

static void circ_get(u8 *dst, const u8 *src, unsigned int qsize,
		     unsigned int out, unsigned int len)
{
	unsigned int len1;

	if (out + len <= qsize) {
		memcpy(dst, src + out, len);
		return;
	}
	len1 = qsize - out;
	memcpy(dst, src + out, len1);
	memcpy(dst + len1, src, len - len1);
}

static struct s5000ap_link *link_default;

struct s5000ap_link *s5000ap_link_get_default(void)
{
	return link_default;
}
EXPORT_SYMBOL_GPL(s5000ap_link_get_default);

static void link_drain_ring(struct s5000ap_link *link, enum link_ring r);

/* --- stan IPC --- */

/*
 * Odpowiednik vendorowego ipc_active(): transport jest wazny tylko wtedy,
 * gdy CP ustawil magic i access. Tu jest to wylacznie odczyt.
 */
static bool link_ipc_active(struct s5000ap_link *link, u32 *magic, u32 *access)
{
	u32 m, a;

	m = READ_ONCE(link->map->magic);
	a = READ_ONCE(link->map->access);
	dma_rmb();

	if (magic)
		*magic = m;
	if (access)
		*access = a;
	return m == S5000AP_IPC_MAGIC && a == 1;
}


/* ===================== SBD ===================== */
/*
 * Uklad zgodny z vendor include/sbd.h + link_device_memory_sbd.c.
 * g_desc na IPC+0x800 (DESC_RGN_OFFSET), wszystkie offsety wzgledem bazy IPC.
 * RX (DL): dopoki rp != wp: dlugosc = size_v[rp] & 0xFFFF, dane pod addr_v[rp],
 *          potem rp++ (AP posiada DL rp).
 * TX (UL): ramka SIPC5 do bufora wp, size_v[wp] = len, wp++, dzwonek 0x81
 *          (MASK_INT_VALID | MASK_SEND_DATA = sig_mask z rb_desc).
 */
#define SBD_G_DESC_OFF		0x800
#define SBD_MAX_CH		32
#define SBD_UL			0
#define SBD_DL			1
#define SBD_SEND_DATA		0x0001
#define SBD_ZEROCOPY_CH		11	/* multipdp: DL to offsety ZMB, nie ramki */

struct sbd_rb_desc_l {
	u16 ch, reserved, direction, signaling;
	u32 sig_mask;
	u16 length, id, buff_size, payload_offset;
} __packed;

struct sbd_rb_channel_l {
	u32 ul_rbd_offset, ul_sbdv_offset, dl_rbd_offset, dl_sbdv_offset;
} __packed;

struct sbd_global_desc_l {
	u32 version, num_channels, rbps_offset;
	struct sbd_rb_channel_l rb_ch[SBD_MAX_CH];
	struct sbd_rb_desc_l rb_desc[SBD_MAX_CH][2];
} __packed;

struct sbd_rb_view {
	u16 ch, len, bsz;
	u32 *addr_v, *size_v;
	u16 *rp, *wp;
};

static bool sbd_off_ok(struct s5000ap_link *link, u64 off, u64 len)
{
	return off + len <= link->ipc_size;
}

/* Zwraca liczbe kanalow albo 0, gdy SBD nie jest (poprawnie) zbudowane. */
static unsigned int sbd_view(struct s5000ap_link *link, unsigned int id,
			     unsigned int dir, struct sbd_rb_view *v)
{
	u8 *base = (u8 *)link->map;
	struct sbd_global_desc_l *g = (void *)(base + SBD_G_DESC_OFF);
	struct sbd_rb_desc_l *rd;
	u32 n, rbps, sbdv, rbd;
	u16 *rbp;

	n = READ_ONCE(g->num_channels);
	if (READ_ONCE(g->version) != 1 || n == 0 || n > SBD_MAX_CH || id >= n)
		return 0;
	rbps = READ_ONCE(g->rbps_offset);
	if (!sbd_off_ok(link, rbps, 2ull * 4 * n))
		return 0;
	rbd = dir == SBD_UL ? g->rb_ch[id].ul_rbd_offset : g->rb_ch[id].dl_rbd_offset;
	sbdv = dir == SBD_UL ? g->rb_ch[id].ul_sbdv_offset : g->rb_ch[id].dl_sbdv_offset;
	if (!sbd_off_ok(link, rbd, sizeof(*rd)))
		return 0;
	rd = (void *)(base + rbd);
	v->ch = rd->ch;
	v->len = rd->length;
	v->bsz = rd->buff_size;
	if (v->len == 0 || !sbd_off_ok(link, sbdv, 8ull * v->len))
		return 0;
	v->addr_v = (u32 *)(base + sbdv);
	v->size_v = v->addr_v + v->len;
	rbp = (u16 *)(base + rbps);
	/* rp[UL], wp[UL], rp[DL], wp[DL] - kazda tablica po n wpisow */
	v->rp = rbp + (dir == SBD_UL ? 0 : 2 * n) + id;
	v->wp = rbp + (dir == SBD_UL ? 1 * n : 3 * n) + id;
	return n;
}

static bool link_sbd_active(struct s5000ap_link *link)
{
	struct sbd_rb_view v;

	return link_ipc_active(link, NULL, NULL) && sbd_view(link, 0, SBD_DL, &v);
}

/* Odbior wszystkich DL ringow. Wolane z przerwania i z debugfs. */
static unsigned int link_sbd_drain(struct s5000ap_link *link)
{
	void (*recv)(void *ctx, u8 ch, struct sk_buff *skb);
	unsigned int id, n, got = 0;
	struct sbd_rb_view v;
	unsigned long flags;
	void *ctx;

	spin_lock_irqsave(&link->sbd_lock, flags);
	recv = link->recv;
	ctx = link->recv_ctx;
	n = sbd_view(link, 0, SBD_DL, &v);
	for (id = 0; id < n; id++) {
		u16 rp, wp;

		if (!sbd_view(link, id, SBD_DL, &v) || v.ch == SBD_ZEROCOPY_CH)
			continue;
		rp = READ_ONCE(*v.rp);
		wp = READ_ONCE(*v.wp);
		dma_rmb();
		if (rp >= v.len || wp >= v.len) {
			link->sbd_bad++;
			continue;
		}
		while (rp != wp) {
			u32 sz = READ_ONCE(v.size_v[rp]);
			u32 len = sz & 0xFFFF;
			u32 off = READ_ONCE(v.addr_v[rp]);
			struct sk_buff *skb;

			if (v.ch >= PS_CH_FIRST && v.ch < PS_CH_FIRST + PS_NUM) {
				if (len && len <= v.bsz && sbd_off_ok(link, off, len))
					ps_deliver(link, (sz >> 16) & 0xff,
						   (u8 *)link->map + off, len);
				else
					link->sbd_bad++;
				rp = (rp + 1) % v.len;
				got++;
				continue;
			}
			if (len < SIPC5_MIN_HEADER_SIZE || len > v.bsz ||
			    !sbd_off_ok(link, off, len)) {
				link->sbd_bad++;
			} else if ((skb = dev_alloc_skb(len))) {
				memcpy(skb_put(skb, len), (u8 *)link->map + off, len);
				if (sipc5_start_valid(skb->data) &&
				    sipc5_get_ch(skb->data) >= 10 &&
				    sipc5_get_ch(skb->data) <= 17) {
					link->ps_rx_frames++;
					link->ps_last_ch = sipc5_get_ch(skb->data);
					link->ps_last_len = len;
					memcpy(link->ps_last, skb->data,
					       min_t(u32, len, sizeof(link->ps_last)));
				}
				if (recv && sipc5_start_valid(skb->data)) {
					link->sbd_rx_frames++;
					link->sbd_rx_per_ch[v.ch & 0xff]++;
					recv(ctx, sipc5_get_ch(skb->data), skb);
				} else {
					link->rx_dropped++;
					dev_kfree_skb_any(skb);
				}
			} else {
				link->rx_dropped++;
				break;	/* sprobujemy przy nastepnym dzwonku */
			}
			rp = (rp + 1) % v.len;
			got++;
		}
		dma_mb();
		WRITE_ONCE(*v.rp, rp);
	}
	spin_unlock_irqrestore(&link->sbd_lock, flags);
	return got;
}

/*
 * Nadawanie przez SBD: dane dzielone na ramki SIPC5 (cfg 0xF8, bez paddingu -
 * link_attrs bez IPC_ALIGNED), kazda <= buff_size kanalu (CP robi 2044 B).
 */
static int link_sbd_send(struct s5000ap_link *link, u8 ch,
			 const u8 *data, unsigned int len)
{
	unsigned int id, n, sent = 0, frames = 0;
	struct sbd_rb_view v;
	unsigned long flags;
	int ret = 0;

	n = sbd_view(link, 0, SBD_UL, &v);
	for (id = 0; id < n; id++)
		if (sbd_view(link, id, SBD_UL, &v) && v.ch == ch)
			break;
	if (id >= n)
		return -ENODEV;

	spin_lock_irqsave(&link->sbd_lock, flags);
	while (sent < len) {
		unsigned int max_pay = min_t(unsigned int, v.bsz, 2048) - SIPC5_MIN_HEADER_SIZE - 4;
		unsigned int pay = min(len - sent, max_pay);
		unsigned int flen = SIPC5_MIN_HEADER_SIZE + pay;
		u16 wp = READ_ONCE(*v.wp), rp = READ_ONCE(*v.rp);
		u32 off;
		u8 *dst;

		dma_rmb();
		if (wp >= v.len || rp >= v.len) {
			ret = -EIO;
			break;
		}
		if ((wp + 1) % v.len == rp) {
			ret = -EBUSY;	/* ring pelny */
			break;
		}
		off = READ_ONCE(v.addr_v[wp]);
		if (!sbd_off_ok(link, off, flen)) {
			ret = -EIO;
			break;
		}
		dst = (u8 *)link->map + off;
		dst[0] = SIPC5_START_MASK;
		dst[1] = ch;
		dst[2] = flen & 0xff;
		dst[3] = (flen >> 8) & 0xff;
		memcpy(dst + SIPC5_MIN_HEADER_SIZE, data + sent, pay);
		WRITE_ONCE(v.size_v[wp], flen);
		dma_wmb();
		WRITE_ONCE(*v.wp, (wp + 1) % v.len);
		sent += pay;
		frames++;
	}
	if (frames) {
		link->sbd_tx_frames += frames;
		dma_wmb();
		s5000ap_cpif_write_issr(link->cpif, link->mbx_ap2cp_msg,
					S5000AP_MASK_INT_VALID | SBD_SEND_DATA);
		s5000ap_cpif_raise_channel(link->cpif, link->int_ap2cp_msg);
	}
	spin_unlock_irqrestore(&link->sbd_lock, flags);
	if (ret && !sent)
		return ret;
	return sent;
}

/* --- dane pakietowe (rmnet) --- */

static void ps_deliver(struct s5000ap_link *link, u8 ch, const u8 *src, u32 len)
{
	struct net_device *nd;
	struct sk_buff *skb;

	if (ch < PS_CH_FIRST || ch >= PS_CH_FIRST + PS_NUM ||
	    !(nd = link->rmnet[ch - PS_CH_FIRST]) || len == 0 || len > PS_MAX_PKT) {
		link->pp_bad++;
		return;
	}
	if (!netif_running(nd)) {
		nd->stats.rx_dropped++;
		return;
	}
	skb = netdev_alloc_skb(nd, len);
	if (!skb) {
		nd->stats.rx_dropped++;
		return;
	}
	memcpy(skb_put(skb, len), src, len);
	skb->dev = nd;
	skb_reset_network_header(skb);
	skb->protocol = (skb->data[0] >> 4) == 6 ? htons(ETH_P_IPV6) : htons(ETH_P_IP);
	nd->stats.rx_packets++;
	nd->stats.rx_bytes += len;
	link->ps_rx_frames++;
	link->ps_last_ch = ch;
	link->ps_last_len = len;
	memcpy(link->ps_last, src, min_t(u32, len, sizeof(link->ps_last)));
	netif_rx(skb);
}

/* Odbior z pakiet-procesora (vendor pktproc_pio_rx). */
static unsigned int link_pktproc_rx(struct s5000ap_link *link)
{
	u32 *gd = (u32 *)link->spare;
	struct pktproc_desc_l *desc;
	u32 num, fore, rear, data_size, got = 0;
	unsigned long flags;
	u8 *data;

	if (!gd || link->spare_size < PKTPROC_DATA_OFF + PKTPROC_ZMB_LEGACY)
		return 0;
	num = READ_ONCE(gd[1]);
	if (num == 0 || PKTPROC_DESC_OFF + (u64)num * sizeof(*desc) > PKTPROC_DATA_OFF)
		return 0;
	desc = (void *)(link->spare + PKTPROC_DESC_OFF);
	data = link->spare + PKTPROC_DATA_OFF;
	data_size = link->spare_size - PKTPROC_DATA_OFF - PKTPROC_ZMB_LEGACY;

	spin_lock_irqsave(&link->sbd_lock, flags);
	fore = READ_ONCE(gd[3]);
	rear = READ_ONCE(gd[4]);
	dma_rmb();
	if (fore >= num || rear >= num) {
		link->pp_bad++;
		spin_unlock_irqrestore(&link->sbd_lock, flags);
		return 0;
	}
	while (rear != fore && got < 512) {
		struct pktproc_desc_l d;
		u32 off;

		memcpy(&d, &desc[rear], sizeof(d));
		off = d.data_addr - (PKTPROC_CP_BASE | PKTPROC_DATA_OFF);
		if (d.channel_id == 0xFF || d.length == 0 || d.length > PS_MAX_PKT ||
		    (d.data_addr & 0xF0000000) != PKTPROC_CP_BASE ||
		    off >= data_size || d.length > data_size - off)
			link->pp_bad++;
		else
			ps_deliver(link, d.channel_id, data + off, d.length);
		rear = (rear + 1) % num;
		got++;
		link->pp_rx++;
	}
	dma_mb();
	WRITE_ONCE(gd[4], rear);
	spin_unlock_irqrestore(&link->sbd_lock, flags);
	return got;
}

/* Nadawanie: surowe IP do ringu QOS_NORMAL, kanal w gornych bitach size_v. */
static int link_ps_send(struct s5000ap_link *link, u8 ch, const u8 *data, unsigned int len)
{
	unsigned int id, n;
	struct sbd_rb_view v;
	unsigned long flags;
	u16 wp, rp;
	u32 off;

	n = sbd_view(link, 0, SBD_UL, &v);
	for (id = 0; id < n; id++)
		if (sbd_view(link, id, SBD_UL, &v) && v.ch == PS_QOS_NORMAL_CH)
			break;
	if (id >= n)
		return -ENODEV;
	if (len > v.bsz)
		return -EMSGSIZE;

	spin_lock_irqsave(&link->sbd_lock, flags);
	wp = READ_ONCE(*v.wp);
	rp = READ_ONCE(*v.rp);
	dma_rmb();
	if (wp >= v.len || rp >= v.len) {
		spin_unlock_irqrestore(&link->sbd_lock, flags);
		return -EIO;
	}
	if ((wp + 1) % v.len == rp) {
		spin_unlock_irqrestore(&link->sbd_lock, flags);
		return -EBUSY;
	}
	off = READ_ONCE(v.addr_v[wp]);
	if (!sbd_off_ok(link, off, len)) {
		spin_unlock_irqrestore(&link->sbd_lock, flags);
		return -EIO;
	}
	memcpy((u8 *)link->map + off, data, len);
	WRITE_ONCE(v.size_v[wp], (len & 0xFFFF) | ((u32)ch << 16));
	dma_wmb();
	WRITE_ONCE(*v.wp, (wp + 1) % v.len);
	link->sbd_tx_frames++;
	link->ps_tx_frames++;
	dma_wmb();
	s5000ap_cpif_write_issr(link->cpif, link->mbx_ap2cp_msg,
				S5000AP_MASK_INT_VALID | SBD_SEND_DATA);
	s5000ap_cpif_raise_channel(link->cpif, link->int_ap2cp_msg);
	spin_unlock_irqrestore(&link->sbd_lock, flags);
	return len;
}

static int rmnet_open(struct net_device *nd)
{
	netif_start_queue(nd);
	return 0;
}

static int rmnet_stop(struct net_device *nd)
{
	netif_stop_queue(nd);
	return 0;
}

static netdev_tx_t rmnet_xmit(struct sk_buff *skb, struct net_device *nd)
{
	struct rmnet_priv *p = netdev_priv(nd);
	int ret;

	if (skb->len > PS_MAX_PKT || skb_linearize(skb)) {
		nd->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	if (!link_sbd_active(p->link)) {
		nd->stats.tx_carrier_errors++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	ret = link_ps_send(p->link, p->ch, skb->data, skb->len);
	if (ret < 0) {
		nd->stats.tx_dropped++;
	} else {
		nd->stats.tx_packets++;
		nd->stats.tx_bytes += skb->len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops rmnet_ops = {
	.ndo_open = rmnet_open,
	.ndo_stop = rmnet_stop,
	.ndo_start_xmit = rmnet_xmit,
};

static void rmnet_setup(struct net_device *nd)
{
	nd->netdev_ops = &rmnet_ops;
	nd->type = ARPHRD_RAWIP;
	nd->flags = IFF_POINTOPOINT | IFF_NOARP;
	nd->hard_header_len = 0;
	nd->addr_len = 0;
	nd->mtu = 1500;
	nd->min_mtu = 68;
	nd->max_mtu = PS_MAX_PKT;
	nd->tx_queue_len = 1000;
	nd->needs_free_netdev = true;
}

static void link_rmnet_create(struct s5000ap_link *link)
{
	unsigned int i;

	for (i = 0; i < PS_NUM; i++) {
		struct net_device *nd;
		struct rmnet_priv *p;
		char name[IFNAMSIZ];

		snprintf(name, sizeof(name), "rmnet%u", i);
		nd = alloc_netdev(sizeof(*p), name, NET_NAME_PREDICTABLE, rmnet_setup);
		if (!nd)
			break;
		p = netdev_priv(nd);
		p->link = link;
		p->ch = PS_CH_FIRST + i;
		SET_NETDEV_DEV(nd, link->dev);
		if (register_netdev(nd)) {
			free_netdev(nd);
			break;
		}
		link->rmnet[i] = nd;
	}
	dev_info(link->dev, "rmnet0..%u gotowe (surowe IP, ch %u..%u)\n",
		 i ? i - 1 : 0, PS_CH_FIRST, PS_CH_FIRST + i - 1);
}

static void link_rmnet_destroy(struct s5000ap_link *link)
{
	unsigned int i;

	for (i = 0; i < PS_NUM; i++)
		if (link->rmnet[i]) {
			unregister_netdev(link->rmnet[i]);
			link->rmnet[i] = NULL;
		}
}

static void link_cp2ap_msg(void *data)
{
	struct s5000ap_link *link = data;
	u32 msg;

	msg = s5000ap_cpif_read_issr(link->cpif, link->mbx_cp2ap_msg);

	spin_lock(&link->lock);
	link->cp2ap_msg_count++;
	link->cp2ap_msg_last = msg;
	spin_unlock(&link->lock);

	if (!(msg & S5000AP_MASK_INT_VALID)) {
		dev_warn_ratelimited(link->dev,
				     "CP->AP msg bez INT_VALID: 0x%04x\n", msg);
		return;
	}

	if (msg & S5000AP_MASK_CMD_VALID) {
		/* Komendy steruja state machine CP, ktorej jeszcze nie ma. */
		dev_info_ratelimited(link->dev, "CP->AP komenda 0x%04x\n",
				     msg & S5000AP_MASK_CMD_FIELD);
		return;
	}

	if (!link_ipc_active(link, NULL, NULL)) {
		dev_warn_ratelimited(link->dev,
				     "CP->AP msg przy nieaktywnym IPC\n");
		return;
	}

	if (link_sbd_active(link)) {
		link_sbd_drain(link);
		link_pktproc_rx(link);
		return;
	}
	if (msg & S5000AP_MASK_SEND_FMT)
		link_drain_ring(link, LINK_RING_FMT);
	if (msg & S5000AP_MASK_SEND_RAW)
		link_drain_ring(link, LINK_RING_RAW);
}

/* --- nadawanie: dostepne, ale zablokowane dopoki CP jest OFFLINE --- */

int s5000ap_link_send_ipc_irq(struct s5000ap_link *link, u16 mask)
{
	if (!link)
		return -ENODEV;
	if (!link_ipc_active(link, NULL, NULL))
		return -ENODEV;

	/* dane musza byc widoczne zanim CP dostanie dzwonek */
	dma_wmb();
	s5000ap_cpif_write_issr(link->cpif, link->mbx_ap2cp_msg,
				mask | S5000AP_MASK_INT_VALID);
	s5000ap_cpif_raise_channel(link->cpif, link->int_ap2cp_msg);
	return 0;
}
EXPORT_SYMBOL_GPL(s5000ap_link_send_ipc_irq);

void s5000ap_link_set_recv(struct s5000ap_link *link,
			   void (*recv)(void *ctx, u8 ch, struct sk_buff *skb),
			   void *ctx)
{
	unsigned long flags;

	if (!link)
		return;
	spin_lock_irqsave(&link->lock, flags);
	link->recv = recv;
	link->recv_ctx = ctx;
	spin_unlock_irqrestore(&link->lock, flags);
}
EXPORT_SYMBOL_GPL(s5000ap_link_set_recv);

/* --- nadawanie ramki --- */

int s5000ap_link_send(struct s5000ap_link *link, u8 ch,
		      const u8 *data, unsigned int len)
{
	struct link_ring_desc d;
	u8 hdr[SIPC5_MAX_HEADER_SIZE];
	unsigned int hdr_len, frame_len, total, pad;
	unsigned long flags;
	u32 in, out;
	u8 cfg;

	if (!link || !data)
		return -EINVAL;
	if (!sipc5_ipc_ch(ch))
		return -EINVAL;
	if (!link_ipc_active(link, NULL, NULL))
		return -ENODEV;
	if (link_sbd_active(link))
		return link_sbd_send(link, ch, data, len);

	/* 4-bajtowy naglowek wystarcza do 64 KiB; wyzej potrzebny ext len */
	cfg = SIPC5_START_MASK | SIPC5_PADDING_EXIST;
	if (len + SIPC5_HEADER_SIZE_WITH_EXT_LEN > 0xffff)
		cfg |= SIPC5_EXT_LENGTH_CFG;

	memset(hdr, 0, sizeof(hdr));
	hdr_len = sipc5_build_header(hdr, cfg, ch, len, 0);
	frame_len = hdr_len + len;
	pad = sipc5_calc_padding_size(frame_len);
	total = frame_len + pad;

	link_ring_desc(link, link_ring_of_ch(ch), &d);
	if (total > d.size - 1)
		return -EMSGSIZE;

	spin_lock_irqsave(&link->lock, flags);

	in = READ_ONCE(*d.tx_head);
	out = READ_ONCE(*d.tx_tail);
	dma_rmb();
	if (in >= d.size || out >= d.size) {
		spin_unlock_irqrestore(&link->lock, flags);
		dev_err_ratelimited(link->dev,
			"ring TX uszkodzony: in=%u out=%u size=%u\n",
			in, out, d.size);
		return -EIO;
	}
	if (circ_space(d.size, in, out) < total) {
		spin_unlock_irqrestore(&link->lock, flags);
		return -EBUSY;	/* CP nie nadazyl; flow control dopiero pozniej */
	}

	circ_put(d.buff, hdr, d.size, in, hdr_len);
	circ_put(d.buff, data, d.size, (in + hdr_len) % d.size, len);
	if (pad) {
		static const u8 zeros[8] = { 0 };

		circ_put(d.buff, zeros, d.size, (in + frame_len) % d.size, pad);
	}

	/* dane przed wskaznikiem, wskaznik przed dzwonkiem */
	dma_wmb();
	WRITE_ONCE(*d.tx_head, (in + total) % d.size);
	dma_wmb();

	link->tx_frames++;
	spin_unlock_irqrestore(&link->lock, flags);

	s5000ap_cpif_write_issr(link->cpif, link->mbx_ap2cp_msg,
				d.send_mask | S5000AP_MASK_INT_VALID);
	s5000ap_cpif_raise_channel(link->cpif, link->int_ap2cp_msg);
	return len;
}
EXPORT_SYMBOL_GPL(s5000ap_link_send);

/* --- odbior: osuszenie jednego ringu --- */

static void link_drain_ring(struct s5000ap_link *link, enum link_ring r)
{
	void (*recv)(void *ctx, u8 ch, struct sk_buff *skb);
	u8 hdr[SIPC5_MIN_HEADER_SIZE];
	unsigned int qsize, rest, total;
	struct sk_buff *skb;
	u32 in, out;
	u8 *buff;
	void *ctx;

	buff = link_rx_buff(link, r, &qsize);
	if (r == LINK_RING_FMT) {
		in = READ_ONCE(link->map->fmt_rx_head);
		out = READ_ONCE(link->map->fmt_rx_tail);
	} else {
		in = READ_ONCE(link->map->raw_rx_head);
		out = READ_ONCE(link->map->raw_rx_tail);
	}
	dma_rmb();

	if (in >= qsize || out >= qsize) {
		link->rx_bad++;
		dev_err_ratelimited(link->dev,
			"ring RX uszkodzony: in=%u out=%u size=%u\n",
			in, out, qsize);
		return;
	}

	recv = link->recv;
	ctx = link->recv_ctx;

	while ((rest = circ_usage(qsize, in, out)) >= SIPC5_MIN_HEADER_SIZE) {
		circ_get(hdr, buff, qsize, out, SIPC5_MIN_HEADER_SIZE);

		if (!sipc5_start_valid(hdr)) {
			link->rx_bad++;
			dev_err_ratelimited(link->dev,
				"zly naglowek SIPC5 0x%02x (in=%u out=%u)\n",
				hdr[SIPC5_CONFIG_OFFSET], in, out);
			out = in;	/* ring nie do odzyskania, porzuc reszte */
			break;
		}

		total = sipc5_get_total_len(hdr);
		if (total < SIPC5_MIN_HEADER_SIZE || total > qsize) {
			link->rx_bad++;
			dev_err_ratelimited(link->dev,
				"zla dlugosc ramki %u\n", total);
			out = in;
			break;
		}
		if (total > rest)
			break;		/* ramka jeszcze niekompletna */

		skb = dev_alloc_skb(total);
		if (!skb) {
			link->rx_dropped++;
			break;		/* sprobujemy przy nastepnym przerwaniu */
		}
		circ_get(skb_put(skb, total), buff, qsize, out, total);
		out = (out + total) % qsize;

		if (recv) {
			link->rx_frames++;
			recv(ctx, sipc5_get_ch(skb->data), skb);
		} else {
			link->rx_dropped++;
			dev_kfree_skb_any(skb);
		}
	}

	dma_wmb();
	if (r == LINK_RING_FMT)
		WRITE_ONCE(link->map->fmt_rx_tail, out);
	else
		WRITE_ONCE(link->map->raw_rx_tail, out);
}

/* --- samotest arytmetyki SIPC5 --- */

static int link_sipc5_selftest(struct device *dev)
{
	u8 frm[SIPC5_MAX_HEADER_SIZE + 8];
	unsigned int hdr, len, total;
	int bad = 0;

	/* naglowek 4-bajtowy, payload 10, z paddingiem */
	memset(frm, 0, sizeof(frm));
	hdr = sipc5_build_header(frm, SIPC5_START_MASK | SIPC5_PADDING_EXIST,
				 SIPC5_CH_ID_FMT_0, 10, 0);
	len = sipc5_get_frame_len(frm);
	total = sipc5_get_total_len(frm);
	if (hdr != 4 || len != 14 || total != 16) {
		dev_err(dev, "SIPC5 4B: hdr=%u len=%u total=%u\n",
			hdr, len, total);
		bad++;
	}

	/* naglowek 5-bajtowy (multi-frame, pole kontrolne) */
	memset(frm, 0, sizeof(frm));
	hdr = sipc5_build_header(frm,
				 SIPC5_START_MASK | SIPC5_MULTI_FRAME_CFG,
				 SIPC5_CH_ID_FMT_0, 3, 0x81);
	len = sipc5_get_frame_len(frm);
	if (hdr != 5 || len != 8 || !sipc5_multi_frame(frm) ||
	    frm[SIPC5_CTRL_OFFSET] != 0x81) {
		dev_err(dev, "SIPC5 5B: hdr=%u len=%u ctrl=0x%02x\n",
			hdr, len, frm[SIPC5_CTRL_OFFSET]);
		bad++;
	}

	/* naglowek 6-bajtowy (dlugosc 32-bitowa) */
	memset(frm, 0, sizeof(frm));
	hdr = sipc5_build_header(frm,
				 SIPC5_START_MASK | SIPC5_EXT_LENGTH_CFG,
				 SIPC5_CH_ID_RFS_0, 100000, 0);
	len = sipc5_get_frame_len(frm);
	if (hdr != 6 || len != 100006 || !sipc5_ext_len(frm)) {
		dev_err(dev, "SIPC5 6B: hdr=%u len=%u\n", hdr, len);
		bad++;
	}

	/* kontrola startu i klasyfikacji kanalow */
	if (!sipc5_start_valid(frm) || sipc5_get_ch(frm) != SIPC5_CH_ID_RFS_0) {
		dev_err(dev, "SIPC5: zly start albo kanal\n");
		bad++;
	}
	if (!sipc5_ipc_ch(SIPC5_CH_ID_FMT_0) ||
	    !sipc5_ipc_ch(SIPC5_CH_ID_RFS_0) ||
	    sipc5_ipc_ch(SIPC5_CH_ID_BOOT_0) ||
	    sipc5_ipc_ch(0)) {
		dev_err(dev, "SIPC5: zla klasyfikacja kanalow\n");
		bad++;
	}
	if (sipc5_calc_padding_size(8) != 0 ||
	    sipc5_calc_padding_size(9) != 7 ||
	    sipc5_calc_padding_size(15) != 1) {
		dev_err(dev, "SIPC5: zly padding\n");
		bad++;
	}

	return bad;
}

/* --- debugfs --- */


static ssize_t link_sbd_poll_write(struct file *f, const char __user *b,
				   size_t len, loff_t *pos)
{
	struct s5000ap_link *link = f->private_data;
	unsigned int got;

	if (!link_sbd_active(link))
		return -ENODEV;
	got = link_sbd_drain(link);
	got += link_pktproc_rx(link);
	dev_info(link->dev, "sbd_poll: odebrano %u ramek\n", got);
	return len;
}

static const struct file_operations link_sbd_poll_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = link_sbd_poll_write,
};

static int link_status_show(struct seq_file *s, void *unused)
{
	struct s5000ap_link *link = s->private;
	struct s5000ap_shm_4mb *m = link->map;
	u32 magic = 0, access = 0;
	bool active;
	u64 count;
	u32 last;

	active = link_ipc_active(link, &magic, &access);

	seq_printf(s, "ipc_region_size=0x%x map_size=0x%zx\n",
		   link->ipc_size, sizeof(*m));
	seq_printf(s, "magic=0x%08x access=0x%08x ipc_active=%u\n",
		   magic, access, active);
	seq_printf(s, "fmt_tx head=%u tail=%u (bufor %u B)\n",
		   READ_ONCE(m->fmt_tx_head), READ_ONCE(m->fmt_tx_tail),
		   S5000AP_SHM_4M_FMT_TX_SZ);
	seq_printf(s, "fmt_rx head=%u tail=%u (bufor %u B)\n",
		   READ_ONCE(m->fmt_rx_head), READ_ONCE(m->fmt_rx_tail),
		   S5000AP_SHM_4M_FMT_RX_SZ);
	seq_printf(s, "raw_tx head=%u tail=%u (bufor %u B)\n",
		   READ_ONCE(m->raw_tx_head), READ_ONCE(m->raw_tx_tail),
		   S5000AP_SHM_4M_RAW_TX_SZ);
	seq_printf(s, "raw_rx head=%u tail=%u (bufor %u B)\n",
		   READ_ONCE(m->raw_rx_head), READ_ONCE(m->raw_rx_tail),
		   S5000AP_SHM_4M_RAW_RX_SZ);

	seq_printf(s, "mbx ap2cp_msg=%u cp2ap_msg=%u ap2cp_status=%u cp2ap_status=%u\n",
		   link->mbx_ap2cp_msg, link->mbx_cp2ap_msg,
		   link->mbx_ap2cp_status, link->mbx_cp2ap_status);
	seq_printf(s, "kanal ap2cp_msg=%u cp2ap_msg=%u\n",
		   link->int_ap2cp_msg, link->irq_cp2ap_msg);
	seq_printf(s, "cp_status=0x%x ap_status=0x%x\n",
		   s5000ap_cpif_extract(link->cpif, link->mbx_cp2ap_status,
					link->sbi_cp_status.mask,
					link->sbi_cp_status.pos),
		   s5000ap_cpif_extract(link->cpif, link->mbx_ap2cp_status,
					link->sbi_ap_status.mask,
					link->sbi_ap_status.pos));

	spin_lock_irq(&link->lock);
	count = link->cp2ap_msg_count;
	last = link->cp2ap_msg_last;
	spin_unlock_irq(&link->lock);
	seq_printf(s, "cp2ap_msg_count=%llu last=0x%04x\n", count, last);
	seq_printf(s, "tx_frames=%llu rx_frames=%llu rx_dropped=%llu rx_bad=%llu\n",
		   link->tx_frames, link->rx_frames, link->rx_dropped,
		   link->rx_bad);
	seq_printf(s, "konsument ramek=%s\n", link->recv ? "podlaczony" : "brak");

	seq_puts(s, "nadawanie zablokowane dopoki ipc_active=0; nic nie zapisano\n");
	{
		unsigned int c;

		seq_printf(s, "sbd_active=%d sbd_rx=%llu sbd_tx=%llu sbd_bad=%llu\n",
			   link_sbd_active(link), link->sbd_rx_frames,
			   link->sbd_tx_frames, link->sbd_bad);
		for (c = 0; c < 256; c++)
			if (link->sbd_rx_per_ch[c])
				seq_printf(s, "  sbd_rx ch%u=%u\n", c, link->sbd_rx_per_ch[c]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(link_status);


/* --- eksperyment PS: surowy pakiet do CP i podglad sciezki DL --- */

static ssize_t link_ps_tx_write(struct file *f, const char __user *b,
				size_t len, loff_t *pos)
{
	struct s5000ap_link *link = f->private_data;
	u8 *buf;
	int ret;

	if (len < 2 || len > 2000)
		return -EINVAL;
	if (!link_sbd_active(link))
		return -ENODEV;
	buf = memdup_user(b, len);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	/* bajt 0 = kanal SIPC (rmnet0 = 10), reszta = surowy pakiet IP */
	ret = link_ps_send(link, buf[0], buf + 1, len - 1);
	kfree(buf);
	if (ret < 0)
		return ret;
	return len;
}

static const struct file_operations link_ps_tx_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = link_ps_tx_write,
};

static int link_ps_dump_show(struct seq_file *s, void *unused)
{
	struct s5000ap_link *link = s->private;
	struct sbd_rb_view v;
	unsigned int id, n, k;

	seq_printf(s, "ps_tx=%llu ps_rx=%llu pp_rx=%llu pp_bad=%llu spare=%p size=0x%x\n",
		   link->ps_tx_frames, link->ps_rx_frames, link->pp_rx, link->pp_bad,
		   link->spare, link->spare_size);
	if (link->ps_rx_frames)
		seq_printf(s, "ps_last ch%u len=%u: %*ph\n", link->ps_last_ch,
			   link->ps_last_len, (int)min_t(u32, link->ps_last_len, 64),
			   link->ps_last);
	if (link->spare && link->spare_size >= 0x200) {
		u32 *gd = (u32 *)link->spare;

		seq_printf(s, "pktproc gdesc: desc=0x%08x num=%u data=0x%08x fore=%u rear=%u\n",
			   gd[0], gd[1], gd[2], gd[3], gd[4]);
		for (k = 0; k < 4; k++)
			seq_printf(s, "  desc[%u]: %*ph\n", k, 32, link->spare + 0x100 + k * 32);
		for (k = 5; k < 16; k++)
			if (gd[k])
				seq_printf(s, "  gdesc[%u]=0x%08x\n", k, gd[k]);
	}
	n = sbd_view(link, 0, SBD_DL, &v);
	for (id = 0; id < n; id++) {
		struct sbd_rb_view u;

		if (!sbd_view(link, id, SBD_DL, &v) || !sbd_view(link, id, SBD_UL, &u))
			continue;
		if (v.ch != 10 && v.ch != 11)
			continue;
		seq_printf(s, "ring id%u ch%u: UL rp=%u wp=%u | DL rp=%u wp=%u len=%u bsz=%u\n",
			   id, v.ch, READ_ONCE(*u.rp), READ_ONCE(*u.wp),
			   READ_ONCE(*v.rp), READ_ONCE(*v.wp), v.len, v.bsz);
		for (k = 0; k < 3; k++)
			seq_printf(s, "   DL[%u] addr=0x%08x size=0x%08x\n", k,
				   READ_ONCE(v.addr_v[k]), READ_ONCE(v.size_v[k]));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(link_ps_dump);

/* --- probe --- */

static void link_read_bitfield(struct device_node *np, const char *name,
			       struct link_bitfield *bf, u32 dmask, u32 dpos)
{
	char prop[48];

	snprintf(prop, sizeof(prop), "mif,%s_mask", name);
	if (of_property_read_u32(np, prop, &bf->mask))
		bf->mask = dmask;
	snprintf(prop, sizeof(prop), "mif,%s_pos", name);
	if (of_property_read_u32(np, prop, &bf->pos))
		bf->pos = dpos;
}

static u32 link_read_u32(struct device_node *np, const char *name, u32 def)
{
	u32 val;

	if (of_property_read_u32(np, name, &val))
		return def;
	return val;
}

static int s5000ap_link_probe(struct platform_device *pdev)
{
	struct device_node *np = pdev->dev.of_node;
	struct s5000ap_link *link;
	void *ipc;
	u32 size = 0;
	int bad, ret;

	BUILD_BUG_ON(sizeof(struct s5000ap_shm_4mb) != 4 * 1024 * 1024);
	BUILD_BUG_ON(offsetof(struct s5000ap_shm_4mb, fmt_tx_buff) != 4096);

	link = devm_kzalloc(&pdev->dev, sizeof(*link), GFP_KERNEL);
	if (!link)
		return -ENOMEM;
	link->dev = &pdev->dev;
	spin_lock_init(&link->lock);
	spin_lock_init(&link->sbd_lock);

	link->cpif = s5000ap_cpif_get_default();
	link->shm = s5000ap_shm_get_default();
	if (!link->cpif || !link->shm)
		return dev_err_probe(&pdev->dev, -EPROBE_DEFER,
				     "CPIF/SHM jeszcze niegotowe\n");

	ipc = s5000ap_shm_region(link->shm, S5000AP_SHM_IPC, &size);
	if (!ipc)
		return dev_err_probe(&pdev->dev, -ENODEV,
				     "region IPC niedostepny\n");
	if (size < sizeof(struct s5000ap_shm_4mb))
		return dev_err_probe(&pdev->dev, -ERANGE,
				     "region IPC 0x%x mniejszy niz mapa 0x%zx\n",
				     size, sizeof(struct s5000ap_shm_4mb));
	link->map = ipc;
	link->ipc_size = size;

	link->int_ap2cp_msg = link_read_u32(np, "mif,int_ap2cp_msg", 0);
	link->irq_cp2ap_msg = link_read_u32(np, "mif,irq_cp2ap_msg", 0);
	link->mbx_ap2cp_msg = link_read_u32(np, "mif,mbx_ap2cp_msg", 0);
	link->mbx_cp2ap_msg = link_read_u32(np, "mif,mbx_cp2ap_msg", 1);
	link->mbx_ap2cp_status =
		link_read_u32(np, "mif,mbx_ap2cp_united_status", 2);
	link->mbx_cp2ap_status =
		link_read_u32(np, "mif,mbx_cp2ap_united_status", 3);
	link_read_bitfield(np, "sbi_cp_status", &link->sbi_cp_status, 0xf, 1);
	link_read_bitfield(np, "sbi_ap_status", &link->sbi_ap_status, 0xf, 1);

	if (link->int_ap2cp_msg >= S5000AP_CPIF_MBOX_CHANNELS ||
	    link->irq_cp2ap_msg >= S5000AP_CPIF_MBOX_CHANNELS ||
	    link->mbx_ap2cp_msg >= S5000AP_CPIF_ISSR_COUNT ||
	    link->mbx_cp2ap_msg >= S5000AP_CPIF_ISSR_COUNT ||
	    link->mbx_ap2cp_status >= S5000AP_CPIF_ISSR_COUNT ||
	    link->mbx_cp2ap_status >= S5000AP_CPIF_ISSR_COUNT)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "konfiguracja mailboxa poza zakresem\n");

	bad = link_sipc5_selftest(&pdev->dev);
	if (bad)
		return dev_err_probe(&pdev->dev, -EINVAL,
				     "samotest SIPC5: %d bledow\n", bad);

	/* Jeden kanal CP->AP. Zaden handler transportu jeszcze nie istnieje. */
	ret = s5000ap_cpif_request_channel(link->cpif, link->irq_cp2ap_msg,
					   link_cp2ap_msg, link);
	if (ret)
		return dev_err_probe(&pdev->dev, ret,
				     "nie udalo sie wziac kanalu %u\n",
				     link->irq_cp2ap_msg);

	platform_set_drvdata(pdev, link);
	link_default = link;

	link->debugfs = debugfs_create_dir("s5000ap_link", NULL);
	debugfs_create_file("status", 0400, link->debugfs, link,
			    &link_status_fops);
	debugfs_create_file("sbd_poll", 0200, link->debugfs, link,
			    &link_sbd_poll_fops);
	link->spare = s5000ap_shm_region(link->shm, S5000AP_SHM_ZMC,
					 &link->spare_size);
	debugfs_create_file("ps_tx", 0200, link->debugfs, link, &link_ps_tx_fops);
	debugfs_create_file("ps_dump", 0400, link->debugfs, link, &link_ps_dump_fops);
	link_rmnet_create(link);

	/*
	 * Podglad surowej pamieci, tylko do odczytu. Naglowek IPC obejmuje
	 * mape 4 KiB razem z obszarem srinfo (0x800) i logiem bootu CP
	 * (0xc00), ktore CP zapisuje sam.
	 */
	link->ipc_blob.data = link->map;
	link->ipc_blob.size = 4096;
	debugfs_create_blob("ipc_head", 0400, link->debugfs, &link->ipc_blob);

	link->ramlog_blob.data = s5000ap_shm_region(link->shm, S5000AP_SHM_LOG,
						    &size);
	link->ramlog_blob.size = link->ramlog_blob.data ? 4096 : 0;
	if (link->ramlog_blob.data)
		debugfs_create_blob("ramlog_head", 0400, link->debugfs,
				    &link->ramlog_blob);

	dev_info(&pdev->dev,
		 "link SIPC5 gotowy: mapa IPC 4 MiB w regionie 0x%x, kanal CP->AP %u, samotest OK; CP OFFLINE\n",
		 size, link->irq_cp2ap_msg);
	return 0;
}

static void s5000ap_link_remove(struct platform_device *pdev)
{
	struct s5000ap_link *link = platform_get_drvdata(pdev);

	s5000ap_cpif_free_channel(link->cpif, link->irq_cp2ap_msg);
	link_rmnet_destroy(link);
	debugfs_remove_recursive(link->debugfs);
	link->debugfs = NULL;
	link_default = NULL;
}

static const struct of_device_id s5000ap_link_of_match[] = {
	{ .compatible = "samsung,exynos9820-s5000ap-link" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5000ap_link_of_match);

static struct platform_driver s5000ap_link_driver = {
	.probe = s5000ap_link_probe,
	.remove = s5000ap_link_remove,
	.driver = {
		.name = "s5000ap-link",
		.of_match_table = s5000ap_link_of_match,
	},
};
module_platform_driver(s5000ap_link_driver);

MODULE_DESCRIPTION("Minimalny link SHMEM/SIPC5 dla S5000AP");
MODULE_LICENSE("GPL");
