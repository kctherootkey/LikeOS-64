/* Host test of the Broadcom full-MAC driver: what the driver calls beyond
 * the wireless core's harness (hnet.c).  The network core's queue/carrier state and the
 * receive hand-off are kept per device (frames are counted and freed: the
 * driver itself counts them on the device); the PCI function, interrupt and
 * MMIO calls belong to the probe path, which the simulated dongle replaces
 * -- reaching one of them is a test bug.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

void test_bug(const char *cond, const char *file, int line, const char *func);
#define UNREACHED() test_bug("probe-path call", __FILE__, __LINE__, __func__)

#define T_NDEV 64
static struct {
	const net_device_t *dev;
	int carrier, stopped;
} g_ns[T_NDEV];
static spinlock_t g_ns_lock = SPINLOCK_INIT("t_ns");

static int ns_slot(const net_device_t *dev)
{
	int free = -1;

	for (int i = 0; i < T_NDEV; i++) {
		if (g_ns[i].dev == dev)
			return i;
		if (!g_ns[i].dev && free < 0)
			free = i;
	}
	if (free >= 0)
		g_ns[free].dev = dev;
	return free;
}

static void ns_set(const net_device_t *dev, int carrier, int stopped)
{
	unsigned long f;
	int i;

	spin_lock_irqsave(&g_ns_lock, f);
	i = ns_slot(dev);
	if (i >= 0) {
		if (carrier >= 0)
			g_ns[i].carrier = carrier;
		if (stopped >= 0)
			g_ns[i].stopped = stopped;
	}
	spin_unlock_irqrestore(&g_ns_lock, f);
}

static int ns_get(const net_device_t *dev, int which)
{
	unsigned long f;
	int i, v = 0;

	spin_lock_irqsave(&g_ns_lock, f);
	i = ns_slot(dev);
	if (i >= 0)
		v = which ? g_ns[i].stopped : g_ns[i].carrier;
	spin_unlock_irqrestore(&g_ns_lock, f);
	return v;
}

void netif_carrier_on(net_device_t *dev)
{
	ns_set(dev, 1, -1);
}

void netif_carrier_off(net_device_t *dev)
{
	ns_set(dev, 0, -1);
}

int netif_carrier_ok(const net_device_t *dev)
{
	return ns_get(dev, 0);
}

void netif_stop_queue(net_device_t *dev)
{
	ns_set(dev, -1, 1);
}

void netif_wake_queue(net_device_t *dev)
{
	ns_set(dev, -1, 0);
}

int netif_queue_stopped(const net_device_t *dev)
{
	return ns_get(dev, 1);
}

/* The core's receive entry: the frame must start at its Ethernet header
 * (wl_netif_rx pushed a pulled header back) and carry the host-order
 * protocol. */
unsigned long brcmft_rx_frames, brcmft_rx_bad;
int (netif_rx)(sk_buff_t *skb)
{
	if (skb->len < ETH_HLEN ||
	    skb->protocol != (((u16)skb->data[12] << 8) | skb->data[13]))
		brcmft_rx_bad++;
	else
		brcmft_rx_frames++;
	kfree_skb(skb);
	return NET_RX_SUCCESS;
}

void ether_setup(net_device_t *dev)
{
	dev->type = ARPHRD_ETHER;
	dev->mtu = 1500;
	memset(dev->broadcast, 0xff, ETH_ALEN);
}

/* ---- the probe path (not reached) ---- */
void device_release_driver(struct device *dev)
{
	(void)dev;
	UNREACHED();
}

const struct pci_device_id *(pci_match_id)(const struct pci_device_id *ids,
					 const pci_device_t *dev)
{
	(void)ids;
	(void)dev;
	UNREACHED();
	return NULL;
}

int (pci_read_config_word)(const pci_device_t *dev, int where, uint16_t *val)
{
	(void)dev;
	(void)where;
	*val = 0xffff;
	UNREACHED();
	return -ENODEV;
}

int (pci_read_config_dword)(const pci_device_t *dev, int where, uint32_t *val)
{
	(void)dev;
	(void)where;
	*val = 0xffffffff;
	UNREACHED();
	return -ENODEV;
}

int (pci_write_config_dword)(const pci_device_t *dev, int where, uint32_t val)
{
	(void)dev;
	(void)where;
	(void)val;
	UNREACHED();
	return -ENODEV;
}

uint64_t (pci_resource_start)(const pci_device_t *dev, int bar)
{
	(void)dev;
	(void)bar;
	UNREACHED();
	return 0;
}

uint64_t (pci_resource_len)(const pci_device_t *dev, int bar)
{
	(void)dev;
	(void)bar;
	UNREACHED();
	return 0;
}

void __iomem *wl_ioremap(phys_addr_t phys, size_t size)
{
	(void)phys;
	(void)size;
	UNREACHED();
	return NULL;
}

void wl_iounmap(volatile void __iomem *addr)
{
	(void)addr;
	UNREACHED();
}

int wl_pci_register_driver(struct wl_pci_driver *drv)
{
	(void)drv;
	UNREACHED();
	return -ENODEV;
}

void wl_pci_unregister_driver(struct wl_pci_driver *drv)
{
	(void)drv;
	UNREACHED();
}

int wl_pci_enable_device(struct pci_dev *pdev)
{
	(void)pdev;
	UNREACHED();
	return -ENODEV;
}

void wl_pci_disable_device(struct pci_dev *pdev)
{
	(void)pdev;
	UNREACHED();
}

void wl_pci_set_master(struct pci_dev *pdev)
{
	(void)pdev;
	UNREACHED();
}

int wl_pci_enable_msi(struct pci_dev *pdev)
{
	(void)pdev;
	UNREACHED();
	return -ENODEV;
}

void wl_pci_disable_msi(struct pci_dev *pdev)
{
	(void)pdev;
	UNREACHED();
}

int wl_request_threaded_irq(int irq, irq_handler_fn_t handler,
			    irq_handler_fn_t thread_fn, unsigned long flags,
			    const char *name, void *dev)
{
	(void)irq;
	(void)handler;
	(void)thread_fn;
	(void)flags;
	(void)name;
	(void)dev;
	UNREACHED();
	return -ENODEV;
}

const char *wl_free_irq(int irq, void *dev_id)
{
	(void)irq;
	(void)dev_id;
	UNREACHED();
	return NULL;
}

void wl_synchronize_irq(int irq)
{
	(void)irq;
	UNREACHED();
}
