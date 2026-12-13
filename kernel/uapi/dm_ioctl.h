// LikeOS device-mapper UAPI - the control interface of /dev/mapper/control
//
// The device-mapper builds block devices (dm-0, dm-1 ...) out of ranges
// of other block devices: logical volumes, stripes, error and zero
// devices.  Userland (libdevmapper, dmsetup, lvm) drives it through ioctls
// on the misc character device /dev/mapper/control (10:236), every one of
// them carrying a struct dm_ioctl header followed by a command-specific
// payload in the same buffer:
//
//   in   version     the interface version the caller was built for;
//                    the major must match, the minor must not be newer
//                    than the kernel's.  The kernel's version comes back.
//        data_size   the size of the whole buffer, header included
//        data_start  where the input payload starts (from the header)
//        name/uuid   the device the command is about (one of them, or the
//                    device number in `dev' with both empty)
//   out  data_start  where the output payload starts
//        data_size   how much of the buffer the kernel used; with
//                    DM_BUFFER_FULL_FLAG set the output did not fit and
//                    the caller retries with a larger buffer
//
// Payloads: struct dm_target_spec + parameter string per target (table
// load, table status), struct dm_target_deps (the devices a table uses),
// struct dm_name_list (the devices), struct dm_target_versions (the target
// types), struct dm_target_msg (a message to a target).  Every record is
// 8-byte aligned; `next' fields chain them.
//
// The layout, the command numbers and the flag bits are fixed by the
// established version 4 interface; the kernel reports the version below.
//
// Mirrored byte-for-byte into the libc include tree, at the established
// path programs include it by; keep both copies identical.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_UAPI_DM_IOCTL_H_
#define _KERNEL_UAPI_DM_IOCTL_H_

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __LIKEOS_KERNEL__
#include <kernel/uapi/types.h>
#include <kernel/uapi/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define DM_DIR "mapper" // the directory under /dev with the device nodes
#define DM_CONTROL_NODE "control"
#define DM_MAX_TYPE_NAME 16
#define DM_NAME_LEN 128
#define DM_UUID_LEN 129

struct dm_ioctl {
	uint32_t version[3]; // in/out: major, minor, patchlevel
	uint32_t data_size; // in/out: the whole buffer, this header included
	uint32_t data_start; // in/out: offset of the payload from here
	uint32_t target_count; // in/out: targets in the payload
	int32_t open_count; // out
	uint32_t flags; // in/out: DM_*_FLAG
	// in: what DM_DEV_WAIT waits to change; out: the device's event count
	uint32_t event_nr;
	uint32_t padding;
	uint64_t dev; // in/out: the device number (packed dev_t)
	char name[DM_NAME_LEN];
	char uuid[DM_UUID_LEN];
	char data[7]; // padding up to 312 bytes, or the start of the data
};

struct dm_target_spec {
	uint64_t sector_start;
	uint64_t length;
	int32_t status; // out only
	// in (table load): offset of the next spec from the start of this
	// one; out (table status): offset of the next spec from the start of
	// the payload.
	uint32_t next;
	char target_type[DM_MAX_TYPE_NAME];
	// followed by the parameter string, NUL terminated
};

struct dm_target_deps {
	uint32_t count;
	uint32_t padding;
	uint64_t dev[]; // packed dev_t of each device the table uses
};

struct dm_name_list {
	uint64_t dev;
	uint32_t next; // offset of the next record from this one, 0: last
	char name[];
	// followed, at the next 8-byte boundary after the name, by
	// uint32_t event_nr, uint32_t flags (DM_NAME_LIST_FLAG_*) and, with
	// DM_NAME_LIST_FLAG_HAS_UUID, at the next 8-byte boundary, the uuid
};

#define DM_NAME_LIST_FLAG_HAS_UUID 1
#define DM_NAME_LIST_FLAG_DOES_NOT_HAVE_UUID 2

struct dm_target_versions {
	uint32_t next;
	uint32_t version[3];
	char name[];
};

struct dm_target_msg {
	uint64_t sector; // a sector of the device: picks the target
	char message[];
};

enum {
	DM_VERSION_CMD = 0,
	DM_REMOVE_ALL_CMD,
	DM_LIST_DEVICES_CMD,
	DM_DEV_CREATE_CMD,
	DM_DEV_REMOVE_CMD,
	DM_DEV_RENAME_CMD,
	DM_DEV_SUSPEND_CMD,
	DM_DEV_STATUS_CMD,
	DM_DEV_WAIT_CMD,
	DM_TABLE_LOAD_CMD,
	DM_TABLE_CLEAR_CMD,
	DM_TABLE_DEPS_CMD,
	DM_TABLE_STATUS_CMD,
	DM_LIST_VERSIONS_CMD,
	DM_TARGET_MSG_CMD,
	DM_DEV_SET_GEOMETRY_CMD,
	DM_DEV_ARM_POLL_CMD,
	DM_GET_TARGET_VERSION_CMD,
};

#define DM_IOCTL 0xfd

#define DM_VERSION _IOWR(DM_IOCTL, DM_VERSION_CMD, struct dm_ioctl)
#define DM_REMOVE_ALL _IOWR(DM_IOCTL, DM_REMOVE_ALL_CMD, struct dm_ioctl)
#define DM_LIST_DEVICES _IOWR(DM_IOCTL, DM_LIST_DEVICES_CMD, struct dm_ioctl)
#define DM_DEV_CREATE _IOWR(DM_IOCTL, DM_DEV_CREATE_CMD, struct dm_ioctl)
#define DM_DEV_REMOVE _IOWR(DM_IOCTL, DM_DEV_REMOVE_CMD, struct dm_ioctl)
#define DM_DEV_RENAME _IOWR(DM_IOCTL, DM_DEV_RENAME_CMD, struct dm_ioctl)
#define DM_DEV_SUSPEND _IOWR(DM_IOCTL, DM_DEV_SUSPEND_CMD, struct dm_ioctl)
#define DM_DEV_STATUS _IOWR(DM_IOCTL, DM_DEV_STATUS_CMD, struct dm_ioctl)
#define DM_DEV_WAIT _IOWR(DM_IOCTL, DM_DEV_WAIT_CMD, struct dm_ioctl)
#define DM_DEV_ARM_POLL _IOWR(DM_IOCTL, DM_DEV_ARM_POLL_CMD, struct dm_ioctl)
#define DM_TABLE_LOAD _IOWR(DM_IOCTL, DM_TABLE_LOAD_CMD, struct dm_ioctl)
#define DM_TABLE_CLEAR _IOWR(DM_IOCTL, DM_TABLE_CLEAR_CMD, struct dm_ioctl)
#define DM_TABLE_DEPS _IOWR(DM_IOCTL, DM_TABLE_DEPS_CMD, struct dm_ioctl)
#define DM_TABLE_STATUS _IOWR(DM_IOCTL, DM_TABLE_STATUS_CMD, struct dm_ioctl)
#define DM_LIST_VERSIONS _IOWR(DM_IOCTL, DM_LIST_VERSIONS_CMD, struct dm_ioctl)
#define DM_TARGET_MSG _IOWR(DM_IOCTL, DM_TARGET_MSG_CMD, struct dm_ioctl)
#define DM_DEV_SET_GEOMETRY \
	_IOWR(DM_IOCTL, DM_DEV_SET_GEOMETRY_CMD, struct dm_ioctl)
#define DM_GET_TARGET_VERSION \
	_IOWR(DM_IOCTL, DM_GET_TARGET_VERSION_CMD, struct dm_ioctl)

// The interface version this kernel implements.
#define DM_VERSION_MAJOR 4
#define DM_VERSION_MINOR 45
#define DM_VERSION_PATCHLEVEL 0
#define DM_VERSION_EXTRA "-ioctl (2026-12-12)"

// struct dm_ioctl.flags
#define DM_READONLY_FLAG (1 << 0) // in/out: read-only table / device
#define DM_SUSPEND_FLAG (1 << 1) // in/out: suspend (not resume); suspended
#define DM_EXISTS_FLAG (1 << 2) // in: ignored
#define DM_PERSISTENT_DEV_FLAG (1 << 3) // in: create with the minor in dev
#define DM_STATUS_TABLE_FLAG (1 << 4) // in: table status gives the table
#define DM_ACTIVE_PRESENT_FLAG (1 << 5) // out: a live table
#define DM_INACTIVE_PRESENT_FLAG (1 << 6) // out: a loaded inactive table
#define DM_BUFFER_FULL_FLAG (1 << 8) // out: the output did not fit
#define DM_SKIP_BDGET_FLAG (1 << 9) // in: open_count not needed
#define DM_SKIP_LOCKFS_FLAG (1 << 10) // in: suspend without syncing
#define DM_NOFLUSH_FLAG (1 << 11) // in: suspend without flushing
#define DM_QUERY_INACTIVE_TABLE_FLAG (1 << 12) // in: about the inactive one
#define DM_UEVENT_GENERATED_FLAG (1 << 13) // out: an event went out
#define DM_UUID_FLAG (1 << 14) // in: rename sets the uuid; list has uuids
#define DM_SECURE_DATA_FLAG (1 << 15) // in: wipe the buffer afterwards
#define DM_DATA_OUT_FLAG (1 << 16) // out: a target message answered
#define DM_DEFERRED_REMOVE (1 << 17) // in/out: remove on the last close
#define DM_DEFERRED_REMOVE_FLAG DM_DEFERRED_REMOVE
#define DM_INTERNAL_SUSPEND_FLAG (1 << 18) // out
#define DM_IMA_MEASUREMENT_FLAG (1 << 19) // in: accepted, nothing measured

#ifdef __cplusplus
}
#endif

#endif // _KERNEL_UAPI_DM_IOCTL_H_
