# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

# Gatehouse - HackintARM ARM64 bootloader (UEFI application)
#
# Builds a freestanding PE32+ EFI application with clang + lld-link.
# No EDK2 / gnu-efi tree required.

TARGET   := BOOTAA64.EFI
.DEFAULT_GOAL := all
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
           -Werror -Wno-unused-parameter -Iinclude -Ibuild -I../lantern/include -I../third_party/minimp3 \
           -I../trestle/include -ffunction-sections -fdata-sections \
           -march=armv8-a+pauth
# Lantern's paravirtual GPU host transport is part of the default build.
# LANTERN=0 leaves it out for diagnostics.
ifneq ($(LANTERN),0)
CFLAGS += -DGH_LANTERN_HOST_TRANSPORT=1
endif

# Trestle is always linked: its virtual PCIe root complex is part of the EL2
# runtime even when the device tree still comes from the ESP.  TRESTLE_TREE=1
# additionally builds the tree with Trestle in place of gatehouse.adt; see
# trestle/Makefile's `coff` target.
TRESTLE_LIB := ../trestle/libtrestle-coff.a
TRESTLE_INCLUDES := $(wildcard ../trestle/include/*.h)
ifdef TRESTLE_TREE
CFLAGS += -DGH_TREE_FROM_TRESTLE=1
endif

ifdef STALL
CFLAGS += -DGH_ATTACH_STALL_MS=$(STALL)
endif

# PAC_MODE selects which text gets PAC-rewritten (0 auto, 1 all, 2 user only,
# 3 kernel only, 4 none).  Only the isolation experiments set it.
ifdef PAC_MODE
CFLAGS += -DGH_PAC_MODE=$(PAC_MODE)
endif

ifdef AES_TRACE
CFLAGS += -DGH_AES_TRACE=1
endif

ifdef TRACE_PROBES
CFLAGS += -DGH_TRACE_PROBES=1
endif

# Board backends (Raspberry Pi: SD, NVMe over PCIe, board detection).  They run
# in the EL2 trap path with the MMU off, so they are built without SIMD (see
# the %.o rule for src/board below and docs/boards-rpi.md).
BOARD_SRCS := src/board/rpi_detect.c src/board/sdhci_brcm.c \
              src/board/brcm_pcie.c src/board/nvme_poll.c \
              src/board/xhci_poll.c src/board/usb_hid.c \
              src/board/usb_msc.c src/board/adt_cpu.c \
              src/board/board_rpi.c

SRCS := src/main.c src/lib.c src/uart.c src/macho.c src/bootargs.c src/fixups.c \
        src/config.c src/patch.c src/adt.c src/memory.c src/stage2.c src/lantern.c \
        src/kext.c src/fdt.c src/sched.c src/svgic.c src/pvirq.c src/gh_logo.c src/pac.c \
        src/pci.c src/shadow.c src/shadow_core.c src/lse.c src/lse_core.c \
        src/picker.c src/audio.c src/diag.c $(BOARD_SRCS)
# The PAuth rewriter is shared with Trestle.  Compile it here for the COFF
# target rather than linking the whole platform library.
PAUTH_OBJ := build/pauth.o
OBJS := $(SRCS:.c=.o) src/jump.o src/el2.o $(PAUTH_OBJ)
HDRS := $(wildcard include/*.h) $(wildcard src/*.h) $(wildcard src/board/*.h) \
        $(TRESTLE_INCLUDES)

# The machine the loader is built for.  Gatehouse is built for one machine at a
# time (buildnrun/CI and ci/build.sh pass MACHINE=<id>); its front-end
# constants are generated from machines/<id>/machine.toml.  See
# machines/README.md.
MACHINE ?= qemu-virt
GH_MACHINE_H := build/gh_machine.h
MACHINE_SRC := $(wildcard ../machines/*/machine.toml) \
               ../machines/machine.py ../machines/gen_gh.py

.PHONY: FORCE
FORCE:

# A stamp so switching MACHINE regenerates the header (make cannot see a
# variable change), without rewriting it -- and so rebuilding every object --
# when the machine is unchanged.
build/gh_machine.stamp: $(MACHINE_SRC) FORCE
	@mkdir -p build
	@printf '%s\n' "$(MACHINE)" | cmp -s - $@ || printf '%s\n' "$(MACHINE)" > $@

$(GH_MACHINE_H): build/gh_machine.stamp $(MACHINE_SRC)
	@mkdir -p build
	python3 ../machines/gen_gh.py --machine $(MACHINE) -o $@

$(OBJS): $(GH_MACHINE_H)

$(PAUTH_OBJ): ../trestle/src/pauth.c ../trestle/include/pauth.h \
              ../trestle/include/trestle.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c $< -o $@

LDFLAGS := /machine:arm64 /subsystem:efi_application /entry:efi_main \
           /nodefaultlib /out:$(TARGET) /debug:none /opt:noref \
           /base:0x40200000 /map:$(TARGET).map

.PHONY: all clean trestle-coff test-shadow test-lse test-core
all: $(TARGET)

# Host unit test for the pure 16K walker / 4K shadow emitter (no EL2, no
# firmware).  Uses the host compiler, not the freestanding target flags.
HOSTCC ?= cc
test-shadow:
	@mkdir -p build
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -I src \
		src/shadow_core.c tests/shadow_test.c -o build/shadow_test
	./build/shadow_test

# Host unit test for the ARMv8.1 LSE decoder and ALU.
test-lse: $(GH_MACHINE_H)
	@mkdir -p build
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -I src -I include -I build \
		src/lse_core.c tests/lse_test.c -o build/lse_test
	./build/lse_test

# Host unit tests for the freestanding config/FDT/Mach-O/ADT/boot_args code.
test-core: $(GH_MACHINE_H)
	@mkdir -p build
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -I include -I build \
		-I../trestle/include -I../lantern/include \
		tests/core_test.c src/config.c src/fdt.c src/macho.c src/adt.c \
		src/bootargs.c -o build/core_test
	./build/core_test
	$(HOSTCC) -Wall -Wextra -Werror -Iinclude tests/ldst_test.c -o build/ldst_test
	./build/ldst_test

$(TARGET): $(OBJS) $(TRESTLE_LIB)
	$(LD) $(LDFLAGS) $(OBJS) $(TRESTLE_LIB)
	@echo "built $(TARGET):"
	@file $(TARGET)

$(TRESTLE_LIB): trestle-coff ;
trestle-coff:
	$(MAKE) -C ../trestle coff MACHINE=$(MACHINE)

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

# EL2 code that touches Device memory must not contain SIMD loads/stores: the
# optimiser otherwise vectorises byte loops into q-register accesses.
# (-mstrict-align is already in CFLAGS.)  More specific than %.o, so it wins.
src/board/%.o: src/board/%.c $(HDRS)
	$(CC) $(CFLAGS) -mgeneral-regs-only -fno-vectorize -fno-slp-vectorize \
	    -c $< -o $@

src/diag.o: src/diag.c $(HDRS)
	$(CC) $(CFLAGS) -mgeneral-regs-only -fno-vectorize -fno-slp-vectorize \
	    -c $< -o $@

src/jump.o: src/jump.S
	$(CC) $(TARGETFLAGS) -c $< -o $@

src/el2.o: src/el2.S
	$(CC) $(TARGETFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET) $(TARGET).map
	rm -rf build
