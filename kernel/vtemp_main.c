#include "vtemp_internal.h"

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

static dev_t vtemp_dev_num;
static struct cdev vtemp_cdev;
static struct class *vtemp_class;
static struct device *vtemp_device;

static int vtemp_open(struct inode *inode, struct file *filp)
{
	struct vtemp_file_ctx *ctx;

	if (iminor(inode) != 0)
		return -ENODEV;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->lock);
	ctx->stream_mode = VTEMP_STREAM_SNAPSHOT;
	ctx->snapshot_done = false;
	ctx->monitor_cursor = (u64)atomic64_read(&vtemp_dev.published_seq);

	filp->private_data = ctx;
	vtemp_core_note_open();

	return 0;
}

static int vtemp_release(struct inode *inode, struct file *filp)
{
	struct vtemp_file_ctx *ctx = filp->private_data;

	(void)inode;

	if (ctx) {
		vtemp_core_note_release();
		mutex_destroy(&ctx->lock);
		kfree(ctx);
		filp->private_data = NULL;
	}

	return 0;
}

static ssize_t vtemp_read(struct file *filp, char __user *buf, size_t count,
			  loff_t *ppos)
{
	struct vtemp_file_ctx *ctx = filp->private_data;
	char kbuf[VTEMP_LINE_BUF_SIZE];
	struct vtemp_sample sample;
	struct vtemp_reading rd;
	size_t copy_len;
	u32 mode;
	int len;

	(void)ppos;

	if (!ctx)
		return -EINVAL;

	if (count == 0)
		return 0;

	mutex_lock(&ctx->lock);
	mode = ctx->stream_mode;
	if (mode == VTEMP_STREAM_SNAPSHOT) {
		if (ctx->snapshot_done) {
			mutex_unlock(&ctx->lock);
			return 0;
		}
		vtemp_core_get_current(&rd);
		len = vtemp_format_sample(&rd.sample, kbuf, sizeof(kbuf));
		if (len <= 0) {
			mutex_unlock(&ctx->lock);
			return -EIO;
		}
		copy_len = min_t(size_t, count, (size_t)len);
		if (copy_to_user(buf, kbuf, copy_len)) {
			mutex_unlock(&ctx->lock);
			return -EFAULT;
		}
		ctx->snapshot_done = true;
		mutex_unlock(&ctx->lock);

		vtemp_core_note_read();
		return (ssize_t)copy_len;
	}
	mutex_unlock(&ctx->lock);

	for (;;) {
		int rc;
		u64 cur;

		mutex_lock(&ctx->lock);
		mode = ctx->stream_mode;
		rc = vtemp_core_read_next_sample(&ctx->monitor_cursor,
						 mode == VTEMP_STREAM_ALERTS,
						 &sample);
		cur = ctx->monitor_cursor;
		mutex_unlock(&ctx->lock);

		if (rc > 0)
			break;
		if (rc < 0)
			return rc;
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(
			    vtemp_dev.sample_wq,
			    (u64)atomic64_read(&vtemp_dev.published_seq) > cur)) {
			return -ERESTARTSYS;
		}
	}

	len = vtemp_format_sample(&sample, kbuf, sizeof(kbuf));
	if (len <= 0)
		return -EIO;

	copy_len = min_t(size_t, count, (size_t)len);
	if (copy_to_user(buf, kbuf, copy_len))
		return -EFAULT;

	vtemp_core_note_read();
	return (ssize_t)copy_len;
}

static ssize_t vtemp_write(struct file *filp, const char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct vtemp_file_ctx *ctx = filp->private_data;
	char kbuf[32];
	size_t len;
	s32 temp_mc = 0;
	int ret;

	(void)ppos;

	if (!ctx)
		return -EINVAL;

	if (count == 0 || count > sizeof(kbuf) - 1)
		return -EINVAL;

	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	kbuf[count] = '\0';
	if (memchr(kbuf, '\0', count) != NULL)
		return -EINVAL;

	len = count;
	while (len > 0 && (kbuf[len - 1] == '\n' || kbuf[len - 1] == '\r'))
		kbuf[--len] = '\0';

	ret = vtemp_parse_temp_str(kbuf, &temp_mc);
	if (ret)
		return ret;

	ret = vtemp_core_inject_temp(temp_mc, NULL);
	if (ret)
		return ret;

	return (ssize_t)count;
}

static const struct file_operations vtemp_fops = {
	.owner          = THIS_MODULE,
	.open           = vtemp_open,
	.release        = vtemp_release,
	.read           = vtemp_read,
	.write          = vtemp_write,
	.unlocked_ioctl = vtemp_core_ioctl,
	.llseek         = noop_llseek,
};

static int __init vtemp_module_init(void)
{
	int ret;

	ret = vtemp_core_init();
	if (ret)
		return ret;

	ret = alloc_chrdev_region(&vtemp_dev_num, 0, 1, VTEMP_DEVICE_NAME);
	if (ret)
		goto err_core;

	cdev_init(&vtemp_cdev, &vtemp_fops);
	vtemp_cdev.owner = THIS_MODULE;
	ret = cdev_add(&vtemp_cdev, vtemp_dev_num, 1);
	if (ret)
		goto err_chrdev;

	vtemp_class = vtemp_class_create(VTEMP_CLASS_NAME);
	if (IS_ERR(vtemp_class)) {
		ret = PTR_ERR(vtemp_class);
		vtemp_class = NULL;
		goto err_cdev;
	}

	vtemp_device = device_create(vtemp_class, NULL, vtemp_dev_num, NULL,
				     "%s", VTEMP_DEVICE_NAME);
	if (IS_ERR(vtemp_device)) {
		ret = PTR_ERR(vtemp_device);
		vtemp_device = NULL;
		goto err_class;
	}

	ret = vtemp_proc_init();
	if (ret)
		goto err_device;

	pr_info("loaded successfully (major=%u, device=/dev/%s)\n",
		(unsigned int)MAJOR(vtemp_dev_num), VTEMP_DEVICE_NAME);
	return 0;

err_device:
	device_destroy(vtemp_class, vtemp_dev_num);
	vtemp_device = NULL;
err_class:
	class_destroy(vtemp_class);
	vtemp_class = NULL;
err_cdev:
	cdev_del(&vtemp_cdev);
err_chrdev:
	unregister_chrdev_region(vtemp_dev_num, 1);
err_core:
	vtemp_core_exit();
	return ret;
}

static void __exit vtemp_module_exit(void)
{
	vtemp_proc_exit();

	if (vtemp_device) {
		device_destroy(vtemp_class, vtemp_dev_num);
		vtemp_device = NULL;
	}

	if (vtemp_class) {
		class_destroy(vtemp_class);
		vtemp_class = NULL;
	}

	cdev_del(&vtemp_cdev);
	unregister_chrdev_region(vtemp_dev_num, 1);
	vtemp_core_exit();

	pr_info("unloaded cleanly\n");
}

module_init(vtemp_module_init);
module_exit(vtemp_module_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Equipe BCC5002 (Dev 1 e Dev 2)");
MODULE_DESCRIPTION("Driver virtual de sensor de temperatura periodico com alertas");
MODULE_VERSION("1.0");
