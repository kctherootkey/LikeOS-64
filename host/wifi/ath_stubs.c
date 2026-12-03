/* Host test of the Qualcomm Atheros drivers: the PCI functions of the
 * probe and error paths (nothing probes in the harness: a call is a test
 * failure), the platform firmware's ACPI tables (none here) and the
 * SMBIOS walk.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define ATHT_STUB(name)                                                  \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}

ATHT_STUB(wl_pci_set_master)
ATHT_STUB(pcim_iomap_table)
ATHT_STUB(pci_read_config_byte)
ATHT_STUB(pci_write_config_byte)
ATHT_STUB(pci_read_config_word)
ATHT_STUB(pci_write_config_word)
ATHT_STUB(pci_read_config_dword)
ATHT_STUB(pci_write_config_dword)
ATHT_STUB(wl_pci_enable_device)
ATHT_STUB(wl_pci_disable_device)
ATHT_STUB(devm_free_irq)
ATHT_STUB(devm_request_threaded_irq)
ATHT_STUB(pcie_capability_clear_and_set_word)
ATHT_STUB(pcie_capability_read_word)
ATHT_STUB(pci_enable_wake)
ATHT_STUB(pci_find_ext_capability)
ATHT_STUB(pci_resource_len)
ATHT_STUB(pci_set_power_state)
ATHT_STUB(wl_pci_alloc_irq_vectors)
ATHT_STUB(wl_pci_free_irq_vectors)
ATHT_STUB(wl_pci_iomap)
ATHT_STUB(wl_pci_iounmap)
ATHT_STUB(pci_disable_link_state)
ATHT_STUB(pcim_enable_device)
ATHT_STUB(pcim_iomap_regions)
ATHT_STUB(wl_pci_disable_msi)
ATHT_STUB(wl_pci_enable_msi)

/* ath5k requests its interrupt line in its probe: the handler is kept
 * for the card model of the test (ath_t_5kc.c) to call. */
static struct {
	int irq;
	void *handler;
	void *dev;
} g_irqs[4];

int wl_request_threaded_irq(int irq, void *handler, void *thread_fn,
			    unsigned long flags, const char *name, void *dev);
int wl_request_threaded_irq(int irq, void *handler, void *thread_fn,
			    unsigned long flags, const char *name, void *dev)
{
	(void)flags;
	(void)name;
	if (thread_fn)
		test_bug("threaded interrupt requested", __FILE__, __LINE__,
			 __func__);
	for (int i = 0; i < 4; i++) {
		if (g_irqs[i].handler)
			continue;
		g_irqs[i].irq = irq;
		g_irqs[i].handler = handler;
		g_irqs[i].dev = dev;
		return 0;
	}
	return -16; /* -EBUSY */
}

const char *wl_free_irq(int irq, void *dev);
const char *wl_free_irq(int irq, void *dev)
{
	for (int i = 0; i < 4; i++)
		if (g_irqs[i].handler && g_irqs[i].irq == irq &&
		    g_irqs[i].dev == dev) {
			g_irqs[i].handler = (void *)0;
			return "";
		}
	return (void *)0;
}

/* The interrupt line masked by the driver (disable_irq nests). */
static int g_irq_depth;

void wl_disable_irq(int irq);
void wl_disable_irq(int irq)
{
	(void)irq;
	g_irq_depth++;
}

void wl_disable_irq_nosync(int irq);
void wl_disable_irq_nosync(int irq)
{
	wl_disable_irq(irq);
}

void wl_enable_irq(int irq);
void wl_enable_irq(int irq)
{
	(void)irq;
	if (g_irq_depth > 0)
		g_irq_depth--;
}

/* Whether a card model may raise the interrupt now. */
int atht_irq_enabled(void);
int atht_irq_enabled(void)
{
	return g_irq_depth == 0;
}

/* The handler a device registered (NULL: none). */
void *atht_irq_handler(void *dev);
void *atht_irq_handler(void *dev)
{
	for (int i = 0; i < 4; i++)
		if (g_irqs[i].handler && g_irqs[i].dev == dev)
			return g_irqs[i].handler;
	return (void *)0;
}

/* No other interrupt is requested here. */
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

/* The SMBIOS structure walk: the structures a test set (ath10k's board
 * data variant, type 0xf8), else none. */
struct dmi_header;
const void *const *atht_dmi_structs;
int dmi_walk(void (*decode)(const struct dmi_header *hdr, void *priv),
	     void *priv);
int dmi_walk(void (*decode)(const struct dmi_header *hdr, void *priv),
	     void *priv)
{
	if (!atht_dmi_structs)
		return -6;
	for (const void *const *s = atht_dmi_structs; *s; s++)
		decode((const struct dmi_header *)*s, priv);
	return 0;
}
