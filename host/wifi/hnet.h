/* Host harness of the wireless core: the fakes of host/wifi/hnet.c.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_HNET_H
#define HOST_WIFI_HNET_H

#include <kernel/uapi/types.h>

struct vfs_file;

/* netlink: user sockets (port ids) */
uint32_t hn_open(int capable);
void hn_close(uint32_t portid);
void hn_join(uint32_t portid, uint32_t group);
/* A request batch: run through the protocol now (dumps to the end). */
int hn_send(uint32_t portid, const void *buf, uint32_t len);
/* One queued skb (possibly several messages): its length, -EAGAIN. */
int hn_recv(uint32_t portid, void *buf, uint32_t len);
int hn_pending(uint32_t portid);
void hn_drain(uint32_t portid);
extern int hn_dump_batches;

/* the net device registry */
extern int hn_up_calls, hn_down_calls;
/* NAPI contexts on their device's list (the groups' netif_napi_add
 * stand-ins link them; netif_napi_del and free_netdev are hnet.c's) */
struct napi_struct;
struct net_device;
void hn_napi_link(struct net_device *dev, struct napi_struct *n);
/* the device's IPv4 addresses (host byte order) become `addrs': the
 * address listeners hear of each one that goes and comes */
void hn_set_inet_addrs(struct net_device *dev, const uint32_t *addrs, int n);
extern unsigned int hn_napi_deleted;

/* devfs */
extern int hn_capable;
struct vfs_file *hn_dev_open(const char *path);
void hn_dev_close(struct vfs_file *f);
long hn_dev_read(struct vfs_file *f, void *buf, long n, int nonblock);
long hn_dev_write(struct vfs_file *f, const void *buf, long n);
long hn_dev_ioctl(struct vfs_file *f, unsigned long req, void *arg);
short hn_dev_poll(struct vfs_file *f, short events);

#endif
