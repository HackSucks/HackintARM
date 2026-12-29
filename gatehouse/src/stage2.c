/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/stage2.c - the stage-2 map Trestle runs the guest under.
 *
 * XNU is a guest now: it runs at EL1 with its own stage-1 tables, and every
 * intermediate physical address it produces goes through Trestle's stage 2.
 * For bring-up the map is the identity map -- the guest sees the physical
 * addresses it would see on the real machine -- with two deliberate holes:
 * Lantern's GPU and IOSurface windows, which fault to Trestle instead of
 * reaching memory.
 *
 * The holes are the point.  Those are the device's real AVP addresses; on
 * QEMU `virt` nothing else claims them, so a fault means the guest has
 * reached the device and Trestle's front-end gets to answer it.  The rest of
 * the PCIe MMIO window stays mapped, so QEMU's BAR placement is unaffected.
 *
 * Nothing here names a machine.  The RAM window comes from memory.c, which
 * read the firmware map, so the same map describes QEMU with any -m, an
 * Apple Silicon machine, or a board.  RAM is Normal and everything else is
 * Device-nGnRnE; RAM edges get 4 KiB pages so no byte outside the window is
 * ever reported as cacheable memory.
 *
 * Granule: 4 KiB.  With T0SZ=25 the walk starts at level 1 and covers a
 * 39-bit IPA (512 GiB), which is every machine this loader targets.  Whole
 * 1 GiB blocks use block descriptors; a block that only partly covers RAM,
 * or that holds a Lantern window, gets an L2 table of 2 MiB blocks, and the
 * 2 MiB chunks that hold a window or a RAM edge get L3 tables.  The window
 * addresses come from the ADT (lantern.c), so a different machine description
 * moves the holes without touching this file.
 */
#include "gh.h"
#include "shadow.h"

#define S2_DESC_VALID  0x1ull
#define S2_DESC_TABLE  0x3ull
/* A level-3 entry is a *page* descriptor, bits [1:0] = 0b11.  0b01 is a
 * block descriptor, which is only legal at levels 1 and 2; at level 3 it is
 * a reserved encoding and faults like an unmapped page. */
#define S2_DESC_PAGE   0x3ull
#define S2_AF          (1ull << 10)
#define S2_SH_INNER    (3ull << 8)
#define S2_AP_RW       (3ull << 6)
#define S2_AP_RO       (1ull << 6)
#define S2_XN          (1ull << 54)
/*
 * Stage 2 carries its memory attributes in the descriptor itself, in
 * MemAttr[3:0] (descriptor bits [5:2]).  MAIR_EL2 is not consulted for
 * stage-2 translations.  The encoding is not MAIR's: 0b0000 is
 * Device-nGnRnE, and 0b1111 is Normal, Outer/Inner write-back.
 */
#define S2_MEMATTR(idx) ((u64)(idx) << 2)

#define S2_MEMATTR_DEVICE 0x0ull
#define S2_MEMATTR_NORMAL 0xfull

#define S2_ENTRIES     512
#define S2_PAGE_4K     (1ull << 12)
#define S2_BLOCK_2M    (1ull << 21)
#define S2_BLOCK_1G    (1ull << 30)

/* A LANTERN_BLOCK is only ever one 2 MiB chunk, and at most two RAM edges
 * need an L2 and two more L3 tables.  The pools are generous because a
 * missing table would silently drop memory; the builder logs if it runs out
 * instead of corrupting a neighbour. */
#define S2_MAX_L2      64
/*
 * Code pages are split lazily as each one is first executed.  A 4 KiB L3
 * table covers one 2 MiB chunk, so 4096 tables describe 8 GiB of executable
 * image -- more than every text mapping a macOS boot creates, including the
 * shared cache, application text and JIT code.  The pool lives in .bss and
 * costs no image bytes.
 */
#define S2_MAX_L3      4096

static u64 s2_l1[S2_ENTRIES] __attribute__((aligned(4096)));
static u64 s2_l2_pool[S2_MAX_L2][S2_ENTRIES] __attribute__((aligned(4096)));
static u64 s2_l3_pool[S2_MAX_L3][S2_ENTRIES] __attribute__((aligned(4096)));
static u32 s2_l2_used;
static u32 s2_l3_used;

/* Published for gh_secondary_entry (el2.S): a secondary installs the same
 * tables without rebuilding them. */
u64 gh_s2_vttbr;
u64 gh_s2_vtcr;
/*
 * The service gets its own copy of the tables with holes for the GIC, so its
 * distributor/redistributor accesses trap to EL2 (to be emulated) while XNU's
 * stay untrapped.  VTTBR carries a per-guest table base, so this is just a
 * second root.
 */
static u64 s2_l1_svc[S2_ENTRIES] __attribute__((aligned(4096)));
u64 gh_s2_vttbr_svc;

static u64 s2_block(u64 pa, u64 attr)
{
	return pa | attr | S2_DESC_VALID;
}

static u64 s2_page(u64 pa, u64 attr)
{
	return pa | attr | S2_DESC_PAGE;
}

static u64 *s2_alloc_l2(void)
{
	if (s2_l2_used >= S2_MAX_L2)
		return 0;
	return s2_l2_pool[s2_l2_used++];
}

static u64 *s2_alloc_l3(void)
{
	if (s2_l3_used >= S2_MAX_L3)
		return 0;
	return s2_l3_pool[s2_l3_used++];
}

static int s2_in_ram(u64 pa, u64 base, u64 top)
{
	return pa >= base && pa < top;
}

/* Does [lo, hi) touch an emulated device window?  Lantern's two windows and
 * the AES/XART engine's two are all left out of stage 2 so the guest's
 * accesses trap to Trestle. */
static int s2_lantern_hit(u64 lo, u64 hi)
{
	u32 w;

	for (w = 0; w < 2; w++) {
		u64 base = gh_lantern_window_base(w);
		u64 end = base + gh_lantern_window_size(w);

		if (base && lo < end && hi > base)
			return 1;
	}
	if (lo < GH_AES0_BASE + GH_AES_WINDOW_SIZE && hi > GH_AES0_BASE)
		return 1;
	if (lo < GH_AES1_BASE + GH_AES_WINDOW_SIZE && hi > GH_AES1_BASE)
		return 1;
	/* AppleVirtualPlatformARMPE's fixed low configuration pages. */
	if (lo < GH_AVP_STR_CFG_BASE + GH_AVP_CFG_SIZE &&
	    hi > GH_AVP_STR_CFG_BASE)
		return 1;
	if (lo < GH_AVP_DMA_CFG_BASE + GH_AVP_CFG_SIZE &&
	    hi > GH_AVP_DMA_CFG_BASE)
		return 1;
#if GH_MACHINE_BOARD
	/* The device tree advertises these, but a Pi has nothing behind
	 * them: trap them so no guest access reaches the real bus. */
	if (lo < GH_PL031_BASE + 0x1000ull && hi > GH_PL031_BASE)
		return 1;
	if (lo < GH_SEALED_BASE + 0x1000ull && hi > GH_SEALED_BASE)
		return 1;
#endif
#if GH_MACHINE_BOARD
	/* Trap the PL011 console page so the EL2 diagnostic can mirror the
	 * service and XNU serial logs to HDMI and an in-RAM ring.  Trap the
	 * whole 4 KiB page: the PrimeCell ID registers sit at 0xfe0..0xffc. */
	{
		u64 ub = GH_UART0_BASE & ~0xfffull;

		if (lo < ub + 0x1000ull && hi > ub)
			return 1;
	}
#endif
	/* The virtual PCIe root complex's ECAM: config accesses are decoded by
	 * Trestle, not by the physical host bridge. */
	if (gh_pci_ecam_hit(lo, hi))
		return 1;
	/*
	 * Core 0's redistributor is NOT trapped.  It was only trapped to protect
	 * the EL2 preempt PPI, and the cooperative scheduler has no such PPI:
	 * the service runs only when XNU lends it the core, so no timer has to
	 * survive a guest's GIC init.
	 */
	return 0;
}

static int s2_is_lantern(u64 pa)
{
	return s2_lantern_hit(pa, pa + 1);
}

/* The service's optional low (<4 GiB) DMA bank lives outside XNU's memory
 * window, so it is Device in XNU's map but Normal memory for the service. */
static int s2_dma_hit(u64 lo, u64 hi)
{
	u64 base = gh_svc_dma_base;
	u64 size = gh_svc_dma_size;

	if (!base || !size)
		return 0;
	return lo < base + size && hi > base;
}

static int s2_is_dma(u64 pa)
{
	return s2_dma_hit(pa, pa + 1);
}

/* Does [lo, hi) touch the GIC's distributor or core 0's redistributor?  Only
 * the service's tables leave these absent, so only the service's accesses trap
 * and can be emulated by the software distributor. */
static int s2_gic_hit(u64 lo, u64 hi)
{
	if (lo < GH_GICD_BASE + 0x10000ull && hi > GH_GICD_BASE)
		return 1;
#if GH_GIC_VERSION >= 3
	if (lo < GH_GICR0_BASE + 0x20000ull && hi > GH_GICR0_BASE)
		return 1;
#endif
	return 0;
}

static int s2_is_gic(u64 pa)
{
	return s2_gic_hit(pa, pa + 1);
}

/* Fill one 2 MiB chunk with 4 KiB pages: RAM is Normal, the Lantern windows
 * are absent, everything else is Device.  Used at RAM edges and for the
 * Lantern chunk, where block granularity is too coarse. */
static void s2_fill_pages(u64 *l3, u64 chunk, u64 base, u64 top, u64 dev,
    u64 ram, int svc)
{
	u32 i;

	for (i = 0; i < S2_ENTRIES; i++) {
		u64 pa = chunk + (u64)i * S2_PAGE_4K;

		if (s2_is_lantern(pa) || (svc && s2_is_gic(pa)))
			l3[i] = 0;
		else if (s2_in_ram(pa, base, top) || (svc && s2_is_dma(pa)))
			l3[i] = s2_page(pa, ram);
		else
			l3[i] = s2_page(pa, dev);
	}
}

static void s2_build_l2(u64 *l2, u64 blk, u64 base, u64 top, u64 dev,
    u64 ram, int svc)
{
	u32 i;

	for (i = 0; i < S2_ENTRIES; i++) {
		u64 chunk = blk + (u64)i * S2_BLOCK_2M;
		u64 end = chunk + S2_BLOCK_2M;
		int special = s2_lantern_hit(chunk, end) ||
		    (svc && (s2_gic_hit(chunk, end) ||
		    s2_dma_hit(chunk, end)));

		if (special) {
			u64 *l3 = s2_alloc_l3();

			if (!l3) {
				gh_log("stage 2: out of L3 tables\n");
				l2[i] = 0;
				continue;
			}
			s2_fill_pages(l3, chunk, base, top, dev, ram, svc);
			l2[i] = (u64)l3 | S2_DESC_TABLE;
		} else if (base <= chunk && end <= top) {
			l2[i] = s2_block(chunk, ram);
		} else if (end <= base || chunk >= top) {
			l2[i] = s2_block(chunk, dev);
		} else {
			u64 *l3 = s2_alloc_l3();

			if (!l3) {
				gh_log("stage 2: out of L3 tables\n");
				l2[i] = 0;
				continue;
			}
			s2_fill_pages(l3, chunk, base, top, dev, ram, svc);
			l2[i] = (u64)l3 | S2_DESC_TABLE;
		}
	}
}

void gh_stage2_init(void)
{
	const u64 dev = S2_AF | S2_AP_RW | S2_MEMATTR(S2_MEMATTR_DEVICE);
	const u64 ram = S2_AF | S2_AP_RW | S2_SH_INNER |
			S2_MEMATTR(S2_MEMATTR_NORMAL) | S2_XN;
	u64 base = gh_memory_base();
	u64 top = gh_memory_top();
	u64 i;
	u64 vtcr;
	u64 hcr;

	if (!base || top <= base) {
		gh_log("stage 2: no RAM window, refusing to map\n");
		for (;;)
			__asm__ volatile("wfi");
	}
	if (top > (1ull << 39)) {
		gh_log("stage 2: RAM above the 39-bit IPA, clamping\n");
		top = 1ull << 39;
	}

	/* Identity map for the whole IPA: devices by default.  RAM blocks are
	 * overwritten below.  There is no per-machine address table. */
	for (i = 0; i < S2_ENTRIES; i++)
		s2_l1[i] = s2_block(i * S2_BLOCK_1G, dev);

	/*
	 * Whole 1 GiB blocks of RAM stay 1 GiB descriptors.  A block that only
	 * partly covers RAM, or that contains a Lantern window, gets a 2 MiB
	 * table so exactly the window bytes are absent and only real memory is
	 * Normal.  Every other block stays the Device block set above.
	 */
	if (base < top) {
		u64 first = base / S2_BLOCK_1G;
		u64 last = (top - 1) / S2_BLOCK_1G;

		for (i = first; i <= last; i++) {
			u64 blk = i * S2_BLOCK_1G;

			if (base <= blk && blk + S2_BLOCK_1G <= top &&
			    !s2_lantern_hit(blk, blk + S2_BLOCK_1G)) {
				s2_l1[i] = s2_block(blk, ram);
			} else {
				u64 *l2 = s2_alloc_l2();

				if (!l2) {
					gh_log("stage 2: out of L2 tables\n");
					continue;
				}
				s2_build_l2(l2, blk, base, top, dev, ram, 0);
				s2_l1[i] = (u64)l2 | S2_DESC_TABLE;
			}
		}
	}

	/* Windows outside the RAM range still need their own block table; the
	 * lanes above only visit RAM blocks. */
	for (i = 0; i < S2_ENTRIES; i++) {
		u64 blk = i * S2_BLOCK_1G;
		u64 *l2;

		if (!s2_lantern_hit(blk, blk + S2_BLOCK_1G))
			continue;
		if ((s2_l1[i] & 3u) == S2_DESC_TABLE)
			continue;
		l2 = s2_alloc_l2();
		if (!l2) {
			gh_log("stage 2: out of L2 tables for Lantern\n");
			continue;
		}
		s2_build_l2(l2, blk, base, top, dev, ram, 0);
		s2_l1[i] = (u64)l2 | S2_DESC_TABLE;
	}

	/*
	 * T0SZ=25 (39-bit IPA), SL0=1 (level 1), WB-walk caches, inner
	 * shareable, 4 KiB granule, 40-bit physical size.  Bit 31 is the
	 * RES1 bit Linux calls VTCR_EL2_RES1; bit 23 is not RES1 here.
	 */
	vtcr = 25ull |
	       (1ull << 6) |		/* SL0 */
	       (1ull << 8) |		/* IRGN0: WB WA */
	       (1ull << 10) |		/* ORGN0: WB WA */
	       (3ull << 12) |		/* SH0: inner shareable */
	       (0ull << 14) |		/* TG0: 4 KiB */
	       (2ull << 16) |		/* PS: 40-bit */
	       (1ull << 31);		/* RES1 */

	gh_s2_vttbr = (u64)s2_l1;
	gh_s2_vtcr = vtcr;

	/* Detect whether XNU's 16K stage-1 tables need shadowing on this core
	 * (or whether config.txt forced the path for testing). */
	gh_shadow_init();

	/*
	 * Service tables: XNU's map plus GIC holes and a Normal view of the
	 * service's low DMA bank.  Rebuild only the 1 GiB blocks that contain
	 * one of those, using the same hole/RAM logic as XNU's map so the
	 * UART, Lantern, AES and ECAM holes are preserved (on Pi 5 the GIC
	 * block also holds the UART and Trestle's device windows).  Every other
	 * block shares XNU's mapping.
	 */
	for (i = 0; i < S2_ENTRIES; i++)
		s2_l1_svc[i] = s2_l1[i];
	for (i = 0; i < S2_ENTRIES; i++) {
		u64 blk = i * S2_BLOCK_1G;
		u64 *l2;

		if (!s2_gic_hit(blk, blk + S2_BLOCK_1G) &&
		    !s2_dma_hit(blk, blk + S2_BLOCK_1G))
			continue;
		l2 = s2_alloc_l2();
		if (!l2) {
			gh_log("stage 2: out of L2 for the service map\n");
			continue;
		}
		s2_build_l2(l2, blk, base, top, dev, ram, 1);
		s2_l1_svc[i] = (u64)l2 | S2_DESC_TABLE;
	}
	gh_s2_vttbr_svc = (u64)s2_l1_svc;

	__asm__ volatile("msr vttbr_el2, %0\n"
			 "msr vtcr_el2, %1\n"
			 "isb\n"
			 "tlbi vmalls12e1is\n"
			 "dsb ish\n"
			 "isb\n"
			 :
			 : "r"((u64)s2_l1), "r"(vtcr)
			 : "memory");

	/* Last: from here every EL1/EL0 access is translated. */
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
	hcr |= 1ull;			/* HCR_EL2.VM */
	__asm__ volatile("msr hcr_el2, %0\n"
			 "isb\n"
			 :
			 : "r"(hcr)
			 : "memory");

	gh_loghex("stage 2         : ", (u64)s2_l1);
	gh_loghex("stage 2 vtcr    : ", vtcr);
	gh_loghex("stage 2 ram     : ", base);
	gh_loghex("stage 2 ram top : ", top);
	gh_loghex("stage 2 window  : ", gh_lantern_window_base(GH_LANTERN_GFX));
	gh_loghex("stage 2 window  : ", gh_lantern_window_base(GH_LANTERN_IOSFC));
	/* XNU reinitialises the PL011 immediately after the eret and would drop
	 * whatever is still in our TX FIFO; drain it before handing over. */
	gh_uart_init();
}

/*
 * Lazy code-page control.
 *
 * XNU, the shared cache, applications and JIT all execute through stage 2.
 * RAM starts execute-never, so the first fetch of each 4 KiB page traps to
 * EL2: patch.c rewrites the page's PAC instructions, and only then is the
 * page made executable.  There is no per-instruction cost afterwards.
 *
 * The same page is made read-only while executable.  A JIT that writes code
 * therefore takes one stage-2 write fault per write episode; the handler
 * makes the page writable and execute-never again, and the next fetch
 * re-patches the new contents.  Normal read-only text never faults.
 */
/* Stage-2 output addresses are bits [47:12].  Split blocks must carry every
 * non-address attribute (notably XN at bit 54) into the new table entries;
 * only the faulted page may become executable later. */
#define S2_DESC_PA_MASK     0x0000fffffffff000ull
#define S2_DESC_PA_MASK_2M  (S2_DESC_PA_MASK & ~(S2_BLOCK_2M - 1))
#define S2_DESC_PA_MASK_1G  (S2_DESC_PA_MASK & ~(S2_BLOCK_1G - 1))
#define S2_DESC_ATTR_MASK   (~(S2_DESC_PA_MASK | 3ull))

static u64 *s2_root(void)
{
	return gh_sched_guest() == GH_VC_SVC ? s2_l1_svc : s2_l1;
}

/*
 * Broadcast TLBI completion on this Cortex-A76 r4p1 is affected by
 * CVE-2025-10263 (Arm erratum 4193800, "Broken broadcast TLBI completion"):
 * a DSB after a broadcast TLBI can complete before earlier invalidations are
 * observed.  Linux mitigates it with ARM64_WORKAROUND_REPEAT_TLBI_SYNC by
 * issuing one more arbitrary broadcast TLBI + DSB after the flush.  Do the
 * same unconditionally; it is harmless on cores without the erratum.
 */
static void s2_tlbi_sync(void)
{
	__asm__ volatile("dsb ish\n"
			 "tlbi vmalle1is\n"
			 "dsb ish\n"
			 "isb\n" ::: "memory");
}

static void s2_flush_all(void)
{
	__asm__ volatile("dsb ish\n"
			 "tlbi vmalls12e1is\n" ::: "memory");
	s2_tlbi_sync();
}

/* Changing a stage-2 leaf permission also needs the combined stage-1+stage-2
 * TLB entry invalidated.  `ipas2e1is` only clears stage-2 entries, so follow it
 * with a stage-1 invalidation for the current VMID, as KVM does.  The barrier
 * between the two is required: another CPU must not refill a combined entry
 * from the old stage-2 mapping. */
static void s2_flush_ipa_list(const u64 *ipas, u32 n)
{
	u32 i;

	if (!n)
		return;
	__asm__ volatile("dsb ish" ::: "memory");
	for (i = 0; i < n; i++) {
		u64 ipa = ipas[i] & ~(S2_PAGE_4K - 1ULL);

		__asm__ volatile("tlbi ipas2e1is, %0"
		    :: "r"(ipa >> 12) : "memory");
	}
	__asm__ volatile("dsb ish\n"
			 "tlbi vmalle1is\n"
			 "dsb ish\n" ::: "memory");
	s2_tlbi_sync();
}

static void s2_flush_ipa(u64 ipa)
{
	s2_flush_ipa_list(&ipa, 1);
}

/* Serialize stage-2 table splits and leaf updates across cores.  A split
 * temporarily clears a block entry for break-before-make; without a lock two
 * cores can split the same entry and lose each other's tables, while another
 * core faulting in that window needs to wait for the new table to appear. */
static volatile u32 s2_table_busy;

static void s2_table_lock(void)
{
	while (__atomic_exchange_n(&s2_table_busy, 1u, __ATOMIC_ACQUIRE))
		__asm__ volatile("yield" ::: "memory");
}

static void s2_table_unlock(void)
{
	__atomic_store_n(&s2_table_busy, 0u, __ATOMIC_RELEASE);
}

/* Split the 1 GiB and 2 MiB blocks covering `ipa` down to a 4 KiB page.
 * Caller holds s2_table_lock.  Returns the L3 entry, or NULL when the tables
 * are exhausted or the IPA is not mapped. */
static u64 *s2_page_entry_root_locked(u64 *root, u64 ipa)
{
	u64 *l2;
	u64 *l3;
	u64 e, base, attr;
	u32 i1 = (u32)((ipa >> 30) & (S2_ENTRIES - 1));
	u32 i2 = (u32)((ipa >> 21) & (S2_ENTRIES - 1));
	u32 i3 = (u32)((ipa >> 12) & (S2_ENTRIES - 1));
	u32 i;

	e = root[i1];
	if ((e & 3u) == S2_DESC_TABLE) {
		l2 = (u64 *)(e & ~0xfffull);
	} else if ((e & 3u) == S2_DESC_VALID) {
		l2 = s2_alloc_l2();
		if (!l2) {
			gh_log("stage 2: out of L2 on code fault\n");
			return 0;
		}
		base = e & S2_DESC_PA_MASK_1G;
		attr = e & S2_DESC_ATTR_MASK;
		for (i = 0; i < S2_ENTRIES; i++)
			l2[i] = (base + (u64)i * S2_BLOCK_2M) |
				attr | S2_DESC_VALID;
		/* Break-before-make: publish the new table contents first, then
		 * invalidate the live block, flush stale stage-2 translations,
		 * and only then link the table. */
		__asm__ volatile("dsb ishst" ::: "memory");
		root[i1] = 0;
		s2_flush_all();
		root[i1] = (u64)l2 | S2_DESC_TABLE;
		__asm__ volatile("dsb ishst\n\tisb" ::: "memory");
	} else {
		return 0;
	}

	e = l2[i2];
	if ((e & 3u) == S2_DESC_TABLE) {
		l3 = (u64 *)(e & ~0xfffull);
	} else if ((e & 3u) == S2_DESC_VALID) {
		l3 = s2_alloc_l3();
		if (!l3) {
			gh_log("stage 2: out of L3 on code fault\n");
			return 0;
		}
		base = e & S2_DESC_PA_MASK_2M;
		attr = e & S2_DESC_ATTR_MASK;
		for (i = 0; i < S2_ENTRIES; i++)
			l3[i] = (base + (u64)i * S2_PAGE_4K) |
				attr | S2_DESC_PAGE;
		__asm__ volatile("dsb ishst" ::: "memory");
		l2[i2] = 0;
		s2_flush_all();
		l2[i2] = (u64)l3 | S2_DESC_TABLE;
		__asm__ volatile("dsb ishst\n\tisb" ::: "memory");
	} else {
		return 0;
	}

	return &l3[i3];
}

static u64 *s2_page_entry_locked(u64 *root, u64 ipa)
{
	return s2_page_entry_root_locked(root, ipa);
}

static int s2_page_state_root(u64 *root, u64 ipa, int *writable,
    int *executable)
{
	u64 *p;
	int rc = 0;

	s2_table_lock();
	p = s2_page_entry_root_locked(root, ipa & ~(S2_PAGE_4K - 1));
	if (!p) {
		rc = -1;
	} else {
		if (writable)
			*writable = (*p & S2_AP_RW) == S2_AP_RW;
		if (executable)
			*executable = (*p & S2_XN) == 0;
	}
	s2_table_unlock();
	return rc;
}

static int s2_page_set_root_noflush_locked(u64 *root, u64 ipa, int writable,
    int executable)
{
	u64 *p = s2_page_entry_root_locked(root, ipa & ~(S2_PAGE_4K - 1));
	u64 e;

	if (!p)
		return -1;
	e = *p;
	e &= ~(S2_AP_RW | S2_XN);
	e |= S2_AP_RO;
	if (writable)
		e |= S2_AP_RW;
	if (!executable)
		e |= S2_XN;
	*p = e;
	return 0;
}

static int s2_page_set_root_noflush(u64 *root, u64 ipa, int writable,
    int executable)
{
	int rc;

	s2_table_lock();
	rc = s2_page_set_root_noflush_locked(root, ipa, writable, executable);
	s2_table_unlock();
	return rc;
}

static int s2_page_set_root(u64 *root, u64 ipa, int writable, int executable)
{
	u64 page = ipa & ~(S2_PAGE_4K - 1ULL);
	int rc;

	s2_table_lock();
	rc = s2_page_set_root_noflush_locked(root, page, writable, executable);
	if (rc == 0)
		s2_flush_ipa(page);
	s2_table_unlock();
	return rc;
}

/* 0 on success, -1 if the IPA has no page descriptor. */
int gh_stage2_page_state(u64 ipa, int *writable, int *executable)
{
	return s2_page_state_root(s2_root(), ipa, writable, executable);
}

/* Non-mutating check that `ipa` is currently mapped in stage 2. */
int gh_stage2_page_mapped(u64 ipa)
{
	u64 *root = s2_root();
	u64 e;
	u32 i1 = (u32)((ipa >> 30) & (S2_ENTRIES - 1));
	u32 i2 = (u32)((ipa >> 21) & (S2_ENTRIES - 1));
	u32 i3 = (u32)((ipa >> 12) & (S2_ENTRIES - 1));
	int mapped;

	s2_table_lock();
	e = root[i1];
	if ((e & 3u) == S2_DESC_TABLE) {
		u64 *l2 = (u64 *)(e & ~0xfffull);

		e = l2[i2];
		if ((e & 3u) == S2_DESC_TABLE) {
			u64 *l3 = (u64 *)(e & ~0xfffull);

			mapped = (l3[i3] & S2_DESC_VALID) != 0;
		} else {
			mapped = (e & S2_DESC_VALID) != 0;
		}
	} else {
		mapped = (e & S2_DESC_VALID) != 0;
	}
	s2_table_unlock();
	return mapped;
}

int gh_stage2_page_set(u64 ipa, int writable, int executable)
{
	return s2_page_set_root(s2_root(), ipa, writable, executable);
}

/* The shadow layer always edits XNU's map, even when it is called from a
 * context-switch path before gh_vc_cur has been updated away from the
 * service. */
int gh_stage2_xnu_page_state(u64 ipa, int *writable, int *executable)
{
	return s2_page_state_root(s2_l1, ipa, writable, executable);
}

int gh_stage2_xnu_page_set(u64 ipa, int writable, int executable)
{
	return s2_page_set_root(s2_l1, ipa, writable, executable);
}

int gh_stage2_xnu_page_set_noflush(u64 ipa, int writable, int executable)
{
	return s2_page_set_root_noflush(s2_l1, ipa, writable, executable);
}

void gh_stage2_xnu_flush_ipa_list(const u64 *ipas, u32 n)
{
	s2_flush_ipa_list(ipas, n);
}

/*
 * Leave [base, base+size) absent.  A BAR is assigned by the guest while it
 * enumerates the virtual root complex; every later access faults to EL2 and
 * is routed to the device model.  The range is 4 KiB-granular because the
 * guest's allocator may place it anywhere in the decode window.
 */
void gh_stage2_unmap_range(u64 base, u64 size)
{
	u64 start = base & ~(S2_PAGE_4K - 1);
	u64 end = (base + size + S2_PAGE_4K - 1) & ~(S2_PAGE_4K - 1);
	u64 p;

	if (end <= start)
		return;
	s2_table_lock();
	for (p = start; p < end; p += S2_PAGE_4K) {
		u64 *e = s2_page_entry_locked(s2_root(), p);

		if (e)
			*e = 0;
	}
	s2_flush_all();
	s2_table_unlock();
}
