// SPDX-License-Identifier: GPL-2.0-only
/*
 * ION compatibility shim on top of dma-buf heaps.
 *
 * Vendor Android userspace (gralloc, camera, media) opens /dev/ion and
 * expects the ION ioctl ABI.  Mainline removed ION in favour of dma-buf
 * heaps, which expose the same buffers through the /dev/dma_heap nodes, so
 * this driver translates the two ABIs instead of resurrecting the old
 * allocator.
 *
 * Both the legacy handle-based ABI (ION_IOC_ALLOC + ION_IOC_SHARE) and the
 * newer fd-based ABI (ION_IOC_ALLOC returning an fd) are handled; they are
 * distinguishable because the ioctl number encodes the argument size.
 */

#define pr_fmt(fmt) "ion-compat: " fmt

#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/ion.h>

/* Legacy ION ABI, kept only for old vendor blobs. */
typedef int ion_user_handle_t;

struct ion_legacy_allocation_data {
	size_t len;
	size_t align;
	unsigned int heap_id_mask;
	unsigned int flags;
	ion_user_handle_t handle;
};

struct ion_legacy_fd_data {
	ion_user_handle_t handle;
	int fd;
};

struct ion_legacy_handle_data {
	ion_user_handle_t handle;
};

#define ION_LEGACY_IOC_ALLOC	_IOWR(ION_IOC_MAGIC, 0, struct ion_legacy_allocation_data)
#define ION_LEGACY_IOC_FREE	_IOWR(ION_IOC_MAGIC, 1, struct ion_legacy_handle_data)
#define ION_LEGACY_IOC_MAP	_IOWR(ION_IOC_MAGIC, 2, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_SHARE	_IOWR(ION_IOC_MAGIC, 4, struct ion_legacy_fd_data)
#define ION_LEGACY_IOC_SYNC	_IOW(ION_IOC_MAGIC, 7, struct ion_legacy_fd_data)

/* Heap ids exposed through ION_IOC_HEAP_QUERY. */
#define ION_COMPAT_HEAP_SYSTEM		0
#define ION_COMPAT_HEAP_SYSTEM_UNCACHED	1
#define ION_COMPAT_HEAP_CMA		2

struct ion_compat_heap {
	const char *name;
	unsigned int type;
};

static const struct ion_compat_heap ion_compat_heaps[] = {
	{ "system", ION_HEAP_TYPE_SYSTEM },
	{ "system-uncached", ION_HEAP_TYPE_SYSTEM },
	{ "cma", ION_HEAP_TYPE_DMA },
};

struct ion_compat_client {
	struct idr handles;
	struct mutex lock;
};

static struct dma_buf *ion_compat_alloc(size_t len, unsigned int heap_id_mask,
					unsigned int flags)
{
	struct dma_heap *heap = NULL;
	const char *name = NULL;
	int i;

	if (!len)
		return ERR_PTR(-EINVAL);

	for (i = 0; i < ARRAY_SIZE(ion_compat_heaps); i++) {
		if (heap_id_mask & BIT(i)) {
			name = ion_compat_heaps[i].name;
			break;
		}
	}

	if (!name)
		name = (flags & ION_FLAG_CACHED) ? "system" : "system-uncached";

	heap = dma_heap_find(name);
	if (!heap)
		heap = dma_heap_find("system");
	if (!heap)
		return ERR_PTR(-ENODEV);

	return dma_heap_buffer_alloc(heap, len, O_RDWR | O_CLOEXEC, 0);
}

static int ion_compat_open(struct inode *inode, struct file *file)
{
	struct ion_compat_client *client;

	client = kzalloc_obj(*client);
	if (!client)
		return -ENOMEM;

	idr_init(&client->handles);
	mutex_init(&client->lock);
	file->private_data = client;

	return 0;
}

static int ion_compat_release(struct inode *inode, struct file *file)
{
	struct ion_compat_client *client = file->private_data;
	struct dma_buf *buf;
	int id;

	mutex_lock(&client->lock);
	idr_for_each_entry(&client->handles, buf, id)
		dma_buf_put(buf);
	idr_destroy(&client->handles);
	mutex_unlock(&client->lock);

	kfree(client);
	return 0;
}

static long ion_compat_alloc_legacy(struct ion_compat_client *client,
				    void __user *arg)
{
	struct ion_legacy_allocation_data data;
	struct dma_buf *buf;
	int id;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;

	buf = ion_compat_alloc(data.len, data.heap_id_mask, data.flags);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	mutex_lock(&client->lock);
	id = idr_alloc(&client->handles, buf, 1, 0, GFP_KERNEL);
	mutex_unlock(&client->lock);
	if (id < 0) {
		dma_buf_put(buf);
		return id;
	}

	data.handle = id;
	if (copy_to_user(arg, &data, sizeof(data)))
		return -EFAULT;

	return 0;
}

static long ion_compat_alloc_fd(void __user *arg)
{
	struct ion_allocation_data data;
	struct dma_buf *buf;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;

	buf = ion_compat_alloc(data.len, data.heap_id_mask, data.flags);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	fd = dma_buf_fd(buf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}

	data.fd = fd;
	if (copy_to_user(arg, &data, sizeof(data)))
		return -EFAULT;

	return 0;
}

static long ion_compat_free(struct ion_compat_client *client, void __user *arg)
{
	struct ion_legacy_handle_data data;
	struct dma_buf *buf;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;

	mutex_lock(&client->lock);
	buf = idr_remove(&client->handles, data.handle);
	mutex_unlock(&client->lock);

	if (!buf)
		return -EINVAL;

	dma_buf_put(buf);
	return 0;
}

static long ion_compat_share(struct ion_compat_client *client, void __user *arg)
{
	struct ion_legacy_fd_data data;
	struct dma_buf *buf;
	int fd;

	if (copy_from_user(&data, arg, sizeof(data)))
		return -EFAULT;

	mutex_lock(&client->lock);
	buf = idr_find(&client->handles, data.handle);
	if (buf)
		get_dma_buf(buf);
	mutex_unlock(&client->lock);

	if (!buf)
		return -EINVAL;

	fd = dma_buf_fd(buf, O_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(buf);
		return fd;
	}

	data.fd = fd;
	if (copy_to_user(arg, &data, sizeof(data)))
		return -EFAULT;

	return 0;
}

static long ion_compat_heap_query(void __user *arg)
{
	struct ion_heap_query query;
	struct ion_heap_data heaps[ARRAY_SIZE(ion_compat_heaps)];
	unsigned int cnt = 0;
	int i;

	if (copy_from_user(&query, arg, sizeof(query)))
		return -EFAULT;

	memset(heaps, 0, sizeof(heaps));
	for (i = 0; i < ARRAY_SIZE(ion_compat_heaps); i++) {
		if (!dma_heap_find(ion_compat_heaps[i].name))
			continue;
		strscpy(heaps[cnt].name, ion_compat_heaps[i].name,
			MAX_HEAP_NAME);
		heaps[cnt].type = ion_compat_heaps[i].type;
		heaps[cnt].heap_id = i;
		cnt++;
	}

	if (query.heaps && query.cnt) {
		unsigned int n = min(query.cnt, cnt);

		if (copy_to_user((void __user *)query.heaps, heaps,
				 n * sizeof(heaps[0])))
			return -EFAULT;
	}

	query.cnt = cnt;
	if (copy_to_user(arg, &query, sizeof(query)))
		return -EFAULT;

	return 0;
}

static long ion_compat_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct ion_compat_client *client = file->private_data;
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case ION_IOC_ALLOC:
		return ion_compat_alloc_fd(uarg);
	case ION_LEGACY_IOC_ALLOC:
		return ion_compat_alloc_legacy(client, uarg);
	case ION_LEGACY_IOC_FREE:
		return ion_compat_free(client, uarg);
	case ION_LEGACY_IOC_MAP:
	case ION_LEGACY_IOC_SHARE:
		return ion_compat_share(client, uarg);
	case ION_LEGACY_IOC_SYNC:
		/* Coherency is handled by the dma-buf exporters. */
		return 0;
	case ION_IOC_HEAP_QUERY:
		return ion_compat_heap_query(uarg);
	default:
		return -ENOTTY;
	}
}

static const struct file_operations ion_compat_fops = {
	.owner = THIS_MODULE,
	.open = ion_compat_open,
	.release = ion_compat_release,
	.unlocked_ioctl = ion_compat_ioctl,
};

static struct miscdevice ion_compat_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &ion_compat_fops,
	.mode = 0666,
};

static int __init ion_compat_init(void)
{
	return misc_register(&ion_compat_misc);
}
device_initcall(ion_compat_init);

static void __exit ion_compat_exit(void)
{
	misc_deregister(&ion_compat_misc);
}
module_exit(ion_compat_exit);

MODULE_DESCRIPTION("ION ioctl compatibility shim over dma-buf heaps");
MODULE_LICENSE("GPL");
