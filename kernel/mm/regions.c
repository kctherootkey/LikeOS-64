/*
 * The search tree over a process's region table: see regions.h.
 *
 * A height-balanced (AVL) tree.  Its links are slot numbers inside the
 * records, and nothing is allocated here, so no operation can fail.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/mm/regions.h>
#include <kernel/uapi/bug.h>

void mm_regions_reset(task_t *t)
{
	t->mmap_tree = (struct mmap_tree){ 0 };
	t->mmap_hwm = 0;
	t->mmap_hint = 0;
}

/* The free space between `below', an end, and `above', a start. */
static inline uint64_t gap_between(uint64_t below, uint64_t above)
{
	return above > below ? above - below : 0;
}

/* Everything a node knows about the records below it, from its children.
 * False: it is what it knew before. */
static bool node_update(const task_t *t, mmap_region_t *r)
{
	const mmap_region_t *a = mm_region_slot(t, r->t_left);
	const mmap_region_t *b = mm_region_slot(t, r->t_right);
	uint64_t end = mm_region_end(r), gap = 0, lo = r->start, hi = end;
	unsigned ha = 0, hb = 0;

	if (a) {
		ha = a->t_height;
		lo = a->t_lo;
		gap = gap_between(a->t_hi, r->start);
		if (a->t_gap > gap)
			gap = a->t_gap;
	}
	if (b) {
		hb = b->t_height;
		hi = b->t_hi;
		if (b->t_gap > gap)
			gap = b->t_gap;
		if (gap_between(end, b->t_lo) > gap)
			gap = b->t_lo - end;
	}
	if (ha < hb)
		ha = hb;
	ha++;
	if (r->t_lo == lo && r->t_hi == hi && r->t_gap == gap &&
	    r->t_height == ha)
		return false;
	r->t_lo = lo;
	r->t_hi = hi;
	r->t_gap = gap;
	r->t_height = (uint8_t)ha;
	return true;
}

/* `was', a child of `parent' (or the root), is replaced by `now'. */
static void link_child(task_t *t, uint32_t parent, uint32_t was, uint32_t now)
{
	mmap_region_t *p = mm_region_slot(t, parent);

	if (!p)
		t->mmap_tree.root = (uint16_t)now;
	else if (p->t_left == was)
		p->t_left = (uint16_t)now;
	else
		p->t_right = (uint16_t)now;
	if (now)
		mm_region_slot(t, now)->t_parent = (uint16_t)parent;
}

/* Turn the tree at `x' so that its left (or right) child takes its place.
 * Returns that child. */
static mmap_region_t *rotate(task_t *t, mmap_region_t *x, bool left_up)
{
	uint32_t xi = mm_region_ref(t, x);
	uint32_t yi = left_up ? x->t_left : x->t_right;
	mmap_region_t *y = mm_region_slot(t, yi);
	uint32_t mi = left_up ? y->t_right : y->t_left;

	link_child(t, x->t_parent, xi, yi);
	if (left_up) {
		x->t_left = (uint16_t)mi;
		y->t_right = (uint16_t)xi;
	} else {
		x->t_right = (uint16_t)mi;
		y->t_left = (uint16_t)xi;
	}
	x->t_parent = (uint16_t)yi;
	if (mi)
		mm_region_slot(t, mi)->t_parent = (uint16_t)xi;
	node_update(t, x);
	node_update(t, y);
	return y;
}

static int node_height(const task_t *t, uint32_t ref)
{
	const mmap_region_t *r = mm_region_slot(t, ref);

	return r ? r->t_height : 0;
}

/* Bring the nodes from `r' upwards up to date, and into balance, as far as
 * something changes: a node looks at its own range and at what its children
 * know, so the ones above one that stays as it was stay as they were too. */
static void fix_upward(task_t *t, mmap_region_t *r)
{
	bool changed = true;

	while (r && changed) {
		int d = node_height(t, r->t_left) - node_height(t, r->t_right);

		if (d > 1) {
			mmap_region_t *c = mm_region_slot(t, r->t_left);

			if (node_height(t, c->t_left) <
			    node_height(t, c->t_right))
				rotate(t, c, false);
			r = rotate(t, r, true);
		} else if (d < -1) {
			mmap_region_t *c = mm_region_slot(t, r->t_right);

			if (node_height(t, c->t_right) <
			    node_height(t, c->t_left))
				rotate(t, c, true);
			r = rotate(t, r, false);
		} else {
			changed = node_update(t, r);
		}
		r = mm_region_slot(t, r->t_parent);
	}
}

/* A new leaf, where `parent' has no child yet. */
static void put_leaf(task_t *t, mmap_region_t *r, uint32_t parent, bool left)
{
	uint32_t me = mm_region_ref(t, r);

	WARN_ON_ONCE(t->mmap_tree.claimed != me); /* not the slot given out */
	t->mmap_tree.claimed = 0;
	r->t_left = 0;
	r->t_right = 0;
	r->t_parent = (uint16_t)parent;
	r->t_height = 0; /* nothing known yet: it changes in any case */
	if (!parent)
		t->mmap_tree.root = (uint16_t)me;
	else if (left)
		mm_region_slot(t, parent)->t_left = (uint16_t)me;
	else
		mm_region_slot(t, parent)->t_right = (uint16_t)me;
	r->in_use = true;
	t->mmap_tree.bytes += r->length;
	t->mmap_hint = me; /* the one that is used next, most likely */
	fix_upward(t, r);
}

void mm_region_insert(task_t *t, mmap_region_t *r)
{
	uint32_t at = t->mmap_tree.root, parent = 0;
	const mmap_region_t *below = NULL, *above = NULL;
	bool left = false;

	while (at) {
		mmap_region_t *p = mm_region_slot(t, at);

		parent = at;
		left = r->start < p->start;
		if (left)
			above = p;
		else
			below = p;
		at = left ? p->t_left : p->t_right;
	}
	WARN_ON_ONCE(!r->length || (below && mm_region_end(below) > r->start) ||
		     (above && above->start < mm_region_end(r)));
	put_leaf(t, r, parent, left);
}

void mm_region_cut(task_t *t, mmap_region_t *r, mmap_region_t *tail)
{
	uint32_t parent = mm_region_ref(t, r);
	bool left = false;

	WARN_ON_ONCE(!tail->length || tail->start <= r->start ||
		     mm_region_end(tail) != mm_region_end(r));
	t->mmap_tree.bytes -= tail->length;
	r->length -= tail->length;
	for (uint32_t at = r->t_right; at; at = mm_region_slot(t, at)->t_left) {
		parent = at;
		left = true;
	}
	/* Each node on the way up to `r' has a new lowest address. */
	put_leaf(t, tail, parent, left);
}

void mm_region_remove(task_t *t, mmap_region_t *r)
{
	uint32_t me = mm_region_ref(t, r), from;

	if (WARN_ON_ONCE(!r->in_use))
		return;
	if (r->t_left && r->t_right) {
		/* The next record above, which has no left child, takes the
		 * place of this one.  It and each node on the way up to it get
		 * a new lowest address, so the walk goes past it. */
		mmap_region_t *s = mm_region_slot(t, r->t_right);
		uint32_t si;

		while (s->t_left)
			s = mm_region_slot(t, s->t_left);
		si = mm_region_ref(t, s);
		from = s->t_parent;
		if (from == me) {
			from = si;
		} else {
			link_child(t, from, si, s->t_right);
			s->t_right = r->t_right;
			mm_region_slot(t, s->t_right)->t_parent = (uint16_t)si;
		}
		s->t_left = r->t_left;
		mm_region_slot(t, s->t_left)->t_parent = (uint16_t)si;
		link_child(t, r->t_parent, me, si);
	} else {
		from = r->t_parent;
		link_child(t, from, me, r->t_left ? r->t_left : r->t_right);
	}
	fix_upward(t, mm_region_slot(t, from));

	t->mmap_tree.bytes -= r->length;
	r->in_use = false;
	r->length = 0;
	r->t_right = t->mmap_tree.free;
	t->mmap_tree.free = (uint16_t)me;
}

void mm_region_join(task_t *t, mmap_region_t *r, mmap_region_t *next)
{
	uint64_t length = next->length;

	WARN_ON_ONCE(mm_region_end(r) != next->start);
	if (next->t_left) {
		mm_region_remove(t, next);
		mm_region_resize(t, r, r->start, r->length + length);
	} else {
		/* It hangs below `r': one way up does for both, as each node on
		 * it has a new lowest address. */
		r->length += length;
		t->mmap_tree.bytes += length;
		mm_region_remove(t, next);
	}
}

void mm_region_resize(task_t *t, mmap_region_t *r, uint64_t start,
		      uint64_t length)
{
	WARN_ON_ONCE(!length);
	t->mmap_tree.bytes += length - r->length;
	r->start = start;
	r->length = length;
	while (r && node_update(t, r))
		r = mm_region_slot(t, r->t_parent);
}

mmap_region_t *mm_region_first(const task_t *t)
{
	mmap_region_t *r = mm_region_slot(t, t->mmap_tree.root);

	while (r && r->t_left)
		r = mm_region_slot(t, r->t_left);
	return r;
}

mmap_region_t *mm_region_next(const task_t *t, const mmap_region_t *r)
{
	mmap_region_t *n = mm_region_slot(t, r->t_right);
	uint32_t me = mm_region_ref(t, r);

	if (n) {
		while (n->t_left)
			n = mm_region_slot(t, n->t_left);
		return n;
	}
	for (n = mm_region_slot(t, r->t_parent); n && n->t_right == me;
	     n = mm_region_slot(t, n->t_parent))
		me = mm_region_ref(t, n);
	return n;
}

mmap_region_t *mm_region_prev(const task_t *t, const mmap_region_t *r)
{
	mmap_region_t *n = mm_region_slot(t, r->t_left);
	uint32_t me = mm_region_ref(t, r);

	if (n) {
		while (n->t_right)
			n = mm_region_slot(t, n->t_right);
		return n;
	}
	for (n = mm_region_slot(t, r->t_parent); n && n->t_left == me;
	     n = mm_region_slot(t, n->t_parent))
		me = mm_region_ref(t, n);
	return n;
}

mmap_region_t *mm_region_search(task_t *t, uint64_t addr)
{
	/* Slots as distances in bytes from slot 0, which there is none: both
	 * children's are ready by the time the comparison is. */
	const uint64_t size = sizeof(mmap_region_t);
	const uint64_t slots = (uint64_t)t->mmap_regions - size;
	const uint64_t last = t->mmap_capacity * size;
	uint64_t at = t->mmap_tree.root * size, best = 0;
	mmap_region_t *r;

	/* Always down to a leaf, and without a jump that depends on `addr':
	 * the processor cannot guess those, and a wrong guess costs more than
	 * the steps saved by stopping at the record. */
	for (int n = 0; at && at <= last && n < MM_REGION_DEPTH; n++) {
		uint64_t left, right, below;

		r = (mmap_region_t *)(slots + at);
		left = r->t_left * size;
		right = r->t_right * size;
		below = -(uint64_t)(addr < mm_region_end(r));
		__asm__("" : "+r"(below)); /* (or the compiler makes a jump) */
		best ^= (best ^ at) & below;
		at = right ^ ((left ^ right) & below);
	}
	if (!best)
		return NULL;
	r = (mmap_region_t *)(slots + best);
	if (addr >= r->start)
		t->mmap_hint = mm_region_ref(t, r);
	return r;
}

/* The top of the highest gap of `length' bytes between the records of the
 * tree at `r'; there is one (t_gap says so). */
static uint64_t highest_gap_in(const task_t *t, const mmap_region_t *r,
			       uint64_t length)
{
	while (r) {
		const mmap_region_t *a = mm_region_slot(t, r->t_left);
		const mmap_region_t *b = mm_region_slot(t, r->t_right);

		if (b && b->t_gap >= length) {
			r = b;
			continue;
		}
		if (b && gap_between(mm_region_end(r), b->t_lo) >= length)
			return b->t_lo;
		if (a && gap_between(a->t_hi, r->start) >= length)
			return r->start;
		r = a;
	}
	return 0;
}

uint64_t mm_region_gap_below(const task_t *t, uint64_t ceiling,
			     uint64_t floor, uint64_t length)
{
	const mmap_region_t *r = mm_region_slot(t, t->mmap_tree.root), *top = NULL;
	uint64_t end;

	if (!length || ceiling < floor || ceiling - floor < length)
		return 0;

	/* The highest record that begins below the ceiling: is there room
	 * between the two? */
	while (r) {
		if (r->start < ceiling) {
			top = r;
			r = mm_region_slot(t, r->t_right);
		} else {
			r = mm_region_slot(t, r->t_left);
		}
	}
	end = ceiling;
	if (!top || mm_region_end(top) <= end - length)
		return end - length;

	/* No.  Then downwards from it, one whole subtree per step: what is
	 * left of it, and its next relative upwards that lies below. */
	for (r = top; r;) {
		const mmap_region_t *a = mm_region_slot(t, r->t_left);
		const mmap_region_t *p;
		uint64_t lo = r->start;

		if (a) {
			if (gap_between(a->t_hi, lo) >= length) {
				end = lo;
				goto found;
			}
			if (a->t_gap >= length) {
				end = highest_gap_in(t, a, length);
				goto found;
			}
			lo = a->t_lo;
		}
		p = mm_region_slot(t, r->t_parent);
		while (p && p->t_left == mm_region_ref(t, r)) {
			r = p;
			p = mm_region_slot(t, r->t_parent);
		}
		if (!p) {
			end = lo; /* below all records */
			goto found;
		}
		if (gap_between(mm_region_end(p), lo) >= length) {
			end = lo;
			goto found;
		}
		r = p;
	}
	return 0;
found:
	return end >= floor && end - floor >= length ? end - length : 0;
}
