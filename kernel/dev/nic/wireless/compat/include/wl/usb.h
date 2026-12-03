/* LikeOS wireless compat layer -- the USB device types (usb.h).
 *
 * The wireless drivers are built for PCIe only: no USB glue is compiled.
 * Shared driver headers still name the USB types in structures and in
 * inline helpers that only a USB build reaches; these are the types and
 * those helpers, with every operation failing (-ENODEV).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_USB_H
#define WL_USB_H

#include <wl/compat.h>

enum usb_device_speed {
	USB_SPEED_UNKNOWN = 0,
	USB_SPEED_LOW,
	USB_SPEED_FULL,
	USB_SPEED_HIGH,
	USB_SPEED_WIRELESS,
	USB_SPEED_SUPER,
	USB_SPEED_SUPER_PLUS,
};
/* Only what shared chip code reads on its USB-only paths (rtw88). */
struct usb_device {
	enum usb_device_speed speed;
};
struct usb_interface {
	struct device dev;
};
struct urb {
	int status;
	void *context;
};
/* a list of submitted URBs (rt2x00 keeps an array of them per device) */
struct usb_anchor {
	struct list_head urb_list;
	spinlock_t lock;
};
struct usb_device_id {
	u16 match_flags;
	u16 idVendor;
	u16 idProduct;
	unsigned long driver_info;
};

#define to_usb_interface(d) container_of(d, struct usb_interface, dev)
static inline struct usb_device *
interface_to_usbdev(struct usb_interface *intf)
{
	(void)intf;
	return NULL;
}
static inline unsigned int usb_rcvbulkpipe(struct usb_device *udev,
					   unsigned int ep)
{
	(void)udev;
	return ep;
}
static inline unsigned int usb_sndbulkpipe(struct usb_device *udev,
					   unsigned int ep)
{
	(void)udev;
	return ep;
}
static inline int usb_bulk_msg(struct usb_device *udev, unsigned int pipe,
			       void *data, int len, int *actual_length,
			       int timeout)
{
	(void)udev;
	(void)pipe;
	(void)data;
	(void)len;
	(void)timeout;
	if (actual_length)
		*actual_length = 0;
	return -ENODEV;
}

#endif /* WL_USB_H */
