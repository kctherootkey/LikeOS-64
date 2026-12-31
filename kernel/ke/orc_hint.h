// LikeOS -- unwind hints for inline assembly
//
// The compiler writes down for every instruction how far the stack pointer
// stands from the function's return address (.eh_frame, from which
// host/orcgen.py makes the table kernel/ke/unwind.c uses).  It does not know
// about a push inside an asm statement.  These records tell the generator;
// they go into a section that is not loaded.
//
// kernel/ke/orc.inc is the same for assembly files.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_ORC_HINT_H_
#define _KERNEL_ORC_HINT_H_

/* From label `from' up to `to' the stack pointer stands `bytes' lower than
 * the compiler knows. */
#define ORC_PUSHED(from, to, bytes)                         \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad " from "\n\t"                                \
	".short " #bytes ", " to " - " from "\n\t"          \
	".byte 0, 0, 5, 0\n\t"                              \
	".popsection\n"

/* The same, and what was pushed last is RBP, which is overwritten after. */
#define ORC_PUSHED_BP(from, to, bytes)                      \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad " from "\n\t"                                \
	".short " #bytes ", " to " - " from "\n\t"          \
	".byte 0, 0, 5, 2\n\t"                              \
	".popsection\n"

/* From label `from' up to `to' the stack holds what the way out to user mode
 * needs: nobody called this code any more. */
#define ORC_LEAVES(from, to)                                \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad " from "\n\t"                                \
	".short 0, " to " - " from "\n\t"                   \
	".byte 0, 0, 5, 4\n\t"                              \
	".popsection\n"

/* For a function written wholly in assembly (no .cfi_ directives): from here
 * on the return address lies `off' - 8 bytes above RSP, and RBP is still the
 * caller's. */
#define ORC_CALL(off)                                       \
	"771:\n\t"                                          \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad 771b\n\t"                                    \
	".short " #off ", 0\n\t"                            \
	".byte 7, 0, 1, 0\n\t"                              \
	".popsection\n"

/* The same with RBP saved `bp' bytes below the caller's RSP. */
#define ORC_CALL_BP(off, bp)                                \
	"771:\n\t"                                          \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad 771b\n\t"                                    \
	".short " #off ", -" #bp "\n\t"                     \
	".byte 7, 1, 1, 0\n\t"                              \
	".popsection\n"

/* Nothing can be said: a trace ends here. */
#define ORC_UNKNOWN                                         \
	"771:\n\t"                                          \
	".pushsection .orc_hints, \"\", @progbits\n\t"      \
	".quad 771b\n\t"                                    \
	".short 0, 0\n\t"                                   \
	".byte 0, 0, 0, 0\n\t"                              \
	".popsection\n"

/* RFLAGS into and out of a general register. */
#define ASM_SAVE_FLAGS(reg)                                 \
	"pushfq\n"                                          \
	"771:\tpopq " reg "\n"                              \
	"772:\n\t" ORC_PUSHED("771b", "772b", 8)
#define ASM_RESTORE_FLAGS(reg)                              \
	"pushq " reg "\n"                                   \
	"771:\tpopfq\n"                                     \
	"772:\n\t" ORC_PUSHED("771b", "772b", 8)

/* `inline': the text above is long but only two instructions, and it is by
 * lines that the compiler judges whether a function is worth inlining. */
static inline unsigned long long arch_save_flags(void)
{
	unsigned long long flags;

	__asm__ __volatile__ __inline__(ASM_SAVE_FLAGS("%0")
					: "=r"(flags)
					:
					: "memory");
	return flags;
}

static inline void arch_restore_flags(unsigned long long flags)
{
	__asm__ __volatile__ __inline__(ASM_RESTORE_FLAGS("%0")
					:
					: "r"(flags)
					: "memory", "cc");
}

#endif /* _KERNEL_ORC_HINT_H_ */
