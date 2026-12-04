// LikeOS -- firmware blobs for devices that need one loaded.
//
// A display controller's power-management microcode, a graphics device's
// scheduling firmware, a wireless adapter's runtime image: files the driver
// reads from /lib/firmware/<name> on the root filesystem and hands to the
// hardware.  So this is only usable once storage is mounted -- a driver
// that initialises earlier asks from its late-init hook, and treats absence
// as a feature it does without rather than a failure.
//
// Two interfaces over one loader:
//   * firmware_request()/firmware_release(): the native one, a buffer and
//     its length;
//   * request_firmware() and family: the conventional driver interface
//     (struct firmware, synchronous and asynchronous forms), used by the
//     wireless drivers through their compat layer.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_KE_FIRMWARE_H
#define KERNEL_KE_FIRMWARE_H

#include <kernel/uapi/types.h>

#define FIRMWARE_DIR "/lib/firmware"
/* Larger than any blob a device here wants (the biggest wireless runtime
 * images are around 16 MB); a bound, not a budget. */
#define FIRMWARE_MAX_BYTES (32u << 20)

/* Read /lib/firmware/<name> whole.  On success *data is a buffer of
 * *len bytes owned by the caller until firmware_release().  -ENOENT
 * when the file is missing, -ENODEV before the root filesystem exists,
 * -EFBIG above the bound, -ENOMEM, -EIO, -EINVAL (bad name).  May
 * sleep. */
int firmware_request(const char *name, void **data, size_t *len);
void firmware_release(void *data);

/* ---- the conventional interface ------------------------------------------
 *
 * `dev' is the requesting device (struct device of the compat layer); it
 * is only used to name the device in messages and may be NULL.  The
 * blob is read-only for the caller and lives until release_firmware(). */
struct device;
struct module;

struct firmware {
	size_t size;
	const uint8_t *data;
	void *priv; /* the loader's */
};

/* A device-name hook for messages (set by the compat layer; NULL: none). */
extern const char *(*firmware_dev_name_hook)(const struct device *dev);
/* Told the outcome of every load of the conventional interface made for a
 * device (`dev' not NULL): the file's name and 0 or the -errno.  Set by the
 * compat layer, which keeps the last failure per device; NULL: none.  Runs
 * in the requester's context (process context). */
extern void (*firmware_result_hook)(struct device *dev, const char *name,
				    int err);

/* Load `name': 0 with *fw set, or -errno with *fw NULL.  Logs a failure.
 * May sleep. */
int request_firmware(const struct firmware **fw, const char *name,
		     struct device *dev);
/* The same without the failure message (callers that try several
 * names). */
int firmware_request_nowarn(const struct firmware **fw, const char *name,
			    struct device *dev);
/* The same: no user-space fallback exists here, so "direct" is the only
 * way there is. */
int request_firmware_direct(const struct firmware **fw, const char *name,
			    struct device *dev);
/* The same, the platform's embedded copies are not consulted (there are
 * none). */
int firmware_request_platform(const struct firmware **fw, const char *name,
			      struct device *dev);
/* Load into the caller's buffer of `size' bytes (-EFBIG when the file is
 * larger).  The struct firmware still has to be released; it does not own
 * `buf'. */
int request_firmware_into_buf(const struct firmware **fw, const char *name,
			      struct device *dev, void *buf, size_t size);
/* Load asynchronously: 0 when queued (then `cont' is called exactly once,
 * in process context on a work queue worker, with the firmware or NULL on
 * failure, and owns the firmware), -ENOMEM/-EINVAL when not queued (then
 * `cont' is never called).  `uevent' and `gfp' are accepted for the
 * conventional signature.  May sleep only as far as allocation does. */
int request_firmware_nowait(struct module *module, int uevent,
			    const char *name, struct device *dev,
			    unsigned int gfp, void *context,
			    void (*cont)(const struct firmware *fw,
					 void *context));
/* The same without the failure message (callers that try several
 * names, the next one from `cont'). */
int firmware_request_nowait_nowarn(struct module *module, const char *name,
				   struct device *dev, unsigned int gfp,
				   void *context,
				   void (*cont)(const struct firmware *fw,
						void *context));
/* Release (NULL is fine).  Any context that may free memory. */
void release_firmware(const struct firmware *fw);
/* Block until every request_firmware_nowait() queued so far has called
 * its callback.  May sleep. */
void firmware_flush_async(void);

#endif
