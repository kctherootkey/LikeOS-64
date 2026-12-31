/* Host tests of the wireless compat layer (host/test-wifi.sh).
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "wltest"
#include <wl/compat.h>
#include <kernel/mm/page_use.h>

bool wl_mac_pton(const char *s, u8 *mac);

/* ---- module parameters registered by this file ---- */
static int p_int = 7;
static bool p_flag = 1;
static unsigned int p_uint;
static char p_str[8] = "none";
static int p_arr[4];
static unsigned int p_arr_n;
static char *p_charp;
module_param(p_int, int, 0444);
module_param(p_flag, bool, 0444);
module_param_named(uintp, p_uint, uint, 0444);
module_param_string(str, p_str, sizeof(p_str), 0444);
module_param_array(p_arr, int, &p_arr_n, 0444);
module_param(p_charp, charp, 0444);

static void t_params(void)
{
	wl_params_apply("root=/dev/sda2 wifi.wltest.p_int=-42 "
			"wifi.wltest.p_flag=0 wifi.wltest.uintp=0x10 "
			"wifi.wltest.str=abcdefghij wifi.other.x=1 "
			"wifi.wltest.p_arr=1,-2,3 wifi.wltest.p_charp=hello "
			"wifi.wltest.nosuch=1 quiet");
	T_EQ(p_int, -42);
	T_EQ(p_flag, 0);
	T_EQ(p_uint, 16);
	T_ASSERT(!kstrcmp(p_str, "none")); /* too long: refused */
	T_EQ(p_arr_n, 3);
	T_EQ(p_arr[1], -2);
	T_ASSERT(p_charp && !kstrcmp(p_charp, "hello"));
	T_EQ(wl_param_set("wltest", "str", "abc"), 0);
	T_ASSERT(!kstrcmp(p_str, "abc"));
	T_EQ(wl_param_set("wltest", "p_int", "x"), -EINVAL);
	T_EQ(wl_param_set("nomod", "p_int", "1"), -ENOENT);
	wl_kfree(p_charp);
	p_charp = NULL;
}

/* ---- bit operations ---- */
static void t_bitops(void)
{
	DECLARE_BITMAP(map, 200);
	DECLARE_BITMAP(other, 200);
	unsigned long bit, n = 0;
	u32 arr[7];

	bitmap_zero(map, 200);
	T_ASSERT(bitmap_empty(map, 200));
	set_bit(0, map);
	set_bit(63, map);
	set_bit(64, map);
	set_bit(199, map);
	T_ASSERT(test_bit(64, map) && !test_bit(65, map));
	T_EQ(find_first_bit(map, 200), 0);
	T_EQ(find_next_bit(map, 200, 1), 63);
	T_EQ(find_next_bit(map, 200, 65), 199);
	T_EQ(find_next_bit(map, 199, 65), 199); /* size bounds */
	T_EQ(find_last_bit(map, 200), 199);
	T_EQ(find_last_bit(map, 199), 64);
	T_EQ(find_first_zero_bit(map, 200), 1);
	for_each_set_bit(bit, map, 200)
		n++;
	T_EQ(n, 4);
	T_EQ(bitmap_weight(map, 200), 4);
	T_EQ(bitmap_weight(map, 199), 3);
	T_ASSERT(test_and_set_bit(5, map) == 0);
	T_ASSERT(test_and_set_bit(5, map) == 1);
	T_ASSERT(test_and_clear_bit(5, map) == 1);
	T_ASSERT(__test_and_change_bit(6, map) == 0 && test_bit(6, map));
	clear_bit(6, map);
	bitmap_fill(other, 200);
	T_ASSERT(bitmap_full(other, 200));
	T_ASSERT(bitmap_subset(map, other, 200));
	bitmap_clear(other, 60, 10);
	T_ASSERT(!test_bit(64, other) && test_bit(70, other));
	T_ASSERT(bitmap_intersects(map, other, 200));
	bitmap_zero(other, 200);
	bitmap_set(other, 10, 70);
	T_EQ(bitmap_weight(other, 200), 70);
	T_EQ(bitmap_find_next_zero_area(other, 200, 0, 5, 0), 0);
	T_EQ(bitmap_find_next_zero_area(other, 200, 1, 8, 7), 80);
	bitmap_shift_left(map, other, 3, 200);
	T_ASSERT(test_bit(13, map) && !test_bit(12, map) && test_bit(82, map));
	bitmap_to_arr32(arr, map, 200);
	bitmap_zero(other, 200);
	bitmap_from_arr32(other, arr, 200);
	T_ASSERT(bitmap_equal(map, other, 200));
	T_EQ(GENMASK(7, 4), 0xf0);
	T_EQ(GENMASK_ULL(63, 62), 0xC000000000000000ULL);
	T_EQ(FIELD_GET(GENMASK(11, 8), 0xabcd), 0xb);
	T_EQ(FIELD_PREP(GENMASK(11, 8), 0x3), 0x300);
	T_EQ(u32_get_bits(0xabcd, 0xff0), 0xbc);
	T_EQ(le16_to_cpu(le16_encode_bits(5, 0x70)), 0x50);
	T_EQ(le32_get_bits(cpu_to_le32(0x12345678), 0xff00), 0x56);
	T_EQ(hweight32(0xf0f0), 8);
	T_EQ(fls(0x80), 8);
	T_EQ(ffs(0x80), 8);
	T_EQ(__ffs(0x80), 7);
	T_EQ(ilog2(4096), 12);
	T_EQ(roundup_pow_of_two(33), 64);
	T_EQ(rounddown_pow_of_two(33), 32);
	T_EQ(order_base_2(33), 6);
	T_EQ(get_order(4097), 1);
	T_EQ(cpu_to_be16(0x1234), 0x3412);
	T_EQ(get_unaligned_le24((const u8[]){ 1, 2, 3 }), 0x030201);
	T_EQ(DIV_ROUND_UP(10, 3), 4);
	T_EQ(clamp(15, 0, 10), 10);
	T_EQ(sign_extend32(0x80, 7), -128);
	T_EQ(bitrev8(0x01), 0x80);
	{
		static const u16 s_cpu = cpu_to_le16(0x1234); /* constant */

		T_EQ(s_cpu, 0x1234);
	}
}

/* ---- formatting, strings, parsing ---- */
static int fmt_eq(const char *want, const char *fmt, ...)
{
	char buf[160];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = wl_vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (kstrcmp(buf, want) || n != (int)kstrlen(want)) {
		kprintf("  got \"%s\" (%d), want \"%s\"\n", buf, n, want);
		return 0;
	}
	return 1;
}

static void t_format(void)
{
	static const u8 mac[6] = { 0x00, 0x1b, 0x2c, 0xaa, 0xbb, 0xff };
	static const u8 ip4[4] = { 192, 168, 1, 254 };
	static const u8 ip6[16] = { 0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0,
				    0,	  0,	0,    0,    0, 0, 0, 1 };
	static const u8 hex[4] = { 0xde, 0xad, 0xbe, 0xef };
	guid_t g;
	char small[6];
	int n;

	T_ASSERT(fmt_eq("x=  42|-7   |00042|+5", "x=%4d|%-5d|%05d|%+d", 42, -7, 42, 5));
	T_ASSERT(fmt_eq("ff 0xff FF 377", "%x %#x %X %o", 255, 255, 255, 255));
	T_ASSERT(fmt_eq("18446744073709551615 -9223372036854775808",
			"%llu %lld", ~0ULL, (long long)(-9223372036854775807LL - 1)));
	T_ASSERT(fmt_eq("12 ab -3", "%zu %hhx %hd", (size_t)12, 0x1ab, 65533));
	T_ASSERT(fmt_eq("[abc][  abc][abc  ][ab]", "[%s][%5s][%-5s][%.2s]", "abc", "abc", "abc", "abc"));
	T_ASSERT(fmt_eq("c% (null)", "%c%% %s", 'c', (char *)NULL));
	T_ASSERT(fmt_eq("00:1b:2c:aa:bb:ff", "%pM", mac));
	T_ASSERT(fmt_eq("ff:bb:aa:2c:1b:00", "%pMR", mac));
	T_ASSERT(fmt_eq("001b2caabbff!", "%pm!", mac));
	T_ASSERT(fmt_eq("192.168.1.254", "%pI4", ip4));
	T_ASSERT(fmt_eq("2001:db8::1", "%pI6c", ip6));
	T_ASSERT(fmt_eq("de ad be ef", "%*ph", 4, hex));
	T_ASSERT(fmt_eq("deadbeef", "%*phN", 4, hex));
	T_ASSERT(fmt_eq("de:ad", "%*phC", 2, hex));
	T_ASSERT(fmt_eq("-ENOMEM", "%pe", ERR_PTR(-ENOMEM)));
	T_EQ(guid_parse("8f0c6c9b-1a2b-4c3d-8e4f-001122334455", &g), 0);
	T_ASSERT(fmt_eq("8f0c6c9b-1a2b-4c3d-8e4f-001122334455", "%pUl", &g));
	T_EQ(g.b[0], 0x9b);
	/* Addresses: never as they are, but for %px; no key here. */
	T_ASSERT(fmt_eq("[(____ptrval____)] 0000000000000000!", "[%p] %pK!",
			(void *)0x1234, (void *)0x1234));
	T_ASSERT(fmt_eq("[0000000000001234][(null)]", "[%px][%p]",
			(void *)0x1234, NULL));
	T_ASSERT(fmt_eq("[    (null)][(null)    ]", "[%10p][%-10p]", NULL,
			NULL));
	T_ASSERT(fmt_eq("0x0000000000001234 0x0000000000001234!", "%pS %pSb!",
			(void *)0x1234, (void *)0x1234));
	n = wl_snprintf(small, sizeof(small), "%s", "hello world");
	T_EQ(n, 11);
	T_ASSERT(!kstrcmp(small, "hello"));
	T_EQ(wl_scnprintf(small, sizeof(small), "%d", 1234567), 5);
	{
		char *s = kasprintf(GFP_KERNEL, "%s-%d", "wlan", 3);

		T_ASSERT(s && !kstrcmp(s, "wlan-3"));
		wl_kfree(s);
	}
	{
		char buf[16];
		ssize_t r = sized_strscpy(buf, "0123456789abcdefXYZ", sizeof(buf));

		T_EQ(r, -E2BIG);
		T_EQ(kstrlen(buf), 15);
		T_EQ(strscpy(buf, "ok"), 2);
	}
}

static void t_parse(void)
{
	unsigned long ul;
	int i;
	u8 u8v;
	s8 s8v;
	bool b;
	u8 mac[6];
	unsigned int a, c;
	char word[8];

	T_EQ(kstrtoul("0x1f\n", 0, &ul), 0);
	T_EQ(ul, 31);
	T_EQ(kstrtoint("-17", 10, &i), 0);
	T_EQ(i, -17);
	T_EQ(kstrtoint("2147483648", 10, &i), -ERANGE);
	T_EQ(kstrtou8("256", 10, &u8v), -ERANGE);
	T_EQ(kstrtos8("-128", 10, &s8v), 0);
	T_EQ(s8v, -128);
	T_EQ(kstrtoul("12x", 10, &ul), -EINVAL);
	T_EQ(kstrtoul("", 10, &ul), -EINVAL);
	T_EQ(kstrtobool("on", &b), 0);
	T_ASSERT(b);
	T_EQ(kstrtobool("N", &b), 0);
	T_ASSERT(!b);
	T_ASSERT(wl_mac_pton("00:11:22:aa:BB:cc", mac));
	T_EQ(mac[4], 0xbb);
	T_ASSERT(!wl_mac_pton("00:11:22:aa:BB", mac));
	/* a string that fails late leaves the address as it was (callers
	 * keep their default) */
	T_ASSERT(!wl_mac_pton("02:03:04:05:06:zz", mac));
	T_EQ(mac[0], 0x00);
	T_EQ(mac[4], 0xbb);
	T_EQ(wl_sscanf("10 0x20 word", "%u %x %7s", &a, &c, word), 3);
	T_EQ(a, 10);
	T_EQ(c, 0x20);
	T_ASSERT(!kstrcmp(word, "word"));
	T_EQ(hex2bin(mac, "a0b1c2", 3), 0);
	T_EQ(mac[2], 0xc2);
	T_EQ(hex2bin(mac, "zz", 1), -EINVAL);
	T_EQ(match_string((const char *const[]){ "a", "bb", "c" }, 3, "bb"), 1);
	T_ASSERT(sysfs_streq("abc\n", "abc"));
	T_ASSERT(wl_strstr("hello world", "o w") != NULL);
	T_EQ(wl_strncasecmp("HeLLo", "hello", 5), 0);
}

/* ---- allocation ---- */
static void t_alloc(void)
{
	struct wl_alloc_stats st0, st1;
	unsigned long flags;
	u8 *p, *q;
	void *atomic_objs[8];

	p = kzalloc(100, GFP_KERNEL);
	T_ASSERT(p && mem_is_zero(p, 100));
	kmemset(p, 0x5a, 100);
	q = krealloc(p, 3000, GFP_KERNEL | __GFP_ZERO);
	T_ASSERT(q && q[99] == 0x5a && q[100] == 0 && q[2999] == 0);
	q = krealloc(q, 10, GFP_KERNEL); /* shrink: kept */
	T_ASSERT(q && q[9] == 0x5a);
	kfree(q);
	kfree(NULL);
	kfree(ZERO_SIZE_PTR);
	T_ASSERT(kmalloc(0, GFP_KERNEL) == ZERO_SIZE_PTR);
	/* vmalloc of nothing fails, unlike kmalloc and kvmalloc */
	T_ASSERT(vmalloc(0) == NULL);
	T_ASSERT(vzalloc(0) == NULL);
	T_ASSERT(vmalloc_array(0, 8) == NULL);
	T_ASSERT(vcalloc(4, 0) == NULL);
	T_ASSERT(vmalloc_array(1UL << 62, 8) == NULL);
	T_ASSERT(kvmalloc(0, GFP_KERNEL) == ZERO_SIZE_PTR);
	p = vzalloc(64);
	T_ASSERT(p && mem_is_zero(p, 64));
	vfree(p);
	T_ASSERT(kmalloc_array(1UL << 62, 8, GFP_KERNEL) == NULL);
	p = kmemdup("abc", 4, GFP_KERNEL);
	T_ASSERT(p && !kstrcmp((char *)p, "abc"));
	kfree_sensitive(p);
	{
		char *s = kstrndup("abcdef", 3, GFP_KERNEL);

		T_ASSERT(s && !kstrcmp(s, "abc"));
		kfree(s);
	}

	/* Interrupts off: the reserve serves, frees are deferred. */
	wl_alloc_drain();
	wl_alloc_get_stats(&st0);
	local_irq_save(flags);
	for (int i = 0; i < 8; i++) {
		atomic_objs[i] = kmalloc(200, GFP_ATOMIC);
		T_ASSERT(atomic_objs[i]);
	}
	T_ASSERT(kmalloc(8192, GFP_ATOMIC | __GFP_NOWARN) == NULL);
	for (int i = 0; i < 8; i++)
		kfree(atomic_objs[i]);
	local_irq_restore(flags);
	wl_alloc_get_stats(&st1);
	T_EQ(st1.atomic_served - st0.atomic_served, 8);
	T_EQ(st1.deferred_frees - st0.deferred_frees, 8);
	T_EQ(st1.atomic_failed - st0.atomic_failed, 1);
	wl_alloc_drain();

	/* Object caches honour the alignment. */
	{
		struct kmem_cache *c = kmem_cache_create("t", 100, 256, 0, NULL);
		void *objs[16];

		T_ASSERT(c);
		for (int i = 0; i < 16; i++) {
			objs[i] = kmem_cache_zalloc(c, GFP_KERNEL);
			T_ASSERT(objs[i] && IS_ALIGNED((unsigned long)objs[i], 256));
			T_ASSERT(mem_is_zero(objs[i], 100));
		}
		for (int i = 0; i < 16; i++)
			kmem_cache_free(c, objs[i]);
		kmem_cache_destroy(c);
	}
	/* Per-CPU copies are separate and cache-line apart. */
	{
		u64 *pc = alloc_percpu(u64);
		int cpu;

		T_ASSERT(pc);
		for_each_possible_cpu(cpu)
			*per_cpu_ptr(pc, cpu) = (u64)cpu * 3;
		for_each_possible_cpu(cpu)
			T_EQ(*per_cpu_ptr(pc, cpu), (u64)cpu * 3);
		T_EQ((char *)per_cpu_ptr(pc, 1) - (char *)per_cpu_ptr(pc, 0), 64);
		free_percpu(pc);
	}
	/* Pages: aligned to their order, use-counted. */
	{
		size_t before = wl_host_pages_in_use();
		struct page *pg = alloc_pages(GFP_KERNEL | __GFP_ZERO, 2);

		T_ASSERT(pg);
		T_ASSERT(IS_ALIGNED(page_to_phys(pg), 4 * PAGE_SIZE));
		T_ASSERT(mem_is_zero(page_address(pg), 4 * PAGE_SIZE));
		get_page(pg);
		T_EQ(page_ref_count(pg), 2);
		/* the counts are the kernel's page-use registry, which the
		 * network stack's skb fragments drop their uses in */
		T_EQ(page_use_count(pg), 2);
		page_use_put(pg);
		T_EQ(page_ref_count(pg), 1);
		page_use_get(pg);
		put_page(pg);
		T_EQ(wl_host_pages_in_use(), before + 4);
		__free_pages(pg, 2);
		T_EQ(wl_host_pages_in_use(), before);
	}
}

/* ---- managed resources ---- */
static int g_order[8], g_norder;

static void act(void *d)
{
	g_order[g_norder++] = (int)(uintptr_t)d;
}

static void t_devres(void)
{
	struct device dev = { 0 };
	void *a, *b;

	device_initialize(&dev);
	dev_set_name(&dev, "test%d", 1);
	T_ASSERT(!kstrcmp(dev_name(&dev), "test1"));
	a = devm_kzalloc(&dev, 64, GFP_KERNEL);
	b = devm_kmalloc_array(&dev, 4, 100, GFP_KERNEL);
	T_ASSERT(a && b && mem_is_zero(a, 64));
	T_EQ(devm_add_action(&dev, act, (void *)1), 0);
	T_EQ(devm_add_action(&dev, act, (void *)2), 0);
	T_EQ(devm_add_action(&dev, act, (void *)3), 0);
	devm_remove_action(&dev, act, (void *)2);
	devm_kfree(&dev, a);
	{
		char *s = devm_kasprintf(&dev, GFP_KERNEL, "x%d", 5);

		T_ASSERT(s && !kstrcmp(s, "x5"));
		s = devm_krealloc(&dev, s, 64, GFP_KERNEL);
		T_ASSERT(s && !kstrcmp(s, "x5"));
		/* shrinking keeps the allocation */
		T_ASSERT(devm_krealloc(&dev, s, 8, GFP_KERNEL) == s);
	}
	{
		/* a zero-size allocation is no resource: growing it is a
		 * fresh allocation, not a read through ZERO_SIZE_PTR */
		u8 *z = devm_kmalloc(&dev, 0, GFP_KERNEL);

		T_ASSERT(z == ZERO_SIZE_PTR);
		z = devm_krealloc(&dev, z, 16, GFP_KERNEL | __GFP_ZERO);
		T_ASSERT(z && z != ZERO_SIZE_PTR && mem_is_zero(z, 16));
		devm_kfree(&dev, z);
	}
	g_norder = 0;
	wl_devres_release_all(&dev);
	T_EQ(g_norder, 2);
	T_EQ(g_order[0], 3); /* newest first */
	T_EQ(g_order[1], 1);
	T_ASSERT(list_empty(&dev.devres_head));
	{
		dma_addr_t h;
		size_t before = wl_host_pages_in_use();
		void *v = dmam_alloc_coherent(&dev, 5000, &h, GFP_KERNEL);

		T_ASSERT(v && h);
		T_EQ(wl_host_pages_in_use(), before + 2);
		wl_devres_release_all(&dev);
		T_EQ(wl_host_pages_in_use(), before);
	}
}

/* ---- DMA ---- */
static void t_dma(void)
{
	struct device dev = { 0 };
	struct dma_pool *pool;
	dma_addr_t h, hs[300];
	void *v, *vs[300];
	size_t before = wl_host_pages_in_use();
	struct kdma_stats st;

	device_initialize(&dev);
	T_EQ(dma_set_mask_and_coherent(&dev, DMA_BIT_MASK(64)), 0);
	/* Coherent: zeroed, aligned to its power-of-two size. */
	v = dma_alloc_coherent(&dev, 3 * PAGE_SIZE, &h, GFP_KERNEL);
	T_ASSERT(v && IS_ALIGNED(h, 4 * PAGE_SIZE));
	T_ASSERT(mem_is_zero(v, 3 * PAGE_SIZE));
	T_ASSERT(virt_to_phys(v) == h);
	dma_free_coherent(&dev, 3 * PAGE_SIZE, v, h);
	/* Large: 2 MB on a 2 MB physical boundary (above the arena's own
	 * 1 MB start alignment). */
	v = dma_alloc_coherent(&dev, 2 << 20, &h, GFP_KERNEL);
	T_ASSERT(v && IS_ALIGNED(h, 2 << 20));
	dma_free_coherent(&dev, 2 << 20, v, h);
	/* A mask nothing fits under. */
	T_EQ(dma_set_mask_and_coherent(&dev, DMA_BIT_MASK(24)), 0);
	v = dma_alloc_coherent(&dev, PAGE_SIZE, &h, GFP_KERNEL);
	T_ASSERT(v && h + PAGE_SIZE - 1 <= DMA_BIT_MASK(24));
	dma_free_coherent(&dev, PAGE_SIZE, v, h);
	T_ASSERT(dma_alloc_coherent(&dev, 20 << 20, &h, GFP_KERNEL) == NULL);
	T_EQ(dma_set_mask_and_coherent(&dev, DMA_BIT_MASK(16)), -EIO);
	T_EQ(dma_set_mask_and_coherent(&dev, DMA_BIT_MASK(32)), 0);

	/* Pool: 200-byte blocks, 64-aligned, never across 512. */
	pool = dma_pool_create("t", &dev, 200, 64, 512);
	T_ASSERT(pool);
	for (int i = 0; i < 300; i++) {
		vs[i] = dma_pool_zalloc(pool, GFP_ATOMIC, &hs[i]);
		T_ASSERT(vs[i]);
		T_ASSERT(IS_ALIGNED(hs[i], 64));
		T_ASSERT(hs[i] / 512 == (hs[i] + 199) / 512);
		T_ASSERT(virt_to_phys(vs[i]) == hs[i]);
		T_ASSERT(mem_is_zero(vs[i], 200));
		kmemset(vs[i], i & 0xff, 200);
		for (int j = 0; j < i; j += 37)
			T_ASSERT(hs[j] != hs[i]);
	}
	T_EQ(kdma_pool_in_use(pool), 300);
	for (int i = 0; i < 300; i += 2)
		dma_pool_free(pool, vs[i], hs[i]);
	/* A double free is refused (and warned about). */
	{
		int w = g_test_warnings;

		dma_pool_free(pool, vs[0], hs[0]);
		T_ASSERT(g_test_warnings > w);
		g_test_warnings = w;
	}
	for (int i = 1; i < 300; i += 2)
		dma_pool_free(pool, vs[i], hs[i]);
	T_EQ(kdma_pool_in_use(pool), 0);
	dma_pool_destroy(pool);

	/* Streaming: a heap buffer has no physical address: it bounces. */
	{
		u8 *buf = kmalloc(1500, GFP_KERNEL);
		dma_addr_t a;

		for (int i = 0; i < 1500; i++)
			buf[i] = (u8)i;
		a = dma_map_single(&dev, buf, 1500, DMA_TO_DEVICE);
		T_ASSERT(!dma_mapping_error(&dev, a));
		T_ASSERT(kmemcmp(phys_to_virt(a), buf, 1500) == 0);
		dma_unmap_single(&dev, a, 1500, DMA_TO_DEVICE);

		a = dma_map_single(&dev, buf, 1500, DMA_FROM_DEVICE);
		T_ASSERT(!dma_mapping_error(&dev, a));
		kmemset(phys_to_virt(a), 0xab, 1500); /* the device writes */
		dma_sync_single_for_cpu(&dev, a + 100, 10, DMA_FROM_DEVICE);
		T_EQ(buf[105], 0xab);
		T_EQ(buf[99], 99);
		dma_unmap_single(&dev, a, 1500, DMA_FROM_DEVICE);
		T_EQ(buf[1499], 0xab);
		kfree(buf);
	}
	/* A direct-mapped page maps without bouncing. */
	{
		struct page *pg = alloc_page(GFP_KERNEL);
		u64 b0;
		dma_addr_t a;

		kdma_get_stats(&st);
		b0 = st.bounces;
		a = dma_map_page(&dev, pg, 128, 256, DMA_BIDIRECTIONAL);
		T_EQ(a, page_to_phys(pg) + 128);
		dma_unmap_page(&dev, a, 256, DMA_BIDIRECTIONAL);
		kdma_get_stats(&st);
		T_EQ(st.bounces, b0);
		__free_page(pg);
	}
	/* Masks narrower than the 4 GB the ordinary allocation prefers (b43's
	 * 30-bit engines; here 24 bits, the arena being 64 MB): with the
	 * ordinary allocation serving from the top, coherent memory and
	 * bounce buffers still come from below the mask, never above it. */
	{
		const u64 m24 = DMA_BIT_MASK(24);
		struct page *pg;
		u64 lowp[4096];
		int nlow = 0;
		u8 *pv;
		dma_addr_t a;

		wl_host_alloc_top_down = 1;
		T_EQ(dma_set_mask_and_coherent(&dev, m24), 0);
		v = dma_alloc_coherent(&dev, 2 * PAGE_SIZE, &h, GFP_KERNEL);
		T_ASSERT(v && h + 2 * PAGE_SIZE - 1 <= m24);
		T_ASSERT(IS_ALIGNED(h, 2 * PAGE_SIZE) && mem_is_zero(v, 2 * PAGE_SIZE));
		dma_free_coherent(&dev, 2 * PAGE_SIZE, v, h);
		/* a page the device cannot reach bounces below the mask */
		pg = alloc_page(GFP_KERNEL);
		T_ASSERT(pg && page_to_phys(pg) > m24);
		pv = page_address(pg);
		for (int i = 0; i < 512; i++)
			pv[i] = (u8)(i * 7);
		a = dma_map_page(&dev, pg, 0, 512, DMA_BIDIRECTIONAL);
		T_ASSERT(!dma_mapping_error(&dev, a) && a + 511 <= m24);
		T_ASSERT(kmemcmp(phys_to_virt(a), pv, 512) == 0);
		kmemset(phys_to_virt(a), 0x5a, 512); /* the device writes */
		dma_unmap_page(&dev, a, 512, DMA_BIDIRECTIONAL);
		T_EQ(pv[0], 0x5a);
		T_EQ(pv[511], 0x5a);
		/* nothing free below the mask: refused, never served above */
		for (;;) {
			u64 p = mm_allocate_contiguous_pages_below(1, 1, m24);

			if (!p)
				break;
			T_ASSERT(p + PAGE_SIZE - 1 <= m24 && nlow < 4096);
			lowp[nlow++] = p;
		}
		T_ASSERT(nlow > 0);
		T_ASSERT(dma_alloc_coherent(&dev, PAGE_SIZE, &h, GFP_KERNEL) == NULL);
		a = dma_map_page(&dev, pg, 0, 64, DMA_TO_DEVICE);
		T_ASSERT(dma_mapping_error(&dev, a));
		for (int i = 0; i < nlow; i++)
			mm_free_contiguous_pages(lowp[i], 1);
		/* the limited allocation honours alignment too */
		{
			u64 p = mm_allocate_contiguous_pages_below(4, 4, m24);

			T_ASSERT(p && IS_ALIGNED(p, 4 * PAGE_SIZE) &&
				 p + 4 * PAGE_SIZE - 1 <= m24);
			mm_free_contiguous_pages(p, 4);
		}
		__free_page(pg);
		wl_host_alloc_top_down = 0;
		T_EQ(dma_set_mask_and_coherent(&dev, DMA_BIT_MASK(32)), 0);
	}
	kdma_get_stats(&st);
	T_EQ(st.bounce_live, 0);
	T_EQ(wl_host_pages_in_use(), before);
}

/* ---- xarray / idr ---- */
#define XN 4096
static void *xref[XN];

static void t_idr(void)
{
	DEFINE_XARRAY(xa);
	struct idr idr;
	unsigned long idx;
	void *e;
	int id, count;

	/* Random operations against a plain array. */
	for (int round = 0; round < 60000; round++) {
		unsigned long i = random_u32() % XN;
		unsigned int op = random_u32() % 3;

		if (op < 2) {
			void *v = xa_mk_value(random_u32() & 0xffff);
			void *old = xa_store(&xa, i, v, GFP_KERNEL);

			T_ASSERT(!xa_is_err(old));
			T_ASSERT(old == xref[i]);
			xref[i] = v;
		} else {
			T_ASSERT(xa_erase(&xa, i) == xref[i]);
			xref[i] = NULL;
		}
		if (round % 997 == 0) {
			for (unsigned long k = 0; k < XN; k++)
				T_ASSERT(xa_load(&xa, k) == xref[k]);
		}
	}
	count = 0;
	xa_for_each(&xa, idx, e) {
		T_ASSERT(xref[idx] == e);
		count++;
	}
	for (int k = 0; k < XN; k++)
		count -= xref[k] != NULL;
	T_EQ(count, 0);
	/* Sparse, huge indices. */
	T_ASSERT(!xa_is_err(xa_store(&xa, 1UL << 40, xa_mk_value(5), GFP_KERNEL)));
	T_ASSERT(xa_load(&xa, 1UL << 40) == xa_mk_value(5));
	T_ASSERT(!xa_is_err(xa_store(&xa, ULONG_MAX, xa_mk_value(6), GFP_KERNEL)));
	T_ASSERT(xa_load(&xa, ULONG_MAX) == xa_mk_value(6));
	idx = (1UL << 40) - 3;
	T_ASSERT(xa_find(&xa, &idx, ULONG_MAX, XA_PRESENT) == xa_mk_value(5));
	T_EQ(idx, 1UL << 40);
	T_EQ(xa_insert(&xa, 1UL << 40, xa_mk_value(1), GFP_KERNEL), -EBUSY);
	xa_destroy(&xa);
	kmemset(xref, 0, sizeof(xref));
	T_ASSERT(xa_empty(&xa));

	/* idr: lowest free, ranges, reuse, cyclic. */
	idr_init(&idr);
	for (int i = 0; i < 200; i++)
		T_EQ(idr_alloc(&idr, xa_mk_value(i), 0, 0, GFP_KERNEL), i);
	T_ASSERT(idr_remove(&idr, 77) == xa_mk_value(77));
	T_EQ(idr_alloc(&idr, xa_mk_value(1000), 0, 0, GFP_KERNEL), 77);
	T_EQ(idr_alloc(&idr, xa_mk_value(1), 150, 160, GFP_KERNEL), -ENOSPC);
	T_EQ(idr_alloc(&idr, xa_mk_value(1), 500, 600, GFP_KERNEL), 500);
	T_ASSERT(idr_find(&idr, 500) == xa_mk_value(1));
	T_ASSERT(idr_replace(&idr, xa_mk_value(2), 500) == xa_mk_value(1));
	T_ASSERT(IS_ERR(idr_replace(&idr, xa_mk_value(2), 501)));
	id = 0;
	count = 0;
	idr_for_each_entry(&idr, e, id)
		count++;
	T_EQ(count, 201);
	/* Fill a 64-slot leaf completely, then allocate past it. */
	T_EQ(idr_alloc(&idr, xa_mk_value(1), 0, 0, GFP_KERNEL), 200);
	idr_destroy(&idr);
	idr_init_base(&idr, 1);
	T_EQ(idr_alloc(&idr, xa_mk_value(1), 0, 0, GFP_KERNEL), 1);
	T_EQ(idr_alloc_cyclic(&idr, xa_mk_value(1), 1, 4, GFP_KERNEL), 2);
	T_EQ(idr_alloc_cyclic(&idr, xa_mk_value(1), 1, 4, GFP_KERNEL), 3);
	idr_remove(&idr, 2);
	T_EQ(idr_alloc_cyclic(&idr, xa_mk_value(1), 1, 4, GFP_KERNEL), 2);
	T_EQ(idr_alloc_cyclic(&idr, NULL, 1, 4, GFP_KERNEL), -ENOSPC);
	idr_destroy(&idr);
	/* xa_alloc with ALLOC1 never hands out 0; a full range is -EBUSY. */
	{
		DEFINE_XARRAY_ALLOC1(xa1);
		u32 aid;

		T_EQ(xa_alloc(&xa1, &aid, xa_mk_value(1), XA_LIMIT(0, 3), GFP_KERNEL), 0);
		T_EQ(aid, 1);
		T_EQ(xa_alloc(&xa1, &aid, NULL, XA_LIMIT(0, 3), GFP_KERNEL), 0);
		T_EQ(aid, 2);
		T_ASSERT(xa_load(&xa1, 2) == NULL); /* reserved, reads NULL */
		T_EQ(xa_alloc(&xa1, &aid, xa_mk_value(3), XA_LIMIT(0, 3), GFP_KERNEL), 0);
		T_EQ(aid, 3);
		T_EQ(xa_alloc(&xa1, &aid, xa_mk_value(4), XA_LIMIT(0, 3), GFP_KERNEL), -EBUSY);
		xa_destroy(&xa1);
	}
	/* Thousands of ids across many leaves. */
	idr_init(&idr);
	for (int i = 0; i < 5000; i++)
		T_EQ(idr_alloc(&idr, xa_mk_value(i), 0, 0, GFP_ATOMIC), i);
	for (int i = 0; i < 5000; i += 3)
		idr_remove(&idr, (unsigned long)i);
	for (int i = 0; i < 5000; i += 3)
		T_EQ(idr_alloc(&idr, xa_mk_value(i), 0, 0, GFP_KERNEL), i);
	T_EQ(idr_alloc(&idr, xa_mk_value(1), 0, 0, GFP_KERNEL), 5000);
	idr_destroy(&idr);
	rcu_barrier(); /* the freed nodes */
}

/* ---- RCU ---- */
#define RCU_MAGIC 0x5243554fu
struct robj {
	u32 magic;
	u32 gen;
	struct rcu_head rcu;
};
static struct robj __rcu *g_robj;
static volatile int g_rcu_stop, g_rcu_running;
static volatile unsigned long g_rcu_reads;

static void rcu_reader(void *arg)
{
	h_set_sim_cpu((int)(uintptr_t)arg);
	__atomic_fetch_add(&g_rcu_running, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&g_rcu_stop, __ATOMIC_ACQUIRE)) {
		struct robj *o;

		rcu_read_lock();
		o = rcu_dereference(g_robj);
		if (o) {
			T_EQ(o->magic, RCU_MAGIC);
			for (int i = 0; i < 50; i++)
				__asm__ volatile("" ::: "memory");
			T_EQ(o->magic, RCU_MAGIC);
		}
		rcu_read_unlock();
		__atomic_fetch_add(&g_rcu_reads, 1, __ATOMIC_RELAXED);
		if ((g_rcu_reads & 63) == 0)
			h_yield();
	}
	__atomic_fetch_sub(&g_rcu_running, 1, __ATOMIC_RELEASE);
}

static volatile int g_cb_count;

static void robj_cb(struct rcu_head *h)
{
	struct robj *o = container_of(h, struct robj, rcu);

	o->magic = 0xdead;
	wl_kfree(o);
	__atomic_fetch_add(&g_cb_count, 1, __ATOMIC_RELEASE);
}

static void t_rcu(void)
{
	unsigned long gp0 = wl_rcu_gp_count();

	g_rcu_stop = 0;
	for (int i = 0; i < WL_HOST_CPUS; i++)
		sched_add_task(rcu_reader, (void *)(uintptr_t)i, NULL, 0);
	while (g_rcu_running < WL_HOST_CPUS)
		h_yield();
	/* synchronize_rcu replacement. */
	for (int i = 0; i < 300; i++) {
		struct robj *n = kzalloc(sizeof(*n), GFP_KERNEL), *old;

		n->magic = RCU_MAGIC;
		n->gen = (u32)i;
		old = rcu_replace_pointer(g_robj, n, 1);
		if (old) {
			synchronize_rcu();
			old->magic = 0xdead; /* a reader seeing this fails */
			wl_kfree(old);
		}
	}
	/* call_rcu / kfree_rcu replacement. */
	g_cb_count = 0;
	for (int i = 0; i < 300; i++) {
		struct robj *n = kzalloc(sizeof(*n), GFP_KERNEL), *old;

		n->magic = RCU_MAGIC;
		old = rcu_replace_pointer(g_robj, n, 1);
		if (old) {
			if (i & 1)
				call_rcu(&old->rcu, robj_cb);
			else
				kfree_rcu(old, rcu);
		}
	}
	rcu_barrier();
	T_EQ(g_cb_count, 150);
	T_ASSERT(wl_rcu_gp_count() > gp0);
	{
		unsigned long c = get_state_synchronize_rcu();

		T_ASSERT(!poll_state_synchronize_rcu(c) || 1);
		cond_synchronize_rcu(c);
		T_ASSERT(poll_state_synchronize_rcu(c));
	}
	__atomic_store_n(&g_rcu_stop, 1, __ATOMIC_RELEASE);
	while (g_rcu_running)
		h_yield();
	{
		struct robj *last = rcu_replace_pointer(g_robj, NULL, 1);

		synchronize_rcu();
		wl_kfree(last);
	}
	T_ASSERT(g_rcu_reads > 1000);
}

/* ---- timers ---- */
static volatile int g_tfired;
static struct timer_list g_t;

static void tfn(struct timer_list *t)
{
	T_ASSERT(t == &g_t);
	g_tfired++;
}

static void rearm_fn(struct timer_list *t)
{
	g_tfired++;
	mod_timer(t, jiffies + 10); /* re-arms itself */
}

/* A periodic timer whose callback is running when the owner deletes it
 * synchronously: the callback re-arms after the delete started. */
static volatile int g_rb_in, g_rb_del_started, g_rb_del_done;
static struct timer_list g_rb_t;

static void rearm_blocking_fn(struct timer_list *t)
{
	g_tfired++;
	__atomic_store_n(&g_rb_in, 1, __ATOMIC_RELEASE);
	while (!__atomic_load_n(&g_rb_del_started, __ATOMIC_ACQUIRE))
		h_yield();
	h_usleep(20000); /* the deleter is waiting for us by now */
	mod_timer(t, jiffies + 1);
}

static void rb_ticker(void *arg)
{
	(void)arg;
	wl_host_tick(1); /* runs the callback in this thread */
}

static void rb_deleter(void *arg)
{
	(void)arg;
	__atomic_store_n(&g_rb_del_started, 1, __ATOMIC_RELEASE);
	timer_delete_sync(&g_rb_t);
	__atomic_store_n(&g_rb_del_done, 1, __ATOMIC_RELEASE);
}

static void t_timers(void)
{
	T_EQ(msecs_to_jiffies(250), 250);
	T_EQ(jiffies_to_msecs(HZ), 1000);
	T_ASSERT(time_after(jiffies + 1, jiffies));
	T_ASSERT(time_before(jiffies - 1, jiffies));
	T_ASSERT(time_after((unsigned long)1, (unsigned long)-1)); /* wrap */
	/* The count starts as the drivers know it, not at 0: a time stamp
	 * never set (0) is long past, also in the first minutes after boot
	 * (iwlwifi: 6 GHz passive scan allowed unless one ran in the last
	 * 3000 s; firmware debug trigger windows). */
	T_ASSERT(time_after(jiffies, (unsigned long)0 + 3000 * HZ));
	T_ASSERT(time_is_before_jiffies((unsigned long)0 + 60 * HZ));
	{
		/* at clock 0 (boot) the count reads INITIAL_JIFFIES */
		unsigned long j0 = jiffies - hrtimer_now_ns() / 1000000ULL;

		T_ASSERT(j0 - 0xfffb6c20UL <= 1 || 0xfffb6c20UL - j0 <= 1);
	}
	timer_setup(&g_t, tfn, 0);
	g_tfired = 0;
	T_EQ(mod_timer(&g_t, jiffies + 50), 0);
	T_ASSERT(timer_pending(&g_t));
	T_EQ(mod_timer(&g_t, jiffies + 50), 1);
	wl_host_tick(4);
	T_EQ(g_tfired, 0);
	wl_host_tick(1);
	T_EQ(g_tfired, 1);
	T_ASSERT(!timer_pending(&g_t));
	mod_timer(&g_t, jiffies + 30);
	T_EQ(del_timer(&g_t), 1);
	wl_host_tick(10);
	T_EQ(g_tfired, 1);
	T_EQ(del_timer_sync(&g_t), 0);
	/* Shutdown: a self re-arming timer stops for good. */
	timer_setup(&g_t, rearm_fn, 0);
	g_tfired = 0;
	mod_timer(&g_t, jiffies);
	wl_host_tick(1);
	wl_host_tick(1);
	T_EQ(g_tfired, 2);
	timer_shutdown_sync(&g_t);
	T_EQ(mod_timer(&g_t, jiffies), 0);
	wl_host_tick(100);
	T_EQ(g_tfired, 2);
	T_ASSERT(!timer_pending(&g_t));
	/* timer_delete_sync() against a callback that re-arms its own timer
	 * while the delete waits for it: neither pending nor running on
	 * return (the owner frees the timer next). */
	timer_setup(&g_rb_t, rearm_blocking_fn, 0);
	g_tfired = 0;
	g_rb_in = g_rb_del_started = g_rb_del_done = 0;
	mod_timer(&g_rb_t, jiffies);
	sched_add_task(rb_ticker, NULL, NULL, 0);
	while (!__atomic_load_n(&g_rb_in, __ATOMIC_ACQUIRE))
		h_yield();
	sched_add_task(rb_deleter, NULL, NULL, 0);
	while (!__atomic_load_n(&g_rb_del_done, __ATOMIC_ACQUIRE))
		h_yield();
	T_ASSERT(!timer_pending(&g_rb_t));
	wl_host_tick(10);
	T_EQ(g_tfired, 1);
	/* ktime */
	{
		ktime_t a = ktime_get(), b = ktime_add_ms(a, 5);

		T_EQ(ktime_ms_delta(b, a), 5);
		T_ASSERT(ktime_after(b, a));
		T_EQ(ktime_to_us(ms_to_ktime(3)), 3000);
	}
}

/* ---- tasklets and threads ---- */
static volatile int g_tl_runs, g_tl_inside, g_tl_overlap;

static void tl_cb(struct tasklet_struct *t)
{
	(void)t;
	if (__atomic_fetch_add(&g_tl_inside, 1, __ATOMIC_ACQ_REL))
		g_tl_overlap = 1;
	h_usleep(50);
	__atomic_fetch_sub(&g_tl_inside, 1, __ATOMIC_ACQ_REL);
	__atomic_fetch_add(&g_tl_runs, 1, __ATOMIC_RELEASE);
}

static struct tasklet_struct g_tl;

static void tl_scheduler(void *arg)
{
	(void)arg;
	for (int i = 0; i < 2000; i++) {
		tasklet_schedule(&g_tl);
		if ((i & 15) == 0)
			h_yield();
	}
}

static DECLARE_TASKLET(g_static_tl, tl_cb);

static volatile int g_kt_loops;

static int kt_fn(void *data)
{
	(void)data;
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		schedule();
		g_kt_loops++;
	}
	return 42;
}

/* A worker thread as the drivers write them (mt76_worker): parks when
 * asked, otherwise sleeps until woken. */
static volatile int g_pk_runs;

static int pk_fn(void *data)
{
	(void)data;
	while (!kthread_should_stop()) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (kthread_should_park()) {
			kthread_parkme();
			continue;
		}
		schedule();
		g_pk_runs++;
	}
	return 7;
}

static void t_tasklets(void)
{
	tasklet_setup(&g_tl, tl_cb);
	g_tl_runs = 0;
	for (int i = 0; i < 3; i++)
		sched_add_task(tl_scheduler, NULL, NULL, 0);
	msleep(300);
	tasklet_kill(&g_tl);
	T_ASSERT(g_tl_runs >= 1);
	T_ASSERT(!g_tl_overlap);
	/* Disabled: comes due, runs on enable. */
	g_tl_runs = 0;
	tasklet_disable(&g_tl);
	tasklet_schedule(&g_tl);
	msleep(50);
	T_EQ(g_tl_runs, 0);
	tasklet_enable(&g_tl);
	for (int i = 0; i < 200 && !g_tl_runs; i++)
		msleep(5);
	T_EQ(g_tl_runs, 1);
	tasklet_kill(&g_tl);
	/* A statically declared one. */
	g_tl_runs = 0;
	tasklet_schedule(&g_static_tl);
	for (int i = 0; i < 200 && !g_tl_runs; i++)
		msleep(5);
	T_EQ(g_tl_runs, 1);
	tasklet_kill(&g_static_tl);

	/* Kernel threads: the sleep idiom, wake-ups, stop. */
	{
		struct task_struct *k = kthread_run(kt_fn, NULL, "kt%d", 1);

		T_ASSERT(!IS_ERR(k));
		for (int i = 0; i < 5; i++) {
			int before = g_kt_loops;

			wake_up_process(k);
			for (int j = 0; j < 400 && g_kt_loops == before; j++)
				msleep(1);
			T_ASSERT(g_kt_loops > before);
		}
		T_EQ(kthread_stop(k), 42);
	}
	{
		struct task_struct *k = kthread_create(kt_fn, NULL, "never");

		T_EQ(kthread_stop(k), -EINTR); /* never woken: never ran */
	}
	/* Park, unpark and park again at once (a channel change disables the
	 * worker right after the previous one enabled it): every park
	 * returns, whether or not the thread saw the unpark in between. */
	{
		struct task_struct *k = kthread_run(pk_fn, NULL, "pk");

		T_ASSERT(!IS_ERR(k));
		for (int i = 0; i < 2000; i++) {
			T_EQ(kthread_park(k), 0);
			T_ASSERT(k->parked);
			kthread_unpark(k);
			if (i & 1)
				wake_up_process(k);
		}
		T_EQ(kthread_park(k), 0);
		kthread_unpark(k);
		T_EQ(kthread_stop(k), 7);
	}
	/* Semaphores and rwsems. */
	{
		struct semaphore s;
		struct rw_semaphore rw;

		sema_init(&s, 1);
		T_EQ(down_trylock(&s), 0);
		T_EQ(down_trylock(&s), 1);
		T_EQ(down_timeout(&s, 20), -ETIME);
		up(&s);
		down(&s);
		up(&s);
		init_rwsem(&rw);
		down_read(&rw);
		T_ASSERT(down_read_trylock(&rw));
		T_ASSERT(!down_write_trylock(&rw));
		up_read(&rw);
		up_read(&rw);
		down_write(&rw);
		T_ASSERT(!down_read_trylock(&rw));
		downgrade_write(&rw);
		T_ASSERT(down_read_trylock(&rw));
		up_read(&rw);
		up_read(&rw);
		T_ASSERT(!rwsem_is_locked(&rw));
	}
}

/* ---- firmware ---- */
static struct completion g_fw_done;
static const struct firmware *volatile g_fw_got;
static volatile int g_fw_calls;

static void fw_cont(const struct firmware *fw, void *ctx)
{
	T_ASSERT(ctx == &g_fw_done);
	g_fw_got = fw;
	g_fw_calls++;
	complete(&g_fw_done);
}

/* Callbacks that block until released (a driver's long bring-up, or one
 * waiting for a lock a probe holds while that probe waits for its own
 * callback): the requests behind them must still run. */
static struct completion g_fw_release, g_fw_last;
static volatile int g_fw_blocked;

static void fw_cont_block(const struct firmware *fw, void *ctx)
{
	(void)ctx;
	release_firmware(fw);
	__atomic_fetch_add(&g_fw_blocked, 1, __ATOMIC_ACQ_REL);
	wait_for_completion(&g_fw_release);
}

static void fw_cont_last(const struct firmware *fw, void *ctx)
{
	(void)ctx;
	release_firmware(fw);
	complete(&g_fw_last);
}

static void t_firmware(void)
{
	static u8 blob[10000];
	const struct firmware *fw;
	u8 small[16], big[20000];

	for (unsigned i = 0; i < sizeof(blob); i++)
		blob[i] = (u8)(i * 7);
	wl_host_fw_set("vendor/fw-1.bin", blob, sizeof(blob));
	T_EQ(request_firmware(&fw, "vendor/fw-1.bin", NULL), 0);
	T_EQ(fw->size, sizeof(blob));
	T_ASSERT(kmemcmp(fw->data, blob, sizeof(blob)) == 0);
	release_firmware(fw);
	T_EQ(firmware_request_nowarn(&fw, "vendor/missing.bin", NULL), -ENOENT);
	T_ASSERT(fw == NULL);
	T_EQ(request_firmware_direct(&fw, "../etc/passwd", NULL), -EINVAL);
	T_EQ(request_firmware_into_buf(&fw, "vendor/fw-1.bin", NULL, small,
				       sizeof(small)),
	     -EFBIG);
	T_EQ(request_firmware_into_buf(&fw, "vendor/fw-1.bin", NULL, big,
				       sizeof(big)),
	     0);
	T_ASSERT(fw->data == big && big[9999] == blob[9999]);
	release_firmware(fw);

	init_completion(&g_fw_done);
	g_fw_calls = 0;
	T_EQ(request_firmware_nowait(THIS_MODULE, 1, "vendor/fw-1.bin", NULL,
				     GFP_KERNEL, &g_fw_done, fw_cont),
	     0);
	wait_for_completion(&g_fw_done);
	T_ASSERT(g_fw_got && g_fw_got->size == sizeof(blob));
	release_firmware(g_fw_got);
	T_EQ(request_firmware_nowait(THIS_MODULE, 1, "vendor/nope.bin", NULL,
				     GFP_KERNEL, &g_fw_done, fw_cont),
	     0);
	wait_for_completion(&g_fw_done);
	T_ASSERT(g_fw_got == NULL);
	firmware_flush_async();
	T_EQ(g_fw_calls, 2);

	/* Three callbacks block; a fourth request still completes. */
	init_completion(&g_fw_release);
	init_completion(&g_fw_last);
	g_fw_blocked = 0;
	for (int i = 0; i < 3; i++)
		T_EQ(request_firmware_nowait(THIS_MODULE, 1, "vendor/fw-1.bin",
					     NULL, GFP_KERNEL, NULL,
					     fw_cont_block),
		     0);
	while (__atomic_load_n(&g_fw_blocked, __ATOMIC_ACQUIRE) < 3)
		msleep(1);
	T_EQ(request_firmware_nowait(THIS_MODULE, 1, "vendor/fw-1.bin", NULL,
				     GFP_KERNEL, NULL, fw_cont_last),
	     0);
	T_ASSERT(wait_for_completion_timeout(&g_fw_last, 5000) != 0);
	complete_all(&g_fw_release);
	firmware_flush_async();
	wl_host_fw_set("vendor/fw-1.bin", NULL, 0);
}

/* ---- hash tables ---- */
struct hobj {
	u32 key;
	u32 val;
	struct rhash_head node;
	struct rcu_head rcu;
};
static const struct rhashtable_params hparams = {
	.key_len = sizeof(u32),
	.key_offset = offsetof(struct hobj, key),
	.head_offset = offsetof(struct hobj, node),
	.nelem_hint = 256,
};

static void free_hobj(void *p, void *arg)
{
	(*(int *)arg)++;
	wl_kfree(p);
}

/* A key whose length is a multiple of 4 but that sits unaligned in its
 * object (a byte array after a byte): the lookup key on the stack is
 * aligned, and both must land in the same bucket. */
struct hobj8 {
	u8 pad;
	u8 key[8]; /* at offset 1 */
	struct rhash_head node;
};
static const struct rhashtable_params hparams8 = {
	.key_len = 8,
	.key_offset = offsetof(struct hobj8, key),
	.head_offset = offsetof(struct hobj8, node),
};

static void t_rhashtable(void)
{
	struct rhashtable ht;
	struct rhashtable_iter it;
	struct hobj *o, *dup;
	int n = 0, freed = 0;

	T_EQ(rhashtable_init(&ht, &hparams), 0);
	for (u32 i = 0; i < 3000; i++) {
		o = kzalloc(sizeof(*o), GFP_KERNEL);
		o->key = i * 7919;
		o->val = i;
		T_EQ(rhashtable_lookup_insert_fast(&ht, &o->node, hparams), 0);
	}
	dup = kzalloc(sizeof(*dup), GFP_KERNEL);
	dup->key = 7919 * 5;
	o = rhashtable_lookup_get_insert_fast(&ht, &dup->node, hparams);
	T_ASSERT(o && o->val == 5);
	wl_kfree(dup);
	for (u32 i = 0; i < 3000; i++) {
		u32 key = i * 7919;

		o = rhashtable_lookup_fast(&ht, &key, hparams);
		T_ASSERT(o && o->val == i);
	}
	{
		u32 key = 1;

		T_ASSERT(!rhashtable_lookup_fast(&ht, &key, hparams));
		key = 7919 * 10;
		o = rhashtable_lookup_fast(&ht, &key, hparams);
		T_EQ(rhashtable_remove_fast(&ht, &o->node, hparams), 0);
		T_EQ(rhashtable_remove_fast(&ht, &o->node, hparams), -ENOENT);
		kfree_rcu(o, rcu);
	}
	rhashtable_walk_enter(&ht, &it);
	rhashtable_walk_start(&it);
	while (rhashtable_walk_next(&it))
		n++;
	rhashtable_walk_stop(&it);
	rhashtable_walk_exit(&it);
	T_EQ(n, 2999);
	rhashtable_free_and_destroy(&ht, free_hobj, &freed);
	T_EQ(freed, 2999);
	{
		struct rhashtable ht8;
		struct hobj8 *objs = kcalloc(64, sizeof(*objs), GFP_KERNEL);
		u64 key;

		T_ASSERT(objs);
		T_EQ(rhashtable_init(&ht8, &hparams8), 0);
		for (u32 i = 0; i < 64; i++) {
			key = 0x1000000000ULL * i + i;
			kmemcpy(objs[i].key, &key, 8);
			T_EQ(rhashtable_insert_fast(&ht8, &objs[i].node, hparams8),
			     0);
		}
		for (u32 i = 0; i < 64; i++) {
			key = 0x1000000000ULL * i + i;
			T_ASSERT(rhashtable_lookup_fast(&ht8, &key, hparams8) ==
				 &objs[i]);
		}
		rhashtable_destroy(&ht8);
		kfree(objs);
	}
	T_EQ(jhash("", 0, 0), 0xdeadbeef);
	T_EQ(jhash("Four score and seven years ago", 30, 0), 0x17770551);
	T_EQ(jhash("Four score and seven years ago", 30, 1), 0xcd628161);
}

/* ---- CRCs and small library routines ---- */
DECLARE_EWMA(sig, 4, 8)

static int cmp_int(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

struct lnode {
	int v;
	struct list_head l;
};

static int cmp_lnode(void *priv, const struct list_head *a,
		     const struct list_head *b)
{
	(void)priv;
	return list_entry(a, struct lnode, l)->v - list_entry(b, struct lnode, l)->v;
}

static void t_misc(void)
{
	static const u8 check[] = "123456789";
	u8 tab[CRC8_TABLE_SIZE];
	int arr[100], key = 42;
	struct ewma_sig e;
	struct lnode nodes[50];
	LIST_HEAD(head);

	T_EQ(crc32_le(~0U, check, 9) ^ ~0U, 0xCBF43926);
	T_EQ(__crc32c_le(~0U, check, 9) ^ ~0U, 0xE3069283);
	T_EQ(crc32_be(~0U, check, 9) ^ ~0U, 0xFC891918);
	T_EQ(crc_ccitt(0xffff, check, 9) ^ 0xffff, 0x906E);
	T_EQ(crc_itu_t(0, check, 9), 0x31C3);
	T_EQ(crc_ccitt_false(0xffff, check, 9), 0x29B1);
	T_EQ(crc16(0, check, 9), 0xBB3D);
	T_EQ(crc7_be(0, check, 9) >> 1, 0x75);
	crc8_populate_msb(tab, 0x07);
	T_EQ(crc8(tab, check, 9, 0), 0xF4);
	crc8_populate_lsb(tab, 0x8C); /* CRC-8/MAXIM, reflected */
	T_EQ(crc8(tab, check, 9, 0), 0xA1);

	for (int i = 0; i < 100; i++)
		arr[i] = (i * 37) % 101;
	sort(arr, 100, sizeof(int), cmp_int, NULL);
	for (int i = 1; i < 100; i++)
		T_ASSERT(arr[i - 1] <= arr[i]);
	T_ASSERT(*(int *)bsearch(&key, arr, 100, sizeof(int), cmp_int) == 42);
	key = 1000;
	T_ASSERT(bsearch(&key, arr, 100, sizeof(int), cmp_int) == NULL);
	for (int i = 0; i < 50; i++) {
		nodes[i].v = (i * 13) % 50;
		list_add_tail(&nodes[i].l, &head);
	}
	list_sort(NULL, &head, cmp_lnode);
	{
		int prev = -1, cnt = 0;
		struct lnode *pos;

		list_for_each_entry(pos, &head, l) {
			T_ASSERT(pos->v >= prev);
			prev = pos->v;
			cnt++;
		}
		T_EQ(cnt, 50);
		T_EQ(list_last_entry(&head, struct lnode, l)->v, 49);
	}
	ewma_sig_init(&e);
	for (int i = 0; i < 100; i++)
		ewma_sig_add(&e, 80);
	T_EQ(ewma_sig_read(&e), 80);
	{
		struct cordic_iq c = cordic_calc_iq(90);

		T_ASSERT(c.i > -400 && c.i < 400);
		T_ASSERT(CORDIC_FLOAT(c.q) == 1);
	}
	{
		struct tm tm;

		time64_to_tm(951782400, 0, &tm); /* 2000-02-29 00:00:00 */
		T_EQ(tm.tm_year, 100);
		T_EQ(tm.tm_mon, 1);
		T_EQ(tm.tm_mday, 29);
	}
	{
		struct kref k;

		kref_init(&k);
		kref_get(&k);
		T_EQ(kref_read(&k), 2);
	}
	{
		atomic_t a = ATOMIC_INIT(5);

		T_ASSERT(atomic_add_unless(&a, 1, 6));
		T_ASSERT(!atomic_add_unless(&a, 1, 6));
		T_EQ(atomic_dec_if_positive(&a), 5);
		T_EQ(atomic_cmpxchg(&a, 5, 9), 5);
		T_EQ(atomic_read(&a), 9);
	}
	{
		static struct llist_head lh;
		struct llist_node n1, n2, *all;

		init_llist_head(&lh);
		T_ASSERT(llist_add(&n1, &lh));
		T_ASSERT(!llist_add(&n2, &lh));
		all = llist_reverse_order(llist_del_all(&lh));
		T_ASSERT(all == &n1 && all->next == &n2);
	}
}

/* ---- the locks of this layer ---- */
static spinlock_t g_lk = SPINLOCK_INIT("t");
static rwlock_t g_rw = __RW_LOCK_UNLOCKED(g_rw);
static seqcount_t g_seq = SEQCNT_ZERO(g_seq);
static volatile u64 g_seq_a, g_seq_b;
static volatile int g_lk_counter, g_lk_stop;

static void lock_worker(void *arg)
{
	(void)arg;
	for (int i = 0; i < 20000; i++) {
		unsigned long flags;

		spin_lock_bh(&g_lk);
		T_ASSERT(in_softirq());
		g_lk_counter++;
		spin_unlock_bh(&g_lk);
		spin_lock_irqsave(&g_lk, flags);
		T_ASSERT(irqs_disabled() && percpu_preempt_count() == 1);
		g_lk_counter++;
		spin_unlock_irqrestore(&g_lk, flags);
		write_lock_bh(&g_rw);
		write_seqcount_begin(&g_seq);
		g_seq_a++;
		g_seq_b++;
		write_seqcount_end(&g_seq);
		write_unlock_bh(&g_rw);
	}
	__atomic_fetch_add(&g_lk_stop, 1, __ATOMIC_RELEASE);
}

static void t_locks(void)
{
	g_lk_counter = 0;
	g_lk_stop = 0;
	for (int i = 0; i < 3; i++)
		sched_add_task(lock_worker, NULL, NULL, 0);
	while (g_lk_stop < 3) {
		unsigned int s;
		u64 a, b;

		do {
			s = read_seqcount_begin(&g_seq);
			a = g_seq_a;
			b = g_seq_b;
		} while (read_seqcount_retry(&g_seq, s));
		T_EQ(a, b);
		read_lock(&g_rw);
		read_unlock(&g_rw);
	}
	T_EQ(g_lk_counter, 3 * 2 * 20000);
	T_EQ(percpu_preempt_count(), 0);
	T_ASSERT(!in_softirq());
	/* The _bh forms count as local_bh_disable() + the lock, because the
	 * spellings mix (iwlwifi's register lock: local_bh_disable();
	 * spin_lock() ... spin_unlock_bh()).  Every mix leaves the gate where
	 * it was. */
	local_bh_disable();
	spin_lock(&g_lk);
	T_EQ(percpu_preempt_count(), 2);
	spin_unlock_bh(&g_lk);
	T_EQ(percpu_preempt_count(), 0);
	spin_lock_bh(&g_lk);
	T_EQ(percpu_preempt_count(), 2);
	spin_unlock(&g_lk);
	local_bh_enable();
	T_EQ(percpu_preempt_count(), 0);
	T_ASSERT(spin_trylock_bh(&g_lk));
	spin_unlock(&g_lk);
	local_bh_enable();
	T_EQ(percpu_preempt_count(), 0);
	local_bh_disable();
	read_lock(&g_rw);
	read_unlock_bh(&g_rw);
	T_EQ(percpu_preempt_count(), 0);
	write_lock_bh(&g_rw);
	write_unlock(&g_rw);
	local_bh_enable();
	T_EQ(percpu_preempt_count(), 0);
	T_ASSERT(!in_softirq());
	{
		DEFINE_MUTEX(m);

		{
			guard(mutex)(&m);
			T_ASSERT(mutex_is_locked(&m));
		}
		T_ASSERT(!mutex_is_locked(&m));
		scoped_guard(spinlock_bh, &g_lk)
			T_ASSERT(spin_is_locked(&g_lk));
		T_ASSERT(!spin_is_locked(&g_lk));
	}
}

/* ---- page pools (wl_page_pool.c) and the owned-page registry ---- */
#include <wl/page_pool.h>
#include <wl/kfifo.h>

static u64 coherent_now(void)
{
	struct kdma_stats st;

	kdma_get_stats(&st);
	return st.coherent_bytes;
}

static struct page_pool *g_pp;
static volatile int g_pp_stop;
static atomic_t g_pp_ops;

static int pp_worker(void *arg)
{
	u32 seed = (u32)(uintptr_t)arg * 2654435761u + 1;
	void *held[32] = { 0 };

	while (!READ_ONCE(g_pp_stop)) {
		unsigned int i;

		seed = seed * 1103515245u + 12345u;
		i = (seed >> 8) % 32;
		if (held[i]) {
			if (seed & 0x10000)
				page_pool_put_full_page(NULL,
							virt_to_head_page(held[i]),
							false);
			else
				wl_free_frag(held[i]);
			held[i] = NULL;
		} else {
			unsigned int off;
			struct page *pg = page_pool_alloc_frag(
				g_pp, &off, 512 + (seed >> 20) % 1536, GFP_ATOMIC);

			if (pg) {
				held[i] = (u8 *)page_address(pg) + off;
				/* the buffer is ours alone: scribble on it */
				memset(held[i], (int)i, 64);
			}
		}
		atomic_inc(&g_pp_ops);
	}
	for (unsigned int i = 0; i < 32; i++)
		if (held[i])
			wl_free_frag(held[i]);
	return 0;
}

static void t_pagepool(void)
{
	struct page_pool_params pp = {
		.order = 0, .pool_size = 16, .nid = NUMA_NO_NODE,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir = DMA_FROM_DEVICE, .max_len = PAGE_SIZE,
	};
	u64 base = coherent_now();
	struct page_pool *pool;
	struct page *a, *b, *c, *d;
	unsigned int oa, ob, oc, od;
	void *km;

	T_ASSERT(IS_ERR(page_pool_create(&(struct page_pool_params){ .order = 9 })));
	pool = page_pool_create(&pp);
	T_ASSERT(!IS_ERR_OR_NULL(pool));
	T_EQ(page_pool_get_dma_dir(pool), DMA_FROM_DEVICE);
	/* two 2 KB fragments per page, then a new page */
	a = page_pool_alloc_frag(pool, &oa, 2048, GFP_ATOMIC);
	b = page_pool_alloc_frag(pool, &ob, 2048, GFP_ATOMIC);
	c = page_pool_alloc_frag(pool, &oc, 2048, GFP_ATOMIC);
	T_ASSERT(a && b && c);
	T_ASSERT(a == b && oa == 0 && ob == 2048);
	T_ASSERT(c != a && oc == 0);
	T_ASSERT(IS_ALIGNED((unsigned long)page_address(a), PAGE_SIZE));
	T_EQ(page_pool_get_dma_addr(a), (dma_addr_t)virt_to_phys(a));
	T_ASSERT(page_pool_get_dma_addr(a) < DMA_BIT_MASK(32));
	T_ASSERT(wl_page_is_owned((u8 *)page_address(a) + 100));
	T_ASSERT(wl_page_is_owned((u8 *)page_address(b) + ob + 2047));
	km = kmalloc(256, GFP_KERNEL);
	T_ASSERT(km && !wl_page_is_owned(km));
	wl_free_frag(km); /* a plain allocation: kfree */
	/* sizes above the page are refused, odd sizes are rounded */
	T_ASSERT(!page_pool_alloc_frag(pool, &od, PAGE_SIZE + 1, GFP_ATOMIC));
	d = page_pool_alloc_frag(pool, &od, 100, GFP_ATOMIC);
	T_ASSERT(d == c && od == 2048);
	T_EQ(page_ref_count(c), 3); /* the pool's use + two fragments */
	T_EQ(page_use_count(c), 3); /* (the same registry) */
	/* page a: both fragments back -> use count zero -> cached */
	page_pool_put_full_page(pool, a, false);
	wl_free_frag((u8 *)page_address(b) + ob);
	T_EQ(page_ref_count(a), 0);
	T_ASSERT(wl_page_is_owned(page_address(a))); /* kept by the pool */
	/* used up c: the next fragment takes the cached page a */
	{
		struct page *e = page_pool_alloc_frag(pool, &oa, 1024, GFP_ATOMIC);

		T_ASSERT(e == c && oa == 2048 + 128); /* 100 -> 128 */
		page_pool_put_full_page(pool, e, false);
		e = page_pool_alloc_frag(pool, &oa, 2048, GFP_ATOMIC);
		T_ASSERT(e == a && oa == 0);
		page_pool_recycle_direct(pool, e);
	}
	/* whole pages */
	d = page_pool_dev_alloc_pages(pool);
	T_ASSERT(d && page_ref_count(d) == 1);
	page_pool_put_page(pool, d, 0, true);
	/* destroy with c still out (two fragments): freed when they return */
	page_pool_destroy(pool);
	T_ASSERT(coherent_now() > base);
	T_ASSERT(wl_page_is_owned(page_address(c)));
	page_pool_put_full_page(NULL, c, false);
	page_pool_put_full_page(NULL, c, false);
	T_ASSERT(!wl_page_is_owned(page_address(c)));
	T_EQ(coherent_now(), base);

	/* four threads allocating and freeing fragments at random */
	pp.pool_size = 64;
	g_pp = page_pool_create(&pp);
	T_ASSERT(!IS_ERR_OR_NULL(g_pp));
	g_pp_stop = 0;
	atomic_set(&g_pp_ops, 0);
	{
		struct task_struct *k[4];

		for (int i = 0; i < 4; i++) {
			k[i] = kthread_run(pp_worker, (void *)(uintptr_t)(i + 1),
					   "pp%d", i);
			T_ASSERT(!IS_ERR(k[i]));
		}
		while (atomic_read(&g_pp_ops) < 200000)
			msleep(5);
		g_pp_stop = 1;
		/* destroyed while the workers still free their buffers */
		page_pool_destroy(g_pp);
		for (int i = 0; i < 4; i++)
			T_EQ(kthread_stop(k[i]), 0);
	}
	T_EQ(coherent_now(), base);
}

/* ---- kfifo ---- */
struct kf_elem {
	u32 seq;
	u16 a;
	u8 b;
};
static DECLARE_KFIFO_PTR(g_kf, struct kf_elem);
static volatile int g_kf_done;

static int kf_producer(void *arg)
{
	u32 n = (u32)(uintptr_t)arg;

	for (u32 i = 0; i < n;) {
		struct kf_elem e = { .seq = i, .a = (u16)(i * 7), .b = (u8)i };

		if (kfifo_put(&g_kf, e))
			i++;
		else
			cond_resched();
	}
	WRITE_ONCE(g_kf_done, 1);
	return 0;
}

/* ---- buses with driver matching (wl_device.c: ssb/bcma use them) ---- */
struct tb_drv {
	struct device_driver drv;
	const char *wants; /* device name it matches */
	int probe_rc;
	int probes, removes;
};
#define to_tb_drv(d) container_of(d, struct tb_drv, drv)

static int tb_match(struct device *dev, const struct device_driver *drv)
{
	const struct tb_drv *t = container_of(drv, const struct tb_drv, drv);

	return !strcmp(dev_name(dev), t->wants);
}

static int tb_probe(struct device *dev)
{
	struct tb_drv *t = to_tb_drv(dev->driver);

	t->probes++;
	if (!t->probe_rc)
		dev_set_drvdata(dev, t);
	return t->probe_rc;
}

static void tb_remove(struct device *dev)
{
	to_tb_drv(dev->driver)->removes++;
}

static const struct bus_type tb_bus = {
	.name = "tbus",
	.match = tb_match,
	.probe = tb_probe,
	.remove = tb_remove,
};

static void t_bus(void)
{
	struct tb_drv a = { .drv = { .name = "a", .bus = &tb_bus },
			    .wants = "dev0" };
	struct tb_drv bad = { .drv = { .name = "bad", .bus = &tb_bus },
			      .wants = "dev1", .probe_rc = -EIO };
	struct tb_drv b = { .drv = { .name = "b", .bus = &tb_bus },
			    .wants = "dev1" };
	struct device d0 = { 0 }, d1 = { 0 }, d2 = { 0 };
	int w = g_test_warnings;

	/* a driver of an unknown bus is refused */
	T_EQ(driver_register(&a.drv), -EINVAL);
	T_EQ(bus_register(&tb_bus), 0);
	T_EQ(bus_register(&tb_bus), -EBUSY);
	/* device first, then its driver */
	device_initialize(&d0);
	dev_set_name(&d0, "dev0");
	d0.bus = &tb_bus;
	T_EQ(device_add(&d0), 0);
	T_ASSERT(!d0.driver);
	T_EQ(driver_register(&a.drv), 0);
	T_ASSERT(d0.driver == &a.drv && dev_get_drvdata(&d0) == &a);
	T_EQ(a.probes, 1);
	/* driver first, then the device; a failing probe leaves it unbound
	 * and the next matching driver is tried */
	T_EQ(driver_register(&bad.drv), 0);
	T_EQ(driver_register(&b.drv), 0);
	device_initialize(&d1);
	dev_set_name(&d1, "dev1");
	d1.bus = &tb_bus;
	T_EQ(device_add(&d1), 0);
	T_EQ(bad.probes, 1);
	T_ASSERT(d1.driver == &b.drv);
	T_EQ(b.probes, 1);
	/* nobody matches dev2 */
	device_initialize(&d2);
	dev_set_name(&d2, "dev2");
	d2.bus = &tb_bus;
	T_EQ(device_add(&d2), 0);
	T_ASSERT(!d2.driver);
	/* release + reprobe (what device_release_driver()/device_reprobe()
	 * of wl_pci.c call for a bus device) */
	wl_bus_release_driver(&d1);
	T_ASSERT(!d1.driver && !dev_get_drvdata(&d1));
	T_EQ(b.removes, 1);
	bad.probe_rc = -ENODEV;
	T_EQ(wl_bus_reprobe(&d1), 0);
	T_ASSERT(d1.driver == &b.drv);
	/* unregistering the driver unbinds its devices */
	driver_unregister(&b.drv);
	T_EQ(b.removes, 2);
	T_ASSERT(!d1.driver);
	driver_unregister(&bad.drv);
	/* device_del unbinds */
	device_del(&d0);
	T_EQ(a.removes, 1);
	T_ASSERT(!d0.driver && !d0.wl_on_bus);
	device_del(&d1);
	device_del(&d2);
	driver_unregister(&a.drv);
	bus_unregister(&tb_bus);
	T_EQ(g_test_warnings, w);
	/* after unregistering, the bus is unknown again */
	d0.bus = &tb_bus;
	T_EQ(device_add(&d0), -EINVAL);
}

static void t_kfifo(void)
{
	struct kf_elem buf[5], e;
	DECLARE_KFIFO_PTR(f, struct kf_elem);
	DECLARE_KFIFO(sf, u32, 8);
	u32 v;

	T_EQ(kfifo_init(&f, buf, sizeof(buf)), 0);
	T_EQ(kfifo_size(&f), 4); /* 5 elements -> 4 */
	T_ASSERT(kfifo_is_empty(&f));
	T_EQ(kfifo_get(&f, &e), 0);
	for (u32 round = 0; round < 1000; round++) {
		for (u32 i = 0; i < 4; i++)
			T_EQ(kfifo_put(&f, ((struct kf_elem){ .seq = round * 4 + i })), 1);
		T_ASSERT(kfifo_is_full(&f));
		T_EQ(kfifo_put(&f, ((struct kf_elem){ .seq = 99 })), 0);
		T_EQ(kfifo_len(&f), 4);
		T_EQ(kfifo_peek(&f, &e), 1);
		T_EQ(e.seq, round * 4);
		for (u32 i = 0; i < 4; i++) {
			T_EQ(kfifo_get(&f, &e), 1);
			T_EQ(e.seq, round * 4 + i);
		}
		T_ASSERT(kfifo_is_empty(&f));
	}
	/* too small: unusable, never overruns */
	T_EQ(kfifo_init(&f, buf, sizeof(buf[0])), -EINVAL);
	T_EQ(kfifo_put(&f, ((struct kf_elem){ .seq = 1 })), 0);
	T_EQ(kfifo_get(&f, &e), 0);
	T_EQ(kfifo_size(&f), 0);
	INIT_KFIFO(sf);
	T_EQ(kfifo_size(&sf), 8);
	T_EQ(kfifo_put(&sf, 5u), 1);
	T_EQ(kfifo_get(&sf, &v), 1);
	T_EQ(v, 5);
	kfifo_reset(&sf);
	T_ASSERT(kfifo_is_empty(&sf));
	/* one producer thread, one consumer: every element once, in order */
	{
		struct kf_elem *ring = kcalloc(64, sizeof(*ring), GFP_KERNEL);
		struct task_struct *k;
		u32 next = 0, n = 300000;

		T_ASSERT(ring);
		T_EQ(kfifo_init(&g_kf, ring, 64 * sizeof(*ring)), 0);
		g_kf_done = 0;
		k = kthread_run(kf_producer, (void *)(uintptr_t)n, "kfp");
		T_ASSERT(!IS_ERR(k));
		while (next < n) {
			if (kfifo_get(&g_kf, &e)) {
				if (e.seq != next || e.a != (u16)(next * 7) ||
				    e.b != (u8)next)
					break;
				next++;
			} else {
				cond_resched();
			}
		}
		T_EQ(next, n);
		T_EQ(kthread_stop(k), 0);
		T_ASSERT(kfifo_is_empty(&g_kf));
		kfree(ring);
	}
}

int main(void);
int main(void)
{
	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	T_EQ(wl_alloc_init(), 0);
	T_EQ(wl_sched_init(), 0);
	T_EQ(wl_rcu_init(), 0);
	test_case("params", t_params);
	test_case("bitops", t_bitops);
	test_case("format", t_format);
	test_case("parse", t_parse);
	test_case("alloc", t_alloc);
	test_case("devres", t_devres);
	test_case("dma", t_dma);
	test_case("idr", t_idr);
	test_case("rcu", t_rcu);
	test_case("timers", t_timers);
	test_case("tasklets", t_tasklets);
	test_case("firmware", t_firmware);
	test_case("rhashtable", t_rhashtable);
	test_case("misc", t_misc);
	test_case("locks", t_locks);
	test_case("pagepool", t_pagepool);
	test_case("kfifo", t_kfifo);
	test_case("bus", t_bus);
	test_summary_and_exit();
	return 0;
}
