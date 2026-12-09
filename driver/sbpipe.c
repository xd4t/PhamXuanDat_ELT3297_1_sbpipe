// SPDX-License-Identifier: GPL-2.0
/*
 * ELT3297: sbpipe - pipe-like character device driver
 *
 * Initial skeleton evolved from simplebuf (step12.c): two independent
 * devices (/dev/sbpipe0 and /dev/sbpipe1), configurable capacity parameter,
 * stream_open(), and a basic in-memory buffer.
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
		 "buffer capacity in bytes per device (64..16777216, default 4096)");

static int trace;
module_param(trace, int, 0444);
MODULE_PARM_DESC(trace, "log each callback: 0 = off, 1 = on");

struct sbpipe_dev {
	char *buf;			/* buffer storage (capacity bytes) */
	size_t capacity;		/* buffer size in bytes            */
	size_t count;			/* valid bytes in buffer [0, cap]  */
	struct cdev cdev;		/* char-device registration        */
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

	if (trace)
		pr_info("sbpipe: open dev %td (minor %u, mode 0x%x)\n",
			dev - devs, iminor(inode),
			(__force unsigned int)file->f_mode);

	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *file)
{
	struct sbpipe_dev *dev = file->private_data;

	if (trace)
		pr_info("sbpipe: release dev %td\n", dev - devs);

	return 0;
}

static ssize_t sbpipe_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t to_read;

	if (count == 0 || dev->count == 0)
		return 0;

	to_read = min_t(size_t, count, dev->count);
	if (copy_to_user(buf, dev->buf, to_read))
		return -EFAULT;

	if (to_read < dev->count)
		memmove(dev->buf, dev->buf + to_read, dev->count - to_read);
	dev->count -= to_read;

	if (trace)
		pr_info("sbpipe: read %zu bytes from dev %td\n",
			to_read, dev - devs);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct sbpipe_dev *dev = file->private_data;
	size_t free_space, to_write;

	if (count == 0)
		return 0;

	free_space = dev->capacity - dev->count;
	if (free_space == 0)
		return -ENOSPC;

	to_write = min_t(size_t, count, free_space);
	if (copy_from_user(dev->buf + dev->count, buf, to_write))
		return -EFAULT;

	dev->count += to_write;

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
		devs[i].count = 0;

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
	kvfree(devs[i].buf);
	devs[i].buf = NULL;
err_devices:
	while (--i >= 0) {
		device_destroy(sbpipe_class, sbpipe_devt(i));
		cdev_del(&devs[i].cdev);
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
MODULE_DESCRIPTION("sbpipe: pipe-like character device driver");
