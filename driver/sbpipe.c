// SPDX-License-Identifier: GPL-2.0
/*
 * ELT3297: sbpipe - pipe-like character device driver
 *
 * Evolved from simplebuf (step12.c). Provides two independent in-memory
 * stream devices (/dev/sbpipe0 and /dev/sbpipe1), each backed by a
 * configurable ring buffer with mutex synchronization, blocking/non-blocking
 * I/O, poll() support, and atomic writes up to 64 bytes.
 *
 * Optional fault-injection build flag (disabled by default):
 *   -DSBPIPE_BUG_NOLOCK : omit mutex locking in read()/write() to verify
 *                         that concurrency tests detect real race bugs.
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
#include <linux/poll.h>
#include <linux/string.h>
#include <linux/version.h>
#include <linux/errno.h>

#define SBPIPE_NDEVS		2
#define SBPIPE_DEFAULT_CAPACITY	4096U
#define SBPIPE_MIN_CAPACITY	64U
#define SBPIPE_MAX_CAPACITY	(16U * 1024U * 1024U)
#define SBPIPE_ATOMIC_LIMIT	64U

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

static inline int sbpipe_rw_lock(struct sbpipe_dev *dev)
{
#ifdef SBPIPE_BUG_NOLOCK
	(void)dev;
	return 0;
#else
	return mutex_lock_interruptible(&dev->lock);
#endif
}

static inline void sbpipe_rw_unlock(struct sbpipe_dev *dev)
{
#ifdef SBPIPE_BUG_NOLOCK
	(void)dev;
#else
	mutex_unlock(&dev->lock);
#endif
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
	size_t avail, head, to_read, first, second;

	if (count == 0)
		return 0;

	if (sbpipe_rw_lock(dev))
		return -ERESTARTSYS;

	while (READ_ONCE(dev->count) == 0) {
		if (READ_ONCE(dev->writers) == 0) {
			sbpipe_rw_unlock(dev);
			return 0;	/* EOF: buffer empty and no writers */
		}
		if (file->f_flags & O_NONBLOCK) {
			sbpipe_rw_unlock(dev);
			return -EAGAIN;
		}
		sbpipe_rw_unlock(dev);

		if (wait_event_interruptible(dev->readq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (sbpipe_rw_lock(dev))
			return -ERESTARTSYS;
	}

	avail = READ_ONCE(dev->count);
	if (avail > dev->capacity)
		avail = dev->capacity;
	head = READ_ONCE(dev->head) % dev->capacity;

	to_read = min_t(size_t, count, avail);
	first = min_t(size_t, to_read, dev->capacity - head);
	second = to_read - first;

	/* Copy to user before advancing head/count so -EFAULT leaves buffer intact */
	if (copy_to_user(buf, dev->buf + head, first)) {
		sbpipe_rw_unlock(dev);
		return -EFAULT;
	}
	if (second > 0 && copy_to_user(buf + first, dev->buf, second)) {
		sbpipe_rw_unlock(dev);
		return -EFAULT;
	}

	WRITE_ONCE(dev->head, (head + to_read) % dev->capacity);
	if (dev->count >= to_read)
		WRITE_ONCE(dev->count, dev->count - to_read);
	else
		WRITE_ONCE(dev->count, 0);

	sbpipe_rw_unlock(dev);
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
	char stack_tmp[SBPIPE_ATOMIC_LIMIT];
	char *tmp;
	size_t need, used, free_space, tail, to_write, first, second, new_count;

	if (count == 0)
		return 0;

	/* Writes <= 64 bytes are atomic: require full space before committing */
	need = (count <= SBPIPE_ATOMIC_LIMIT) ? count : 1;

	if (sbpipe_rw_lock(dev))
		return -ERESTARTSYS;

	for (;;) {
		used = READ_ONCE(dev->count);
		free_space = (used < dev->capacity) ? (dev->capacity - used) : 0;
		if (free_space >= need)
			break;

		if (file->f_flags & O_NONBLOCK) {
			sbpipe_rw_unlock(dev);
			return -EAGAIN;
		}
		sbpipe_rw_unlock(dev);

		if (wait_event_interruptible(dev->writeq,
					     READ_ONCE(dev->count) <= dev->capacity - need))
			return -ERESTARTSYS;

		if (sbpipe_rw_lock(dev))
			return -ERESTARTSYS;
	}

	to_write = min_t(size_t, count, free_space);
	if (to_write <= sizeof(stack_tmp)) {
		tmp = stack_tmp;
	} else {
		tmp = kvmalloc(to_write, GFP_KERNEL);
		if (!tmp) {
			sbpipe_rw_unlock(dev);
			return -ENOMEM;
		}
	}

	/* Stage from user space first so -EFAULT leaves ring buffer untouched */
	if (copy_from_user(tmp, buf, to_write)) {
		if (tmp != stack_tmp)
			kvfree(tmp);
		sbpipe_rw_unlock(dev);
		return -EFAULT;
	}

	tail = READ_ONCE(dev->tail) % dev->capacity;
	first = min_t(size_t, to_write, dev->capacity - tail);
	second = to_write - first;

	memcpy(dev->buf + tail, tmp, first);
	if (second > 0)
		memcpy(dev->buf, tmp + first, second);

	WRITE_ONCE(dev->tail, (tail + to_write) % dev->capacity);
	new_count = dev->count + to_write;
	if (new_count > dev->capacity)
		new_count = dev->capacity;
	WRITE_ONCE(dev->count, new_count);

	if (tmp != stack_tmp)
		kvfree(tmp);

	sbpipe_rw_unlock(dev);
	wake_up_interruptible(&dev->readq);

	if (trace)
		pr_info("sbpipe: write %zu bytes to dev %td\n",
			to_write, dev - devs);

	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *file, poll_table *wait)
{
	struct sbpipe_dev *dev = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &dev->readq, wait);
	poll_wait(file, &dev->writeq, wait);

	mutex_lock(&dev->lock);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (dev->count == 0 && dev->writers == 0)
		mask |= EPOLLHUP;
	mutex_unlock(&dev->lock);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner		= THIS_MODULE,
	.open		= sbpipe_open,
	.release	= sbpipe_release,
	.read		= sbpipe_read,
	.write		= sbpipe_write,
	.poll		= sbpipe_poll,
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
#ifdef SBPIPE_BUG_NOLOCK
	pr_info("sbpipe: fault-injection mode active (SBPIPE_BUG_NOLOCK)\n");
#endif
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
