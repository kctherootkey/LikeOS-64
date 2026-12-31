/*
 * What the kernel sources are built with here, in front of everything else.
 *
 * "cli" is refused outside the kernel, and stepping over it in a signal
 * handler costs more than everything the tests do.  The assembler takes it
 * for this macro instead.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
__asm__(".macro cli\n\tnop\n.endm\n");
