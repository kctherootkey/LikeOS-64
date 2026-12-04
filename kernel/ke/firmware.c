// LikeOS -- firmware blobs, read from the root filesystem.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/firmware.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/workqueue.h>
#include <kernel/ke/mutex.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/bug.h>

int firmware_request(const char *name, void **data, size_t *len)
{
	char path[160];
	struct kstat st;
	vfs_file_t *f = NULL;
	uint8_t *buf;
	long got, total = 0;
	int rc;

	if (!name || !data || !len)
		return -EINVAL;
	*data = NULL;
	*len = 0;
	if (!name[0] || name[0] == '/')
		return -EINVAL;
	/* No walking out of the firmware directory through the name. */
	for (const char *q = name; *q; q++)
		if (q[0] == '.' && q[1] == '.')
			return -EINVAL;
	if (kstrlen(name) + sizeof(FIRMWARE_DIR "/") > sizeof(path))
		return -EINVAL;
	ksnprintf(path, sizeof(path), FIRMWARE_DIR "/%s", name);

	rc = vfs_stat(path, &st);
	if (rc != ST_OK)
		return -ENOENT;
	if (st.st_size == 0)
		return -EIO;
	if (st.st_size > FIRMWARE_MAX_BYTES)
		return -EFBIG;
	rc = vfs_open(path, 0, &f);
	if (rc != ST_OK || !f)
		return -ENOENT;
	buf = kalloc((size_t)st.st_size);
	if (!buf) {
		vfs_close(f);
		return -ENOMEM;
	}
	while (total < (long)st.st_size) {
		got = vfs_read(f, buf + total, (long)st.st_size - total);
		if (got <= 0)
			break;
		total += got;
	}
	vfs_close(f);
	if (total != (long)st.st_size) {
		kprintf("firmware: %s: short read (%ld of %lu bytes)\n", name,
			total, (unsigned long)st.st_size);
		kfree(buf);
		return -EIO;
	}
	*data = buf;
	*len = (size_t)total;
	return 0;
}

void firmware_release(void *data)
{
	if (data)
		kfree(data);
}

/* ==========================================================================
 * The conventional interface
 * ========================================================================== */

const char *(*firmware_dev_name_hook)(const struct device *dev);
void (*firmware_result_hook)(struct device *dev, const char *name, int err);

static const char *fw_dev_name(const struct device *dev)
{
	const char *n = NULL;

	if (dev && firmware_dev_name_hook)
		n = firmware_dev_name_hook(dev);
	return n ? n : "firmware";
}

#define FW_WARN 0x1u

static int fw_load(const struct firmware **fwp, const char *name,
		   struct device *dev, unsigned int opts)
{
	struct firmware *fw;
	void *data;
	size_t len;
	int rc;

	if (!fwp)
		return -EINVAL;
	*fwp = NULL;
	if (!name)
		return -EINVAL;
	might_sleep();
	fw = kalloc(sizeof(*fw));
	if (!fw)
		return -ENOMEM;
	rc = firmware_request(name, &data, &len);
	if (dev && firmware_result_hook)
		firmware_result_hook(dev, name, rc);
	if (rc) {
		kfree(fw);
		if (opts & FW_WARN)
			kprintf("%s: firmware %s%s: not loaded (error %d)\n",
				fw_dev_name(dev), FIRMWARE_DIR "/", name, rc);
		return rc;
	}
	fw->size = len;
	fw->data = data;
	fw->priv = data;
	*fwp = fw;
	return 0;
}

int request_firmware(const struct firmware **fw, const char *name,
		     struct device *dev)
{
	return fw_load(fw, name, dev, FW_WARN);
}

int firmware_request_nowarn(const struct firmware **fw, const char *name,
			    struct device *dev)
{
	return fw_load(fw, name, dev, 0);
}

int request_firmware_direct(const struct firmware **fw, const char *name,
			    struct device *dev)
{
	return fw_load(fw, name, dev, 0);
}

int firmware_request_platform(const struct firmware **fw, const char *name,
			      struct device *dev)
{
	return fw_load(fw, name, dev, FW_WARN);
}

int request_firmware_into_buf(const struct firmware **fwp, const char *name,
			      struct device *dev, void *buf, size_t size)
{
	const struct firmware *tmp;
	struct firmware *fw;
	int rc;

	if (!fwp)
		return -EINVAL;
	*fwp = NULL;
	if (!buf)
		return -EINVAL;
	rc = fw_load(&tmp, name, dev, FW_WARN);
	if (rc)
		return rc;
	if (tmp->size > size) {
		release_firmware(tmp);
		return -EFBIG;
	}
	kmemcpy(buf, tmp->data, tmp->size);
	fw = (struct firmware *)tmp;
	firmware_release(fw->priv);
	fw->priv = NULL; /* the caller's buffer is not ours to free */
	fw->data = buf;
	*fwp = fw;
	return 0;
}

void release_firmware(const struct firmware *fw)
{
	struct firmware *f = (struct firmware *)fw;

	if (!f)
		return;
	if (f->priv)
		firmware_release(f->priv);
	f->priv = NULL;
	f->data = NULL;
	kfree(f);
}

/* ---- asynchronous requests ------------------------------------------------ */

struct fw_async {
	struct work_struct work;
	struct device *dev;
	void *context;
	void (*cont)(const struct firmware *fw, void *context);
	unsigned int opts; /* FW_WARN or 0 */
	char name[];
};

static volatile uint32_t fw_async_pending;

/* The callbacks' own queue.  A callback may block for long (a driver's
 * whole bring-up, a driver that waits for another device or for a lock a
 * probe holds while that probe waits for its own callback), and every
 * request of every device must still get to run: as many workers as a
 * queue may have, so one blocked callback never holds up another.  Made
 * on the first request (process context, like the request). */
static struct workqueue_struct *fw_wq;
static DEFINE_MUTEX(fw_wq_lock);

static struct workqueue_struct *fw_async_queue(void)
{
	struct workqueue_struct *wq = __atomic_load_n(&fw_wq, __ATOMIC_ACQUIRE);

	if (wq)
		return wq;
	mutex_lock(&fw_wq_lock);
	wq = fw_wq;
	if (!wq) {
		wq = alloc_workqueue("firmware", 0, WQ_MAX_ACTIVE);
		if (wq)
			__atomic_store_n(&fw_wq, wq, __ATOMIC_RELEASE);
	}
	mutex_unlock(&fw_wq_lock);
	return wq;
}

static void fw_async_work(struct work_struct *w)
{
	struct fw_async *a = container_of(w, struct fw_async, work);
	const struct firmware *fw = NULL;

	(void)fw_load(&fw, a->name, a->dev, a->opts);
	a->cont(fw, a->context);
	/* The work item is not touched by the worker after we return, so the
	 * request may free itself here. */
	kfree(a);
	__atomic_fetch_sub(&fw_async_pending, 1, __ATOMIC_RELEASE);
}

static int fw_request_async(const char *name, struct device *dev,
			    void *context,
			    void (*cont)(const struct firmware *fw,
					 void *context),
			    unsigned int opts)
{
	struct workqueue_struct *wq;
	struct fw_async *a;
	size_t n;

	if (!name || !cont)
		return -EINVAL;
	n = kstrlen(name);
	if (n == 0 || n > 255)
		return -EINVAL;
	wq = fw_async_queue();
	if (!wq)
		return -ENOMEM;
	a = kalloc(sizeof(*a) + n + 1);
	if (!a)
		return -ENOMEM;
	kmemcpy(a->name, name, n + 1);
	a->dev = dev;
	a->context = context;
	a->cont = cont;
	a->opts = opts;
	INIT_WORK(&a->work, fw_async_work);
	__atomic_fetch_add(&fw_async_pending, 1, __ATOMIC_ACQ_REL);
	if (!queue_work(wq, &a->work)) {
		/* A fresh item is never pending: cannot happen. */
		__atomic_fetch_sub(&fw_async_pending, 1, __ATOMIC_RELEASE);
		kfree(a);
		WARN_ON_ONCE(1);
		return -EBUSY;
	}
	return 0;
}

int request_firmware_nowait(struct module *module, int uevent,
			    const char *name, struct device *dev,
			    unsigned int gfp, void *context,
			    void (*cont)(const struct firmware *fw,
					 void *context))
{
	(void)module;
	(void)uevent;
	(void)gfp;
	return fw_request_async(name, dev, context, cont, FW_WARN);
}

int firmware_request_nowait_nowarn(struct module *module, const char *name,
				   struct device *dev, unsigned int gfp,
				   void *context,
				   void (*cont)(const struct firmware *fw,
						void *context))
{
	(void)module;
	(void)gfp;
	return fw_request_async(name, dev, context, cont, 0);
}

void firmware_flush_async(void)
{
	struct workqueue_struct *wq = __atomic_load_n(&fw_wq, __ATOMIC_ACQUIRE);

	might_sleep();
	if (!wq)
		return; /* nothing was ever requested */
	/* A worker of that queue would wait for itself. */
	if (WARN_ON_ONCE(current_is_worker_of(wq)))
		return;
	/* A callback may queue the next request (a driver trying an older
	 * firmware name): flush until none is left. */
	while (__atomic_load_n(&fw_async_pending, __ATOMIC_ACQUIRE))
		flush_workqueue(wq);
}
