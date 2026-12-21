// SPDX-License-Identifier: GPL-2.0
/*
 * s5000ap-attty - most tty <-> userspace dla emulatora AT modemu S5000AP.
 *
 * /dev/ttySIPC0   - prawdziwy port tty z rodzicem (platform "s5000ap-at"),
 *                   ktory ModemManager moze przyjac jako port AT.
 * /dev/sipc-at    - urzadzenie sterujace dla demona:
 *                   read()  zwraca bajty zapisane przez klienta tty (np. MM),
 *                   write() wpycha odpowiedz do tty (klient ja odczyta).
 *
 * Nie dotyka modemu ani pamieci wspoldzielonej - czysty most bajtow.
 */
#include <linux/kfifo.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define AT_FIFO_SIZE	(64 * 1024)

static struct platform_device *at_pdev;
static struct tty_driver *at_drv;
static struct tty_port at_port;
static DEFINE_KFIFO(at_tx, u8, AT_FIFO_SIZE);	/* tty -> demon */
static DEFINE_SPINLOCK(at_lock);
static DECLARE_WAIT_QUEUE_HEAD(at_wq);
static atomic_t at_ctl_open = ATOMIC_INIT(0);

/* --- strona tty (klient, np. ModemManager) --- */

static int at_tty_open(struct tty_struct *tty, struct file *filp)
{
	return tty_port_open(&at_port, tty, filp);
}

static void at_tty_close(struct tty_struct *tty, struct file *filp)
{
	tty_port_close(&at_port, tty, filp);
}

static ssize_t at_tty_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
	unsigned long flags;
	unsigned int n;

	spin_lock_irqsave(&at_lock, flags);
	n = kfifo_in(&at_tx, buf, count);
	spin_unlock_irqrestore(&at_lock, flags);
	if (n)
		wake_up_interruptible(&at_wq);
	return n;
}

static unsigned int at_tty_write_room(struct tty_struct *tty)
{
	return kfifo_avail(&at_tx);
}

static const struct tty_operations at_tty_ops = {
	.open = at_tty_open,
	.close = at_tty_close,
	.write = at_tty_write,
	.write_room = at_tty_write_room,
};

static const struct tty_port_operations at_port_ops = {};

/* --- strona sterujaca (demon) --- */

static int at_ctl_open_f(struct inode *inode, struct file *f)
{
	if (atomic_cmpxchg(&at_ctl_open, 0, 1))
		return -EBUSY;	/* tylko jeden demon naraz */
	return 0;
}

static int at_ctl_release(struct inode *inode, struct file *f)
{
	atomic_set(&at_ctl_open, 0);
	return 0;
}

static ssize_t at_ctl_read(struct file *f, char __user *buf, size_t len,
			   loff_t *pos)
{
	unsigned int copied;
	int ret;

	if (kfifo_is_empty(&at_tx)) {
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(at_wq, !kfifo_is_empty(&at_tx));
		if (ret)
			return ret;
	}
	ret = kfifo_to_user(&at_tx, buf, len, &copied);
	return ret ? ret : copied;
}

static ssize_t at_ctl_write(struct file *f, const char __user *buf, size_t len,
			    loff_t *pos)
{
	u8 *tmp;
	int n;

	if (len > AT_FIFO_SIZE)
		len = AT_FIFO_SIZE;
	tmp = memdup_user(buf, len);
	if (IS_ERR(tmp))
		return PTR_ERR(tmp);
	n = tty_insert_flip_string(&at_port, tmp, len);
	tty_flip_buffer_push(&at_port);
	kfree(tmp);
	return n;
}

static __poll_t at_ctl_poll(struct file *f, poll_table *wait)
{
	__poll_t m = EPOLLOUT | EPOLLWRNORM;

	poll_wait(f, &at_wq, wait);
	if (!kfifo_is_empty(&at_tx))
		m |= EPOLLIN | EPOLLRDNORM;
	return m;
}

static const struct file_operations at_ctl_fops = {
	.owner = THIS_MODULE,
	.open = at_ctl_open_f,
	.release = at_ctl_release,
	.read = at_ctl_read,
	.write = at_ctl_write,
	.poll = at_ctl_poll,
	.llseek = noop_llseek,
};

static struct miscdevice at_ctl_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "sipc-at",
	.fops = &at_ctl_fops,
	.mode = 0600,
};

static int __init at_init(void)
{
	struct device *dev;
	int ret;

	at_pdev = platform_device_register_simple("s5000ap-at", -1, NULL, 0);
	if (IS_ERR(at_pdev))
		return PTR_ERR(at_pdev);

	at_drv = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW |
				     TTY_DRIVER_DYNAMIC_DEV);
	if (IS_ERR(at_drv)) {
		ret = PTR_ERR(at_drv);
		goto err_pdev;
	}
	at_drv->driver_name = "s5000ap_at";
	at_drv->name = "ttySIPC";
	at_drv->type = TTY_DRIVER_TYPE_SERIAL;
	at_drv->subtype = SERIAL_TYPE_NORMAL;
	at_drv->init_termios = tty_std_termios;
	at_drv->init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
	at_drv->init_termios.c_iflag = 0;
	at_drv->init_termios.c_oflag = 0;
	at_drv->init_termios.c_lflag = 0;
	tty_set_operations(at_drv, &at_tty_ops);

	tty_port_init(&at_port);
	at_port.ops = &at_port_ops;
	tty_port_link_device(&at_port, at_drv, 0);

	ret = tty_register_driver(at_drv);
	if (ret)
		goto err_drv;

	dev = tty_port_register_device(&at_port, at_drv, 0, &at_pdev->dev);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto err_reg;
	}

	ret = misc_register(&at_ctl_dev);
	if (ret)
		goto err_dev;

	pr_info("s5000ap-attty: /dev/ttySIPC0 <-> /dev/sipc-at gotowe\n");
	return 0;

err_dev:
	tty_unregister_device(at_drv, 0);
err_reg:
	tty_unregister_driver(at_drv);
err_drv:
	tty_port_destroy(&at_port);
	tty_driver_kref_put(at_drv);
err_pdev:
	platform_device_unregister(at_pdev);
	return ret;
}

static void __exit at_exit(void)
{
	misc_deregister(&at_ctl_dev);
	tty_unregister_device(at_drv, 0);
	tty_unregister_driver(at_drv);
	tty_port_destroy(&at_port);
	tty_driver_kref_put(at_drv);
	platform_device_unregister(at_pdev);
}

module_init(at_init);
module_exit(at_exit);
MODULE_DESCRIPTION("S5000AP AT emulator tty bridge");
MODULE_LICENSE("GPL");
