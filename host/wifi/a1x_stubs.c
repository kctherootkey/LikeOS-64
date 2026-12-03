/* Host test of the Qualcomm Wi-Fi 6/6E/7 drivers: the PCI, interrupt and
 * MMIO functions of the probe paths (nothing probes in the harness: a call
 * is a test failure), the firmware tables (no SMBIOS, no ACPI here).  The
 * interrupt functions are a1x_irq.c's recording table.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define A1XT_STUB(name)                                                  \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}

A1XT_STUB(wl_ioremap)
A1XT_STUB(wl_iounmap)
A1XT_STUB(wl_pci_iounmap)
A1XT_STUB(pci_read_config_word)
A1XT_STUB(pci_read_config_dword)
A1XT_STUB(pci_write_config_word)
A1XT_STUB(pcie_capability_clear_and_set_word)
A1XT_STUB(pcie_capability_read_word)
A1XT_STUB(pci_is_enabled)
A1XT_STUB(pci_irq_vector)
A1XT_STUB(wl_pci_free_irq_vectors)
A1XT_STUB(wl_pci_disable_device)
A1XT_STUB(irq_get_msi_desc)
A1XT_STUB(pci_resource_len)
A1XT_STUB(wl_cpumask_of)
A1XT_STUB(wl_pci_alloc_irq_vectors)
A1XT_STUB(wl_pci_assign_resource)
A1XT_STUB(wl_pci_enable_device)
A1XT_STUB(wl_pci_iomap)
A1XT_STUB(wl_pci_set_master)

/* No interrupt is ever requested here. */
void wl_synchronize_irq(unsigned int irq);
void wl_synchronize_irq(unsigned int irq)
{
	(void)irq;
}

/* No SMBIOS: no quirk matches, no structures. */
const void *dmi_first_match(const void *list);
const void *dmi_first_match(const void *list)
{
	(void)list;
	return (void *)0;
}

struct dmi_header;
int dmi_walk(void (*decode)(const struct dmi_header *hdr, void *priv),
	     void *priv);
int dmi_walk(void (*decode)(const struct dmi_header *hdr, void *priv),
	     void *priv)
{
	(void)decode;
	(void)priv;
	return -6;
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
