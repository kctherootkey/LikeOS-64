/* Host test of the older PCI/PCIe drivers: what rt61pci (Ralink RT2561/
 * RT2561S/RT2661) offers lg_t_rt2x.c -- its ops, firmware check, EEPROM
 * decoding and receive descriptor parser are static in rt61pci.c, which
 * this unit includes (the kernel build compiles it as it is).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "rt61pci.c"

const struct rt2x00_ops *lgt_rt61_ops(void);
const struct rt2x00_ops *lgt_rt61_ops(void)
{
	return &rt61pci_ops;
}

/* The EEPROM decoding (RF chip, antennas, LEDs, frequency offset) and the
 * band/channel set-up from whatever the EEPROM holds; 0 or the error. */
int lgt_rt61_decode_eeprom(struct rt2x00_dev *rt2x00dev);
int lgt_rt61_decode_eeprom(struct rt2x00_dev *rt2x00dev)
{
	int rc = rt61pci_init_eeprom(rt2x00dev);

	if (rc)
		return rc;
	return rt61pci_probe_hw_mode(rt2x00dev);
}

unsigned int lgt_rt61_eeprom_size(void);
unsigned int lgt_rt61_eeprom_size(void)
{
	return EEPROM_SIZE;
}

/* The receive descriptor parser over a hostile descriptor (entry's
 * desc) and frame. */
void lgt_rt61_fill_rxdone(struct queue_entry *entry,
			  struct rxdone_entry_desc *rxdesc);
void lgt_rt61_fill_rxdone(struct queue_entry *entry,
			  struct rxdone_entry_desc *rxdesc)
{
	rt61pci_fill_rxdone(entry, rxdesc);
}
