/*
 * request.c - one line of a client, taken apart (likepkgd)
 *
 * Pure and strict: a word, key or value that the protocol does not know is
 * an error, so that nothing is ever half understood.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>

#include "likepkgd.h"

static const struct {
	const char *word;
	enum verb verb;
	const char *keys;	/* " key key ", NULL: takes a bare word */
} g_verbs[] = {
	{ "HELLO", V_HELLO, NULL },
	{ "LIST", V_LIST, " what libraries system " },
	{ "SEARCH", V_SEARCH, " text what libraries system " },
	{ "INFO", V_INFO, " id " },
	{ "FILES", V_FILES, " id " },
	{ "PLAN", V_PLAN, " op id keep reinstall force " },
	{ "PLANFILE", V_PLANFILE, " reinstall " },
	{ "AUTH", V_AUTH, " password " },
	{ "COMMIT", V_COMMIT, " plan " },
	{ "CANCEL", V_CANCEL, " " },
	{ "REFRESH", V_REFRESH, " " },
	{ "STATUS", V_STATUS, " " },
	{ "SUBSCRIBE", V_SUBSCRIBE, " " },
};

static const char *const g_ops[] = { "install", "update", "remove",
				     "rollback", "autoremove" };

/* Whether key (n bytes) is one of the words of keys. */
static int known_key(const char *keys, const char *key, size_t n)
{
	for (const char *p = keys + 1; *p; p = strchr(p, ' ') + 1)
		if (strcspn(p, " ") == n && !memcmp(p, key, n))
			return 1;
	return 0;
}

static int parse_what(char *v, unsigned *what)
{
	for (char *next; v; v = next) {
		next = strchr(v, ',');
		if (next)
			*next++ = '\0';
		if (!strcmp(v, "installed"))
			*what |= LP_LIST_INSTALLED;
		else if (!strcmp(v, "available"))
			*what |= LP_LIST_AVAILABLE;
		else if (!strcmp(v, "updates"))
			*what |= LP_LIST_UPDATES;
		else
			return -1;
	}
	return 0;
}

const char *request_parse(char *line, struct request *rq)
{
	static const char bad_value[] = "a value is not valid";
	char *tok[LPP_MAX_TOKENS];
	const char *keys;
	int n = lpp_split(line, tok, LPP_MAX_TOKENS), op = -1, plan = 0;
	size_t k;

	memset(rq, 0, sizeof(*rq));
	rq->fd = -1;
	if (n <= 0)
		return "malformed request";
	for (k = 0; k < sizeof(g_verbs) / sizeof(g_verbs[0]); k++)
		if (!strcmp(tok[0], g_verbs[k].word))
			break;
	if (k == sizeof(g_verbs) / sizeof(g_verbs[0]))
		return "unknown request";
	rq->verb = g_verbs[k].verb;
	keys = g_verbs[k].keys;
	if (!keys)
		return n == 2 && !strcmp(tok[1], "1") ? NULL :
			       "this service speaks protocol version 1";

	for (int i = 1; i < n; i++) {
		char *v = strchr(tok[i], '=');
		size_t len = v ? (size_t)(v - tok[i]) : 0;
		unsigned flag = 0;

		if (!v || !known_key(keys, tok[i], len))
			return "unknown argument";
		*v++ = '\0';
		if (strcmp(tok[i], "id") || rq->verb != V_PLAN)
			for (int m = 1; m < i; m++)
				if (!strcmp(tok[m], tok[i]))
					return "an argument appears twice";
		/* Decoding never makes a value longer. */
		if (lpp_decode(v, strlen(v) + 1, v) < 0)
			return bad_value;
		if (!strcmp(tok[i], "id")) {
			if (!*v)
				return bad_value;
			rq->ids[rq->nids++] = v;
			rq->id = v;
			continue;
		}
		if (!strcmp(tok[i], "text")) {
			rq->text = v;
			continue;
		}
		if (!strcmp(tok[i], "password")) {
			rq->password = v;
			continue;
		}
		if (!strcmp(tok[i], "what")) {
			if (parse_what(v, &rq->what))
				return bad_value;
			continue;
		}
		if (!strcmp(tok[i], "plan")) {
			if (lpp_parse_u64(v, UINT64_MAX, &rq->plan))
				return bad_value;
			plan = 1;
			continue;
		}
		if (!strcmp(tok[i], "op")) {
			for (op = 4; op >= 0; op--)
				if (!strcmp(v, g_ops[op]))
					break;
			if (op < 0)
				return bad_value;
			rq->op = (enum plan_op)op;
			continue;
		}
		if (!strcmp(tok[i], "libraries"))
			flag = LP_LIST_LIBRARIES;
		else if (!strcmp(tok[i], "system"))
			flag = LP_LIST_SYSTEM;
		else if (!strcmp(tok[i], "keep"))
			flag = LP_KEEP_DEPENDENCIES;
		else if (!strcmp(tok[i], "reinstall"))
			flag = LP_REINSTALL;
		else if (!strcmp(tok[i], "force"))
			flag = LP_FORCE_RUNNING;
		if (strcmp(v, "0") && strcmp(v, "1"))
			return bad_value;
		if (*v == '1' && rq->verb != V_LIST && rq->verb != V_SEARCH)
			rq->flags |= flag;
		else if (*v == '1')
			rq->what |= flag;
	}

	switch (rq->verb) {
	case V_LIST:
	case V_SEARCH:
		if (!(rq->what & (LP_LIST_INSTALLED | LP_LIST_AVAILABLE |
				  LP_LIST_UPDATES)) ||
		    (rq->verb == V_SEARCH && !rq->text))
			return "an argument is missing";
		break;
	case V_INFO:
	case V_FILES:
		if (!rq->id)
			return "an argument is missing";
		break;
	case V_AUTH:
		if (!rq->password)
			return "an argument is missing";
		break;
	case V_COMMIT:
		if (!plan)
			return "an argument is missing";
		break;
	case V_PLAN:
		if (op < 0 || (op == P_ROLLBACK ? rq->nids != 1 :
			       op == P_AUTOREMOVE ? rq->nids != 0 :
			       op != P_UPDATE && !rq->nids))
			return "wrong number of packages";
		break;
	default:
		break;
	}
	return NULL;
}
