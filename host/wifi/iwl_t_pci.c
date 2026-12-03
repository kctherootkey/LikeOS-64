/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the PCI
 * device table and device information lookup of
 * kernel/dev/nic/wireless/iwlwifi/pcie/drv.c, compiled in this unit so the
 * test reaches the file-local tables.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/iwlwifi/pcie/drv.c"
#include "iwl_test.h"

int iwlt_pci_ids(void)
{
	return (int)ARRAY_SIZE(iwl_hw_card_ids) - 1; /* without the end */
}

int iwlt_pci_id(int i, unsigned short *device, unsigned short *subdevice,
		const struct iwl_mac_cfg **mac)
{
	const struct pci_device_id *id;

	if (i < 0 || i >= iwlt_pci_ids())
		return -1;
	id = &iwl_hw_card_ids[i];
	*device = (unsigned short)id->device;
	*subdevice = (unsigned short)id->subdevice;
	*mac = (const struct iwl_mac_cfg *)id->driver_data;
	return (int)id->vendor;
}

const struct iwl_mac_cfg *iwlt_pci_mac_cfg(unsigned short device,
					   unsigned short subdevice)
{
	for (int i = 0; i < iwlt_pci_ids(); i++) {
		const struct pci_device_id *id = &iwl_hw_card_ids[i];

		if (id->vendor != PCI_VENDOR_ID_INTEL || id->device != device)
			continue;
		if (id->subdevice != PCI_ANY_ID && id->subdevice != subdevice)
			continue;
		return (const struct iwl_mac_cfg *)id->driver_data;
	}
	return NULL;
}

const struct iwl_dev_info *iwlt_dev_info(const struct iwl_mac_cfg *mac,
					 unsigned short device,
					 unsigned short subdevice,
					 unsigned int rf_id)
{
	return iwl_pci_find_dev_info(device, subdevice,
				     CSR_HW_RFID_TYPE(rf_id),
				     CSR_HW_RFID_IS_CDB(rf_id),
				     IWL_SUBDEVICE_RF_ID(subdevice),
				     IWL_SUBDEVICE_BW_LIM(subdevice),
				     !mac->integrated);
}

int iwlt_dev_infos(void)
{
	return (int)ARRAY_SIZE(iwl_dev_info_table);
}

const struct iwl_dev_info *iwlt_dev_info_at(int i)
{
	if (i < 0 || i >= iwlt_dev_infos())
		return NULL;
	return &iwl_dev_info_table[i];
}
