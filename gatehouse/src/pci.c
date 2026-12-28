// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/pci.c - EL2 bridge to Trestle's virtual PCIe root complex.
//
// The register model lives in trestle/src/pci.c; this file only:
//   - builds the selected machine's root complex before the handover,
//   - routes trapped ECAM/BAR accesses into it,
//   - leaves assigned BAR ranges out of stage 2,
//   - turns its MSI/INTx callbacks into GIC operations.
//
// Adding a device is a backend plus a registration call, not more trap code.
#include "gh.h"
#include "machines.h"
#include "pci.h"
#include "pcie.h"
#include "virtio_blk.h"
#include "board/board_rpi.h"

static trestle_pcie g_rc;
static int          g_pci_ready;
static u64          g_msi_base;
static u64          g_msi_size;

// A bring-up block backend.  Real boards register their own backend (NVMe,
// SATA, USB, SD) through trestle_virtio_blk_add(); this one exists so the
// virtual function can be exercised on QEMU while the root disk is still the
// host's passthrough device.
static u8                 g_blk_mem[1024 * 1024];
static trestle_block_ops  g_blk_ops;
static trestle_memblock   g_blk_store;
static trestle_virtio_blk g_blk;

// One root complex, shared by every core that takes an EL2 data abort.
static volatile u32 g_pci_lock;

static void gh_pci_lock(void)
{
	u32 v;

	for (;;) {
		__asm__ volatile("ldaxr %w0, [%1]"
		    : "=&r"(v) : "r"(&g_pci_lock) : "memory");
		if (v != 0)
			continue;
		__asm__ volatile("stxr %w0, %w2, [%1]"
		    : "=&r"(v) : "r"(&g_pci_lock), "r"(1u) : "memory");
		if (v == 0)
			return;
	}
}

static int gh_pci_trylock(void)
{
	u32 v;

	__asm__ volatile("ldaxr %w0, [%1]"
	    : "=&r"(v) : "r"(&g_pci_lock) : "memory");
	if (v != 0) {
		__asm__ volatile("clrex" ::: "memory");
		return 0;
	}
	__asm__ volatile("stxr %w0, %w2, [%1]"
	    : "=&r"(v) : "r"(&g_pci_lock), "r"(1u) : "memory");
	return v == 0;
}

static void gh_pci_unlock(void)
{
	__asm__ volatile("stlr %w0, [%1]"
	    :: "r"(0u), "r"(&g_pci_lock) : "memory");
}

static void gh_pci_pend_gic(u32 id, int level)
{
	volatile u32 *reg;

	if (id >= 1020u)
		return;
	if (level) {
		/* Enable, then make it pending.  XNU normally enabled it when
		 * it resolved the device's interrupt, but a bring-up backend
		 * can be probed before that. */
		reg = (volatile u32 *)(gh_gicd_base() + 0x100u +
		    4u * (id / 32u));
		*reg = 1u << (id % 32u);
		reg = (volatile u32 *)(gh_gicd_base() + 0x200u +
		    4u * (id / 32u));
		*reg = 1u << (id % 32u);
	} else {
		reg = (volatile u32 *)(gh_gicd_base() + 0x280u +
		    4u * (id / 32u));
		*reg = 1u << (id % 32u);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static void gh_pci_msi(void *ctx, u64 addr, u32 data)
{
	(void)ctx;
	/*
	 * The ADT tells the guest where the machine's MSI frame is; writing
	 * the vector's data word to the doorbell is the whole operation.  A
	 * platform without a frame falls back to poking the distributor with
	 * the SPI number the controller handed out.
	 */
	if (g_msi_size && addr >= g_msi_base && addr < g_msi_base + g_msi_size) {
		*(volatile u32 *)(usize)addr = data;
		__asm__ volatile("dsb sy" ::: "memory");
		return;
	}
	if (data >= 32u && data < 1024u)
		gh_pci_pend_gic(data, 1);
}

static void gh_pci_intx(void *ctx, u32 irq, int level)
{
	(void)ctx;
	gh_pci_pend_gic(irq, level);
}

static void gh_pci_bar_map(void *ctx, u64 base, u64 size)
{
	(void)ctx;
	gh_stage2_unmap_range(base, size);
}

void gh_pci_init(void)
{
	trestle_machine *m = trestle_machine_selected();
	const trestle_machine_window *w;

	if (m == 0)
		return;
	if (trestle_pcie_install(&g_rc) != TRESTLE_OK ||
	    trestle_pcie_start(&g_rc.device, m) != TRESTLE_OK) {
		gh_log("pci: root complex init failed\n");
		return;
	}
	g_rc.host.ops.msi = gh_pci_msi;
	g_rc.host.ops.intx = gh_pci_intx;
	g_rc.host.ops.bar_map = gh_pci_bar_map;
	g_rc.host.ops.ctx = 0;

	w = trestle_machine_find_window(m, "gic-msi-frame");
	if (w != 0) {
		g_msi_base = m->soc_base + w->offset;
		g_msi_size = w->size;
	}
	g_pci_ready = 1;
	gh_loghex("pci ecam        : ", g_rc.host.ecam_base);
	gh_loghex("pci mmio        : ", g_rc.host.mmio_base);
	gh_loghex("pci msi frame   : ", g_msi_base);
	gh_loghex("pci passthrough : ", (u64)g_rc.host.passthrough);

	/*
	 * The test disk exists only on the bring-up machine (the one whose
	 * host ECAM is still reachable).  A board registers a real backend
	 * instead; no Gatehouse code changes are needed for that.
	 */
	if (g_rc.host.passthrough &&
	    trestle_memblock_init(&g_blk_store, g_blk_mem, sizeof(g_blk_mem),
	        &g_blk_ops) == TRESTLE_OK &&
	    trestle_virtio_blk_init(&g_blk, "virtio-blk-bringup",
	        &g_blk_ops, &g_blk_store) == TRESTLE_OK &&
	    trestle_virtio_blk_add(&g_blk, &g_rc.host, 16) == TRESTLE_OK) {
		gh_log("pci virtio-blk  : slot 16\n");
	}

	/* Physical devices on a Raspberry Pi: NVMe and microSD behind virtio-blk
	 * functions, USB keyboards and mice behind virtio-input.  No-op on every other machine (see src/board/board_rpi.c). */
	(void)gh_board_rpi_register_devices(&g_rc.host);
}

int gh_pci_ecam_hit(u64 lo, u64 hi)
{
	if (!g_pci_ready || !g_rc.host.ecam_size)
		return 0;
	return lo < g_rc.host.ecam_base + g_rc.host.ecam_size &&
	       hi > g_rc.host.ecam_base;
}

int gh_pci_owns(u64 ipa)
{
	if (!g_pci_ready)
		return 0;
	return trestle_pci_host_owns(&g_rc.host, ipa);
}

int gh_pci_mmio(u64 ipa, u32 size, int is_write, u64 *value)
{
	u64 v = 0;
	int handled = 0;

	if (!g_pci_ready)
		return 0;
	gh_pci_lock();
	if (ipa >= g_rc.host.ecam_base &&
	    ipa < g_rc.host.ecam_base + g_rc.host.ecam_size) {
		u64 off = ipa - g_rc.host.ecam_base;
		u32 bus = (u32)((off >> 20) & 0xffu);
		u32 dev = (u32)((off >> 15) & 0x1fu);
		u32 fn = (u32)((off >> 12) & 0x7u);
		u32 reg = (u32)(off & 0xfffu);

		if (is_write)
			handled = trestle_pci_config_write(&g_rc.host, bus, dev,
			    fn, reg, size, *value);
		else
			handled = trestle_pci_config_read(&g_rc.host, bus, dev,
			    fn, reg, size, &v);
	} else {
		handled = trestle_pci_host_mmio(&g_rc.host, ipa, size,
		    is_write, is_write ? value : &v);
	}
	/* A guest that just parked input buffers or finished a virtio request is
	 * the moment queued events can go out; the poll is rate-limited inside. */
	{
		void gh_diag_marker(u32 colour);

		gh_diag_marker(0xff0000);
		gh_board_rpi_poll();
		gh_diag_marker(0x00ff00);
	}
	gh_pci_unlock();
	if (!is_write)
		*value = v;
	return handled;
}

/*
 * Called wherever EL2 gets control without a PCI access (the idle WFI trap,
 * next to the Lantern and AES polls).  Skipped if another core is inside the
 * root complex: that core's own access polls on its way out.
 */
void gh_pci_poll(void)
{
	if (!g_pci_ready || !gh_pci_trylock())
		return;
	{
		void gh_diag_marker(u32 colour);

		gh_diag_marker(0xff0000);
		gh_board_rpi_poll();
		gh_diag_marker(0x00ff00);
	}
	gh_pci_unlock();
}