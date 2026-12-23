# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

# Trestle - HackintARM platform layer (freestanding, machine-portable)
#
# Builds a freestanding aarch64 static library.  Nothing here links a C
# library or assumes a particular machine; the machine description is passed
# in at run time (see include/trestle.h).

LIB      := libtrestle.a
CC       := clang
AR       := llvm-ar

.DEFAULT_GOAL := all

TARGETFLAGS := --target=aarch64-none-elf
CFLAGS  := $(TARGETFLAGS) -ffreestanding -fno-stack-protector -fno-builtin \
           -mno-red-zone -mstrict-align -O2 -g -Wall -Wextra -Werror \
           -Wno-unused-parameter \
           -Iinclude -Ibuild -ffunction-sections -fdata-sections \
           -march=armv8-a+pauth

SRCS := src/main.c src/boot.c src/adt.c src/machines.c src/platform.c \
        src/platform_nodes.c src/nvram.c src/rtc.c src/pmgr.c src/panic.c \
        src/aprr.c src/pcie.c src/pauth.c src/pci.c src/virtio.c \
        src/virtio_blk.c src/virtio_input.c
OBJS := $(SRCS:.c=.o)
HDRS := $(wildcard include/*.h)

# Trestle's machine descriptions are generated from the machine files, the same
# data gatehouse/dt/build_adt.py reads.  machines.c includes one of these:
#
#   machines_gen.inc   the machine this build is for (MACHINE=<id>), plus
#                      trestle_machine_selected().  The library and the COFF
#                      image link this one.
#   machines_all.inc   every machine, for the model tests, which build and
#                      compare both trees.
MACHINE      ?= qemu-virt
MACHINES_DIR := ../machines
MACHINES_INC := build/machines_gen.inc
MACHINES_ALL := build/machines_all.inc
MACHINES_SRC := $(wildcard $(MACHINES_DIR)/*/machine.toml) \
                $(MACHINES_DIR)/machine.py $(MACHINES_DIR)/gen_trestle.py
MACHINE_STAMP := build/machine.stamp

.PHONY: FORCE
FORCE:

# make cannot see a variable change, so a stamp records MACHINE.  Rewriting the
# stamp only when it changes keeps switching back and forth from rebuilding
# every object.
$(MACHINE_STAMP): FORCE
	@mkdir -p build
	@printf '%s\n' "$(MACHINE)" | cmp -s - $@ || printf '%s\n' "$(MACHINE)" > $@

$(MACHINES_INC): $(MACHINE_STAMP) $(MACHINES_SRC)
	@mkdir -p build
	python3 $(MACHINES_DIR)/gen_trestle.py --machine $(MACHINE) -o $@

$(MACHINES_ALL): $(MACHINES_SRC)
	@mkdir -p build
	python3 $(MACHINES_DIR)/gen_trestle.py --all -o $@

# The generated file is compiled in by machines.c.
src/machines.o: $(MACHINES_INC)

# Everything except the entry point is machine-independent and host-buildable,
# which is what the model tests link.
MODEL_SRCS := src/boot.c src/adt.c src/machines.c src/platform.c \
              src/platform_nodes.c src/nvram.c src/rtc.c src/pmgr.c \
              src/panic.c src/aprr.c src/pcie.c src/pauth.c src/pci.c \
              src/virtio.c src/virtio_blk.c src/virtio_input.c

.PHONY: all clean test coff adt-diff
all: $(LIB)

$(LIB): $(OBJS)
	$(AR) rcs $@ $(OBJS)
	@echo "built $@:"
	@ls -l $@

%.o: %.c $(HDRS)
	$(CC) $(CFLAGS) -c $< -o $@

# The COFF build: the same sources compiled for aarch64-unknown-windows, which
# is what the UEFI boot image (a PE/COFF application) links.  This is the
# "standalone library" Gatehouse can consume; linking trestle_main into
# Gatehouse in place of the Python ADT generator is the remaining step (the two
# trees differ, see tools/adt_diff.py).
COFF_LIB    := libtrestle-coff.a
COFF_CFLAGS := --target=aarch64-unknown-windows -ffreestanding \
               -fno-stack-protector -fno-builtin -mno-red-zone -mstrict-align \
               -O2 -g -Wall -Wextra -Wno-unused-parameter -Iinclude -Ibuild \
               -ffunction-sections -fdata-sections -march=armv8-a+pauth

coff: $(COFF_LIB)

$(COFF_LIB): $(SRCS) $(HDRS) $(MACHINES_INC)
	@mkdir -p build/coff
	@for f in $(SRCS); do \
		$(CC) $(COFF_CFLAGS) -c $$f -o build/coff/$$(basename $$f .c).o || exit 1; \
	done
	$(AR) rcs $@ build/coff/*.o
	@echo "built $@ (COFF, for the UEFI boot image)"

# Host-side model tests.  The device models, the tree builder and the machine
# descriptions are freestanding but link against the host libc without pulling
# in a machine dependency: only src/main.c reads the machine's clock, and the
# tests supply their own.
test: tests/nvram_test tests/adt_test tests/pauth_test tests/pcie_test \
      tests/input_test
	./tests/nvram_test
	./tests/adt_test
	./tests/pauth_test
	./tests/pcie_test
	./tests/input_test

# Cross-check Trestle's bring-up tree against the one
# gatehouse/dt/build_adt.py generates for the same machine -- the tree Gatehouse
# ships today.  The two have to agree node for node and property for property
# (tools/adt_diff.py); this is the gate that keeps the standalone extraction
# honest, and it is what let the two trees drift (the gfx/AES/sealed nodes, the
# GICv2m frame, the PCIe 64-bit window, the CPU count).
ADT_CPUS ?= 6
# --soc-name "" omits /product/product-soc-name: the host CPU's name is a
# boot fact, not machine data, and adt_test builds the tree without one.
ADT_ARGS := --cpus $(ADT_CPUS) --gsrp syscfg --soc-name ""

adt-diff: tests/adt_test
	@mkdir -p build
	python3 ../gatehouse/dt/build_adt.py -o build/gh-template.adt $(ADT_ARGS)
	./tests/adt_test build/trestle.adt
	python3 ../tools/adt_diff.py build/gh-template.adt build/trestle.adt

tests/nvram_test: tests/nvram_test.c src/nvram.c src/adt.c $(HDRS)
	$(CC) -O2 -g -Wall -Wextra -Iinclude tests/nvram_test.c src/nvram.c \
	      src/adt.c -o $@

tests/pauth_test: tests/pauth_test.c src/pauth.c $(HDRS)
	$(CC) -O2 -g -Wall -Wextra -Iinclude tests/pauth_test.c src/pauth.c \
	      -o $@

tests/pcie_test: tests/pcie_test.c $(MODEL_SRCS) $(HDRS) $(MACHINES_ALL)
	$(CC) -O2 -g -Wall -Wextra -Iinclude -Ibuild \
	      -DMACHINES_INC='"machines_all.inc"' \
	      tests/pcie_test.c $(MODEL_SRCS) -o $@

tests/input_test: tests/input_test.c $(MODEL_SRCS) $(HDRS) $(MACHINES_ALL)
	$(CC) -O2 -g -Wall -Wextra -Iinclude -Ibuild \
	      -DMACHINES_INC='"machines_all.inc"' \
	      tests/input_test.c $(MODEL_SRCS) -o $@

# Builds the whole tree for the bring-up machine, checks the properties the
# boot path depends on, exercises the device models' MMIO, and (given a path)
# writes the serialised tree out so tools/adt_diff.py can compare it with
# gatehouse/dt/build_adt.py's.
tests/adt_test: tests/adt_test.c $(MODEL_SRCS) $(HDRS) $(MACHINES_ALL)
	$(CC) -O2 -g -Wall -Wextra -Iinclude -Ibuild \
	      -DMACHINES_INC='"machines_all.inc"' \
	      tests/adt_test.c $(MODEL_SRCS) -o $@

clean:
	rm -f $(OBJS) $(LIB) tests/nvram_test tests/adt_test tests/pauth_test tests/pcie_test tests/input_test
	rm -f $(MACHINES_INC) $(MACHINES_ALL) $(MACHINE_STAMP)
	rm -rf build/coff $(COFF_LIB)
