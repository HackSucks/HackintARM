# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

# Gatehouse - HackintARM ARM64 bootloader (UEFI application)
#
# Builds a freestanding PE32+ EFI application with clang + lld-link.
# No EDK2 / gnu-efi tree required.

TARGET   := BOOTAA64.EFI
CC       := clang
LD       := lld-link
OBJCOPY  := llvm-objcopy

TARGETFLAGS := --target=aarch64-unknown-windows
# -mstrict-align: the code that runs after the handoff (gh_jump_to_kernel,
# gh_stage2_init and the EL2 trap handler) executes with the EL2 MMU and
# caches off, so every access is Device-nGnRnE and an unaligned access is an
# alignment fault.  Without this, the optimiser happily merges three adjacent
# u64 stores into one 16-byte store at an 8-byte offset.
CFLAGS  := $(TARGETFLAGS) -ffreestanding -fno-stack-protector -fno-builtin \
           -fshort-wchar -mno-red-zone -mstrict-align -O2 -g -Wall -Wextra \
           -Wno-unused-parameter -Iinclude -I../lantern/include \
           -I../trestle/include -ffunction-sections -fdata-sections \
           -march=armv8-a+pauth
ifdef LANTERN
CFLAGS += -DGH_LANTERN_HOST_TRANSPORT=1
endif

ifdef STALL
CFLAGS += -DGH_ATTACH_STALL_MS=$(STALL)
endif

ifdef AES_TRACE
CFLAGS += -DGH_AES_TRACE=1
endif

SRCS := src/main.c src/lib.c src/uart.c src/macho.c src/bootargs.c src/fixups.c \
        src/config.c src/patch.c src/adt.c src/memory.c src/stage2.c src/lantern.c \
        src/kext.c
OBJS := $(SRCS:.c=.o) src/jump.o src/el2.o
HDRS := $(wildcard include/*.h)

LDFLAGS := /machine:arm64 /subsystem:efi_application /entry:efi_main \
           /nodefaultlib /out:$(TARGET) /debug:none /opt:noref \
           /base:0x40200000

.PHONY: all clean
all: $(TARGET)

$(TARGET): $(OBJS)
	$(LD) $(LDFLAGS) $(OBJS)
	@echo "built $(TARGET):"
	@file $(TARGET)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

src/jump.o: src/jump.S
	$(CC) $(TARGETFLAGS) -c $< -o $@

src/el2.o: src/el2.S
	$(CC) $(TARGETFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
