# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld

CFLAGS = -Wall -Wextra -O2 -g -nostdlib -fno-builtin -fstack-protector-strong \
         -mno-red-zone -ffreestanding -fPIC

LDFLAGS = -shared -nostdlib -Bsymbolic --build-id=sha1 --hash-style=gnu -soname libtestlib.so

SRC = testlib.c
OBJ = testlib.o
OUT = libtestlib.so

all: $(OUT)

$(OUT): $(OBJ)
	$(LD) $(LDFLAGS) -o $@ $^

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(OUT)

.PHONY: all clean
