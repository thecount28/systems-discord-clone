// SPDX-License-Identifier: GPL-2.0
/*
 * voip_dev.c - Linux character device that simulates a hardware DSP ring.
 *
 * Device path:
 *   /dev/voip_ring
 *
 * Why this exists:
 *   Real embedded audio systems often cross a kernel/user boundary when an
 *   application exchanges samples with a DMA-backed codec or DSP. This module
 *   gives the C++ relay a safe teaching target: write UDP audio frames into a
 *   kernel-space circular buffer and read them back like a hardware FIFO.
 *
 * Interview concepts highlighted here:
 *   - file_operations: the VFS calls these function pointers for open/read/write.
 *   - copy_from_user/copy_to_user: explicit kernel/user memory boundary checks.
 *   - mutex: protects ring state because multiple processes may access /dev.
 *   - wait queues: readers can sleep until data is available instead of polling.
 */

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

#define DEVICE_NAME "voip_ring"
#define CLASS_NAME "voip"
#define RING_SIZE (1 << 20) /* 1 MiB kernel-space circular byte buffer. */

static dev_t voip_devno;
static struct cdev voip_cdev;
static struct class *voip_class;
static struct device *voip_device;

struct voip_ring {
	char *data;
	size_t head; /* next write offset */
	size_t tail; /* next read offset */
	size_t used; /* bytes currently stored */
	struct mutex lock;
	wait_queue_head_t readable;
	wait_queue_head_t writable;
};

static struct voip_ring ring;

static int voip_open(struct inode *inode, struct file *file)
{
	pr_info("voip_ring: opened by pid=%d\n", current->pid);
	return 0;
}

static int voip_release(struct inode *inode, struct file *file)
{
	pr_info("voip_ring: closed by pid=%d\n", current->pid);
	return 0;
}

static ssize_t voip_read(struct file *file, char __user *user_buf, size_t count, loff_t *ppos)
{
	size_t copied = 0;

	if (count == 0)
		return 0;

	/*
	 * Blocking read: sleep until a writer places bytes in the ring. The
	 * wait queue lets the scheduler run another task instead of spinning.
	 */
	if (wait_event_interruptible(ring.readable, ring.used > 0))
		return -ERESTARTSYS;

	mutex_lock(&ring.lock);
	while (copied < count && ring.used > 0) {
		size_t chunk = min(count - copied, min(ring.used, RING_SIZE - ring.tail));

		/*
		 * copy_to_user is the guarded kernel -> user transition. A raw
		 * memcpy to a user pointer would be a security bug.
		 */
		if (copy_to_user(user_buf + copied, ring.data + ring.tail, chunk)) {
			mutex_unlock(&ring.lock);
			return copied ? (ssize_t)copied : -EFAULT;
		}

		ring.tail = (ring.tail + chunk) & (RING_SIZE - 1);
		ring.used -= chunk;
		copied += chunk;
	}
	mutex_unlock(&ring.lock);

	wake_up_interruptible(&ring.writable);
	return (ssize_t)copied;
}

static ssize_t voip_write(struct file *file, const char __user *user_buf, size_t count, loff_t *ppos)
{
	size_t copied = 0;

	if (count == 0)
		return 0;

	while (copied < count) {
		size_t chunk;

		if (wait_event_interruptible(ring.writable, ring.used < RING_SIZE))
			return -ERESTARTSYS;

		mutex_lock(&ring.lock);
		chunk = min(count - copied, min(RING_SIZE - ring.used, RING_SIZE - ring.head));

		/*
		 * copy_from_user validates and copies user-space bytes into kernel
		 * memory. This is the main context boundary this driver demonstrates.
		 */
		if (copy_from_user(ring.data + ring.head, user_buf + copied, chunk)) {
			mutex_unlock(&ring.lock);
			return copied ? (ssize_t)copied : -EFAULT;
		}

		ring.head = (ring.head + chunk) & (RING_SIZE - 1);
		ring.used += chunk;
		copied += chunk;
		mutex_unlock(&ring.lock);
		wake_up_interruptible(&ring.readable);
	}

	return (ssize_t)copied;
}

static __poll_t voip_poll(struct file *file, poll_table *wait)
{
	__poll_t mask = 0;

	poll_wait(file, &ring.readable, wait);
	poll_wait(file, &ring.writable, wait);

	mutex_lock(&ring.lock);
	if (ring.used > 0)
		mask |= POLLIN | POLLRDNORM;
	if (ring.used < RING_SIZE)
		mask |= POLLOUT | POLLWRNORM;
	mutex_unlock(&ring.lock);

	return mask;
}

static const struct file_operations voip_fops = {
	.owner = THIS_MODULE,
	.open = voip_open,
	.release = voip_release,
	.read = voip_read,
	.write = voip_write,
	.poll = voip_poll,
	.llseek = no_llseek,
};

static int __init voip_init(void)
{
	int ret;

	ring.data = kzalloc(RING_SIZE, GFP_KERNEL);
	if (!ring.data)
		return -ENOMEM;

	mutex_init(&ring.lock);
	init_waitqueue_head(&ring.readable);
	init_waitqueue_head(&ring.writable);

	ret = alloc_chrdev_region(&voip_devno, 0, 1, DEVICE_NAME);
	if (ret)
		goto free_ring;

	cdev_init(&voip_cdev, &voip_fops);
	ret = cdev_add(&voip_cdev, voip_devno, 1);
	if (ret)
		goto unregister_region;

	voip_class = class_create(CLASS_NAME);
	if (IS_ERR(voip_class)) {
		ret = PTR_ERR(voip_class);
		goto delete_cdev;
	}

	voip_device = device_create(voip_class, NULL, voip_devno, NULL, DEVICE_NAME);
	if (IS_ERR(voip_device)) {
		ret = PTR_ERR(voip_device);
		goto destroy_class;
	}

	pr_info("voip_ring: loaded major=%d minor=%d size=%d\n",
		MAJOR(voip_devno), MINOR(voip_devno), RING_SIZE);
	return 0;

destroy_class:
	class_destroy(voip_class);
delete_cdev:
	cdev_del(&voip_cdev);
unregister_region:
	unregister_chrdev_region(voip_devno, 1);
free_ring:
	kfree(ring.data);
	return ret;
}

static void __exit voip_exit(void)
{
	device_destroy(voip_class, voip_devno);
	class_destroy(voip_class);
	cdev_del(&voip_cdev);
	unregister_chrdev_region(voip_devno, 1);
	kfree(ring.data);
	pr_info("voip_ring: unloaded\n");
}

module_init(voip_init);
module_exit(voip_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Santhosh + Codex");
MODULE_DESCRIPTION("Kernel-space circular buffer character device for VoIP frames");
MODULE_VERSION("1.0");
