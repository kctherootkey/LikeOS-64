/*
 * <linux/hid.h> -- the USB HID class numbers user space shares with the
 * kernel: interface class/subclass/protocol, report types, class requests,
 * class descriptor types and the largest report descriptor.
 *
 * The numbers are fixed by the HID specification and the established
 * interface and must never change.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_HID_H
#define _LIKEOS_UAPI_HID_H

#define USB_INTERFACE_CLASS_HID 3
#define USB_INTERFACE_SUBCLASS_BOOT 1
#define USB_INTERFACE_PROTOCOL_KEYBOARD 1
#define USB_INTERFACE_PROTOCOL_MOUSE 2

enum hid_report_type {
	HID_INPUT_REPORT = 0,
	HID_OUTPUT_REPORT = 1,
	HID_FEATURE_REPORT = 2,
	HID_REPORT_TYPES,
};

enum hid_class_request {
	HID_REQ_GET_REPORT = 0x01,
	HID_REQ_GET_IDLE = 0x02,
	HID_REQ_GET_PROTOCOL = 0x03,
	HID_REQ_SET_REPORT = 0x09,
	HID_REQ_SET_IDLE = 0x0A,
	HID_REQ_SET_PROTOCOL = 0x0B,
};

/* Class-specific descriptor types (the class type bit, 0x20, plus the
 * number). */
#define HID_DT_HID 0x21
#define HID_DT_REPORT 0x22
#define HID_DT_PHYSICAL 0x23

#define HID_MAX_DESCRIPTOR_SIZE 4096

#endif /* _LIKEOS_UAPI_HID_H */
