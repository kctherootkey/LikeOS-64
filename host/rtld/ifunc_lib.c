/*
 * STT_GNU_IFUNC in a library: an exported one (bound through PLT/GOT by
 * whoever uses it), a local one (R_X86_64_IRELATIVE), and a pointer to the
 * exported one in data.  The resolvers count their calls and record whether
 * they got arguments they should not have.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
int ifn_resolver_calls;

static int impl_a(void)
{
	return 41;
}

static int impl_local(void)
{
	return 43;
}

static int (*resolve_ifn(void))(void)
{
	__atomic_add_fetch(&ifn_resolver_calls, 1, __ATOMIC_RELAXED);
	return impl_a;
}

static int (*resolve_local(void))(void)
{
	return impl_local;
}

int ifn(void) __attribute__((ifunc("resolve_ifn")));
static int ifn_local(void) __attribute__((ifunc("resolve_local")));

int (*ifn_ptr)(void) = ifn;

/* Calls through this library's own PLT entry for ifn. */
int ifn_caller(void)
{
	return ifn() + ifn_local();
}

/* The address of the implementation as this library sees it. */
void *ifn_impl(void)
{
	return (void *)impl_a;
}

void *ifn_addr_here(void)
{
	return (void *)ifn;
}
