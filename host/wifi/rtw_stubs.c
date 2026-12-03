/* Host test of the Realtek drivers: the PCI functions of the probe and
 * error paths (nothing probes in the harness: a call is a test failure),
 * and the platform firmware's ACPI tables (none here).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define RTWT_STUB(name)                                                  \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}

RTWT_STUB(wl_pci_set_master)
RTWT_STUB(pcim_iomap_table)
RTWT_STUB(pci_read_config_byte)
RTWT_STUB(pci_write_config_byte)
RTWT_STUB(pci_read_config_word)
RTWT_STUB(pci_write_config_word)
RTWT_STUB(pci_read_config_dword)
RTWT_STUB(pci_write_config_dword)
RTWT_STUB(wl_pci_enable_device)
RTWT_STUB(wl_pci_disable_device)
RTWT_STUB(devm_free_irq)
RTWT_STUB(devm_request_threaded_irq)
RTWT_STUB(pcie_capability_clear_and_set_word)
RTWT_STUB(pcie_capability_read_word)
RTWT_STUB(pci_enable_wake)
RTWT_STUB(pci_find_ext_capability)
RTWT_STUB(pci_resource_len)
RTWT_STUB(pci_set_power_state)
RTWT_STUB(wl_pci_alloc_irq_vectors)
RTWT_STUB(wl_pci_free_irq_vectors)
RTWT_STUB(wl_pci_iomap)
RTWT_STUB(wl_pci_iounmap)

/* No interrupt is ever requested here. */
void wl_synchronize_irq(unsigned int irq);
void wl_synchronize_irq(unsigned int irq)
{
	(void)irq;
}

/* No SMBIOS: no quirk matches. */
const void *dmi_first_match(const void *list);
const void *dmi_first_match(const void *list)
{
	(void)list;
	return (void *)0;
}

int dmi_matches(const void *id);
int dmi_matches(const void *id)
{
	(void)id;
	return 0;
}

/* No ACPI device methods. */
void *wl_acpi_evaluate_dsm(void *handle, const void *guid,
			   unsigned long long rev, unsigned long long func,
			   void *argv4);
void *wl_acpi_evaluate_dsm(void *handle, const void *guid,
			   unsigned long long rev, unsigned long long func,
			   void *argv4)
{
	(void)handle;
	(void)guid;
	(void)rev;
	(void)func;
	(void)argv4;
	return (void *)0;
}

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
