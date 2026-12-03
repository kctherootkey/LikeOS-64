/*
 * netmgrd: client requests (the verbs of <netmgr/proto.h>).
 *
 * Every request is parsed strictly: a tag, a known verb, only the keys
 * that verb takes, each at most once, every value decoded and range-
 * checked.  A change is allowed for root and the user at the console (the
 * same rule as devd, auth.c), decided for every request.  A password is
 * decoded into a buffer that is wiped right after use and never logged.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netmgrd.h"
#include "psk.h"

const char *radio_word(void);

enum verb {
	V_HELLO,
	V_SUBSCRIBE,
	V_STATUS,
	V_NETWORKS,
	V_KNOWN,
	V_SCAN,
	V_CONNECT,
	V_DISCONNECT,
	V_FORGET,
	V_AUTOCONNECT,
	V_PRIORITY,
	V_RADIO,
	V_AIRPLANE,
};

static const struct {
	const char *name;
	int modify;
	const char *keys[7];
} g_verbs[] = {
	[V_HELLO] = { "HELLO", 0, { "version" } },
	[V_SUBSCRIBE] = { "SUBSCRIBE", 0, { NULL } },
	[V_STATUS] = { "STATUS", 0, { NULL } },
	[V_NETWORKS] = { "NETWORKS", 0, { "iface" } },
	[V_KNOWN] = { "KNOWN", 0, { NULL } },
	[V_SCAN] = { "SCAN", 1, { "iface" } },
	[V_CONNECT] = { "CONNECT",
			1,
			{ "ssid", "password", "security", "hidden",
			  "autoconnect", "iface" } },
	[V_DISCONNECT] = { "DISCONNECT", 1, { "iface" } },
	[V_FORGET] = { "FORGET", 1, { "ssid" } },
	[V_AUTOCONNECT] = { "AUTOCONNECT", 1, { "ssid", "on" } },
	[V_PRIORITY] = { "PRIORITY", 1, { "ssid", "value" } },
	[V_RADIO] = { "RADIO", 1, { "on" } },
	[V_AIRPLANE] = { "AIRPLANE", 1, { "on" } },
};

#define NVERBS ((int)(sizeof(g_verbs) / sizeof(g_verbs[0])))

int request_verb(const char *verb, int *needs_modify)
{
	for (int v = 0; v < NVERBS; v++)
		if (!strcmp(verb, g_verbs[v].name)) {
			if (needs_modify)
				*needs_modify = g_verbs[v].modify;
			return v;
		}
	return -1;
}

/* Only the verb's keys, each once. */
static int keys_ok(int v, char *const *tok, int n)
{
	for (int i = 2; i < n; i++) {
		const char *eq = strchr(tok[i], '=');
		size_t kl;
		int found = 0;

		if (!eq || eq == tok[i])
			return 0;
		kl = (size_t)(eq - tok[i]);
		for (int k = 0; k < 7 && g_verbs[v].keys[k]; k++)
			if (strlen(g_verbs[v].keys[k]) == kl &&
			    !memcmp(g_verbs[v].keys[k], tok[i], kl))
				found = 1;
		if (!found)
			return 0;
		for (int j = 2; j < i; j++)
			if (!strncmp(tok[j], tok[i], kl + 1))
				return 0;
	}
	return 1;
}

static void reply_head(struct nmp_msg *m, const char *tag)
{
	nmp_msg_line(m, tag);
	nmp_msg_word(m, "OK");
	nmp_msg_end(m);
}

static void reply_err(struct nmp_msg *m, const char *tag, int err,
		      const char *msg)
{
	m->len = 0;
	m->line_start = 0;
	m->overflow = 0;
	nmp_msg_line(m, tag);
	nmp_msg_word(m, "ERR");
	nmp_msg_word(m, nmp_errname(err));
	nmp_msg_enc(m, msg && *msg ? msg : strerror(err < 0 ? -err : err));
	nmp_msg_end(m);
}

static int get_ssid(char *const *tok, int n, uint8_t *ssid)
{
	const char *v = nmp_find(tok, n, 2, "ssid", NULL);
	uint8_t tmp[33];
	long l;

	if (!v)
		return -1;
	l = nmp_decode(tmp, sizeof(tmp), v);
	if (l < 1 || l > 32)
		return -1;
	memcpy(ssid, tmp, (size_t)l);
	return (int)l;
}

static struct iface *get_wifi(char *const *tok, int n, int *err)
{
	const char *v = nmp_find(tok, n, 2, "iface", NULL);
	char name[17];
	struct iface *i;

	*err = 0;
	if (!v)
		return NULL; /* all of them / the first */
	if (nmp_decode(name, sizeof(name), v) < 1 ||
	    strlen(name) >= sizeof(((struct iface *)0)->name)) {
		*err = -EINVAL;
		return NULL;
	}
	i = iface_by_name(name);
	if (!i || !i->wifi) {
		*err = -ENODEV;
		return NULL;
	}
	return i;
}

/* ---- records --------------------------------------------------------------------------- */

static void kv_mac(struct nmp_msg *m, const char *key, const uint8_t *mac)
{
	char b[18];

	snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1],
		 mac[2], mac[3], mac[4], mac[5]);
	nmp_msg_kv(m, key, b);
}

static void kv_ip(struct nmp_msg *m, const char *key, uint32_t a)
{
	nmp_msg_kv(m, key, a ? ipstr(a) : "");
}

static void iface_record(struct nmp_msg *m, const struct iface *i)
{
	char dns[80] = "";
	uint32_t gw = 0, list[4];
	int nd = 0;

	nmp_msg_line(m, "iface");
	nmp_msg_kv(m, "name", i->name);
	nmp_msg_kv(m, "kind", i->wifi ? "wifi" : "wired");
	nmp_msg_kv(m, "state", nmp_state_name(i->state < 0 ? 0 : i->state));
	nmp_msg_kv_u64(m, "carrier", i->carrier ? 1 : 0);
	nmp_msg_kv_u64(m, "primary", i->primary ? 1 : 0);
	kv_mac(m, "mac", i->mac);
	kv_ip(m, "addr", i->addr);
	kv_ip(m, "mask", i->addr ? i->mask : 0);
	if (i->applied_on) {
		if (i->applied.nroutes) {
			for (int k = 0; k < i->applied.nroutes; k++)
				if (!i->applied.routes[k].mask)
					gw = i->applied.routes[k].gw;
		} else if (i->applied.nrouters) {
			gw = i->applied.routers[0];
		}
		for (int k = 0; k < i->applied.ndns && nd < 4; k++)
			list[nd++] = i->applied.dns[k];
	} else if (i->external) {
		uint32_t kd = 0;

		netcfg_kernel_info(i->name, &kd, &gw);
		if (i->ext_dns)
			list[nd++] = i->ext_dns;
	}
	kv_ip(m, "gw", gw);
	for (int k = 0; k < nd; k++) {
		size_t l = strlen(dns);

		snprintf(dns + l, sizeof(dns) - l, "%s%s", k ? "," : "",
			 ipstr(list[k]));
	}
	nmp_msg_kv(m, "dns", dns);
	nmp_msg_kv_u64(m, "metric", (uint64_t)iface_metric(i));
	nmp_msg_kv(m, "source", i->applied_on ? "dhcp" :
				i->external   ? "kernel" :
						"");
	if (i->applied_on) {
		uint64_t end = dhcp_lease_end(&i->applied), now = now_ms();

		if (end != UINT64_MAX)
			nmp_msg_kv_i64(m, "expires",
				       wall_s() +
					       (int64_t)((end > now ? end - now :
								      0) /
							 1000));
	}
	if (i->wifi) {
		const struct wifi *w = i->wifi;

		if (w->wpa_completed && w->st.ssid_len > 0) {
			nmp_msg_kv_bytes(m, "ssid", w->st.ssid,
					 (size_t)w->st.ssid_len);
			if (w->st.have_bssid)
				kv_mac(m, "bssid", w->st.bssid);
			nmp_msg_kv_u64(m, "freq", (uint64_t)(w->st.freq > 0 ?
								     w->st.freq :
								     0));
			nmp_msg_kv_i64(m, "signal", w->signal < 0 ? w->signal :
								    0);
			if (w->security[0])
				nmp_msg_kv(m, "security", w->security);
		} else if (w->attempt) {
			nmp_msg_kv_bytes(m, "ssid", w->att_ssid,
					 (size_t)w->att_len);
		}
	}
	nmp_msg_end(m);
}

static void do_status(struct nmp_msg *m)
{
	struct iface *sorted[MAX_IFACES];
	int n = 0;

	nmp_msg_line(m, "radio");
	nmp_msg_kv(m, "wifi", radio_word());
	nmp_msg_kv_u64(m, "airplane", g_radio.airplane ? 1 : 0);
	nmp_msg_kv_u64(m, "rfkill", g_rfkill_present ? 1 : 0);
	nmp_msg_kv(m, "primary", iface_primary_name());
	nmp_msg_end(m);
	for (struct iface *i = g_ifaces; i && n < MAX_IFACES; i = i->next)
		if (!i->left_alone) /* unmanaged.c: not netmgrd's */
			sorted[n++] = i;
	for (int a = 1; a < n; a++)
		for (int b = a; b > 0 && sorted[b]->ifindex < sorted[b - 1]->ifindex;
		     b--) {
			struct iface *t = sorted[b];

			sorted[b] = sorted[b - 1];
			sorted[b - 1] = t;
		}
	for (int k = 0; k < n; k++)
		iface_record(m, sorted[k]);
}

struct grp {
	const struct wpa_bss *best;
	int count;
};

static int grp_cmp(const void *a, const void *b)
{
	const struct grp *x = a, *y = b;

	return y->best->level - x->best->level;
}

static void networks_of(struct nmp_msg *m, struct iface *i)
{
	struct wifi *w = i->wifi;
	struct grp *g;
	int ng = 0;

	if (!w || !w->nbss)
		return;
	g = calloc((size_t)w->nbss, sizeof(*g));
	if (!g)
		return;
	for (int k = 0; k < w->nbss; k++) {
		const struct wpa_bss *b = &w->bss[k];
		int found = -1;

		if (b->hidden || b->mesh_or_ibss || b->ssid_len < 1)
			continue;
		for (int j = 0; j < ng && found < 0; j++)
			if (g[j].best->ssid_len == b->ssid_len &&
			    !memcmp(g[j].best->ssid, b->ssid,
				    (size_t)b->ssid_len) &&
			    !strcmp(g[j].best->security, b->security))
				found = j;
		if (found < 0) {
			g[ng].best = b;
			g[ng].count = 1;
			ng++;
		} else {
			g[found].count++;
			if (b->level > g[found].best->level)
				g[found].best = b;
		}
	}
	qsort(g, (size_t)ng, sizeof(*g), grp_cmp);
	for (int j = 0; j < ng; j++) {
		const struct wpa_bss *b = g[j].best;
		struct known_net *k = known_find(b->ssid, b->ssid_len);
		int cur = (w->wpa_completed && w->st.ssid_len == b->ssid_len &&
			   !memcmp(w->st.ssid, b->ssid, (size_t)b->ssid_len)) ||
			  (w->attempt && w->att_len == b->ssid_len &&
			   !memcmp(w->att_ssid, b->ssid, (size_t)b->ssid_len));

		nmp_msg_line(m, "net");
		nmp_msg_kv(m, "iface", i->name);
		nmp_msg_kv_bytes(m, "ssid", b->ssid, (size_t)b->ssid_len);
		nmp_msg_kv(m, "security", b->security);
		nmp_msg_kv_i64(m, "signal", b->level);
		nmp_msg_kv_u64(m, "freq", (uint64_t)b->freq);
		kv_mac(m, "bssid", b->bssid);
		nmp_msg_kv_u64(m, "count", (uint64_t)g[j].count);
		nmp_msg_kv_u64(m, "known", k ? 1 : 0);
		nmp_msg_kv_u64(m, "current", cur ? 1 : 0);
		nmp_msg_kv_u64(m, "autoconnect", k && k->autoconnect ? 1 : 0);
		nmp_msg_end(m);
	}
	free(g);
}

static void do_known(struct nmp_msg *m)
{
	for (struct known_net *k = g_known; k; k = k->next) {
		nmp_msg_line(m, "known");
		nmp_msg_kv_bytes(m, "ssid", k->ssid, (size_t)k->ssid_len);
		nmp_msg_kv(m, "security", k->security);
		nmp_msg_kv_u64(m, "autoconnect", k->autoconnect ? 1 : 0);
		nmp_msg_kv_i64(m, "priority", k->priority);
		nmp_msg_kv_u64(m, "hidden", k->hidden ? 1 : 0);
		nmp_msg_kv_i64(m, "last", k->last_connected);
		nmp_msg_end(m);
	}
}

/* ---- radio --------------------------------------------------------------------------- */

static void radio_apply(void)
{
	if (state_save(NETMGR_WIFI_DIR, NETMGR_STATE_NAME, &g_radio) < 0)
		log_warn("cannot save the radio state");
	rfkill_apply();
	wifi_radio_changed();
	event_radio();
}

/* ---- the dispatcher ------------------------------------------------------------------- */

void request_handle(char *line, uint32_t uid, int32_t pid, int *subscribe,
		    struct nmp_msg *m)
{
	char *tok[NMP_MAX_TOKENS];
	uint64_t tagv;
	const char *tag;
	int n, v, modify = 0, err = 0, b;
	struct iface *i;

	*subscribe = 0;
	n = nmp_split(line, tok, NMP_MAX_TOKENS);
	if (n < 2 || nmp_parse_u64(tok[0], UINT32_MAX, &tagv) < 0 ||
	    tagv == 0)
		return; /* no tag to answer: the connection is closed */
	tag = tok[0];
	v = request_verb(tok[1], &modify);
	if (v < 0) {
		reply_err(m, tag, EOPNOTSUPP, "unknown request");
		return;
	}
	if (!keys_ok(v, tok, n)) {
		reply_err(m, tag, EINVAL, "unknown or repeated argument");
		return;
	}
	if (modify && !auth_may_modify(uid, pid)) {
		reply_err(m, tag, EPERM,
			  "only the user at the console (or root) may change "
			  "the network settings");
		return;
	}

	switch (v) {
	case V_HELLO: {
		const char *ver = nmp_find(tok, n, 2, "version", NULL);
		uint64_t x;

		if (ver && (nmp_parse_u64(ver, 1000, &x) < 0 || x < 1)) {
			reply_err(m, tag, EINVAL, "bad version");
			return;
		}
		reply_head(m, tag);
		nmp_msg_line(m, "hello");
		nmp_msg_kv_u64(m, "version", NMP_VERSION);
		nmp_msg_kv_u64(m, "may", auth_may_modify(uid, pid) ? 1 : 0);
		nmp_msg_end(m);
		break;
	}
	case V_SUBSCRIBE:
		*subscribe = 1;
		reply_head(m, tag);
		break;
	case V_STATUS:
		reply_head(m, tag);
		do_status(m);
		break;
	case V_NETWORKS:
		i = get_wifi(tok, n, &err);
		if (err) {
			reply_err(m, tag, err, "no such Wi-Fi interface");
			return;
		}
		reply_head(m, tag);
		if (i)
			networks_of(m, i);
		else
			for (struct iface *x = g_ifaces; x; x = x->next)
				if (x->wifi)
					networks_of(m, x);
		break;
	case V_KNOWN:
		reply_head(m, tag);
		do_known(m);
		break;
	case V_SCAN: {
		int any = 0, first = 0;

		i = get_wifi(tok, n, &err);
		if (err) {
			reply_err(m, tag, err, "no such Wi-Fi interface");
			return;
		}
		for (struct iface *x = g_ifaces; x; x = x->next) {
			int r;

			if (!x->wifi || (i && x != i))
				continue;
			r = wifi_scan(x);
			if (r == 0)
				any = 1;
			else if (!first)
				first = r;
		}
		if (!any) {
			reply_err(m, tag, first ? first : -ENODEV,
				  first == -ENETDOWN ? "Wi-Fi is switched off" :
				  first == -EAGAIN   ? "Wi-Fi is starting" :
						       "no Wi-Fi interface");
			return;
		}
		reply_head(m, tag);
		break;
	}
	case V_CONNECT: {
		uint8_t ssid[32];
		char pw[NMP_REQ_MAX];
		long pl = -1;
		const char *p, *sec, *msg = "";
		char secb[20];
		int sl, hidden = 0, ac = -1, r;

		sl = get_ssid(tok, n, ssid);
		if (sl < 0) {
			reply_err(m, tag, EINVAL, "an SSID has 1 to 32 bytes");
			return;
		}
		p = nmp_find(tok, n, 2, "password", NULL);
		if (p) {
			pl = nmp_decode(pw, sizeof(pw), p);
			psk_wipe((void *)p, strlen(p));
			if (pl < 1 || pl > 128) {
				psk_wipe(pw, sizeof(pw));
				reply_err(m, tag, EINVAL,
					  "a password has 1 to 128 bytes");
				return;
			}
		}
		sec = nmp_find(tok, n, 2, "security", NULL);
		if (sec) {
			if (nmp_decode(secb, sizeof(secb), sec) < 1) {
				psk_wipe(pw, sizeof(pw));
				reply_err(m, tag, EINVAL, "bad security");
				return;
			}
			sec = secb;
		}
		if ((p = nmp_find(tok, n, 2, "hidden", NULL)) &&
		    (hidden = nmp_parse_bool(p)) < 0) {
			psk_wipe(pw, sizeof(pw));
			reply_err(m, tag, EINVAL, "hidden is 0 or 1");
			return;
		}
		if ((p = nmp_find(tok, n, 2, "autoconnect", NULL)) &&
		    (ac = nmp_parse_bool(p)) < 0) {
			psk_wipe(pw, sizeof(pw));
			reply_err(m, tag, EINVAL, "autoconnect is 0 or 1");
			return;
		}
		i = get_wifi(tok, n, &err);
		if (!err && !i)
			i = iface_first_wifi();
		if (!i) {
			psk_wipe(pw, sizeof(pw));
			reply_err(m, tag, err ? err : -ENODEV,
				  "no Wi-Fi interface");
			return;
		}
		r = wifi_connect(i, ssid, sl, pl > 0 ? pw : NULL,
				 pl > 0 ? (size_t)pl : 0, sec, hidden, ac, &msg);
		psk_wipe(pw, sizeof(pw));
		if (r < 0) {
			reply_err(m, tag, r, msg);
			return;
		}
		iface_recompute();
		reply_head(m, tag);
		break;
	}
	case V_DISCONNECT: {
		int any = 0, first = 0;

		i = get_wifi(tok, n, &err);
		if (err) {
			reply_err(m, tag, err, "no such Wi-Fi interface");
			return;
		}
		for (struct iface *x = g_ifaces; x; x = x->next) {
			int r;

			if (!x->wifi || (i && x != i))
				continue;
			r = wifi_disconnect(x);
			if (r == 0)
				any = 1;
			else if (!first)
				first = r;
		}
		if (!any) {
			reply_err(m, tag, first ? first : -ENODEV,
				  "nothing to disconnect");
			return;
		}
		iface_recompute();
		reply_head(m, tag);
		break;
	}
	case V_FORGET: {
		uint8_t ssid[32];
		int sl = get_ssid(tok, n, ssid), r;

		if (sl < 0) {
			reply_err(m, tag, EINVAL, "an SSID has 1 to 32 bytes");
			return;
		}
		r = wifi_forget(ssid, sl);
		if (r == -ENOENT) {
			reply_err(m, tag, ENOENT, "no such saved network");
			return;
		}
		iface_recompute();
		reply_head(m, tag);
		break;
	}
	case V_AUTOCONNECT:
	case V_PRIORITY: {
		uint8_t ssid[32];
		int sl = get_ssid(tok, n, ssid), r;
		const char *val = nmp_find(tok, n, 2,
					   v == V_PRIORITY ? "value" : "on",
					   NULL);
		int64_t x = 0;

		if (sl < 0) {
			reply_err(m, tag, EINVAL, "an SSID has 1 to 32 bytes");
			return;
		}
		if (v == V_AUTOCONNECT) {
			b = nmp_parse_bool(val);
			if (b < 0) {
				reply_err(m, tag, EINVAL, "on is 0 or 1");
				return;
			}
			r = wifi_set_autoconnect(ssid, sl, b);
		} else {
			if (!val || nmp_parse_i64(val, -1000, 1000, &x) < 0) {
				reply_err(m, tag, ERANGE,
					  "the priority is -1000..1000");
				return;
			}
			r = wifi_set_priority(ssid, sl, (int)x);
		}
		if (r == -ENOENT) {
			reply_err(m, tag, ENOENT, "no such saved network");
			return;
		}
		if (r < 0) {
			reply_err(m, tag, r, "cannot save the change");
			return;
		}
		reply_head(m, tag);
		break;
	}
	case V_RADIO:
	case V_AIRPLANE:
		b = nmp_parse_bool(nmp_find(tok, n, 2, "on", NULL));
		if (b < 0) {
			reply_err(m, tag, EINVAL, "on is 0 or 1");
			return;
		}
		if (v == V_RADIO) {
			g_radio.wifi_enabled = b;
		} else {
			g_radio.airplane = b;
			g_radio.wifi_enabled = !b;
		}
		log_info("%s switched %s", v == V_RADIO ? "Wi-Fi" : "airplane mode",
			 b ? "on" : "off");
		radio_apply();
		iface_recompute();
		reply_head(m, tag);
		break;
	default:
		reply_err(m, tag, EOPNOTSUPP, "unknown request");
		return;
	}
	if (nmp_msg_overflow(m))
		reply_err(m, tag, E2BIG, "the reply is too large");
}
