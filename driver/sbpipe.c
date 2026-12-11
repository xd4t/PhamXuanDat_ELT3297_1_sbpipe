// SPDX-License-Identifier: GPL-2.0
/*
 * ELT3297: sbpipe - pipe-like character device driver
 *
 * Evolved from simplebuf (step12.c). Provides two independent in-memory
 * stream devices (/dev/sbpipe0 and /dev/sbpipe1), each backed by a
 * configurable ring buffer with mutex synchronization, blocking I/O,
 * and EOF notification when all writers close.
 */

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/string.h>
#include <linux/version.h>
#include <linux/errno.h>

#define SBPIPE_NDEVS		2
#define SBPIPE_DEFAULT_CAPACITY	4096U
#define SBPIPE_MIN_CAPACITY	64U
#define SBPIPE_MAX_CAPACITY	(16U * 1024U * 1024U)

static unsigned int capacity = SBPIPE_DEFAULT_CAPACITY;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity,
		 "ring buffer capacity in bytes per device (64..16777216, default 4096)");

static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

struct sbpipe_dev {
	char *buf;			/* ring buffer storage (capacity bytes) */
	size_t capacity;		/* buffer size in bytes                 */
	size_t head;			/* next byte index to read [0, cap)     */
	size_t tail;			/* next byte index to write [0, cap)    */
	size_t count;			/* valid bytes in buffer [0, cap]       */
	unsigned int readers;		/* open fds with FMODE_READ             */
	unsigned int writers;		/* open fds with FMODE_WRITE            */
	struct mutex lock;		/* protects buffer state and counters   */
	wait_queue_head_t readq;	/* readers waiting for data or EOF      */
	wait_queue_head_t writeq;	/* writers waiting for free space       */
	struct cdev cdev;		/* char-device registration             */
};

static struct sbpipe_dev devs[SBPIPE_NDEVS];
static dev_t base_dev;
static struct class *sbpipe_class;

static dev_t sbpipe_devt(int i)
{
	return MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
}

static int sbpipe_open(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev =
		container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	int ret;

	ret = stream_open(inode, file);
	if (ret)
		return ret;

	file->private_data = dev;

	mutex_lock(&dev->lock);
	if (file->f_mode & FMODE_READ)
		dev->readers++;
	if (file->f_mode & FMODE_WRITE)
		WRITE_ONCE(dev->writers, dev->writers + 1);
	mutex_unlock(&dev->lock);

	if (trace)
		pr_info("sbpipe: open dev %td (minor %u, mode 0x%x)\n",
			dev - devs, iminor(inode),
			(__force unsigned int)file->f_mode);

	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;
	bool wake_readers = false;

	mutex_lock(&dev->lock);
	if ((file->f_mode & FMODE_READ) && dev->readers > 0)
		dev->readers--;
	if ((file->f_mode & FMODE_WRITE) && dev->writers > 0) {
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
	}
	mutex_unlock(&dev->lock);

	if (wake_readers)
		wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe: release dev %td\n", dev - devs);

	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t to_read, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (READ_ONCE(dev->count) == 0) {
		if (READ_ONCE(dev->writers) == 0) {
			mutex_unlock(&dev->lock);
			return 0;	/* EOF: buffer empty and no writers */
		}
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->readq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	to_read = min_t(size_t, count, dev->count);
	first = min_t(size_t, to_read, dev->capacity - dev->head);
	second = to_read - first;

	if (copy_to_user(buf, dev->buf + dev->head, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->head = (dev->head + to_read) % dev->capacity;
	dev->count -= to_read;

	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->writeq);

	if (trace)
		pr_info("sbpipe: read %zu bytes from dev %td\n",
			to_read, dev - devs);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t free_space, to_write, first, second;

	if (count == 0)
		return 0;

	if (mutex_lock_interruptible(&dev->lock))
		return -ERESTARTSYS;

	while (READ_ONCE(dev->count) == dev->capacity) {
		mutex_unlock(&dev->lock);

		if (wait_event_interruptible(dev->writeq,
					     READ_ONCE(dev->count) < dev->capacity))
			return -ERESTARTSYS;

		if (mutex_lock_interruptible(&dev->lock))
			return -ERESTARTSYS;
	}

	free_space = dev->capacity - dev->count;
	to_write = min_t(size_t, count, free_space);
	first = min_t(size_t, to_write, dev->capacity - dev->tail);
	second = to_write - first;

	if (copy_from_user(dev->buf + dev->tail, buf, first)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	if (second > 0 && copy_from_user(dev->buf, buf + first, second)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_write) % dev->capacity;
	dev->count += to_write;

	mutex_unlock(&dev->lock);
	wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe: write %zu bytes to dev %td\n",
			to_write, dev - devs);

	return (ssize_t)to_write;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 12, 0)
	.llseek		= no_llseek,
#endif
};

static int __init sbpipe_init(void)
{
	struct device *d;
	int ret, i;

	if (capacity < SBPIPE_MIN_CAPACITY || capacity > SBPIPE_MAX_CAPACITY) {
		pr_err("sbpipe: capacity must be in [%u, %u], got %u\n",
		       SBPIPE_MIN_CAPACITY, SBPIPE_MAX_CAPACITY, capacity);
		return -EINVAL;
	}
	if (trace != 0 && trace != 1) {
		pr_err("sbpipe: trace must be 0 or 1, got %d\n", trace);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&base_dev, 0, SBPIPE_NDEVS, "sbpipe");
	if (ret)
		return ret;

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 4, 0)
	sbpipe_class = class_create(THIS_MODULE, "sbpipe");
#else
	sbpipe_class = class_create("sbpipe");
#endif
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		goto err_unregister;
	}

	for (i = 0; i < SBPIPE_NDEVS; i++) {
		devs[i].buf = kvmalloc(capacity, GFP_KERNEL);
		if (!devs[i].buf) {
			ret = -ENOMEM;
			goto err_devices;
		}
		devs[i].capacity = capacity;
		devs[i].head = 0;
		devs[i].tail = 0;
		devs[i].count = 0;
		devs[i].readers = 0;
		devs[i].writers = 0;
		mutex_init(&devs[i].lock);
		init_waitqueue_head(&devs[i].readq);
		init_waitqueue_head(&devs[i].writeq);

		cdev_init(&devs[i].cdev, &sbpipe_fops);
		devs[i].cdev.owner = THIS_MODULE;
		ret = cdev_add(&devs[i].cdev, sbpipe_devt(i), 1);
		if (ret)
			goto err_buf;

		d = device_create(sbpipe_class, NULL, sbpipe_devt(i), NULL,
				  "sbpipe%d", i);
		if (IS_ERR(d)) {
			ret = PTR_ERR(d);
			goto err_cdev;
		}
	}

	pr_info("sbpipe: loaded, %d devices at %u:%u (capacity=%u, trace=%d)\n",
		SBPIPE_NDEVS, MAJOR(base_dev), MINOR(base_dev), capacity, trace);
	return 0;

err_cdev:
	cdev_del(&devs[i].cdev);
err_buf:
	mutex_destroy(&devs[i].lock);
	kvfree(devs[i].buf);
	devs[i].buf = NULL;
err_devices:
	while (--i >= 0) {
		device_destroy(sbpipe_class, sbpipe_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kvfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sbpipe_class);
err_unregister:
	unregister_chrdev_region(base_dev, SBPIPE_NDEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{
	int i = SBPIPE_NDEVS;

	while (--i >= 0) {
		device_destroy(sbpipe_class, sbpipe_devt(i));
		cdev_del(&devs[i].cdev);
		mutex_destroy(&devs[i].lock);
		kvfree(devs[i].buf);
		devs[i].buf = NULL;
	}
	class_destroy(sbpipe_class);
	unregister_chrdev_region(base_dev, SBPIPE_NDEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("ELT3297 Student");
MODULE_DESCRIPTION("sbpipe: pipe-like character device driver with ring buffer and synchronization");
