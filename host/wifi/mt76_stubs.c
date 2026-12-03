/* Host test of the MediaTek drivers: the PCI functions of the probe and
 * error paths (nothing probes in the harness: a call is a test failure),
 * and the platform firmware's ACPI tables (none here).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define MT76T_STUB(name)                                                 \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}

MT76T_STUB(wl_pci_set_master)
MT76T_STUB(pcim_iomap_table)
MT76T_STUB(devm_request_threaded_irq)
MT76T_STUB(devm_free_irq)
MT76T_STUB(wl_pci_free_irq_vectors)
MT76T_STUB(pcim_enable_device)
MT76T_STUB(pci_read_config_word)
MT76T_STUB(pcim_iomap_regions)
MT76T_STUB(pcie_capability_read_word)
MT76T_STUB(wl_pci_alloc_irq_vectors)
MT76T_STUB(pci_read_config_dword)
MT76T_STUB(wl_pci_get_device)
MT76T_STUB(pci_write_config_word)
MT76T_STUB(pci_restore_state)
MT76T_STUB(pcie_capability_clear_and_set_word)
MT76T_STUB(wl_pci_enable_device)
MT76T_STUB(wl_pci_disable_device)
MT76T_STUB(pci_save_state)
MT76T_STUB(pcim_iomap_region)

/* No ACPI namespace: every lookup fails (AE_NOT_FOUND). */
unsigned int acpi_get_handle(void *parent, const char *path, void **ret);
unsigned int acpi_get_handle(void *parent, const char *path, void **ret)
{
	(void)parent;
	(void)path;
	if (ret)
		*ret = (void *)0;
	return 0x0005;
}

unsigned int acpi_evaluate_object(void *h, const char *path, void *args,
				  void *ret);
unsigned int acpi_evaluate_object(void *h, const char *path, void *args,
				  void *ret)
{
	(void)h;
	(void)path;
	(void)args;
	(void)ret;
	return 0x0005;
}
