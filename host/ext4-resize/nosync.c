/*
 * For the build machine's tools (LD_PRELOAD): the images are thrown away
 * after each case, so nothing has to reach the disk of the build machine.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
int fsync(int fd);
int fdatasync(int fd);
void sync(void);

int fsync(int fd)
{
	(void)fd;
	return 0;
}

int fdatasync(int fd)
{
	(void)fd;
	return 0;
}

void sync(void)
{
}
