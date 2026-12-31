/*
 * Loads a small kernel that was linked by host/link-kernel.sh for a low
 * address, so that its code runs in the test program.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef RUNIMAGE_H
#define RUNIMAGE_H

#include <elf.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* Returns its entry point. */
static void *runimage_load(const char *file)
{
	int fd = open(file, O_RDONLY);
	Elf64_Ehdr eh;
	Elf64_Phdr ph;
	void *at;

	if (fd < 0 || pread(fd, &eh, sizeof(eh), 0) != sizeof(eh))
		goto bad;
	for (int i = 0; i < eh.e_phnum; i++) {
		if (pread(fd, &ph, sizeof(ph),
			  (off_t)(eh.e_phoff + i * sizeof(ph))) != sizeof(ph))
			goto bad;
		if (ph.p_type != PT_LOAD)
			continue;
		at = mmap((void *)ph.p_vaddr, ph.p_memsz,
			  PROT_READ | PROT_WRITE | PROT_EXEC,
			  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
			  -1, 0);
		if (at != (void *)ph.p_vaddr ||
		    pread(fd, at, ph.p_filesz, (off_t)ph.p_offset) !=
			    (ssize_t)ph.p_filesz)
			goto bad;
	}
	close(fd);
	return (void *)eh.e_entry;
bad:
	perror(file);
	exit(2);
}

#endif
