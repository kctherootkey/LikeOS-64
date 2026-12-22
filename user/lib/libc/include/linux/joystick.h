/*
 * <linux/joystick.h> -- the joystick device interface (/dev/input/jsN):
 * read() returns struct js_event records (a button or an axis changed;
 * JS_EVENT_INIT marks the initial state), and these requests read the
 * driver version, the number of axes and buttons, the name, and the
 * correction and axis/button mappings.
 *
 * LikeOS has no joystick nodes (game controllers appear as event devices,
 * <linux/input.h>): programs that use the interface compile unchanged and
 * find no device.
 *
 * The request numbers and structure layouts are fixed by the established
 * interface and must never change.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_JOYSTICK_H
#define _LIKEOS_UAPI_JOYSTICK_H

#include <linux/input.h>
#include <linux/ioctl.h>
#include <linux/types.h>

#define JS_VERSION 0x020100

#define JS_EVENT_BUTTON 0x01
#define JS_EVENT_AXIS 0x02
#define JS_EVENT_INIT 0x80

struct js_event {
	__u32 time; /* milliseconds */
	__s16 value;
	__u8 type;
	__u8 number; /* axis or button */
};

struct js_corr {
	__s32 coef[8];
	__s16 prec;
	__u16 type;
};

#define JS_CORR_NONE 0x00
#define JS_CORR_BROKEN 0x01

#define JSIOCGVERSION _IOR('j', 0x01, __u32)
#define JSIOCGAXES _IOR('j', 0x11, __u8)
#define JSIOCGBUTTONS _IOR('j', 0x12, __u8)
#define JSIOCGNAME(len) _IOC(_IOC_READ, 'j', 0x13, len)
#define JSIOCSCORR _IOW('j', 0x21, struct js_corr)
#define JSIOCGCORR _IOR('j', 0x22, struct js_corr)
#define JSIOCSAXMAP _IOW('j', 0x31, __u8[ABS_CNT])
#define JSIOCGAXMAP _IOR('j', 0x32, __u8[ABS_CNT])
#define JSIOCSBTNMAP _IOW('j', 0x33, __u16[KEY_MAX - BTN_MISC + 1])
#define JSIOCGBTNMAP _IOR('j', 0x34, __u16[KEY_MAX - BTN_MISC + 1])

#endif /* _LIKEOS_UAPI_JOYSTICK_H */
