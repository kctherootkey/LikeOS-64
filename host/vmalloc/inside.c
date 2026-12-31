
/* Copied behind kernel/mm/vmalloc.c by test-vmalloc.sh: what the test asks
 * about its insides.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
void test_stop(const char *what, uint64_t a, uint64_t b);
int test_lock_held(void);
uint64_t test_check_tree(void);
uint64_t test_fit(uint64_t lo, uint64_t size);
void *test_piece_new(uint64_t pages, bool large, uint64_t phys, uint64_t *at);
void test_piece_drop(uint64_t at);
uint64_t test_slot_take(void);
void test_slot_free(uint64_t slot);
void test_stack_area(uint64_t *start, uint64_t *end);
uint64_t test_waiting(void);
void test_forget(void);
uint64_t test_used(bool large);
void test_set_counts(uint64_t counts);

int test_lock_held(void)
{
	return vm_lock.locked;
}

struct seen {
	uint64_t end, count;
};

static void check_node(const struct vm_piece *p, struct seen *s)
{
	uint64_t max = p->gap;
	int l = height(p->child[0]), r = height(p->child[1]);

	if (p->child[0])
		check_node(p->child[0], s);
	if (p->start < s->end)
		test_stop("pieces overlap or are not in order", p->start,
			  s->end);
	if (p->gap != p->start - s->end)
		test_stop("the gap in front of a piece", p->start, p->gap);
	s->end = p->end;
	s->count++;
	if (p->child[1])
		check_node(p->child[1], s);
	if (l - r > 1 || r - l > 1 || p->height != 1 + (l > r ? l : r))
		test_stop("the tree is not balanced", p->start, p->height);
	for (int i = 0; i < 2; i++)
		if (p->child[i] && p->child[i]->max_gap > max)
			max = p->child[i]->max_gap;
	if (max != p->max_gap)
		test_stop("the largest gap below a piece", p->start,
			  p->max_gap);
}

/* How many pieces there are, those given back too. */
uint64_t test_check_tree(void)
{
	struct seen s = { vm_start, 0 };
	uint64_t flags;

	spin_lock_irqsave(&vm_lock, &flags);
	check_node(vm_tree, &s);
	spin_unlock_irqrestore(&vm_lock, flags);
	if (s.end != vm_end.end)
		test_stop("the end is not the last", s.end, vm_end.end);
	return s.count - 2;
}

/* The search, and the same by looking at every gap. */
uint64_t test_fit(uint64_t lo, uint64_t size)
{
	uint64_t got = tree_fit(vm_tree, lo, size), want = 0;

	for (struct vm_piece *p = tree_from(0); p && !want;
	     p = p == &vm_end ? NULL : tree_from(p->end)) {
		uint64_t at = p->start - p->gap;

		if (at < lo)
			at = lo;
		if (at < p->start && p->start - at >= size)
			want = at;
	}
	if (got != want)
		test_stop("the first gap that fits", got, want);
	return got;
}

void *test_piece_new(uint64_t pages, bool large, uint64_t phys, uint64_t *at)
{
	struct vm_piece *p = piece_new(pages, large, phys);

	if (p) {
		*at = p->start;
		p->owns = false;
	}
	return p;
}
void test_piece_drop(uint64_t at)
{
	struct vm_piece *p = piece_take(at, false);
	struct vm_dead_list none = { 0, 0 };

	if (!p)
		test_stop("a piece is not found", at, 0);
	vm_give_back(p, &none, 1);
}

uint64_t test_slot_take(void)
{
	uint64_t flags, slot;

	spin_lock_irqsave(&vm_lock, &flags);
	slot = stack_slot_take();
	spin_unlock_irqrestore(&vm_lock, flags);
	return slot;
}
void test_slot_free(uint64_t slot)
{
	stack_slots_free(&slot, 1);
}
void test_stack_area(uint64_t *start, uint64_t *end)
{
	*start = stack_area.start;
	*end = stack_area.end;
}
/* Before a second vmalloc_init(), which the kernel never does. */
void test_forget(void)
{
	while (stack_kept_count) {
		uint64_t base = (uint64_t)stack_kept[--stack_kept_count];

		stack_unmap(base, (base - stack_area.start) / STACK_SLOT_BYTES);
	}
	vm_flush(true);
	vm_tree = NULL;
	vm_end = (struct vm_piece){ 0 };
}
uint64_t test_waiting(void)
{
	return vm_lazy;
}
/* The two counters of this processor. */
void test_set_counts(uint64_t counts)
{
	__asm__ volatile("movq %0, %%gs:%c1"
			 : : "r"(counts), "i"(PERCPU_PREEMPT_COUNT_OFFSET));
}
uint64_t test_used(bool large)
{
	return (large ? &vm_large : &vm_small)->used;
}
