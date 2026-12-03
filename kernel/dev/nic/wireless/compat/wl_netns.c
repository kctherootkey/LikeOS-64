/* LikeOS wireless compat layer -- network namespaces: there is exactly
 * one, so "per-namespace" driver data is one zeroed area per registered
 * pernet_operations, found by the id the registration hands out
 * (net_generic(net, id) -> wl_net_generic(id)).  The init hook runs once at
 * registration, the exit hook at unregistration.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/net-net_namespace.h>
#include <wl/net-netns-generic.h>

#define WL_NETNS_MAX 8

static DEFINE_MUTEX(wl_netns_lock);
static void *wl_netns_data[WL_NETNS_MAX];
static struct pernet_operations *wl_netns_ops[WL_NETNS_MAX];

void *wl_net_generic(unsigned int id)
{
	/* ids start at 1: 0 is "never registered" */
	if (WARN_ON_ONCE(id == 0 || id > WL_NETNS_MAX))
		return NULL;
	return READ_ONCE(wl_netns_data[id - 1]);
}

int register_pernet_device(struct pernet_operations *ops)
{
	void *data = NULL;
	int slot = -1, rc;

	might_sleep();
	if (ops->size) {
		data = kzalloc(ops->size, GFP_KERNEL);
		if (!data)
			return -ENOMEM;
	}
	mutex_lock(&wl_netns_lock);
	for (int i = 0; i < WL_NETNS_MAX; i++) {
		if (!wl_netns_ops[i]) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		mutex_unlock(&wl_netns_lock);
		kfree(data);
		return -ENOSPC;
	}
	wl_netns_ops[slot] = ops;
	WRITE_ONCE(wl_netns_data[slot], data);
	if (ops->id)
		*ops->id = (unsigned int)slot + 1;
	mutex_unlock(&wl_netns_lock);
	rc = ops->init ? ops->init(NULL) : 0;
	if (rc) {
		mutex_lock(&wl_netns_lock);
		wl_netns_ops[slot] = NULL;
		WRITE_ONCE(wl_netns_data[slot], NULL);
		mutex_unlock(&wl_netns_lock);
		kfree(data);
	}
	return rc;
}

void unregister_pernet_device(struct pernet_operations *ops)
{
	int slot = -1;
	void *data;

	might_sleep();
	mutex_lock(&wl_netns_lock);
	for (int i = 0; i < WL_NETNS_MAX; i++)
		if (wl_netns_ops[i] == ops)
			slot = i;
	mutex_unlock(&wl_netns_lock);
	if (slot < 0)
		return;
	if (ops->exit)
		ops->exit(NULL);
	mutex_lock(&wl_netns_lock);
	data = wl_netns_data[slot];
	WRITE_ONCE(wl_netns_data[slot], NULL);
	wl_netns_ops[slot] = NULL;
	mutex_unlock(&wl_netns_lock);
	kfree(data);
}
