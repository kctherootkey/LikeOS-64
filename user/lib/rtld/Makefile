# Makefile for ld-likeos.so — LikeOS runtime dynamic linker
#
# Copyright (C) 2026 The LikeOS Project

CC      = gcc
AS      = gcc
LD      = ld

# -g: the debug information goes to symbols/ when the image build strips the
# loader.  The linker script drops .eh_frame, as nothing unwinds the loader
# at run time; with -fno-asynchronous-unwind-tables the same tables go to
# .debug_frame instead, where a debugger finds them.
CFLAGS  = -Wall -Wextra -Werror=implicit-function-declaration \
	-Werror=misleading-indentation -O2 -g \
          -fno-asynchronous-unwind-tables \
          -fPIC -fno-builtin -fstack-protector-strong \
          -nostdlib -nostdinc -ffreestanding \
          -mno-red-zone -mcmodel=small \
          -fvisibility=hidden

ASFLAGS = -c -g

LDFLAGS = -shared -nostdlib -T rtld.lds \
          -Bsymbolic --no-undefined \
          -z now -z relro \
          --build-id=sha1 --hash-style=gnu

TARGET  = ld-likeos.so
OBJS    = rtld.o rtld_entry.o rtld_stack_chk.o

all: $(TARGET)

$(TARGET): $(OBJS) rtld.lds
	$(LD) $(LDFLAGS) -o $@ $(OBJS)

rtld.o: rtld.c rtld_syscall.h Makefile
	$(CC) $(CFLAGS) -c -o $@ rtld.c

rtld_stack_chk.o: rtld_stack_chk.c Makefile
	$(CC) $(CFLAGS) -c -o $@ rtld_stack_chk.c

rtld_entry.o: rtld_entry.S Makefile
	$(AS) $(ASFLAGS) -o $@ rtld_entry.S

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
