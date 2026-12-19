// SPDX-License-Identifier: GPL-2.0
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define SBPIPE_NAME       "sbpipe"
#define SBPIPE_NUM_DEVS   2
#define SBPIPE_ATOMIC_MAX 64U
#define SBPIPE_MAX_CAP    (16U * 1024U * 1024U)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity per device in bytes (default 4096, min 64)");

struct sbpipe_dev {
	struct cdev cdev;
	struct mutex lock;
	wait_queue_head_t readq;
	wait_queue_head_t writeq;

	unsigned char *buf;
	size_t capacity;
	size_t head;
	size_t tail;
	size_t count;

	unsigned int writers;
};

static dev_t sbpipe_devt;
static struct class *sbpipe_class;
static struct sbpipe_dev sbpipe_devs[SBPIPE_NUM_DEVS];

#ifdef SBPIPE_BUG_NOLOCK
#define sbpipe_lock(d)               do { (void)(d); } while (0)
#define sbpipe_lock_interruptible(d) (0)
#define sbpipe_unlock(d)             do { (void)(d); } while (0)
#else
#define sbpipe_lock(d)               mutex_lock(&(d)->lock)
#define sbpipe_lock_interruptible(d) mutex_lock_interruptible(&(d)->lock)
#define sbpipe_unlock(d)             mutex_unlock(&(d)->lock)
#endif

static inline size_t sbpipe_free_space_locked(const struct sbpipe_dev *dev)
{
	return (dev->count < dev->capacity) ? (dev->capacity - dev->count) : 0;
}

static inline size_t sbpipe_free_space_once(const struct sbpipe_dev *dev)
{
	size_t c = READ_ONCE(dev->count);

	return (c < dev->capacity) ? (dev->capacity - c) : 0;
}

static int sbpipe_open(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = container_of(inode->i_cdev, struct sbpipe_dev, cdev);
	int ret;

	ret = stream_open(inode, filp);
	if (ret)
		return ret;

	filp->private_data = dev;

	if (filp->f_mode & FMODE_WRITE) {
		sbpipe_lock(dev);
		WRITE_ONCE(dev->writers, dev->writers + 1);
		sbpipe_unlock(dev);
	}

	return 0;
}

static int sbpipe_release(struct inode *inode, struct file *filp)
{
	struct sbpipe_dev *dev = filp->private_data;
	bool wake_readers = false;

	if (filp->f_mode & FMODE_WRITE) {
		sbpipe_lock(dev);
		WRITE_ONCE(dev->writers, dev->writers - 1);
		if (dev->writers == 0)
			wake_readers = true;
		sbpipe_unlock(dev);

		if (wake_readers)
			wake_up_interruptible(&dev->readq);
	}

	return 0;
}

static ssize_t sbpipe_read(struct file *filp, char __user *ubuf,
			   size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t avail, to_read, chunk1, chunk2;

	(void)ppos;

	if (len == 0)
		return 0;

	if (sbpipe_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (dev->count == 0) {
		if (dev->writers == 0) {
			sbpipe_unlock(dev);
			return 0;
		}
		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_unlock(dev);
			return -EAGAIN;
		}
		sbpipe_unlock(dev);

		if (wait_event_interruptible(dev->readq,
					     READ_ONCE(dev->count) > 0 ||
					     READ_ONCE(dev->writers) == 0))
			return -ERESTARTSYS;

		if (sbpipe_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	avail = min_t(size_t, dev->count, dev->capacity);
	to_read = min_t(size_t, len, avail);
	chunk1 = min_t(size_t, to_read, dev->capacity - dev->head);
	chunk2 = to_read - chunk1;

	if (copy_to_user(ubuf, dev->buf + dev->head, chunk1)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}
	if (chunk2 > 0 && copy_to_user(ubuf + chunk1, dev->buf, chunk2)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	dev->head = (dev->head + to_read) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count - to_read);

	sbpipe_unlock(dev);
	wake_up_interruptible(&dev->writeq);

	return (ssize_t)to_read;
}

static ssize_t sbpipe_write(struct file *filp, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	struct sbpipe_dev *dev = filp->private_data;
	size_t need, free_sp, to_write, chunk1, chunk2;

	(void)ppos;

	if (len == 0)
		return 0;

	// Ghi <= 64 byte phai doi du cho de luu nguyen mot lan
	need = (len <= SBPIPE_ATOMIC_MAX) ? len : 1;

	if (sbpipe_lock_interruptible(dev))
		return -ERESTARTSYS;

	while (sbpipe_free_space_locked(dev) < need) {
		if (filp->f_flags & O_NONBLOCK) {
			sbpipe_unlock(dev);
			return -EAGAIN;
		}
		sbpipe_unlock(dev);

		if (wait_event_interruptible(dev->writeq,
					     sbpipe_free_space_once(dev) >= need))
			return -ERESTARTSYS;

		if (sbpipe_lock_interruptible(dev))
			return -ERESTARTSYS;
	}

	free_sp = sbpipe_free_space_locked(dev);
	to_write = min_t(size_t, len, free_sp);
	chunk1 = min_t(size_t, to_write, dev->capacity - dev->tail);
	chunk2 = to_write - chunk1;

	if (copy_from_user(dev->buf + dev->tail, ubuf, chunk1)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}
	if (chunk2 > 0 && copy_from_user(dev->buf, ubuf + chunk1, chunk2)) {
		sbpipe_unlock(dev);
		return -EFAULT;
	}

	dev->tail = (dev->tail + to_write) % dev->capacity;
	WRITE_ONCE(dev->count, dev->count + to_write);

	sbpipe_unlock(dev);
	wake_up_interruptible(&dev->readq);

	return (ssize_t)to_write;
}

static __poll_t sbpipe_poll(struct file *filp, poll_table *wait)
{
	struct sbpipe_dev *dev = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &dev->readq, wait);
	poll_wait(filp, &dev->writeq, wait);

	sbpipe_lock(dev);
	if (dev->count > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (dev->writers == 0)
		mask |= EPOLLHUP;
	if (dev->count < dev->capacity)
		mask |= EPOLLOUT | EPOLLWRNORM;
	sbpipe_unlock(dev);

	return mask;
}

static const struct file_operations sbpipe_fops = {
	.owner   = THIS_MODULE,
	.open    = sbpipe_open,
	.release = sbpipe_release,
	.read    = sbpipe_read,
	.write   = sbpipe_write,
	.poll    = sbpipe_poll,
};

static int __init sbpipe_init(void)
{
	int ret, i;

	if (capacity < SBPIPE_ATOMIC_MAX || capacity > SBPIPE_MAX_CAP) {
		pr_err("sbpipe: invalid capacity=%u (valid: %u..%u)\n",
		       capacity, SBPIPE_ATOMIC_MAX, SBPIPE_MAX_CAP);
		return -EINVAL;
	}

	ret = alloc_chrdev_region(&sbpipe_devt, 0, SBPIPE_NUM_DEVS, SBPIPE_NAME);
	if (ret) {
		pr_err("sbpipe: alloc_chrdev_region failed (%d)\n", ret);
		return ret;
	}

	sbpipe_class = class_create(SBPIPE_NAME);
	if (IS_ERR(sbpipe_class)) {
		ret = PTR_ERR(sbpipe_class);
		pr_err("sbpipe: class_create failed (%d)\n", ret);
		goto err_chrdev;
	}

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		struct sbpipe_dev *dev = &sbpipe_devs[i];
		struct device *devnode;

		mutex_init(&dev->lock);
		init_waitqueue_head(&dev->readq);
		init_waitqueue_head(&dev->writeq);
		dev->capacity = capacity;

		dev->buf = kvmalloc(capacity, GFP_KERNEL);
		if (!dev->buf) {
			ret = -ENOMEM;
			goto err_devs;
		}

		cdev_init(&dev->cdev, &sbpipe_fops);
		dev->cdev.owner = THIS_MODULE;

		ret = cdev_add(&dev->cdev, sbpipe_devt + i, 1);
		if (ret) {
			kvfree(dev->buf);
			goto err_devs;
		}

		devnode = device_create(sbpipe_class, NULL, sbpipe_devt + i,
					NULL, "%s%d", SBPIPE_NAME, i);
		if (IS_ERR(devnode)) {
			ret = PTR_ERR(devnode);
			cdev_del(&dev->cdev);
			kvfree(dev->buf);
			goto err_devs;
		}
	}

#ifdef SBPIPE_BUG_NOLOCK
	pr_warn("sbpipe: loaded (nolock mode, capacity=%u)\n", capacity);
#else
	pr_info("sbpipe: loaded (major=%d, capacity=%u)\n",
		MAJOR(sbpipe_devt), capacity);
#endif
	return 0;

err_devs:
	while (i > 0) {
		i--;
		device_destroy(sbpipe_class, sbpipe_devt + i);
		cdev_del(&sbpipe_devs[i].cdev);
		kvfree(sbpipe_devs[i].buf);
	}
	class_destroy(sbpipe_class);
err_chrdev:
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);
	return ret;
}

static void __exit sbpipe_exit(void)
{

	#ifdef SBPIPE_BUG_NOLOCK
		pr_info("sbpipe: [nolock exit] head=%zu tail=%zu count=%zu cap=%zu writers=%d\n",
			sbpipe_devs[0].head, sbpipe_devs[0].tail,
			sbpipe_devs[0].count, sbpipe_devs[0].capacity,
			(int)sbpipe_devs[0].writers);
	#endif
	int i;

	for (i = 0; i < SBPIPE_NUM_DEVS; i++) {
		device_destroy(sbpipe_class, sbpipe_devt + i);
		cdev_del(&sbpipe_devs[i].cdev);
		kvfree(sbpipe_devs[i].buf);
	}

	class_destroy(sbpipe_class);
	unregister_chrdev_region(sbpipe_devt, SBPIPE_NUM_DEVS);
	pr_info("sbpipe: unloaded\n");
}

module_init(sbpipe_init);
module_exit(sbpipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Ta Duc Manh");
MODULE_DESCRIPTION("Concurrent pipe-like character device driver (sbpipe)");
