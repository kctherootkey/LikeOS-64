/*
 * netmgrd: supplicant control interface parsers (see wpaparse.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "netmgr/proto.h"
#include "wpaparse.h"

static int hexv(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

int wpa_parse_mac(const char *s, size_t len, uint8_t mac[6])
{
	if (len < 17)
		return -1;
	for (int i = 0; i < 6; i++) {
		int h = hexv(s[3 * i]), l = hexv(s[3 * i + 1]);

		if (h < 0 || l < 0 || (i < 5 && s[3 * i + 2] != ':'))
			return -1;
		mac[i] = (uint8_t)(h << 4 | l);
	}
	return 0;
}

/* Strict decimal int (optional '-') of exactly `len' chars. */
static int parse_int(const char *s, size_t len, int *out)
{
	long v = 0;
	size_t i = 0;
	int neg = 0;

	if (len && s[0] == '-') {
		neg = 1;
		i = 1;
	}
	if (i >= len || len - i > 9)
		return -1;
	for (; i < len; i++) {
		if (s[i] < '0' || s[i] > '9')
			return -1;
		v = v * 10 + (s[i] - '0');
	}
	*out = (int)(neg ? -v : v);
	return 0;
}

int wpa_ssid_decode(const char *t, size_t tl, uint8_t *out, size_t cap)
{
	size_t o = 0;

	for (size_t i = 0; i < tl; i++) {
		unsigned char c = (unsigned char)t[i];
		int v;

		if (c == '\\') {
			if (++i >= tl)
				return -1;
			switch (t[i]) {
			case '\\':
				v = '\\';
				break;
			case '"':
				v = '"';
				break;
			case 'e':
				v = 0x1b;
				break;
			case 'n':
				v = '\n';
				break;
			case 'r':
				v = '\r';
				break;
			case 't':
				v = '\t';
				break;
			case 'x': {
				int h, l;

				if (i + 2 >= tl)
					return -1;
				h = hexv(t[i + 1]);
				l = hexv(t[i + 2]);
				if (h < 0 || l < 0)
					return -1;
				v = h << 4 | l;
				i += 2;
				break;
			}
			default:
				return -1;
			}
		} else if (c < 0x20 || c > 0x7e) {
			return -1;
		} else {
			v = c;
		}
		if (o >= cap)
			return -1;
		out[o++] = (uint8_t)v;
	}
	return (int)o;
}

void wpa_hex(const uint8_t *in, size_t len, char *out)
{
	static const char h[] = "0123456789abcdef";

	for (size_t i = 0; i < len; i++) {
		out[2 * i] = h[in[i] >> 4];
		out[2 * i + 1] = h[in[i] & 15];
	}
	out[2 * len] = '\0';
}

/* Does the bracket group [start, end) contain the key management `km'
 * as one of its '+'-separated names?  A group is "WPA2-PSK+SAE-CCMP". */
static int group_has(const char *g, size_t gl, const char *km)
{
	size_t kl = strlen(km), i;

	/* skip the protocol name ("WPA2-", "WPA-", "RSN-") */
	for (i = 0; i < gl && g[i] != '-'; i++)
		;
	if (i >= gl)
		return 0;
	i++;
	while (i < gl) {
		size_t s = i;

		/* a name ends at '+', or at the cipher part ("-CCMP") which
		 * follows the last name -- but names contain '-' themselves
		 * ("PSK-SHA256", "SAE-EXT-KEY", "EAP-SUITE-B-192"), so compare
		 * prefixes */
		while (i < gl && g[i] != '+')
			i++;
		if (i - s >= kl && !memcmp(g + s, km, kl) &&
		    (i - s == kl || g[s + kl] == '-' || g[s + kl] == '+'))
			return 1;
		i++;
	}
	return 0;
}

const char *wpa_flags_security(const char *f, size_t len)
{
	int psk = 0, sae = 0, eap = 0, owe = 0, wep = 0, rsn = 0,
	    owe_open = 0;

	for (size_t i = 0; i < len; i++) {
		size_t s, e;

		if (f[i] != '[')
			continue;
		s = i + 1;
		for (e = s; e < len && f[e] != ']'; e++)
			;
		if (e >= len)
			break;
		if ((e - s >= 4 && !memcmp(f + s, "WPA-", 4)) ||
		    (e - s >= 5 && !memcmp(f + s, "WPA2-", 5)) ||
		    (e - s >= 4 && !memcmp(f + s, "RSN-", 4))) {
			rsn = 1;
			if (group_has(f + s, e - s, "PSK") ||
			    group_has(f + s, e - s, "FT/PSK"))
				psk = 1;
			if (group_has(f + s, e - s, "SAE") ||
			    group_has(f + s, e - s, "FT/SAE"))
				sae = 1;
			if (group_has(f + s, e - s, "EAP") ||
			    group_has(f + s, e - s, "FT/EAP") ||
			    group_has(f + s, e - s, "FILS"))
				eap = 1;
			if (group_has(f + s, e - s, "OWE"))
				owe = 1;
		} else if (e - s == 3 && !memcmp(f + s, "WEP", 3)) {
			wep = 1;
		} else if (e - s == 14 && !memcmp(f + s, "OWE-TRANS-OPEN", 14)) {
			owe_open = 1;
		}
		i = e;
	}
	if (psk && sae)
		return NMP_SEC_WPA2_WPA3;
	if (sae)
		return NMP_SEC_WPA3;
	if (psk)
		return NMP_SEC_WPA2;
	if (owe)
		return NMP_SEC_OWE;
	if (eap)
		return NMP_SEC_ENTERPRISE;
	if (rsn)
		return NMP_SEC_ENTERPRISE; /* an unknown key management */
	if (wep)
		return NMP_SEC_WEP;
	(void)owe_open; /* the open side of an OWE transition network */
	return NMP_SEC_OPEN;
}

static int is_hidden(const uint8_t *s, int len)
{
	for (int i = 0; i < len; i++)
		if (s[i])
			return 0;
	return 1;
}

static int not_ap(const char *f, size_t len)
{
	for (size_t i = 0; i + 6 <= len; i++)
		if (!memcmp(f + i, "[IBSS]", 6) || !memcmp(f + i, "[MESH]", 6))
			return 1;
	return 0;
}

/* The next line of `text': [*ls, *le) without '\n'.  0 at the end. */
static int next_line(const char *text, size_t len, size_t *pos, size_t *ls,
		     size_t *le)
{
	size_t p = *pos, e;

	if (p >= len)
		return 0;
	for (e = p; e < len && text[e] != '\n'; e++)
		;
	*ls = p;
	*le = e;
	*pos = e < len ? e + 1 : len;
	return 1;
}

int wpa_parse_scan_results(const char *text, size_t len, struct wpa_bss *out,
			   int max)
{
	size_t pos = 0, ls, le;
	int n = 0;

	if (!next_line(text, len, &pos, &ls, &le) || le - ls < 5 ||
	    memcmp(text + ls, "bssid", 5))
		return -1;
	while (n < max && next_line(text, len, &pos, &ls, &le)) {
		const char *f[5];
		size_t fl[5];
		int nf = 0;
		struct wpa_bss b;
		size_t s = ls;

		/* five tab-separated fields; the SSID (last) is escaped and
		 * holds no tab */
		for (size_t i = ls; i <= le && nf < 5; i++) {
			if (i == le || (text[i] == '\t' && nf < 4)) {
				f[nf] = text + s;
				fl[nf] = i - s;
				nf++;
				s = i + 1;
			}
		}
		if (nf != 5)
			continue;
		memset(&b, 0, sizeof(b));
		b.id = -1;
		if (fl[0] != 17 || wpa_parse_mac(f[0], fl[0], b.bssid) < 0 ||
		    parse_int(f[1], fl[1], &b.freq) < 0 ||
		    parse_int(f[2], fl[2], &b.level) < 0 || b.freq <= 0 ||
		    b.freq > 100000 || b.level < -200 || b.level > 100)
			continue;
		b.ssid_len = wpa_ssid_decode(f[4], fl[4], b.ssid, WPA_SSID_MAX);
		if (b.ssid_len < 0)
			continue;
		b.security = wpa_flags_security(f[3], fl[3]);
		b.hidden = is_hidden(b.ssid, b.ssid_len);
		b.mesh_or_ibss = not_ap(f[3], fl[3]);
		if (b.level > 0)
			b.level = 0; /* a quality, not dBm: unknown */
		out[n++] = b;
	}
	return n;
}

int wpa_parse_bss_chunk(const char *text, size_t len, struct wpa_bss *out,
			int max, int *last_id, int *end)
{
	size_t pos = 0, ls, le;
	struct wpa_bss b;
	int n = 0, have = 0, bad = 0;

	*end = 0;
	memset(&b, 0, sizeof(b));
	b.id = -1;
	while (next_line(text, len, &pos, &ls, &le)) {
		const char *l = text + ls;
		size_t ll = le - ls;

		if (ll == 4 && (!memcmp(l, "====", 4) || !memcmp(l, "####", 4))) {
			if (have && !bad && b.id >= 0 && n < max) {
				if (!b.security)
					b.security = NMP_SEC_OPEN;
				b.hidden = is_hidden(b.ssid, b.ssid_len);
				out[n++] = b;
			}
			if (b.id >= 0 && b.id > *last_id)
				*last_id = b.id;
			if (l[0] == '#')
				*end = 1;
			memset(&b, 0, sizeof(b));
			b.id = -1;
			have = bad = 0;
			continue;
		}
		have = 1;
		if (ll > 3 && !memcmp(l, "id=", 3)) {
			if (parse_int(l + 3, ll - 3, &b.id) < 0 || b.id < 0)
				bad = 1;
		} else if (ll > 6 && !memcmp(l, "bssid=", 6)) {
			if (ll != 23 || wpa_parse_mac(l + 6, 17, b.bssid) < 0)
				bad = 1;
		} else if (ll > 5 && !memcmp(l, "freq=", 5)) {
			if (parse_int(l + 5, ll - 5, &b.freq) < 0 ||
			    b.freq <= 0 || b.freq > 100000)
				bad = 1;
		} else if (ll > 6 && !memcmp(l, "level=", 6)) {
			if (parse_int(l + 6, ll - 6, &b.level) < 0 ||
			    b.level < -200 || b.level > 100)
				bad = 1;
			else if (b.level > 0)
				b.level = 0;
		} else if (ll >= 6 && !memcmp(l, "flags=", 6)) {
			b.security = wpa_flags_security(l + 6, ll - 6);
			b.mesh_or_ibss = not_ap(l + 6, ll - 6);
		} else if (ll >= 5 && !memcmp(l, "ssid=", 5)) {
			b.ssid_len = wpa_ssid_decode(l + 5, ll - 5, b.ssid,
						     WPA_SSID_MAX);
			if (b.ssid_len < 0)
				bad = 1;
		}
		/* other keys: ignored */
	}
	return n;
}

/* Find `key' ("reason=") as a word in [s, s+len): at the start or after a
 * blank; the LAST occurrence when `last'.  Returns the value's offset and
 * length (up to the next blank) or -1. */
static long find_kv(const char *s, size_t len, const char *key, int last,
		    size_t *vlen)
{
	size_t kl = strlen(key);
	long found = -1;

	for (size_t i = 0; i + kl <= len; i++) {
		if ((i == 0 || s[i - 1] == ' ') && !memcmp(s + i, key, kl)) {
			size_t e = i + kl;

			while (e < len && s[e] != ' ')
				e++;
			found = (long)(i + kl);
			*vlen = e - (i + kl);
			if (!last)
				break;
		}
	}
	return found;
}

static int kv_int(const char *s, size_t len, const char *key, int last,
		  int *out)
{
	size_t vl = 0;
	long o = find_kv(s, len, key, last, &vl);

	if (o < 0)
		return -1;
	return parse_int(s + o, vl, out);
}

static int starts(const char *s, size_t len, const char *p)
{
	size_t pl = strlen(p);

	return len >= pl && !memcmp(s, p, pl);
}

int wpa_parse_event(const char *msg, size_t len, struct wpa_event *ev)
{
	const char *s = msg;
	size_t l = len, vl;
	long o;

	memset(ev, 0, sizeof(*ev));
	ev->net_id = -1;
	/* "<N>" priority prefix */
	if (l < 3 || s[0] != '<')
		return -1;
	{
		size_t i = 1;

		while (i < l && i < 4 && s[i] >= '0' && s[i] <= '9')
			i++;
		if (i == 1 || i >= l || s[i] != '>')
			return -1;
		s += i + 1;
		l -= i + 1;
	}
	while (l && (s[l - 1] == '\n' || s[l - 1] == '\0'))
		l--;

	if (starts(s, l, "CTRL-EVENT-CONNECTED ")) {
		ev->type = WPA_EV_CONNECTED;
		o = -1;
		for (size_t i = 0; i + 17 <= l; i++)
			if (wpa_parse_mac(s + i, 17, ev->bssid) == 0) {
				o = (long)i;
				break;
			}
		if (o < 0)
			memset(ev->bssid, 0, 6);
		(void)kv_int(s, l, "[id=", 0, &ev->net_id);
		if (ev->net_id < 0)
			(void)kv_int(s, l, "id=", 0, &ev->net_id);
	} else if (starts(s, l, "CTRL-EVENT-DISCONNECTED ")) {
		ev->type = WPA_EV_DISCONNECTED;
		o = find_kv(s, l, "bssid=", 0, &vl);
		if (o >= 0 && vl == 17)
			(void)wpa_parse_mac(s + o, 17, ev->bssid);
		(void)kv_int(s, l, "reason=", 0, &ev->reason);
		(void)kv_int(s, l, "locally_generated=", 0, &ev->locally);
	} else if (starts(s, l, "CTRL-EVENT-SCAN-RESULTS")) {
		ev->type = WPA_EV_SCAN_RESULTS;
	} else if (starts(s, l, "CTRL-EVENT-SCAN-FAILED")) {
		ev->type = WPA_EV_SCAN_FAILED;
	} else if (starts(s, l, "CTRL-EVENT-SSID-TEMP-DISABLED ")) {
		ev->type = WPA_EV_TEMP_DISABLED;
		(void)kv_int(s, l, "id=", 0, &ev->net_id);
		/* the reason is the last key (the SSID before it may hold
		 * anything, even " reason=") */
		o = find_kv(s, l, "reason=", 1, &vl);
		ev->reason = WPA_TD_OTHER;
		if (o >= 0) {
			if (vl == 9 && !memcmp(s + o, "WRONG_KEY", 9))
				ev->reason = WPA_TD_WRONG_KEY;
			else if (vl == 11 && !memcmp(s + o, "AUTH_FAILED", 11))
				ev->reason = WPA_TD_AUTH_FAILED;
			else if (vl == 11 && !memcmp(s + o, "CONN_FAILED", 11))
				ev->reason = WPA_TD_CONN_FAILED;
		}
	} else if (starts(s, l, "CTRL-EVENT-SSID-REENABLED ")) {
		ev->type = WPA_EV_REENABLED;
		(void)kv_int(s, l, "id=", 0, &ev->net_id);
	} else if (starts(s, l, "CTRL-EVENT-AUTH-REJECT ")) {
		ev->type = WPA_EV_AUTH_REJECT;
		if (l >= 23 + 17)
			(void)wpa_parse_mac(s + 23, 17, ev->bssid);
		(void)kv_int(s, l, "status_code=", 0, &ev->status);
	} else if (starts(s, l, "CTRL-EVENT-ASSOC-REJECT ")) {
		ev->type = WPA_EV_ASSOC_REJECT;
		o = find_kv(s, l, "bssid=", 0, &vl);
		if (o >= 0 && vl == 17)
			(void)wpa_parse_mac(s + o, 17, ev->bssid);
		(void)kv_int(s, l, "status_code=", 0, &ev->status);
	} else if (starts(s, l, "CTRL-EVENT-NETWORK-NOT-FOUND")) {
		ev->type = WPA_EV_NOT_FOUND;
	} else if (starts(s, l, "CTRL-EVENT-TERMINATING")) {
		ev->type = WPA_EV_TERMINATING;
	} else if (starts(s, l, "CTRL-EVENT-EAP-FAILURE")) {
		ev->type = WPA_EV_EAP_FAILURE;
	} else if (starts(s, l, "WPA: 4-Way Handshake failed")) {
		ev->type = WPA_EV_HANDSHAKE_FAILED;
	} else {
		ev->type = WPA_EV_NONE;
	}
	return 0;
}

int wpa_parse_status(const char *text, size_t len, struct wpa_status *st)
{
	size_t pos = 0, ls, le;
	int any = 0;

	memset(st, 0, sizeof(*st));
	st->id = -1;
	st->ssid_len = -1;
	while (next_line(text, len, &pos, &ls, &le)) {
		const char *l = text + ls;
		size_t ll = le - ls;

		if (starts(l, ll, "wpa_state=")) {
			size_t vl = ll - 10;

			if (vl >= sizeof(st->state))
				return -1;
			memcpy(st->state, l + 10, vl);
			st->state[vl] = '\0';
			any = 1;
		} else if (starts(l, ll, "bssid=")) {
			if (ll == 23 && wpa_parse_mac(l + 6, 17, st->bssid) == 0)
				st->have_bssid = 1;
		} else if (starts(l, ll, "freq=")) {
			if (parse_int(l + 5, ll - 5, &st->freq) < 0)
				st->freq = 0;
		} else if (starts(l, ll, "ssid=")) {
			st->ssid_len = wpa_ssid_decode(l + 5, ll - 5, st->ssid,
						       WPA_SSID_MAX);
		} else if (starts(l, ll, "id=")) {
			if (parse_int(l + 3, ll - 3, &st->id) < 0)
				st->id = -1;
		} else if (starts(l, ll, "key_mgmt=")) {
			size_t vl = ll - 9;

			if (vl < sizeof(st->key_mgmt)) {
				memcpy(st->key_mgmt, l + 9, vl);
				st->key_mgmt[vl] = '\0';
			}
		}
	}
	return any ? 0 : -1;
}

int wpa_parse_id(const char *text, size_t len)
{
	int v;

	while (len && (text[len - 1] == '\n' || text[len - 1] == '\0'))
		len--;
	if (parse_int(text, len, &v) < 0 || v < 0 || v > 65535)
		return -1;
	return v;
}

int wpa_reply_ok(const char *text, size_t len)
{
	return len >= 3 && !memcmp(text, "OK\n", 3);
}
