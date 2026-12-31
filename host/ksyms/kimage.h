/*
 * Maps the linked kernel into a test program, at an address below 2 GB: the
 * code cannot run there, but its tables can be read the way the kernel reads
 * them.  kimage.sh gives the program the kernel's symbols, moved along.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef KIMAGE_H
#define KIMAGE_H

#include <elf.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

/* the kernel's own names for the same types */
#define _KERNEL_TYPES_H_

#define KIMAGE_LINKED 0xFFFFFFFF80000000ULL
#define KIMAGE_AT 0x60000000ULL
#define KIMAGE_MOVE (KIMAGE_LINKED - KIMAGE_AT)

static inline void kimage_map(const char *file)
{
	int fd = open(file, O_RDONLY);
	Elf64_Ehdr eh;
	Elf64_Phdr ph;

	if (fd < 0 || pread(fd, &eh, sizeof(eh), 0) != sizeof(eh))
		goto bad;
	for (int i = 0; i < eh.e_phnum; i++) {
		char *to;

		if (pread(fd, &ph, sizeof(ph),
			  (off_t)(eh.e_phoff + i * sizeof(ph))) != sizeof(ph))
			goto bad;
		if (ph.p_type != PT_LOAD)
			continue;
		to = (char *)(ph.p_vaddr - KIMAGE_MOVE);
		if (mmap(to, ph.p_memsz, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE |
				 MAP_NORESERVE,
			 -1, 0) != to)
			goto bad;
		for (uint64_t n = 0; n < ph.p_filesz;) {
			ssize_t r = pread(fd, to + n, ph.p_filesz - n,
					  (off_t)(ph.p_offset + n));

			if (r <= 0)
				goto bad;
			n += (uint64_t)r;
		}
	}
	close(fd);
	return;
bad:
	perror(file);
	exit(2);
}

#endif
