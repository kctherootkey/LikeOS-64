/* Host test of the MediaTek drivers: mt76x0e (MT7610E, MT7630E, MT7650E)
 * and mt76x2e (MT7612E, MT7602E, MT7662E) -- PCI tables, firmware names,
 * the firmware loaders over the real images and mutated ones
 * (host/test-wifi.sh mt76).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "mt76x02.h"
#include "mt76x02_mcu.h"
#include "mt76x0/mt76x0.h"
#include "mt76x0/mcu.h"
#include "mt76_test.h"

/* mt76x2's own entry points (its header cannot share this file) */
int mt76x2_mcu_init(struct mt76x02_dev *dev);
#define MT7662_FIRMWARE "mt7662.bin"
#define MT7662_ROM_PATCH "mt7662_rom_patch.bin"

int wl_init_mt76x0e_driver(void);
int wl_init_mt76pci_driver(void);

void mt76x02t_tables(void)
{
	const struct wl_pci_driver *drv;
	const struct pci_device_id *id;
	int n = 0;

	drv = mt76t_pci_driver(wl_init_mt76x0e_driver);
	for (id = drv->id_table; id->vendor; id++)
		n++;
	T_EQ(n, 3);
	T_ASSERT(mt76t_fw_listed(MT7610E_FIRMWARE));
	T_ASSERT(mt76t_fw_listed(MT7650E_FIRMWARE));
	drv = mt76t_pci_driver(wl_init_mt76pci_driver);
	n = 0;
	for (id = drv->id_table; id->vendor; id++)
		n++;
	T_EQ(n, 3);
	T_ASSERT(mt76t_fw_listed(MT7662_FIRMWARE));
	T_ASSERT(mt76t_fw_listed(MT7662_ROM_PATCH));
}

/* The MCU: semaphores free, firmware running, ROM patch applied. */
static unsigned int x02_rr(unsigned int addr, unsigned int val)
{
	if (addr == MT_MCU_SEMAPHORE_00 || addr == MT_MCU_SEMAPHORE_03 ||
	    addr == MT_MCU_COM_REG0)
		return val | 0x3;
	if (addr == 0x0708) /* MT_MCU_CLOCK_CTL (mt76x2/mcu.h) */
		return val | 0x1;
	return val;
}

static struct mt76x02_dev *mk_dev(u16 chip, bool rom_applied)
{
	struct mt76_dev *mdev = mt76t_bare_dev(sizeof(struct mt76x02_dev),
					       ((u32)chip << 16) | 0x0201);
	struct mt76x02_dev *dev = container_of(mdev, struct mt76x02_dev, mt76);

	mdev->eeprom.size = 512;
	mdev->eeprom.data = devm_kzalloc(mdev->dev, mdev->eeprom.size,
					 GFP_KERNEL);
	T_ASSERT(mdev->eeprom.data);
	mt76t_rr_hook = x02_rr;
	(void)rom_applied;
	return dev;
}

static int load(u16 chip)
{
	struct mt76x02_dev *dev = mk_dev(chip, false);
	int ret;

	mt76t_copy_bytes = 0;
	mt76t_copy_oob = 0;
	if (chip == 0x7662 || chip == 0x7612 || chip == 0x7602)
		ret = mt76x2_mcu_init(dev);
	else
		ret = mt76x0e_mcu_init(dev);
	T_EQ(mt76t_copy_oob, 0);
	mt76t_rr_hook = NULL;
	mt76t_bare_free(&dev->mt76);
	return ret;
}

static void real(u16 chip, const char *const *files, int n)
{
	unsigned long len[2], total = 0;
	u8 *d[2];
	int i;

	for (i = 0; i < n; i++) {
		d[i] = mt76t_fw_read(files[i], &len[i]);
		T_ASSERT(d[i]);
		mt76t_fw_set(files[i], d[i], len[i]);
		total += len[i];
	}
	T_EQ(load(chip), 0);
	/* the images went into the MCU windows whole (headers aside) */
	T_ASSERT(mt76t_copy_bytes > 0 && mt76t_copy_bytes <= total);
	kprintf("mt76: %04x: %lu B of firmware, %llu B into the MCU\n", chip,
		total, mt76t_copy_bytes);
	for (i = 0; i < n; i++) {
		mt76t_fw_set(files[i], NULL, 0);
		mt76t_fw_free(d[i]);
	}
}

void mt76x02t_fw_real(void)
{
	static const char *const x0a[] = { MT7610E_FIRMWARE };
	static const char *const x0b[] = { MT7650E_FIRMWARE };
	static const char *const x2[] = { MT7662_ROM_PATCH, MT7662_FIRMWARE };

	real(0x7610, x0a, 1);
	real(0x7650, x0b, 1);
	real(0x7662, x2, 2);
	real(0x7612, x2, 2);
}

/* Headers with random sizes, mostly consistent with the file length
 * (as a damaged or hostile image that passes the size check). */
void mt76x02t_fw_fuzz(void)
{
	static u8 img[8192];
	int iters = mt76t_iters(50000) / 5, i, ok = 0;

	for (i = 0; i < iters; i++) {
		static const u16 chips[] = { 0x7610, 0x7650, 0x7662, 0x7612 };
		u16 chip = chips[mt76t_rand() % 4];
		struct mt76x02_fw_header *h = (void *)img;
		u32 ilm = mt76t_rand() % 3000, dlm = mt76t_rand() % 3000;
		int len = (int)(sizeof(*h) + ilm + dlm);

		for (int k = 0; k < len; k += 4)
			put_unaligned_le32(mt76t_rand(), img + k);
		switch (mt76t_rand() % 4) {
		case 0: /* sums that wrap */
			h->ilm_len = cpu_to_le32(0xffffffffu - dlm -
						 (u32)sizeof(*h) + (u32)len + 1);
			h->dlm_len = cpu_to_le32(dlm);
			break;
		case 1: /* random */
			break;
		default:
			h->ilm_len = cpu_to_le32(ilm);
			h->dlm_len = cpu_to_le32(dlm);
			break;
		}
		if (chip == 0x7610 || chip == 0x7650) {
			mt76t_fw_set(chip == 0x7610 ? MT7610E_FIRMWARE :
						      MT7650E_FIRMWARE,
				     img, (unsigned long)len);
		} else {
			mt76t_fw_set(MT7662_FIRMWARE, img, (unsigned long)len);
			mt76t_fw_set(MT7662_ROM_PATCH, img,
				     (unsigned long)(mt76t_rand() % 4000));
		}
		if (!load(chip))
			ok++;
	}
	kprintf("mt76: mt76x0/x2 firmware fuzz: %d images, %d loaded\n",
		iters, ok);
	mt76t_fw_set(MT7610E_FIRMWARE, NULL, 0);
	mt76t_fw_set(MT7650E_FIRMWARE, NULL, 0);
	mt76t_fw_set(MT7662_FIRMWARE, NULL, 0);
	mt76t_fw_set(MT7662_ROM_PATCH, NULL, 0);
}

/* ===========================================================================
 * Hostile receive descriptors (the RXWI of MT76x0/MT76x2 and the frame
 * behind it) through mt76x02_queue_rx_skb, delivered to net80211 by the
 * core (a radio registered without chip bring-up: the receive path
 * reads no chip register)
 * ======================================================================== */

static void rx_fuzz_one(u16 chip)
{
	int iters = mt76t_iters(100000), i, w0, warns, passed = 0;
	struct mt76x02_dev *dev = mk_dev(chip, true);
	struct mt76_dev *mdev = &dev->mt76;
	int rl = (int)sizeof(struct mt76x02_rxwi);
	struct net_device *ndev;
	u8 b[2048];

	mt76t_rr_hook = NULL;
	mt76t_fake_queues(mdev);
	mdev->phy.cap.has_2ghz = true;
	mdev->phy.cap.has_5ghz = true;
	mdev->phy.antenna_mask = chip == 0x7610 ? 1 : 3;
	mdev->phy.chainmask = chip == 0x7610 ? 0x101 : 0x202;
	eth_random_addr(mdev->phy.macaddr);
	T_EQ(mt76_register_device(mdev, true, mt76_rates,
				  ARRAY_SIZE(mt76_rates)), 0);
	T_ASSERT(mdev->phy.chandef.chan);
	/* interface up (the test driver's start), then the radio runs */
	ndev = mt76t_first_netdev(mdev->hw);
	T_ASSERT(ndev);
	rtnl_lock();
	T_EQ(dev_change_flags(ndev, IFF_UP), 0);
	rtnl_unlock();
	set_bit(MT76_STATE_RUNNING, &mdev->phy.state);

	w0 = g_test_warnings;
	for (i = 0; i < iters; i++) {
		int len = (int)(mt76t_rand() % 2048);
		enum mt76_rxq_id q = mt76t_rand() % 16 ? MT_RXQ_MAIN :
							  MT_RXQ_MCU;
		struct mt76x02_rxwi *rxwi = (void *)b;
		struct sk_buff *skb;

		for (int k = 0; k < (int)sizeof(b); k += 4)
			put_unaligned_le32(mt76t_rand(), b + k);
		if (mt76t_rand() % 4) {
			/* an MPDU length near the buffer's, a plausible
			 * header, no WCID (no station) mostly */
			u32 ctl = le32_to_cpu(rxwi->ctl) & ~MT_RXWI_CTL_MPDU_LEN;
			int mpdu = len - rl + (int)(mt76t_rand() % 16) - 8;

			ctl |= FIELD_PREP(MT_RXWI_CTL_MPDU_LEN,
					  (u32)(mpdu < 0 ? 0 : mpdu));
			if (mt76t_rand() % 2)
				ctl |= MT_RXWI_CTL_WCID;
			rxwi->ctl = cpu_to_le32(ctl);
			b[rl] = (u8)(mt76t_rand() % 2 ? 0x80 : 0x88);
			b[rl + 1] = (u8)(mt76t_rand() % 4);
		}
		if (mt76t_rand() % 8 == 0)
			len = (int)(mt76t_rand() % (rl + 32));
		if (mt76t_rand() % 2)
			mdev->phy.chandef.chan =
				mt76t_rand() % 2 ?
				&mdev->phy.sband_2g.sband.channels[0] :
				&mdev->phy.sband_5g.sband.channels[0];
		skb = mt76t_rx_buffer(b, len);
		local_bh_disable();
		mt76x02_queue_rx_skb(mdev, q, skb, NULL);
		passed += skb_queue_len(&mdev->rx_skb[MT_RXQ_MAIN]);
		mt76_rx_poll_complete(mdev, MT_RXQ_MAIN, NULL);
		local_bh_enable();
		if (i % 64 == 0)
			skb_queue_purge(&mdev->mcu.res_q);
	}
	skb_queue_purge(&mdev->mcu.res_q);
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	kprintf("mt76: %04x RX fuzz: %d descriptors, %d to net80211, %d "
		"warnings\n", chip, iters, passed, warns);
	T_ASSERT(passed > 0);
	rtnl_lock();
	dev_change_flags(ndev, 0);
	rtnl_unlock();
	clear_bit(MT76_STATE_RUNNING, &mdev->phy.state);
	mt76_unregister_device(mdev);
	mt76t_bare_free(mdev);
}

void mt76x02t_rx_fuzz(void)
{
	rx_fuzz_one(0x7610);
	rx_fuzz_one(0x7612);
}
