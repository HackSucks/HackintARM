# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# service/Makefile - the co-located GPU service.
#
# One static musl binary as /init, packed as an initramfs, booted on top of the
# target's mini Linux (tinyconfig + machines/$(TARGET)/kernel.fragment).  The
# first slice scans out a test pattern through KMS, which is what proves the
# service owns the display path on a target.
#
# The kernel, musl and the uapi headers are build inputs under build/service;
# `make deps` fetches and builds them.  Everything is cross-compiled for
# aarch64.

ROOT       := $(abspath $(CURDIR)/..)
BUILD      := $(ROOT)/build/service
KERNEL_SRC ?= $(BUILD)/linux-6.18.67
SYSROOT    ?= $(BUILD)/musl-aarch64
KHDR       ?= $(BUILD)/kernel-headers
TARGET     ?= qemu-virt
OUT        ?= $(BUILD)/out/$(TARGET)
# Lantern's reims-vgpu fork, cross-built for the target (lantern/build-reims-aarch64.sh).
REIMS      ?= $(BUILD)/reims-aarch64
# Vulkan ICD for the target.  machines/$(TARGET)/mesa.json names the one
# driver: qemu-virt has no Vulkan driver and uses the dev-only lavapipe
# closure (service/fetch-lavapipe.sh, controlled by LAVAPIPE); boards with a
# real GPU (pi4/pi5 V3DV, rk3588 PanVK) build/stage their ICD with
# service/build-mesa.sh from the same mesa.json (controlled by MESA).
LAVAPIPE   ?= 1
MESA       ?= 1
MESA_JSON  := $(ROOT)/machines/$(TARGET)/mesa.json
VULKAN_DRIVER := $(shell python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("vulkan_driver") or "")' '$(MESA_JSON)' 2>/dev/null)
MESA_ROOT  ?= $(BUILD)/mesa-root/$(TARGET)

ifeq ($(VULKAN_DRIVER),)
VK_ICD_PATH := /usr/share/vulkan/icd.d/lvp_icd.aarch64.json
VK_DRIVER_NAME := lavapipe
else ifeq ($(VULKAN_DRIVER),v3dv)
VK_ICD_PATH := /usr/share/vulkan/icd.d/broadcom_icd.aarch64.json
VK_DRIVER_NAME := v3dv
else ifeq ($(VULKAN_DRIVER),panvk)
VK_ICD_PATH := /usr/share/vulkan/icd.d/panfrost_icd.aarch64.json
VK_DRIVER_NAME := panvk
else ifeq ($(VULKAN_DRIVER),turnip)
VK_ICD_PATH := /usr/share/vulkan/icd.d/freedreno_icd.aarch64.json
VK_DRIVER_NAME := turnip
else ifeq ($(VULKAN_DRIVER),radv)
VK_ICD_PATH := /usr/share/vulkan/icd.d/radeon_icd.aarch64.json
VK_DRIVER_NAME := radv
else ifeq ($(VULKAN_DRIVER),anv)
VK_ICD_PATH := /usr/share/vulkan/icd.d/intel_icd.aarch64.json
VK_DRIVER_NAME := anv
else
VK_ICD_PATH := /usr/share/vulkan/icd.d/$(VULKAN_DRIVER)_icd.aarch64.json
VK_DRIVER_NAME := $(VULKAN_DRIVER)
endif

CROSS      ?= aarch64-linux-gnu-
TRIPLE     ?= aarch64-linux-musl
# Rust's musl libunwind (self-contained, no glibc's _dl_find_object), which the
# prebuilt std's unwinding references.
RUST_TRIPLE ?= aarch64-unknown-linux-musl
RUST_SELF  := $(shell rustc --print target-libdir --target $(RUST_TRIPLE))/self-contained
CLANG      ?= clang
NPROC      := $(shell nproc)

# -I the installed uapi headers ahead of musl's own minimal set: DRM's uapi
# (drm/*.h) is not in musl, and the kernel tree is its canonical source.
#
# The C compile is a musl one, so make the include search hermetic: -nostdinc
# plus musl's own headers, then clang's builtins.  Without it, clang 18 (the
# GitHub runner's) adds the system's aarch64-linux-gnu glibc headers for a
# --target=aarch64-linux-musl and init.c fails with __gnuc_va_list / __time64_t
# errors; clang 23 (which the dev host had) does not, so it only showed in CI.
CLANG_RESOURCE := $(shell $(CLANG) -print-resource-dir)
CFLAGS  := --target=$(TRIPLE) --sysroot=$(SYSROOT) -nostdinc \
           -isystem $(SYSROOT)/include -isystem $(CLANG_RESOURCE)/include \
           -O2 -fno-stack-protector -march=armv8-a \
           -I$(REIMS)/include \
           -I$(ROOT)/lantern/include \
           -isystem $(KHDR)/include -Wall -Wextra \
           -DSERVICE_VK_ICD='"$(VK_ICD_PATH)"' \
           -DSERVICE_VK_DRIVER='"$(VK_DRIVER_NAME)"'
# Link with the GNU driver: clang ships no aarch64 compiler-rt here, so libgcc
# is the only builtins library.  -nostdlib keeps glibc out; musl's crt1/crti/
# crtn and libc.a are named explicitly.
# The service is dynamic, not static: reims loads the Vulkan loader and its ICD
# (libvulkan.so, a Mesa driver .so) with dlopen, which a static musl binary
# cannot do.  The loader and ICD are packed into the initramfs.
LDFLAGS := -nostdlib -Wl,-dynamic-linker=/lib/ld-musl-aarch64.so.1

# Per-target kernel output.  The source tree is shared, but the configured
# and built Image is copied here after each target's kernel build, so building
# or switching to another target (for example pi5) never overwrites the
# qemu-virt kernel the QEMU harness boots.
KERNEL_IMAGE := $(BUILD)/kernel/$(TARGET)/Image
# Fixes to the fetched kernel tree.  The tree is a build input, not checked
# in, so they are applied here and only once (a second make is a no-op).
KERNEL_PATCHES := $(ROOT)/service/patches/0001-arm64-mmu-map-lantern-dram-normal-in-devmem.patch \
                  $(ROOT)/service/patches/0003-mfd-bcm2835-pm-add-BCM2712-power-and-reset.patch

.PHONY: all kernel headers initramfs check-sizes boot clean deps mesa test-scale

ifeq ($(MESA),1)
ifneq ($(VULKAN_DRIVER),)
ICD_DEP := $(MESA_ROOT)/.complete
endif
endif

all: $(OUT)/service.img

# ---- the target's mini Linux ----------------------------------------------
kernel: $(KERNEL_IMAGE)

$(KERNEL_IMAGE): $(ROOT)/machines/$(TARGET)/kernel.fragment
$(KERNEL_IMAGE): $(ROOT)/service/irqchip/irq-lantern.c
$(KERNEL_IMAGE): $(KERNEL_PATCHES)
	for p in $(KERNEL_PATCHES); do \
	    if patch -d $(KERNEL_SRC) -p1 -R --dry-run -f < $$p \
	        >/dev/null 2>&1; then \
	        :; \
	    elif patch -d $(KERNEL_SRC) -p1 --dry-run -f < $$p \
	        >/dev/null 2>&1; then \
	        echo "service: applying $$(basename $$p)"; \
	        patch -d $(KERNEL_SRC) -p1 -f < $$p || exit 1; \
	    else \
	        echo "service: $$(basename $$p) does not apply" >&2; \
	        exit 1; \
	    fi; \
	done
	install -m 644 $(ROOT)/service/irqchip/irq-lantern.c \
	    $(KERNEL_SRC)/drivers/irqchip/irq-lantern.c
	grep -q 'irq-lantern' $(KERNEL_SRC)/drivers/irqchip/Makefile || \
	    echo 'obj-y += irq-lantern.o' >> $(KERNEL_SRC)/drivers/irqchip/Makefile
	$(MAKE) -C $(KERNEL_SRC) ARCH=arm64 CROSS_COMPILE=$(CROSS) tinyconfig
	$(KERNEL_SRC)/scripts/kconfig/merge_config.sh -m -O $(KERNEL_SRC) \
	    $(KERNEL_SRC)/.config $(ROOT)/machines/$(TARGET)/kernel.fragment
	$(MAKE) -C $(KERNEL_SRC) ARCH=arm64 CROSS_COMPILE=$(CROSS) olddefconfig
	$(MAKE) -C $(KERNEL_SRC) ARCH=arm64 CROSS_COMPILE=$(CROSS) -j$(NPROC) Image
	mkdir -p $(dir $(KERNEL_IMAGE))
	cp $(KERNEL_SRC)/arch/arm64/boot/Image $(KERNEL_IMAGE)

# ---- the service binary and its initramfs ---------------------------------
mesa:
	MESA_ROOT="$(MESA_ROOT)" $(ROOT)/service/build-mesa.sh $(TARGET)

$(MESA_ROOT)/.complete: $(MESA_JSON) $(ROOT)/service/build-mesa.sh
	MESA_ROOT="$(MESA_ROOT)" $(ROOT)/service/build-mesa.sh $(TARGET)

headers: $(KHDR)/.stamp

$(KHDR)/.stamp:
	@command -v rsync >/dev/null 2>&1 || \
	    { echo "service: rsync not found; install rsync (Linux headers_install uses it)" >&2; exit 1; }
	$(MAKE) -C $(KERNEL_SRC) ARCH=arm64 INSTALL_HDR_PATH=$(KHDR) headers_install
	touch $@

$(OUT):
	mkdir -p $(OUT)

$(OUT)/sdl_stubs.o: sdl_stubs.c | $(OUT)
	$(CLANG) $(CFLAGS) -c sdl_stubs.c -o $@

$(OUT)/scale.o: scale.c scale.h | $(OUT)
	$(CLANG) $(CFLAGS) -c scale.c -o $@

$(OUT)/init: init.c scale.h $(OUT)/scale.o $(KHDR)/.stamp $(REIMS)/lib/libreims_vgpu_c.a $(OUT)/sdl_stubs.o | $(OUT)
	$(CLANG) $(CFLAGS) -c init.c -o $(OUT)/init.o
	$(CROSS)gcc $(LDFLAGS) \
	    $(SYSROOT)/lib/crt1.o $(SYSROOT)/lib/crti.o $(OUT)/init.o $(OUT)/scale.o $(OUT)/sdl_stubs.o \
	    -L$(SYSROOT)/lib -L$(RUST_SELF) \
	    -Wl,--gc-sections \
	    -Wl,--start-group $(REIMS)/lib/libreims_vgpu_c.a -lunwind -lc -lgcc -Wl,--end-group \
	    $(SYSROOT)/lib/crtn.o -o $@

$(OUT)/initramfs.cpio.gz: $(OUT)/init $(ICD_DEP)
	rm -rf $(OUT)/rootfs
	mkdir -p $(OUT)/rootfs/dev $(OUT)/rootfs/proc $(OUT)/rootfs/sys
	# Stage a stripped copy: the service is a firmware-class init that never
	# reads its own symbols, and the unstripped $(OUT)/init stays for a fault
	# that wants a stack trace (tools/parse_stackshot.py).
	$(CROSS)strip --strip-all -o $(OUT)/rootfs/init $(OUT)/init
	# The guest's persisted keystore blob (produced by a host-mode boot into
	# build/xart.state): the service seeds the xART window with it so the
	# root volume can unlock without a host.
	# Accept both the documented build/xart.state and the historical
	# build/service/xart.state location.
	if [ -s "$(ROOT)/build/xart.state" ]; then \
	  cp "$(ROOT)/build/xart.state" "$(OUT)/rootfs/xart.state"; \
	elif [ -s "$(BUILD)/xart.state" ]; then \
	  cp "$(BUILD)/xart.state" "$(OUT)/rootfs/xart.state"; \
	fi
	# The Vulkan loader/ICD the reims backend dlopens.  qemu-virt uses the
	# dev-only lavapipe closure (service/fetch-lavapipe.sh) unless
	# LAVAPIPE=0, which builds the shipping shape the size gate measures.
	# A target with a real GPU in machines/$(TARGET)/mesa.json stages only
	# its own driver's closure (pi4/pi5: V3DV, not lavapipe) unless MESA=0.
	if [ -n "$(VULKAN_DRIVER)" ]; then \
	  if [ "$(MESA)" = 1 ]; then \
	    [ -d "$(MESA_ROOT)/usr" ] || { \
	      echo "service: $(MESA_ROOT) missing; run service/build-mesa.sh $(TARGET)" >&2; \
	      exit 1; \
	    }; \
	    cp -a "$(MESA_ROOT)/usr" $(OUT)/rootfs/ ; \
	    if [ -d "$(MESA_ROOT)/lib" ]; then \
	      cp -a "$(MESA_ROOT)/lib" $(OUT)/rootfs/ ; \
	    fi; \
	  fi; \
	elif [ "$(LAVAPIPE)" = 1 ] && [ -d "$(BUILD)/lavapipe-root" ]; then \
	  cp -a $(BUILD)/lavapipe-root/lib $(OUT)/rootfs/ ; \
	  mkdir -p $(OUT)/rootfs/usr ; \
	  cp -a $(BUILD)/lavapipe-root/usr/lib $(OUT)/rootfs/usr/ ; \
	  cp -a $(BUILD)/lavapipe-root/usr/share $(OUT)/rootfs/usr/ ; \
	fi
	# musl's dynamic loader.  /init is dynamically linked and names
	# /lib/ld-musl-aarch64.so.1, so the image must carry it even on a target
	# with no dev ICD to bring one in; musl installs the loader as libc.so
	# and resolves the binary's NEEDED libc.so from itself.  Staged last so
	# it is the sysroot's loader (the one /init was linked against) even
	# when the lavapipe closure also ships a musl under that name.
	mkdir -p $(OUT)/rootfs/lib
	cp -a $(SYSROOT)/lib/libc.so $(OUT)/rootfs/lib/ld-musl-aarch64.so.1
	ln -sf ld-musl-aarch64.so.1 $(OUT)/rootfs/lib/libc.musl-aarch64.so.1
	cd $(OUT)/rootfs && find . | cpio -o -H newc --quiet | gzip -9 \
	    > ../initramfs.cpio.gz

# A single on-disk image for the size gates: the initramfs, which is the whole
# root filesystem.  The kernel is measured on its own.
$(OUT)/service.img: $(OUT)/initramfs.cpio.gz
	cp $< $@

# ---- gates and boot --------------------------------------------------------
check-sizes: all kernel
	python3 $(ROOT)/ci/check-sizes.py --target $(TARGET) \
	    --kernel $(KERNEL_IMAGE) --rootfs $(OUT)/initramfs.cpio.gz \
	    --total $(OUT)/service.img

boot: all kernel
	TARGET="$(TARGET)" $(ROOT)/service/run-qemu.sh

# Host test for the pure geometry/scaling code used by the KMS sink.
test-scale:
	@mkdir -p $(BUILD)/tests
	$(CC) -std=c11 -Wall -Wextra -Werror -I. tests/test_scale.c scale.c \
	    -o $(BUILD)/tests/test_scale
	$(BUILD)/tests/test_scale

deps:
	$(ROOT)/service/fetch-deps.sh

clean:
	rm -rf $(OUT)
