/* Host test of the older PCI/PCIe drivers (host/test-wifi.sh legacy): the
 * PCI functions the probe paths use, on a fake configuration space (the
 * drivers' devices are built by the tests, no PCI core probes them), and
 * the platform firmware's tables (none here).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "lg_test.h"

typedef struct pci_device pci_device_t;

static unsigned char g_cfg[4096];

void lgt_pci_cfg_reset(unsigned char revision)
{
	for (unsigned int i = 0; i < sizeof(g_cfg); i++)
		g_cfg[i] = 0;
	g_cfg[0x08] = revision;
}

static int cfg_ok(int where, int n)
{
	return where >= 0 && where + n <= (int)sizeof(g_cfg);
}

int pci_read_config_byte(const pci_device_t *d, int where, unsigned char *v);
int pci_read_config_byte(const pci_device_t *d, int where, unsigned char *v)
{
	(void)d;
	*v = cfg_ok(where, 1) ? g_cfg[where] : 0xff;
	return 0;
}

int pci_read_config_word(const pci_device_t *d, int where, unsigned short *v);
int pci_read_config_word(const pci_device_t *d, int where, unsigned short *v)
{
	(void)d;
	*v = cfg_ok(where, 2) ? (unsigned short)(g_cfg[where] |
						  g_cfg[where + 1] << 8) : 0xffff;
	return 0;
}

int pci_read_config_dword(const pci_device_t *d, int where, unsigned int *v);
int pci_read_config_dword(const pci_device_t *d, int where, unsigned int *v)
{
	(void)d;
	*v = cfg_ok(where, 4) ? (unsigned int)g_cfg[where] |
				 (unsigned int)g_cfg[where + 1] << 8 |
				 (unsigned int)g_cfg[where + 2] << 16 |
				 (unsigned int)g_cfg[where + 3] << 24 :
				0xffffffffu;
	return 0;
}

int pci_write_config_byte(const pci_device_t *d, int where, unsigned char v);
int pci_write_config_byte(const pci_device_t *d, int where, unsigned char v)
{
	(void)d;
	if (cfg_ok(where, 1))
		g_cfg[where] = v;
	return 0;
}

int pci_write_config_word(const pci_device_t *d, int where, unsigned short v);
int pci_write_config_word(const pci_device_t *d, int where, unsigned short v)
{
	(void)d;
	if (cfg_ok(where, 2)) {
		g_cfg[where] = (unsigned char)v;
		g_cfg[where + 1] = (unsigned char)(v >> 8);
	}
	return 0;
}

int pci_write_config_dword(const pci_device_t *d, int where, unsigned int v);
int pci_write_config_dword(const pci_device_t *d, int where, unsigned int v)
{
	(void)d;
	if (cfg_ok(where, 4))
		for (int i = 0; i < 4; i++)
			g_cfg[where + i] = (unsigned char)(v >> (8 * i));
	return 0;
}

/* No SMBIOS: no quirk matches. */
const void *dmi_first_match(const void *list);
const void *dmi_first_match(const void *list)
{
	(void)list;
	return (void *)0;
}

int dmi_check_system(const void *list);
int dmi_check_system(const void *list)
{
	(void)list;
	return 0;
}

/* No interrupt is ever requested here. */
void wl_synchronize_irq(unsigned int irq);
void wl_synchronize_irq(unsigned int irq)
{
	(void)irq;
}

/* Nothing probes through the PCI core here: these are never called by
 * the tests (a call is a test failure)... */

#define LGT_STUB(name)                                                   \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}
LGT_STUB(wl_pci_disable_device)
LGT_STUB(wl_iounmap)
LGT_STUB(wl_ioremap)
LGT_STUB(wl_pci_iounmap)
LGT_STUB(wl_pci_set_master)
LGT_STUB(wl_pci_iomap)
LGT_STUB(wl_pci_enable_device)
LGT_STUB(wl_pci_disable_msi)
LGT_STUB(pci_resource_start)
LGT_STUB(wl_pci_resource_flags)
LGT_STUB(wl_pci_enable_msi)
LGT_STUB(pci_resource_len)
LGT_STUB(pcie_set_readrq)

/* ...and these are, with no hardware behind them. */
int wl_request_threaded_irq(int irq, void *handler, void *thread_fn,
			    unsigned long flags, const char *name, void *dev);
int wl_request_threaded_irq(int irq, void *handler, void *thread_fn,
			    unsigned long flags, const char *name, void *dev)
{
	(void)irq;
	(void)handler;
	(void)thread_fn;
	(void)flags;
	(void)name;
	(void)dev;
	return 0;
}

void wl_free_irq(unsigned int irq, void *dev);
void wl_free_irq(unsigned int irq, void *dev)
{
	(void)irq;
	(void)dev;
}

int pcie_capability_read_word(void *dev, int pos, unsigned short *val);
int pcie_capability_read_word(void *dev, int pos, unsigned short *val)
{
	(void)dev;
	(void)pos;
	*val = 0;
	return 0;
}

int pcie_capability_clear_and_set_word(void *dev, int pos,
				       unsigned short clear, unsigned short set);
int pcie_capability_clear_and_set_word(void *dev, int pos,
				       unsigned short clear, unsigned short set)
{
	(void)dev;
	(void)pos;
	(void)clear;
	(void)set;
	return 0;
}

int pci_find_capability(void *dev, int cap);
int pci_find_capability(void *dev, int cap)
{
	(void)dev;
	(void)cap;
	return 0;
}

const void *pci_match_id(const void *ids, void *dev);
const void *pci_match_id(const void *ids, void *dev)
{
	(void)ids;
	(void)dev;
	return (void *)0;
}
