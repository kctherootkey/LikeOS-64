/* LikeOS wireless compat layer -- UEFI variable reads for drivers (see
 * wl/efi.h), over the runtime services of kernel/hal/efi.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
/* LikeOS headers first (see wl/types.h on `bool'). */
#include <kernel/hal/efi.h>

/* The driver-side declarations, restated with plain types: wl/efi.h and
 * kernel/hal/efi.h both name efi_guid_t, so one file cannot see both. */
struct wl_efi_guid {
	uint8_t b[16];
};
struct wl_efi_services {
	unsigned long (*get_variable)(uint16_t *name, struct wl_efi_guid *vendor,
				      uint32_t *attr, unsigned long *data_size,
				      void *data);
};
int wl_efi_rt_supported(unsigned int mask);
unsigned long wl_efi_get_variable(uint16_t *name, struct wl_efi_guid *vendor,
				  uint32_t *attr, unsigned long *data_size,
				  void *data);

#define WL_EFI_RT_GET_VARIABLE 0x0008
#define WL_EFI_RT_GET_NEXT_VARIABLE_NAME 0x0010

int wl_efi_rt_supported(unsigned int mask)
{
	if (mask & ~(unsigned int)(WL_EFI_RT_GET_VARIABLE |
				   WL_EFI_RT_GET_NEXT_VARIABLE_NAME))
		return 0;
	return efi_runtime_available() != 0;
}

unsigned long wl_efi_get_variable(uint16_t *name, struct wl_efi_guid *vendor,
				  uint32_t *attr, unsigned long *data_size,
				  void *data)
{
	uint64_t size;
	efi_status_t st;

	_Static_assert(sizeof(struct wl_efi_guid) == sizeof(efi_guid_t),
		       "GUID layouts differ");
	if (!name || !vendor || !data_size)
		return EFI_INVALID_PARAMETER;
	if (!efi_runtime_available())
		return EFI_UNSUPPORTED;
	size = data ? *data_size : 0;
	st = efi_get_variable(name, (const efi_guid_t *)vendor, attr, &size,
			      data);
	if (st == EFI_SUCCESS || st == EFI_BUFFER_TOO_SMALL)
		*data_size = (unsigned long)size;
	return st;
}

const struct wl_efi_services wl_efi = {
	.get_variable = wl_efi_get_variable,
};
