// Host test: the /sys entries of a character device come, go and come back
// with it.  The sound card of a controller can be replaced by another
// driver's while the system runs: programs that look for sound devices must
// then find the new card's nodes only.
//
// Copyright (C) 2026 The LikeOS Project

#include "../../kernel/fs/sysfs.c"

int printf(const char *fmt, ...);

void mm_memset(void *d, int v, size_t n) { __builtin_memset(d, v, n); }
void mm_memcpy(void *d, const void *s, size_t n) { __builtin_memcpy(d, s, n); }
uint64_t timer_get_epoch(void) { return 1; }

static int fails, checks;

static void look(const char *path, int want)
{
	struct pfs_node *n = pfs_lookup(&g_sysfs, path);

	checks++;
	if (!!n != want) {
		fails++;
		printf("  FAIL %s is %s\n", path, n ? "still there" : "missing");
	}
	if (n)
		pfs_node_put(n);
}

static void card(const char *mixer, const char *minor, int want)
{
	char p[96];

	ksnprintf(p, sizeof(p), "class/sound/%s", mixer);
	look(p, want);
	ksnprintf(p, sizeof(p), "dev/char/14:%s", minor);
	look(p, want);
	ksnprintf(p, sizeof(p), "bus/pci/devices/0000:00:1f.3/sound/%s", mixer);
	look(p, want);
	ksnprintf(p, sizeof(p), "bus/pci/devices/0000:00:1f.3/sound/%s/uevent",
		  mixer);
	look(p, want);
}

int main(void)
{
	static pci_device_t dev;

	pfs_init(&g_sysfs, "/sys");
	dev.device = 0x1f;
	dev.function = 3;
	for (int round = 0; round < 3; round++) {
		sysfs_add_char_device("mixer", 14, 0, "sound", &dev);
		card("mixer", "0", 1);
		sysfs_remove_char_device("mixer", 14, 0, "sound", &dev);
		card("mixer", "0", 0);
		look("class/sound", 1);
		look("bus/pci/devices/0000:00:1f.3", 1);
		sysfs_add_char_device("mixer1", 14, 16, "sound", &dev);
		card("mixer", "0", 0);
		card("mixer1", "16", 1);
		sysfs_remove_char_device("mixer1", 14, 16, "sound", &dev);
		/* one that was never there */
		sysfs_remove_char_device("dsp", 14, 3, "sound", &dev);
	}
	/* no PCI parent, a name with a directory */
	sysfs_add_char_device("snd/timer", 14, 33, "sound", NULL);
	look("devices/virtual/sound/timer/dev", 1);
	sysfs_remove_char_device("snd/timer", 14, 33, "sound", NULL);
	look("devices/virtual/sound/timer/dev", 0);
	look("class/sound/timer", 0);
	printf("%d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
