// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * ringdev - a character device backed by an in-kernel ring buffer.
 *
 * Each /dev/ringdevN behaves like a small pipe that any process can open:
 * write() appends bytes, read() consumes them in FIFO order.
 *
 *   - read() on an empty buffer sleeps until data arrives
 *     (or fails with EAGAIN when the file was opened with O_NONBLOCK);
 *   - write() on a full buffer sleeps until a reader makes room
 *     (or fails with EAGAIN with O_NONBLOCK);
 *   - poll()/select()/epoll report readability and writability;
 *   - ioctl() reads statistics, clears the buffer or resizes it.
 *
 * Concurrency model: one mutex per device protects the ring and the
 * counters.  Sleeping happens on two wait queues with the mutex dropped.
 * Every wait condition is re-checked under the mutex after waking,
 * because another reader or writer may have got there first.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/wait.h>

#include "ring.h"
#include "../include/ringdev_ioctl.h"

#define RINGDEV_MIN_SIZE	16u
#define RINGDEV_MAX_SIZE	(1u << 20)	/* 1 MiB per device */
#define RINGDEV_MAX_DEVICES	8u

static unsigned int buffer_size = 4096;
module_param(buffer_size, uint, 0444);
MODULE_PARM_DESC(buffer_size,
		 "Initial buffer size in bytes, a power of two in [16, 1048576] (default 4096)");

static unsigned int ndevices = 2;
module_param(ndevices, uint, 0444);
MODULE_PARM_DESC(ndevices, "Number of /dev/ringdevN devices, 1..8 (default 2)");

struct ringdev {
	struct mutex lock;		/* protects everything below */
	struct ring ring;
	wait_queue_head_t readq;	/* readers waiting for data */
	wait_queue_head_t writeq;	/* writers waiting for space */
	u64 bytes_written;
	u64 bytes_read;
	unsigned int open_count;	/* open file descriptions */
	/*
	 * Allocated separately (cdev_alloc), not embedded: the cdev's kobject
	 * may outlive this struct (its release can run after cdev_del returns),
	 * so it must not live inside memory that ringdev_cleanup() frees.
	 */
	struct cdev *cdev;
	struct device *dev;
};

static dev_t ringdev_base;
static struct class *ringdev_class;
static struct ringdev *ringdevs;

static bool ringdev_size_ok(u32 size)
{
	return is_power_of_2(size) && size >= RINGDEV_MIN_SIZE &&
	       size <= RINGDEV_MAX_SIZE;
}

/*
 * Lockless checks used as wait_event and poll conditions.  They may be
 * stale by the time the caller acts; callers that act re-check under
 * the mutex.  A stale "true" just causes a retry; a stale "false" cannot
 * lose a wake-up because the waker changes the counters before calling
 * wake_up and the waiter re-evaluates after queueing itself.
 */
static bool ringdev_readable(struct ringdev *rd)
{
	return ring_used(&rd->ring) != 0;
}

static bool ringdev_writable(struct ringdev *rd)
{
	return ring_free(&rd->ring) != 0;
}

static int ringdev_open(struct inode *inode, struct file *filp)
{
	unsigned int minor = iminor(inode);	/* minors start at 0 */
	struct ringdev *rd;

	if (minor >= ndevices)
		return -ENODEV;
	rd = &ringdevs[minor];
	filp->private_data = rd;
	mutex_lock(&rd->lock);
	rd->open_count++;
	mutex_unlock(&rd->lock);
	/* A stream has no file position: lseek/pread/pwrite fail with ESPIPE. */
	return stream_open(inode, filp);
}

static int ringdev_release(struct inode *inode, struct file *filp)
{
	struct ringdev *rd = filp->private_data;

	mutex_lock(&rd->lock);
	rd->open_count--;
	mutex_unlock(&rd->lock);
	return 0;
}

/*
 * Take rd->lock once @ready(rd) holds, sleeping on @wq while it does not.
 * Returns 0 with the lock held, or -EAGAIN (O_NONBLOCK) / -ERESTARTSYS
 * (signal) without it.  -ERESTARTSYS lets the kernel transparently restart
 * the system call if the signal handler was installed with SA_RESTART;
 * otherwise user space sees EINTR.
 */
static int ringdev_lock_when(struct ringdev *rd, struct file *filp,
			     wait_queue_head_t *wq,
			     bool (*ready)(struct ringdev *rd))
{
	if (mutex_lock_interruptible(&rd->lock))
		return -ERESTARTSYS;

	while (!ready(rd)) {
		mutex_unlock(&rd->lock);
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		/* Sleep without the lock, so the other side can make progress. */
		if (wait_event_interruptible(*wq, ready(rd)))
			return -ERESTARTSYS;
		if (mutex_lock_interruptible(&rd->lock))
			return -ERESTARTSYS;
		/* Re-check: another reader/writer may have won the race. */
	}
	return 0;
}

static ssize_t ringdev_read(struct file *filp, char __user *ubuf,
			    size_t count, loff_t *ppos)
{
	struct ringdev *rd = filp->private_data;
	struct ring_seg seg[2];
	size_t done = 0;
	int i, err;

	if (count == 0)
		return 0;

	err = ringdev_lock_when(rd, filp, &rd->readq, ringdev_readable);
	if (err)
		return err;

	ring_read_segs(&rd->ring, count, seg);
	for (i = 0; i < 2 && seg[i].len; i++) {
		size_t left = copy_to_user(ubuf + done, seg[i].ptr, seg[i].len);

		done += seg[i].len - left;
		if (left)
			break;	/* bad user pointer: keep what was copied */
	}
	/* Consume only the bytes the caller really received. */
	ring_commit_read(&rd->ring, done);
	rd->bytes_read += done;
	mutex_unlock(&rd->lock);

	if (!done)
		return -EFAULT;
	wake_up_interruptible_poll(&rd->writeq, EPOLLOUT | EPOLLWRNORM);
	return done;
}

static ssize_t ringdev_write(struct file *filp, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	struct ringdev *rd = filp->private_data;
	struct ring_seg seg[2];
	size_t done = 0;
	int i, err;

	if (count == 0)
		return 0;

	err = ringdev_lock_when(rd, filp, &rd->writeq, ringdev_writable);
	if (err)
		return err;

	/* Short write: store what fits now, like a socket, not all-or-nothing. */
	ring_write_segs(&rd->ring, count, seg);
	for (i = 0; i < 2 && seg[i].len; i++) {
		size_t left = copy_from_user(seg[i].ptr, ubuf + done, seg[i].len);

		done += seg[i].len - left;
		if (left)
			break;
	}
	/* Publish only fully copied bytes; the rest of the segment is unused. */
	ring_commit_write(&rd->ring, done);
	rd->bytes_written += done;
	mutex_unlock(&rd->lock);

	if (!done)
		return -EFAULT;
	wake_up_interruptible_poll(&rd->readq, EPOLLIN | EPOLLRDNORM);
	return done;
}

static __poll_t ringdev_poll(struct file *filp, poll_table *wait)
{
	struct ringdev *rd = filp->private_data;
	__poll_t mask = 0;

	/* Register on both queues first, then test: no lost wake-ups. */
	poll_wait(filp, &rd->readq, wait);
	poll_wait(filp, &rd->writeq, wait);

	if (ringdev_readable(rd))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (ringdev_writable(rd))
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

static int ringdev_resize(struct ringdev *rd, u32 size)
{
	unsigned char *newbuf, *old;

	if (!ringdev_size_ok(size))
		return -EINVAL;

	/*
	 * Allocate before taking the lock: the allocation may sleep for long.
	 * _ACCOUNT charges it to the caller's memory cgroup, since user space
	 * chooses the size.
	 */
	newbuf = kvzalloc(size, GFP_KERNEL_ACCOUNT);
	if (!newbuf)
		return -ENOMEM;

	if (mutex_lock_interruptible(&rd->lock)) {
		kvfree(newbuf);
		return -ERESTARTSYS;
	}
	if (ring_used(&rd->ring) > size) {
		mutex_unlock(&rd->lock);
		kvfree(newbuf);
		return -EBUSY;
	}
	old = ring_migrate(&rd->ring, newbuf, size);
	mutex_unlock(&rd->lock);

	kvfree(old);
	/* A bigger buffer may have room for writers that were waiting. */
	wake_up_interruptible_poll(&rd->writeq, EPOLLOUT | EPOLLWRNORM);
	return 0;
}

static long ringdev_ioctl(struct file *filp, unsigned int cmd,
			  unsigned long arg)
{
	struct ringdev *rd = filp->private_data;
	void __user *uarg = (void __user *)arg;

	if (_IOC_TYPE(cmd) != RINGDEV_IOC_MAGIC)
		return -ENOTTY;

	switch (cmd) {
	case RINGDEV_IOC_GET_INFO: {
		struct ringdev_info info;

		memset(&info, 0, sizeof(info));	/* no stack bytes leak via padding */
		if (mutex_lock_interruptible(&rd->lock))
			return -ERESTARTSYS;
		info.capacity = ring_capacity(&rd->ring);
		info.used = ring_used(&rd->ring);
		info.bytes_written = rd->bytes_written;
		info.bytes_read = rd->bytes_read;
		info.open_count = rd->open_count;
		mutex_unlock(&rd->lock);

		/* Copy outside the lock: the copy can fault and sleep. */
		if (copy_to_user(uarg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case RINGDEV_IOC_CLEAR:
		/* Destroying data needs a file opened for writing. */
		if (!(filp->f_mode & FMODE_WRITE))
			return -EBADF;
		if (mutex_lock_interruptible(&rd->lock))
			return -ERESTARTSYS;
		ring_discard(&rd->ring);
		rd->bytes_written = 0;
		rd->bytes_read = 0;
		mutex_unlock(&rd->lock);
		wake_up_interruptible_poll(&rd->writeq, EPOLLOUT | EPOLLWRNORM);
		return 0;
	case RINGDEV_IOC_RESIZE: {
		u32 size;

		if (!(filp->f_mode & FMODE_WRITE))
			return -EBADF;
		if (get_user(size, (u32 __user *)uarg))
			return -EFAULT;
		return ringdev_resize(rd, size);
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations ringdev_fops = {
	.owner		= THIS_MODULE,	/* pins the module while a file is open */
	.open		= ringdev_open,
	.release	= ringdev_release,
	.read		= ringdev_read,
	.write		= ringdev_write,
	.poll		= ringdev_poll,
	.unlocked_ioctl	= ringdev_ioctl,
	/* struct ringdev_info has the same layout for 32-bit callers. */
	.compat_ioctl	= compat_ptr_ioctl,
};

/* Step 1 for each device: memory only, nothing visible to user space yet. */
static int ringdev_alloc(struct ringdev *rd)
{
	unsigned char *buf = kvzalloc(buffer_size, GFP_KERNEL);

	if (!buf)
		return -ENOMEM;
	mutex_init(&rd->lock);
	init_waitqueue_head(&rd->readq);
	init_waitqueue_head(&rd->writeq);
	ring_init(&rd->ring, buf, buffer_size);	/* size validated in init */
	return 0;
}

/* Step 2: make the device reachable, first through its cdev, then /dev. */
static int ringdev_register(struct ringdev *rd, unsigned int index)
{
	dev_t devt = MKDEV(MAJOR(ringdev_base), index);
	struct device *dev;
	int err;

	rd->cdev = cdev_alloc();
	if (!rd->cdev)
		return -ENOMEM;
	rd->cdev->ops = &ringdev_fops;
	rd->cdev->owner = THIS_MODULE;
	err = cdev_add(rd->cdev, devt, 1);
	if (err) {
		kobject_put(&rd->cdev->kobj);	/* frees the unregistered cdev */
		rd->cdev = NULL;
		return err;
	}

	dev = device_create(ringdev_class, NULL, devt, NULL, "ringdev%u", index);
	if (IS_ERR(dev))
		return PTR_ERR(dev);	/* cleanup deletes the cdev */
	rd->dev = dev;
	return 0;
}

/*
 * Undo whatever part of init succeeded; also the module_exit path.
 * Devices are made unreachable first, memory is freed after.
 */
static void ringdev_cleanup(void)
{
	unsigned int i;

	for (i = 0; ringdevs && i < ndevices; i++) {
		struct ringdev *rd = &ringdevs[i];

		if (rd->dev)
			device_destroy(ringdev_class, MKDEV(MAJOR(ringdev_base), i));
		if (rd->cdev)
			cdev_del(rd->cdev);
	}
	for (i = 0; ringdevs && i < ndevices; i++) {
		struct ringdev *rd = &ringdevs[i];

		if (rd->ring.buf) {
			kvfree(rd->ring.buf);
			mutex_destroy(&rd->lock);
		}
	}
	kfree(ringdevs);
	ringdevs = NULL;
	if (!IS_ERR_OR_NULL(ringdev_class))
		class_destroy(ringdev_class);
	ringdev_class = NULL;
	unregister_chrdev_region(ringdev_base, ndevices);
}

static int __init ringdev_init(void)
{
	unsigned int i;
	int err;

	if (!ringdev_size_ok(buffer_size)) {
		pr_err("buffer_size=%u must be a power of two in [%u, %u]\n",
		       buffer_size, RINGDEV_MIN_SIZE, RINGDEV_MAX_SIZE);
		return -EINVAL;
	}
	if (ndevices < 1 || ndevices > RINGDEV_MAX_DEVICES) {
		pr_err("ndevices=%u must be in [1, %u]\n", ndevices,
		       RINGDEV_MAX_DEVICES);
		return -EINVAL;
	}

	err = alloc_chrdev_region(&ringdev_base, 0, ndevices, KBUILD_MODNAME);
	if (err)
		return err;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	ringdev_class = class_create(KBUILD_MODNAME);
#else
	ringdev_class = class_create(THIS_MODULE, KBUILD_MODNAME);
#endif
	if (IS_ERR(ringdev_class)) {
		err = PTR_ERR(ringdev_class);
		goto fail;
	}

	ringdevs = kcalloc(ndevices, sizeof(*ringdevs), GFP_KERNEL);
	if (!ringdevs) {
		err = -ENOMEM;
		goto fail;
	}

	/*
	 * Allocate every buffer before registering any device, so the likely
	 * failure (memory) happens while nothing can have been opened yet.
	 */
	for (i = 0; i < ndevices; i++) {
		err = ringdev_alloc(&ringdevs[i]);
		if (err)
			goto fail;
	}
	for (i = 0; i < ndevices; i++) {
		err = ringdev_register(&ringdevs[i], i);
		if (err)
			goto fail;
	}

	pr_info("%u device(s), major %u, buffer %u bytes\n", ndevices,
		MAJOR(ringdev_base), buffer_size);
	return 0;

fail:
	ringdev_cleanup();
	return err;
}

static void __exit ringdev_exit(void)
{
	ringdev_cleanup();
	pr_info("unloaded\n");
}

module_init(ringdev_init);
module_exit(ringdev_exit);

MODULE_AUTHOR("Madhav Singh");
MODULE_DESCRIPTION("Blocking ring-buffer character device with poll and ioctl");
MODULE_LICENSE("Dual MIT/GPL");
