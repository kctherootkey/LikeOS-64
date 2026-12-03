/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the
 * functions of the PCIe transport, the op modes and the PCI layer that the
 * tested files call but the tests never reach.  Each one fails the
 * test when it is called.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
void test_bug(const char *cond, const char *file, int line, const char *func);

#define IWLT_STUB(name)                                                  \
	void name(void);                                                 \
	void name(void)                                                  \
	{                                                                \
		test_bug("unexpected call of " #name, __FILE__, __LINE__, \
			 __func__);                                      \
	}

IWLT_STUB(iwl_bios_print_ppag)
IWLT_STUB(iwl_fw_dbg_ini_collect)
IWLT_STUB(iwl_opmodes_init)
IWLT_STUB(iwl_pcie_freeze_txq_timer)
IWLT_STUB(iwl_pcie_gen1_2_activate_nic)
IWLT_STUB(iwl_pcie_gen1_2_op_mode_enter)
IWLT_STUB(iwl_pcie_gen1_2_remove)
IWLT_STUB(iwl_pcie_reclaim)
IWLT_STUB(iwl_pcie_set_q_ptrs)
IWLT_STUB(iwl_pci_gen1_2_probe)
IWLT_STUB(iwl_read32)
/* pci_assign_resource() is a compat function now; the probe that
 * calls it never runs here */
IWLT_STUB(wl_pci_assign_resource)
IWLT_STUB(iwl_trans_pcie_copy_imr)
IWLT_STUB(iwl_trans_pcie_ctx_info_v2_load_pnvm)
IWLT_STUB(iwl_trans_pcie_ctx_info_v2_load_reduce_power)
IWLT_STUB(iwl_trans_pcie_ctx_info_v2_set_pnvm)
IWLT_STUB(iwl_trans_pcie_ctx_info_v2_set_reduce_power)
IWLT_STUB(iwl_trans_pcie_d3_resume)
IWLT_STUB(iwl_trans_pcie_d3_suspend)
IWLT_STUB(iwl_trans_pcie_dump_data)
IWLT_STUB(iwl_trans_pcie_fw_alive)
IWLT_STUB(iwl_trans_pcie_gen2_fw_alive)
IWLT_STUB(iwl_trans_pcie_gen2_op_mode_leave)
IWLT_STUB(iwl_trans_pcie_gen2_start_fw)
IWLT_STUB(iwl_trans_pcie_gen2_stop_device)
IWLT_STUB(iwl_trans_pcie_grab_nic_access)
IWLT_STUB(iwl_trans_pcie_op_mode_leave)
IWLT_STUB(iwl_trans_pcie_read32)
IWLT_STUB(iwl_trans_pcie_read_config32)
IWLT_STUB(iwl_trans_pcie_read_mem)
IWLT_STUB(iwl_trans_pcie_read_mem_no_grab)
IWLT_STUB(iwl_trans_pcie_read_prph)
IWLT_STUB(iwl_trans_pcie_release_nic_access)
IWLT_STUB(iwl_trans_pcie_resched_with_nic_access)
IWLT_STUB(iwl_trans_pcie_reset)
IWLT_STUB(iwl_trans_pcie_rxq_dma_data)
IWLT_STUB(iwl_trans_pcie_send_hcmd)
IWLT_STUB(iwl_trans_pcie_set_bits_mask)
IWLT_STUB(iwl_trans_pcie_start_fw)
IWLT_STUB(iwl_trans_pcie_start_hw)
IWLT_STUB(iwl_trans_pcie_stop_device)
IWLT_STUB(iwl_trans_pcie_sw_reset)
IWLT_STUB(iwl_trans_pcie_sync_nmi)
IWLT_STUB(iwl_trans_pcie_tx)
IWLT_STUB(iwl_trans_pcie_txq_disable)
IWLT_STUB(iwl_trans_pcie_txq_enable)
IWLT_STUB(iwl_trans_pcie_txq_set_shared_mode)
IWLT_STUB(iwl_trans_pcie_wait_txq_empty)
IWLT_STUB(iwl_trans_pcie_wait_txqs_empty)
IWLT_STUB(iwl_trans_pcie_write32)
IWLT_STUB(iwl_trans_pcie_write8)
IWLT_STUB(iwl_trans_pcie_write_prph)
IWLT_STUB(iwl_trans_pci_interrupts)
IWLT_STUB(iwl_txq_dyn_alloc)
IWLT_STUB(iwl_txq_dyn_free)
IWLT_STUB(iwl_txq_gen2_tx)
IWLT_STUB(iwl_write32)
IWLT_STUB(iwl_write_prph_delay)
IWLT_STUB(pcim_enable_device)
IWLT_STUB(pcim_iomap)
IWLT_STUB(pci_read_config_dword)
IWLT_STUB(wl_pci_register_driver)
IWLT_STUB(wl_pci_set_master)
IWLT_STUB(wl_pci_unregister_driver)

/* A register read the NVM parser logs (the OTP version): reads as 0. */
unsigned int iwl_read_prph(void *trans, unsigned int ofs);
unsigned int iwl_read_prph(void *trans, unsigned int ofs)
{
	(void)trans;
	(void)ofs;
	return 0;
}
