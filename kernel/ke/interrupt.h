// LikeOS Kernel Executive - Interrupt Management
// IDT, IRQ, and exception handling for 64-bit kernel
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_INTERRUPT_H_
#define _KERNEL_INTERRUPT_H_

#include <kernel/io/console.h>

// I/O port functions
static inline void outb(uint16_t port, uint8_t val)
{
	__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
	uint8_t ret;
	__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
	return ret;
}

static inline void outw(uint16_t port, uint16_t val)
{
	__asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint16_t inw(uint16_t port)
{
	uint16_t ret;
	__asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
	return ret;
}

static inline void outl(uint16_t port, uint32_t val)
{
	__asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint32_t inl(uint16_t port)
{
	uint32_t ret;
	__asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
	return ret;
}

static inline void io_wait(void)
{
	outb(0x80, 0);
}

// IDT entry structure for 64-bit long mode
struct idt_entry {
	uint16_t offset_low; // Lower 16 bits of handler address
	uint16_t selector; // Code segment selector
	uint8_t ist; // Interrupt Stack Table offset (0 for now)
	uint8_t type_attr; // Type and attributes
	uint16_t offset_mid; // Middle 16 bits of handler address
	uint32_t offset_high; // Upper 32 bits of handler address
	uint32_t zero; // Reserved, must be zero
} __attribute__((packed));

// IDT descriptor
struct idt_descriptor {
	uint16_t limit;
	uint64_t base;
} __attribute__((packed));

// TSS structure for 64-bit mode
struct tss_entry {
	uint32_t reserved1;
	uint64_t rsp0; // Stack pointer for privilege level 0
	uint64_t rsp1; // Stack pointer for privilege level 1
	uint64_t rsp2; // Stack pointer for privilege level 2
	uint64_t reserved2;
	uint64_t ist1; // Interrupt Stack Table entries
	uint64_t ist2;
	uint64_t ist3;
	uint64_t ist4;
	uint64_t ist5;
	uint64_t ist6;
	uint64_t ist7;
	uint64_t reserved3;
	uint16_t reserved4;
	uint16_t iopb_offset; // I/O Permission Bitmap offset
} __attribute__((packed));

// GDT entry structure for TSS
struct gdt_tss_entry {
	uint16_t limit_low;
	uint16_t base_low;
	uint8_t base_mid;
	uint8_t access;
	uint8_t granularity;
	uint8_t base_high;
	uint32_t base_upper;
	uint32_t reserved;
} __attribute__((packed));

// IDT constants
#define IDT_ENTRIES 256
#define IDT_TYPE_INTERRUPT_GATE 0x8E
#define IDT_TYPE_TRAP_GATE 0x8F

// IRQ constants
#define IRQ_BASE 32 // IRQs mapped to interrupts 32-47
#define IRQ_KEYBOARD 1
#define IRQ_TIMER 0

// PIC ports
#define PIC1_CMD 0x20
#define PIC1_DATA 0x21
#define PIC2_CMD 0xA0
#define PIC2_DATA 0xA1

// PIC commands
#define PIC_EOI 0x20

// Function prototypes
void interrupts_init(void);
void interrupts_set_lapic_active(int active);
void pic_init(void);
void irq_enable(uint8_t irq);
void irq_disable(uint8_t irq);
void pic_send_eoi(uint8_t irq);
void idt_debug_entry(uint8_t num);
void traps_init_early(void);
void gdt_install_tss(void);

// Exception handlers
int exception_handler(uint64_t *regs);

/* Crash report for a process raising a core-dumping signal on itself
 * (abort()); called from sys_kill in the sender's syscall. */
struct task;
void report_userspace_self_signal(struct task *sender, int signum,
				  const char *signame);
/* Crash report for a process ended by a signal whose handler's frame did
 * not fit on its stack.  `regs': the exception frame, or NULL (system call
 * return path). */
void report_userspace_bad_frame(struct task *t, int signum,
				uint64_t fault_addr, uint64_t *regs);
void kernel_oops(const char *reason, uint64_t *regs);
/* The interrupt or IST stack of any processor `sp' belongs to; 0 if none. */
int interrupt_stack_bounds(uint64_t sp, uint64_t *lo, uint64_t *hi);
__attribute__((noreturn, format(printf, 1, 2))) void panic(const char *fmt,
							   ...);

// IRQ handlers
void irq_handler(uint64_t *regs);
void keyboard_irq_handler(void);
void mouse_irq_handler(void);

// Assembly interrupt stubs (defined in assembly)
extern void isr0(void);
extern void isr1(void);
extern void isr2(void);
extern void isr3(void);
extern void isr4(void);
extern void isr5(void);
extern void isr6(void);
extern void isr7(void);
extern void isr8(void);
extern void isr9(void);
extern void isr10(void);
extern void isr11(void);
extern void isr12(void);
extern void isr13(void);
extern void isr14(void);
extern void isr15(void);
extern void isr16(void);
extern void isr17(void);
extern void isr18(void);
extern void isr19(void);
extern void isr20(void);
extern void isr21(void);
extern void isr22(void);
extern void isr23(void);
extern void isr24(void);
extern void isr25(void);
extern void isr26(void);
extern void isr27(void);
extern void isr28(void);
extern void isr29(void);
extern void isr30(void);
extern void isr31(void);

// TSS management for user mode
void tss_set_kernel_stack(uint64_t stack_top);

uint64_t tss_get_kernel_stack(void);

/* The stacks for a double fault, an NMI and a machine check.  Each begins
 * below its topmost 16 bytes, which hold the address of the CPU's per-CPU
 * data: isr_ist_stub in interrupt.asm. */
#define IST_STACK_SIZE 8192
#define IST_STACK_START (IST_STACK_SIZE - 16)

/* For the area of a processor (cpu_area.h): the interrupt descriptor table, a
 * page of its own in the kernel image, and a copy of the segment descriptor
 * table with this task state segment. */
const void *interrupts_idt(void);
void gdt_copy(void *table, uint64_t tss_base);
#define GDT_BYTES 64
#define GDT_TSS 0x28

// Get IDT and GDT descriptors for AP initialization
void *interrupts_get_idt_descriptor(void);
void *gdt_get_descriptor(void);

// IRQ stubs
extern void irq32(void); // Timer
extern void irq33(void); // Keyboard
extern void irq34(void);
extern void irq35(void);
extern void irq36(void);
extern void irq37(void);
extern void irq38(void);
extern void irq39(void);
extern void irq40(void);
extern void irq41(void);
extern void irq42(void);
extern void irq43(void);
extern void irq44(void);
extern void irq45(void);
extern void irq46(void);
extern void irq47(void);
extern void irq16(void); // IOAPIC GSI 16 (vector 48)
extern void irq17(void); // IOAPIC GSI 17 (vector 49)
extern void irq27(void); // MSI: E1000 NIC (vector 59)
extern void irq28(void); // MSI: e1000e NIC (vector 60)
extern void irq29(void); // MSI: vmxnet3 NIC (vector 61)
extern void irq30(void); // HPET comparator: high-resolution timers (vector 62)

// MSI vector assignment.  Never below 56: vectors 32..57 are the low I/O
// APIC lines (32 + GSI), and an edge-triggered MSI sharing a vector with a
// level-triggered line can leave that line masked for good.  No I/O APIC
// line is ever routed to one of these fixed vectors (kernel/ke/irq_gsi.c).
#define E1000_MSI_VECTOR 59 // IDT vector for E1000 NIC
#define E1000E_MSI_VECTOR 60 // IDT vector for e1000e (82574L/82583V) NIC
#define VMXNET3_MSI_VECTOR 61 // IDT vector for vmxnet3 paravirt NIC
#define HRTIMER_VECTOR 62 // IDT vector for the HPET comparator (hrtimer.c)
#define ACPI_SCI_VECTOR 58 // IDT vector for the ACPI SCI (acpica/oslikeos.c)

// IPI stubs (SMP inter-processor interrupts)
extern void ipi_vector_0xFC(void); // Reschedule
extern void ipi_vector_0xFD(void); // Halt CPU
extern void ipi_vector_0xFE(void); // TLB shootdown
extern void ipi_vector_0xFF(void); // LAPIC spurious

// IPI handler (called from assembly)
void ipi_handler(uint64_t *regs);

#endif // _KERNEL_INTERRUPT_H_
