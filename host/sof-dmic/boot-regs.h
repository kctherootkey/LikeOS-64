// Register access of the DSP driver, redirected into the model.
//
// Copyright (C) 2026 The LikeOS Project
#ifndef BOOT_REGS_H
#define BOOT_REGS_H
unsigned int fake_read(int bar, unsigned int off, int size);
void fake_write(int bar, unsigned int off, unsigned int v, int size);
#endif
