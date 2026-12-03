/* LikeOS wireless compat layer -- reading UEFI variables (efi.h): the
 * runtime variable service of the firmware, as kernel/hal/efi.c offers it.
 *
 * Names are NUL-terminated UCS-2 (drivers built with -fshort-wchar write
 * them as L"..." literals).  efi.get_variable() has the conventional
 * signature and status codes; it sleeps (one firmware call at a time).
 * efi_rt_services_supported() is false when the machine booted without
 * runtime services (legacy BIOS, efi=noruntime, a failed set-up).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_EFI_H
#define WL_EFI_H

#include <wl/compat.h>

typedef u16 efi_char16_t;
typedef unsigned long efi_status_t;
/* EFI_GUID memory layout: Data1..Data3 little-endian, then 8 bytes. */
typedef struct {
	u8 b[16];
} __aligned(4) efi_guid_t;
#define EFI_GUID(a, b, c, d0, d1, d2, d3, d4, d5, d6, d7)                \
	((efi_guid_t){ { (a) & 0xff, ((a) >> 8) & 0xff, ((a) >> 16) & 0xff, \
			 ((a) >> 24) & 0xff, (b) & 0xff, ((b) >> 8) & 0xff, \
			 (c) & 0xff, ((c) >> 8) & 0xff, (d0), (d1), (d2),  \
			 (d3), (d4), (d5), (d6), (d7) } })

#define EFI_ERROR_BIT_WL (1UL << 63)
#define EFI_SUCCESS 0UL
#define EFI_INVALID_PARAMETER (EFI_ERROR_BIT_WL | 2)
#define EFI_UNSUPPORTED (EFI_ERROR_BIT_WL | 3)
#define EFI_BUFFER_TOO_SMALL (EFI_ERROR_BIT_WL | 5)
#define EFI_DEVICE_ERROR (EFI_ERROR_BIT_WL | 7)
#define EFI_OUT_OF_RESOURCES (EFI_ERROR_BIT_WL | 9)
#define EFI_NOT_FOUND (EFI_ERROR_BIT_WL | 14)
#define EFI_ACCESS_DENIED (EFI_ERROR_BIT_WL | 15)
#define EFI_SECURITY_VIOLATION (EFI_ERROR_BIT_WL | 26)

#define EFI_VARIABLE_NON_VOLATILE 0x00000001u
#define EFI_VARIABLE_BOOTSERVICE_ACCESS 0x00000002u
#define EFI_VARIABLE_RUNTIME_ACCESS 0x00000004u

#define EFI_RT_SUPPORTED_GET_VARIABLE 0x0008
#define EFI_RT_SUPPORTED_GET_NEXT_VARIABLE_NAME 0x0010

int wl_efi_rt_supported(unsigned int mask);
efi_status_t wl_efi_get_variable(efi_char16_t *name, efi_guid_t *vendor,
				 u32 *attr, unsigned long *data_size,
				 void *data);
#define efi_rt_services_supported(mask) wl_efi_rt_supported(mask)
#define efi_enabled(feature) wl_efi_rt_supported(EFI_RT_SUPPORTED_GET_VARIABLE)

/* `efi.get_variable(...)' */
struct wl_efi_services {
	efi_status_t (*get_variable)(efi_char16_t *name, efi_guid_t *vendor,
				     u32 *attr, unsigned long *data_size,
				     void *data);
};
extern const struct wl_efi_services wl_efi;
#define efi wl_efi

#endif /* WL_EFI_H */
