// SPDX-License-Identifier: GPL-2.0-only
/*
 * Urzadzenia userspace SIPC5 dla Samsung S5000AP — minimalny profil.
 *
 * Cztery urzadzenia IODEV_MISC i nic wiecej: zadnego IODEV_NET, IODEV_DUMMY,
 * rmnet, multipdp, dump, CIQ ani sysfs waketime/loopback. Modul celowo nie
 * ma wlasnego wezla DT i laduje sie po s5000ap-link, bo zalezy od jego
 * symboli — dzieki temu misc_register() nie moze wyprzedzic linku.
 *
 * Dopoki CP jest OFFLINE, zapis zwraca -ENODEV, a odczyt blokuje sie na
 * pustej kolejce. Nic nie udaje dzialajacego transportu.
 */

#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/skbuff.h>
#include <linux/uaccess.h>

#include "s5000ap-cpif.h"
#include "s5000ap-link.h"

#define IODEV_RXQ_LIMIT		2048
#define IODEV_MAX_WRITE		8192

struct s5000ap_iodev {
	const char *name;
	u8 ch;
	struct miscdevice miscdev;
	struct sk_buff_head rxq;
	wait_queue_head_t wq;
	atomic_t opened;
	bool registered;
	bool raw_boot;		/* kanal boot: kopia do regionu boot, nie SIPC5 */
};

static struct s5000ap_link *iodev_link;
static void *iodev_boot_base;
static u32 iodev_boot_size;

static struct s5000ap_iodev iodevs[] = {
	{ .name = "umts_boot0", .ch = SIPC5_CH_ID_BOOT_0, .raw_boot = true },
	{ .name = "umts_ipc0",  .ch = SIPC5_CH_ID_FMT_0 },
	{ .name = "umts_ipc1",  .ch = SIPC5_CH_ID_FMT_1 },
	{ .name = "umts_rfs0",  .ch = SIPC5_CH_ID_RFS_0 },
};

static struct s5000ap_iodev *iodev_by_ch(u8 ch)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(iodevs); i++)
		if (iodevs[i].ch == ch)
			return &iodevs[i];
	return NULL;
}

static struct s5000ap_iodev *iodev_of_file(struct file *filp)
{
	struct miscdevice *md = filp->private_data;

	return container_of(md, struct s5000ap_iodev, miscdev);
}

/* --- odbior z linku (kontekst przerwania kanalu mailboxa) --- */

static void iodev_recv(void *ctx, u8 ch, struct sk_buff *skb)
{
	struct s5000ap_iodev *iod = iodev_by_ch(ch);
	unsigned int hdr_len, frame_len;

	if (!iod || !atomic_read(&iod->opened)) {
		dev_kfree_skb_any(skb);
		return;
	}
	if (skb_queue_len(&iod->rxq) >= IODEV_RXQ_LIMIT) {
		dev_kfree_skb_any(skb);
		return;
	}

	/* userspace dostaje sam payload: bez naglowka i bez paddingu */
	hdr_len = sipc5_get_hdr_len(skb->data);
	frame_len = sipc5_get_frame_len(skb->data);
	if (frame_len < hdr_len || frame_len > skb->len) {
		dev_kfree_skb_any(skb);
		return;
	}
	skb_trim(skb, frame_len);
	skb_pull(skb, hdr_len);

	skb_queue_tail(&iod->rxq, skb);
	wake_up_interruptible(&iod->wq);
}

/* --- file operations --- */

static int iodev_open(struct inode *inode, struct file *filp)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);

	atomic_inc(&iod->opened);
	return 0;
}

static int iodev_release(struct inode *inode, struct file *filp)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);

	if (atomic_dec_and_test(&iod->opened))
		skb_queue_purge(&iod->rxq);
	return 0;
}

static ssize_t iodev_read(struct file *filp, char __user *buf, size_t count,
			  loff_t *ppos)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);
	struct sk_buff *skb;
	size_t copied;

	if (iod->raw_boot) {
		size_t n;

		if (!iodev_boot_base)
			return -ENODEV;
		if (*ppos >= iodev_boot_size)
			return 0;
		n = min_t(size_t, count, iodev_boot_size - *ppos);
		if (copy_to_user(buf, iodev_boot_base + *ppos, n))
			return -EFAULT;
		*ppos += n;
		return n;
	}

	skb = skb_dequeue(&iod->rxq);
	while (!skb) {
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(iod->wq,
					     !skb_queue_empty(&iod->rxq)))
			return -ERESTARTSYS;
		skb = skb_dequeue(&iod->rxq);
	}

	copied = min(count, (size_t)skb->len);
	if (copy_to_user(buf, skb->data, copied)) {
		skb_queue_head(&iod->rxq, skb);
		return -EFAULT;
	}

	/* Ramka SIPC5 jest niepodzielna: reszta, ktora sie nie zmiescila, przepada. */
	if (copied < skb->len)
		dev_warn_ratelimited(iod->miscdev.this_device,
				     "bufor %zu < ramka %u, obcieto\n",
				     count, skb->len);
	dev_kfree_skb_any(skb);
	return copied;
}

static ssize_t iodev_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);
	void *payload;
	int ret;

	if (!count)
		return 0;

	if (iod->raw_boot) {
		size_t n;

		if (!iodev_boot_base)
			return -ENODEV;
		if (*ppos >= iodev_boot_size)
			return -ENOSPC;
		n = min_t(size_t, count, iodev_boot_size - *ppos);
		if (copy_from_user(iodev_boot_base + *ppos, buf, n))
			return -EFAULT;
		/* dane musza byc w pamieci zanim CP w ogole wystartuje */
		dma_wmb();
		*ppos += n;
		return n;
	}

	if (count > IODEV_MAX_WRITE)
		return -EMSGSIZE;
	if (!iodev_link)
		return -ENODEV;

	payload = memdup_user(buf, count);
	if (IS_ERR(payload))
		return PTR_ERR(payload);

	ret = s5000ap_link_send(iodev_link, iod->ch, payload, count);
	kfree(payload);
	return ret;
}

static __poll_t iodev_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);

	poll_wait(filp, &iod->wq, wait);
	if (!skb_queue_empty(&iod->rxq))
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static loff_t iodev_llseek(struct file *filp, loff_t off, int whence)
{
	struct s5000ap_iodev *iod = iodev_of_file(filp);
	loff_t pos;

	if (!iod->raw_boot)
		return -ESPIPE;

	switch (whence) {
	case SEEK_SET:
		pos = off;
		break;
	case SEEK_CUR:
		pos = filp->f_pos + off;
		break;
	case SEEK_END:
		pos = iodev_boot_size + off;
		break;
	default:
		return -EINVAL;
	}
	if (pos < 0 || pos > iodev_boot_size)
		return -EINVAL;
	filp->f_pos = pos;
	return pos;
}

static const struct file_operations iodev_fops = {
	.owner = THIS_MODULE,
	.open = iodev_open,
	.release = iodev_release,
	.read = iodev_read,
	.write = iodev_write,
	.poll = iodev_poll,
	.llseek = iodev_llseek,
};

/* --- init --- */

static void iodev_teardown(void)
{
	unsigned int i;

	if (iodev_link)
		s5000ap_link_set_recv(iodev_link, NULL, NULL);

	for (i = 0; i < ARRAY_SIZE(iodevs); i++) {
		if (!iodevs[i].registered)
			continue;
		misc_deregister(&iodevs[i].miscdev);
		iodevs[i].registered = false;
		skb_queue_purge(&iodevs[i].rxq);
	}
	iodev_link = NULL;
}

static int __init s5000ap_iodev_init(void)
{
	unsigned int i;
	int ret;

	iodev_link = s5000ap_link_get_default();
	if (!iodev_link) {
		pr_err("s5000ap-iodev: brak linku, nie rejestruje urzadzen\n");
		return -ENODEV;
	}

	iodev_boot_base = s5000ap_shm_region(s5000ap_shm_get_default(),
					     S5000AP_SHM_BOOT, &iodev_boot_size);
	if (!iodev_boot_base)
		pr_warn("s5000ap-iodev: brak regionu boot; umts_boot0 bez transportu\n");

	for (i = 0; i < ARRAY_SIZE(iodevs); i++) {
		struct s5000ap_iodev *iod = &iodevs[i];

		skb_queue_head_init(&iod->rxq);
		init_waitqueue_head(&iod->wq);
		atomic_set(&iod->opened, 0);

		iod->miscdev.minor = MISC_DYNAMIC_MINOR;
		iod->miscdev.name = iod->name;
		iod->miscdev.fops = &iodev_fops;

		ret = misc_register(&iod->miscdev);
		if (ret) {
			pr_err("s5000ap-iodev: misc_register(%s): %d\n",
			       iod->name, ret);
			iodev_teardown();
			return ret;
		}
		iod->registered = true;
	}

	/* Konsument ramek dopiero teraz, gdy wszystkie kolejki istnieja. */
	s5000ap_link_set_recv(iodev_link, iodev_recv, NULL);

	pr_info("s5000ap-iodev: %zu urzadzen gotowych; region boot 0x%x B; CP OFFLINE\n",
		ARRAY_SIZE(iodevs), iodev_boot_size);
	return 0;
}

static void __exit s5000ap_iodev_exit(void)
{
	iodev_teardown();
}

module_init(s5000ap_iodev_init);
module_exit(s5000ap_iodev_exit);

MODULE_DESCRIPTION("Urzadzenia userspace SIPC5 dla S5000AP");
MODULE_LICENSE("GPL");
