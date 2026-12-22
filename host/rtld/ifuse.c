/*
 * Calls the IFUNC of libifunc through a lazily bound PLT slot.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
int ifn(void);
int ifuse(void)
{
	return ifn() + 1;
}
