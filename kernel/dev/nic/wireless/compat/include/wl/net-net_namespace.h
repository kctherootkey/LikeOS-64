/* LikeOS wireless compat layer -- network namespaces: there is one.  A
 * driver's per-namespace data (net_generic) lives in a static area owned by
 * the pernet operations registered for it; the namespace pointer itself is
 * NULL everywhere (wl/wireless-config.h: init_net, dev_net, read_pnet).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NET_NET_NAMESPACE_H
#define WL_NET_NET_NAMESPACE_H
#include <wl/compat.h>
#include <wl/wireless-config.h>

#define __net_init
#define __net_exit

struct pernet_operations {
	int (*init)(struct net *net);
	void (*exit)(struct net *net);
	unsigned int *id;
	size_t size;
};

/* registers the one namespace: its data area (size bytes, zeroed) and its
 * init hook; 0 or a negative error */
int register_pernet_device(struct pernet_operations *ops);
void unregister_pernet_device(struct pernet_operations *ops);
#define register_pernet_subsys(ops) register_pernet_device(ops)
#define unregister_pernet_subsys(ops) unregister_pernet_device(ops)
static inline struct net *get_net(struct net *net)
{
	return net;
}
static inline void put_net(struct net *net)
{
	(void)net;
}
#define sock_net(sk) ((struct net *)NULL)
/* the one namespace (NULL pointer, see wl/wireless-config.h) */
#define for_each_net(net) for ((net) = NULL; !(net); (net) = (void *)1)
#define for_each_net_rcu(net) for_each_net(net)

#endif /* WL_NET_NET_NAMESPACE_H */
