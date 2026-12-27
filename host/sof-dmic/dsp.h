// The audio DSP's own rules for the host test: which modules and pipelines
// exist, how they are connected, what state each is in, and what a message
// needs for the firmware to accept it.  The point it is strictest about is
// the direction of a stream: only a module with a gateway knows it, the
// others learn it from a neighbour when they are connected, and a pipeline
// with a module that never learned it cannot be completed.
//
// Copyright (C) 2026 The LikeOS Project

#define DSP_MODULES 96
#define DSP_PIPES 32
#define DSP_LINKS 128

enum { ST_INIT, ST_READY, ST_PREPARED, ST_PAUSED, ST_ACTIVE };

struct dsp_module {
	uint32_t id; /* instance << 16 | module */
	uint32_t pipe, core, dp;
	uint32_t cpc; /* cycles for a chunk of 1 ms, 0: not said */
	uint32_t need; /* what it should have said, 0: nobody knows */
	int directed, capture, gateway, state;
	char name[9];
	struct ipc4_audio_format in, out;
	int data_len; /* of the last setup data, -1 before any */
	uint16_t data_outputs; /* the beamformer's, from its data */
	int used;
};

struct dsp_pipe {
	int used, state;
	uint32_t core;
};

struct dsp_link {
	int used;
	uint32_t src, dst, sq, dq;
};

static struct {
	struct dsp_module m[DSP_MODULES]; /* in the order of creation */
	int nm;
	struct dsp_pipe p[DSP_PIPES];
	struct dsp_link l[DSP_LINKS];
	char why[160];
	int refused; /* messages turned down */
} dsp;

static int dsp_clocks[2]; /* starts at the slow clock and at the fast one */

#define DSP_NO(...)                                                \
	do {                                                       \
		ksnprintf(dsp.why, sizeof(dsp.why), __VA_ARGS__);  \
		dsp.refused++;                                     \
		return -EOPNOTSUPP;                                \
	} while (0)

static struct dsp_module *dsp_mod(uint32_t id)
{
	for (int i = 0; i < dsp.nm; i++)
		if (dsp.m[i].used && dsp.m[i].id == id)
			return &dsp.m[i];
	return NULL;
}

/* Everything is gone again after a teardown. */
static int dsp_left(void)
{
	int n = 0;

	for (int i = 0; i < dsp.nm; i++)
		n += dsp.m[i].used;
	for (int i = 0; i < DSP_PIPES; i++)
		n += dsp.p[i].used;
	for (int i = 0; i < DSP_LINKS; i++)
		n += dsp.l[i].used;
	return n;
}

/* What a module says it needs is the firmware's own figure for its chunks,
 * or nothing. */
static int dsp_cpc(struct dsp_module *m, const struct ipc4_base_module_cfg *b)
{
	m->cpc = b->cpc;
	m->need = manifest_cpc(m->id & 0xffff, b->ibs, b->obs);
	if (m->cpc && m->cpc != m->need)
		DSP_NO("%s: says %u cycles for %u/%u bytes, not %u", m->name,
		       m->cpc, b->ibs, b->obs, m->need);
	return 0;
}

static int dsp_init(uint32_t primary, uint32_t ext, const char *name,
		    const void *data, size_t len)
{
	const struct ipc4_base_module_cfg *b = data;
	uint32_t id = primary & 0xffffff, node = IPC4_INVALID_NODE_ID;
	struct dsp_module *m;

	if (dsp_mod(id))
		DSP_NO("%s %#x exists", name, id);
	if (((ext >> 16) & 0xff) >= DSP_PIPES ||
	    !dsp.p[(ext >> 16) & 0xff].used)
		DSP_NO("%s: no pipeline %u", name, (ext >> 16) & 0xff);
	if (dsp.nm == DSP_MODULES) { /* close the gaps, keep the order */
		int n = 0;

		for (int i = 0; i < dsp.nm; i++)
			if (dsp.m[i].used)
				dsp.m[n++] = dsp.m[i];
		dsp.nm = n;
	}
	if (dsp.nm == DSP_MODULES)
		DSP_NO("too many modules");
	m = &dsp.m[dsp.nm++];
	kmemset(m, 0, sizeof(*m));
	m->used = 1;
	m->id = id;
	m->pipe = (ext >> 16) & 0xff;
	m->core = (ext >> 24) & 0xf;
	m->dp = (ext >> 28) & 1;
	m->state = ST_READY;
	m->data_len = -1;
	kmemcpy(m->name, name, 8);
	if (ext & IPC4_MOD_EXT_EXTENDED_INIT) {
		/* only what it needs is looked at, behind the objects */
		size_t pre = sizeof(struct ipc4_module_init_ext_init) + 4 +
			     sizeof(struct ipc4_dp_memory_data);

		if (len < pre + sizeof(*b))
			DSP_NO("%s: setup of %u bytes", name, (unsigned)len);
		b = (const void *)((const uint8_t *)data + pre);
		return dsp_cpc(m, b);
	}
	if (len < sizeof(*b))
		DSP_NO("%s: setup of %u bytes", name, (unsigned)len);
	m->in = m->out = b->audio_fmt;
	if (dsp_cpc(m, b))
		return -22;
	if (!b->ibs || !b->obs)
		DSP_NO("%s: buffers of %u and %u bytes", name, b->ibs, b->obs);
	if (!kstrncmp(name, "COPIER", 6)) {
		const struct ipc4_copier_data *c = data;

		m->out = c->out_format;
		node = c->gtw_cfg.node_id;
	}
	if (node != IPC4_INVALID_NODE_ID) {
		uint32_t t = (node >> 8) & 0x1f;

		m->gateway = m->directed = 1;
		m->capture = t == 1 || t == 9 || t == 11 || t == 13 ||
			     t == 17;
		if (!m->capture && t != 0 && t != 8 && t != 12 && t != 16)
			DSP_NO("%s: gateway type %u", name, t);
	}
	return 0;
}

static int dsp_bind(uint32_t primary, uint32_t ext)
{
	struct dsp_module *s = dsp_mod(primary & 0xffffff);
	struct dsp_module *d = dsp_mod(ext & 0xffffff);
	struct dsp_link *l = NULL;

	if (!s || !d)
		DSP_NO("connecting %#x to %#x: one is missing",
		       primary & 0xffffff, ext & 0xffffff);
	if (s->dp && d->dp)
		DSP_NO("%s to %s: both run on their own", s->name, d->name);
	for (int i = 0; i < DSP_LINKS; i++) {
		if (!dsp.l[i].used)
			l = l ? l : &dsp.l[i];
		else if (dsp.l[i].src == s->id &&
			 dsp.l[i].sq == ((ext >> 27) & 7))
			DSP_NO("%s: output %u taken", s->name, (ext >> 27) & 7);
		else if (dsp.l[i].dst == d->id &&
			 dsp.l[i].dq == ((ext >> 24) & 7))
			DSP_NO("%s: input %u taken", d->name, (ext >> 24) & 7);
	}
	if (!l)
		DSP_NO("too many connections");
	l->used = 1;
	l->src = s->id;
	l->dst = d->id;
	l->sq = (ext >> 27) & 7;
	l->dq = (ext >> 24) & 7;
	if (!d->directed && s->directed) {
		d->directed = 1;
		d->capture = s->capture;
	} else if (!s->directed && d->directed) {
		s->directed = 1;
		s->capture = d->capture;
	}
	return 0;
}

static int dsp_unbind(uint32_t primary, uint32_t ext)
{
	struct dsp_module *s = dsp_mod(primary & 0xffffff);
	struct dsp_module *d = dsp_mod(ext & 0xffffff);

	if (!s || !d)
		DSP_NO("disconnecting %#x from %#x: one is missing",
		       primary & 0xffffff, ext & 0xffffff);
	if (s->pipe == d->pipe)
		return 0;
	for (int i = 0; i < DSP_LINKS; i++)
		if (dsp.l[i].used && dsp.l[i].src == s->id &&
		    dsp.l[i].dst == d->id && dsp.l[i].sq == ((ext >> 27) & 7) &&
		    dsp.l[i].dq == ((ext >> 24) & 7)) {
			dsp.l[i].used = 0;
			return 0;
		}
	DSP_NO("%s and %s are not connected", s->name, d->name);
}

/* The beamformer's data ends exactly where its lists do. */
static int dsp_beam(struct dsp_module *m, const uint16_t *d, uint32_t size)
{
	uint32_t n = d[2], pos = 14, sets = d[6] + (uint32_t)d[7];

	for (uint32_t i = 0; i < n * sets; i++) {
		if (pos * 2 >= size)
			DSP_NO("%s: filter %u is missing", m->name, i);
		if (!d[pos])
			DSP_NO("%s: filter %u is empty", m->name, i);
		pos += 10u + d[pos];
	}
	for (uint32_t i = 0; i < n; i++)
		if (d[pos + i] >= (m->in.fmt_cfg & 0xff))
			DSP_NO("%s: takes channel %u of %u", m->name,
			       d[pos + i], m->in.fmt_cfg & 0xff);
	pos += n * (3u + d[7]) + 4u * d[6] + 4u * d[5];
	if (pos * 2 != size)
		DSP_NO("%s: data of %u bytes, not %u", m->name, pos * 2, size);
	return 0;
}

static int dsp_config(uint32_t primary, uint32_t ext, const void *data,
		      size_t len)
{
	struct dsp_module *m = dsp_mod(primary & 0xffffff);
	uint32_t param = (ext >> 20) & 0xff;
	int beam, drc, gain;

	if (!m)
		DSP_NO("setup for %#x: missing", primary & 0xffffff);
	beam = !kstrncmp(m->name, "TDFB", 4);
	drc = !kstrncmp(m->name, "DRC", 3);
	gain = !kstrncmp(m->name, "GAIN", 4);
	if (param == IPC4_SWITCH_CONTROL_PARAM_ID ||
	    param == IPC4_ENUM_CONTROL_PARAM_ID) {
		const struct ipc4_ctl_payload *c = data;

		if (len < 20 || len != 20u + 8u * c->num_elems)
			DSP_NO("%s: a control of %u bytes", m->name,
			       (unsigned)len);
		if (gain && param == IPC4_SWITCH_CONTROL_PARAM_ID) {
			for (int i = 0; i < c->num_elems; i++)
				if (!c->chan[i].value)
					DSP_NO("%s: muted", m->name);
			return 0;
		}
		if ((beam || drc) && c->num_elems != 1)
			DSP_NO("%s: control %u with %u values", m->name, c->id,
			       c->num_elems);
		if ((beam && c->id > 1) ||
		    (drc && (c->id || param != IPC4_SWITCH_CONTROL_PARAM_ID)))
			DSP_NO("%s: no control %u", m->name, c->id);
		return 0;
	}
	if (gain || !kstrncmp(m->name, "COPIER", 6))
		return 0;
	if (ext & IPC4_MOD_EXT_MSG_FIRST_BLOCK) {
		m->data_len = (int)(ext & 0xfffff);
		if (beam) {
			uint32_t size;

			if (len < 28)
				DSP_NO("%s: data of %u bytes", m->name,
				       (unsigned)len);
			kmemcpy(&size, data, 4);
			if (size != (uint32_t)m->data_len)
				DSP_NO("%s: %u bytes that say %u", m->name,
				       m->data_len, size);
			kmemcpy(&m->data_outputs, (const uint8_t *)data + 6, 2);
			if (len == size)
				return dsp_beam(m, data, size);
		}
	}
	return 0;
}

/* The far end of a pipeline: a module without a neighbour that way, or one
 * whose neighbours are all in other pipelines. */
static struct dsp_module *dsp_end(uint32_t pipe, int sink)
{
	struct dsp_module *end = NULL;

	for (int i = 0; i < dsp.nm; i++) {
		struct dsp_module *m = &dsp.m[i];
		int n = 0, inside = 0;

		if (!m->used || m->pipe != pipe)
			continue;
		for (int k = 0; k < DSP_LINKS; k++) {
			const struct dsp_link *l = &dsp.l[k];
			struct dsp_module *o;

			if (!l->used || (sink ? l->src : l->dst) != m->id)
				continue;
			n++;
			o = dsp_mod(sink ? l->dst : l->src);
			if (o && o->pipe == pipe)
				inside = 1;
		}
		if (!n)
			return m;
		if (!inside)
			end = m;
	}
	return end;
}

static int dsp_complete(uint32_t pipe)
{
	struct dsp_module *sink;

	for (int i = 0; i < dsp.nm; i++) {
		struct dsp_module *m = &dsp.m[i], *s = NULL;

		if (!m->used || m->pipe != pipe || m->directed)
			continue;
		for (int k = 0; k < DSP_LINKS && !s; k++)
			if (dsp.l[k].used && dsp.l[k].dst == m->id)
				s = dsp_mod(dsp.l[k].src);
		if (!s)
			continue;
		if (!s->directed)
			DSP_NO("pipeline %u: %s does not know its direction",
			       pipe, m->name);
		m->directed = 1;
		m->capture = s->capture;
	}
	sink = dsp_end(pipe, 1);
	if (!sink || !dsp_end(pipe, 0))
		DSP_NO("pipeline %u has no ends", pipe);
	if (sink->core != dsp.p[pipe].core)
		DSP_NO("pipeline %u runs on core %u, its end on %u", pipe,
		       dsp.p[pipe].core, sink->core);
	dsp.p[pipe].state = ST_READY;
	return 0;
}

/* What the modules look at when their pipeline is about to run. */
static int dsp_prepare(uint32_t pipe)
{
	for (int i = 0; i < dsp.nm; i++) {
		struct dsp_module *m = &dsp.m[i];
		int in = 0, out = 0;

		if (!m->used || m->pipe != pipe)
			continue;
		if (!m->directed)
			DSP_NO("%s runs without a direction", m->name);
		for (int k = 0; k < DSP_LINKS; k++) {
			if (!dsp.l[k].used)
				continue;
			in += dsp.l[k].dst == m->id;
			out += dsp.l[k].src == m->id;
		}
		if (!in && !(m->gateway))
			DSP_NO("%s has no input", m->name);
		if (!out && !(m->gateway))
			DSP_NO("%s has no output", m->name);
		if (!kstrncmp(m->name, "TDFB", 4)) {
			if (m->data_len <= 0)
				DSP_NO("%s has no filter data", m->name);
			if (m->data_outputs != (m->out.fmt_cfg & 0xff))
				DSP_NO("%s: data for %u channels, runs with %u",
				       m->name, m->data_outputs,
				       m->out.fmt_cfg & 0xff);
		}
		m->state = ST_PREPARED;
	}
	dsp.p[pipe].state = ST_PREPARED;
	return 0;
}

static void dsp_all(uint32_t pipe, int state)
{
	dsp.p[pipe].state = state;
	for (int i = 0; i < dsp.nm; i++)
		if (dsp.m[i].used && dsp.m[i].pipe == pipe)
			dsp.m[i].state = state;
}

/* The firmware sets the DSP's clock when a pipeline starts: by what the
 * modules said they need, those of this pipeline and those that run
 * already; one that said nothing gets the fastest.  Pipelines started by
 * the same message do not run yet, so the last one decides.  At the slow
 * clock (38.4 MHz) a stream that needs more leaves no time to answer the
 * driver.  Returns the kHz asked for. */
#define DSP_SLOW_KHZ 38400u
#define DSP_FAST_KHZ 393216u
static uint32_t dsp_clock(uint32_t pipe)
{
	uint32_t khz = 20000;

	for (int i = 0; i < dsp.nm; i++) {
		const struct dsp_module *m = &dsp.m[i];

		if (!m->used || (m->state != ST_ACTIVE && m->pipe != pipe))
			continue;
		khz = m->cpc && khz < DSP_FAST_KHZ ? khz + m->cpc : DSP_FAST_KHZ;
	}
	return khz;
}

static int dsp_clock_check(const uint32_t *data)
{
	uint32_t khz = dsp_clock(data[data[0]]), need = 20000;

	for (int i = 0; i < dsp.nm; i++) {
		const struct dsp_module *m = &dsp.m[i];
		int runs = m->state == ST_ACTIVE;

		for (uint32_t k = 1; k <= data[0]; k++)
			runs |= m->pipe == data[k];
		if (m->used && runs)
			need += m->need ? m->need : DSP_FAST_KHZ;
	}
	if (khz < DSP_SLOW_KHZ && need >= DSP_SLOW_KHZ)
		DSP_NO("the slow clock for a stream that needs %u kHz", need);
	if (khz >= DSP_SLOW_KHZ && need < DSP_SLOW_KHZ)
		DSP_NO("the fast clock for a stream that needs %u kHz", need);
	dsp_clocks[khz >= DSP_SLOW_KHZ]++;
	return 0;
}

static int dsp_set_state(uint32_t primary, uint32_t ext, const uint32_t *data,
			 size_t len)
{
	uint32_t want = primary & 0xffff, one[2] = { 1, (primary >> 16) & 0xff };
	int rc;

	if (ext & 1) {
		if (len < 8 || len != 4u * (data[0] + 1))
			DSP_NO("a list of %u bytes", (unsigned)len);
	} else {
		data = one;
	}
	for (uint32_t i = 1; i <= data[0]; i++) {
		uint32_t p = data[i];

		if (p >= DSP_PIPES || !dsp.p[p].used)
			DSP_NO("no pipeline %u", p);
		switch (want) {
		case IPC4_PIPE_PAUSED:
		case IPC4_PIPE_RESET:
			rc = dsp.p[p].state == ST_INIT ? dsp_complete(p) : 0;
			break;
		case IPC4_PIPE_RUNNING:
			if (dsp.p[p].state == ST_INIT)
				DSP_NO("pipeline %u runs before its completion",
				       p);
			rc = dsp.p[p].state == ST_READY ? dsp_prepare(p) : 0;
			break;
		default:
			DSP_NO("state %u", want);
		}
		if (rc)
			return rc;
	}
	if (want == IPC4_PIPE_RUNNING && data[0]) {
		rc = dsp_clock_check(data);
		if (rc)
			return rc;
	}
	for (uint32_t i = 1; i <= data[0]; i++) {
		uint32_t p = data[i];

		if (want == IPC4_PIPE_RUNNING)
			dsp_all(p, ST_ACTIVE);
		else if (want == IPC4_PIPE_RESET)
			dsp_all(p, ST_READY);
		else if (dsp.p[p].state == ST_ACTIVE)
			dsp_all(p, ST_PAUSED);
	}
	return 0;
}

static void dsp_forget(struct dsp_module *m)
{
	for (int k = 0; k < DSP_LINKS; k++)
		if (dsp.l[k].used &&
		    (dsp.l[k].src == m->id || dsp.l[k].dst == m->id))
			dsp.l[k].used = 0;
	m->used = 0;
}

static int dsp_delete(uint32_t id)
{
	struct dsp_module *m = dsp_mod(id);

	if (!m)
		DSP_NO("deleting %#x: missing", id);
	if (m->state != ST_READY)
		DSP_NO("deleting %s in state %d", m->name, m->state);
	dsp_forget(m);
	return 0;
}

static int dsp_pipe_delete(uint32_t p)
{
	if (p >= DSP_PIPES || !dsp.p[p].used)
		DSP_NO("deleting pipeline %u: missing", p);
	for (int i = 0; i < dsp.nm; i++) {
		if (!dsp.m[i].used || dsp.m[i].pipe != p)
			continue;
		if (dsp.m[i].state != ST_READY)
			DSP_NO("deleting pipeline %u: %s is in state %d", p,
			       dsp.m[i].name, dsp.m[i].state);
		dsp_forget(&dsp.m[i]);
	}
	dsp.p[p].used = 0;
	return 0;
}

static int dsp_message(uint32_t primary, uint32_t ext, const char *name,
		       const void *data, size_t len)
{
	uint32_t type = (primary >> 24) & 0x1f, p = (primary >> 16) & 0xff;

	if (primary & (1u << 30)) {
		switch (type) {
		case IPC4_MOD_INIT_INSTANCE:
			return dsp_init(primary, ext, name, data, len);
		case IPC4_MOD_BIND:
			return dsp_bind(primary, ext);
		case IPC4_MOD_UNBIND:
			return dsp_unbind(primary, ext);
		case IPC4_MOD_LARGE_CONFIG_SET:
			return dsp_config(primary, ext, data, len);
		case IPC4_MOD_DELETE_INSTANCE:
			return dsp_delete(primary & 0xffffff);
		}
		return 0;
	}
	switch (type) {
	case IPC4_GLB_CREATE_PIPELINE:
		if (p >= DSP_PIPES || dsp.p[p].used)
			DSP_NO("pipeline %u is taken", p);
		dsp.p[p].used = 1;
		dsp.p[p].state = ST_INIT;
		dsp.p[p].core = (ext >> 20) & 0xf;
		return 0;
	case IPC4_GLB_DELETE_PIPELINE:
		return dsp_pipe_delete(p);
	case IPC4_GLB_SET_PIPELINE_STATE:
		return dsp_set_state(primary, ext, data, len);
	}
	return 0;
}
