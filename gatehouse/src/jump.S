/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/jump.S - leave UEFI and hand control to XNU.
 *
 *   gh_jump_to_kernel(entry, boot_args_pa, stack_top, clean_base, clean_len)
 *     x0 = kernel entry (physical)
 *     x1 = boot_args  (physical)
 *     x2 = scratch stack top
 *     x3 = region to flush from (the loaded kernel image)
 *     x4 = region length
 *
 * Why we enter the kernel with translation disabled
 * -------------------------------------------------
 * XNU's start.s programs TCR_EL1 itself (MOV64 x1, TCR_EL1_BOOT) and then
 * keeps executing *before* it invalidates the TLB and installs its own
 * translation tables.  UEFI hands us a 4K-granule identity map; XNU's
 * TCR_EL1_BOOT selects a 16K granule.  Writing TCR_EL1 while translation is
 * enabled therefore reinterprets the active TTBR0 with the wrong granule and
 * the next instruction fetch translation-faults (observed as a level-1
 * translation abort at common_start+4).
 *
 * iBoot avoids this by already being configured the way XNU expects.  Since we
 * cannot know the firmware's granule, we instead hand XNU a clean, translation
 * -off machine: start.s builds its bootstrap tables and turns the MMU on
 * itself, so nothing between entry and its own `msr SCTLR_EL1` depends on an
 * identity mapping existing.
 *
 * Why the transition happens here and not at Gatehouse entry
 * ----------------------------------------------------------
 * With the virtualization extensions enabled, the firmware itself runs at
 * EL2 (in VHE host mode on QEMU `virt`) and services its own interrupts
 * there.  Pulling UEFI down to EL1 mid-boot fights the firmware's live
 * exception state.  Instead Gatehouse runs at whatever EL the firmware uses,
 * and Trestle takes ownership of EL2 only at the final handoff, when Boot
 * Services are gone and nothing but XNU is left to run.  The same code path
 * works on hardware: the bootloader either is entered at EL2 or installs
 * Trestle from a firmware-provided EL2 context, then erets to XNU at EL1.
 */
	.text
	.globl gh_jump_to_kernel
gh_jump_to_kernel:
	msr	daifset, #0xf

	mov	x19, x0			/* entry */
	mov	x20, x1			/* boot_args */
	mov	x21, x2			/* scratch stack, kept for the scheduler */
	mov	sp, x2			/* scratch stack (physical) */

	/* Clean the loader's own image/globals while UEFI's caches are still
	 * on.  We are about to clear SCTLR_EL2.C and build the EL2 map with
	 * caches off; without this, dirty UEFI cache lines (memory map runs,
	 * service globals, config) would not be visible to those reads. */
	bl	gh_flush_loader_image

	/* Flush everything we wrote (kernel image, boot_args, device tree)
	 * to the point of coherency: with translation off, all accesses are
	 * non-cacheable, so the kernel must observe our stores in memory. */
	mrs	x7, ctr_el0
	ubfx	x7, x7, #16, #4		/* CTR_EL0.DminLine */
	mov	x8, #4
	lsl	x7, x8, x7		/* x7 = data cache line size */
	sub	x8, x7, #1		/* x8 = line mask */
	bic	x3, x3, x8		/* start, rounded down */
	add	x5, x3, x4		/* end = start + length */
	add	x5, x5, x8
	bic	x5, x5, x8		/* end, rounded up */
1:	dc	civac, x3
	add	x3, x3, x7
	cmp	x3, x5
	b.lo	1b
	dsb	ish

	/*
	 * The service guest's RAM window is written by main.c and read by a
	 * *different* core (the one PSCI starts into gh_service_park), so it
	 * needs the same clean-to-PoC before that core comes up.  x7/x8 still
	 * hold the cache line size and mask.
	 */
	adrp	x3, gh_svc_win_size
	ldr	x4, [x3, :lo12:gh_svc_win_size]
	cbz	x4, 2f
	adrp	x3, gh_svc_win_base
	ldr	x3, [x3, :lo12:gh_svc_win_base]
	bic	x3, x3, x8
	add	x5, x3, x4
	add	x5, x5, x8
	bic	x5, x5, x8
3:	dc	civac, x3
	add	x3, x3, x7
	cmp	x3, x5
	b.lo	3b
	dsb	ish
2:

	/* Drop any stale instruction cache lines for the code we loaded. */
	ic	iallu
	dsb	ish
	isb

	/* Which exception level is actually active? */
	mrs	x9, CurrentEL
	lsr	x9, x9, #2
	cmp	x9, #2
	b.eq	.Lel2

	/* EL1: turn translation and caches off before touching TCR/TTBR. */
	mrs	x6, sctlr_el1
	bic	x6, x6, #0x1		/* M : MMU off */
	bic	x6, x6, #0x4		/* C : data cache off */
	bic	x6, x6, #(1 << 12)	/* I : instruction cache off */
	msr	sctlr_el1, x6
	isb

	tlbi	vmalle1
	dsb	ish
	isb
	b	.Lenter

.Lel2:
	/*
	 * EL2 is active.  With VHE (HCR_EL2.E2H==1) the firmware's live MMU
	 * and caches are SCTLR_EL2, so that is what has to be turned off;
	 * SCTLR_EL1 belongs to the guest and is only written for XNU.
	 */
	mrs	x6, sctlr_el2
	bic	x6, x6, #0x1		/* M */
	bic	x6, x6, #0x4		/* C */
	bic	x6, x6, #(1 << 12)	/* I */
	msr	sctlr_el2, x6
	isb

	tlbi	alle2
	dsb	ish
	isb

	/* The guest starts cold: no MMU, no caches.  start.s sets these. */
	msr	sctlr_el1, xzr
	isb
	tlbi	vmalls12e1
	dsb	ish
	isb

	/*
	 * Trestle's EL2 state.  Stage 2 is installed later, in
	 * gh_stage2_init, immediately before the eret; until then VM=0, so
	 * guest-physical == physical.  Physical IRQ/FIQ/SError are routed to
	 * EL1, FP/SIMD is not trapped, pointer authentication is enabled for
	 * EL1 (API/APK; without them every PAC instruction at EL1 is
	 * UNDEFINED), and the guest may read the physical counter and use the
	 * physical timer.
	 */
	mov	x6, #1
	lsl	x6, x6, #31		/* HCR_EL2.RW: EL1 is AArch64 */
	mov	x7, #3
	lsl	x7, x7, #40		/* HCR_EL2.{APK,API}: allow PAC at EL1 */
	orr	x6, x6, x7
	orr	x6, x6, #(1 << 13)	/* HCR_EL2.TWI: trap EL1 WFI to EL2 */
	msr	hcr_el2, x6
	isb				/* E2H change takes effect here */
	msr	cptr_el2, xzr
	msr	hstr_el2, xzr
	/* EL1PCTEN | EL1PCEN | EVNTEN, EVNTI=8: a periodic event stream
	 * (~9.5 us at 54 MHz) wakes early XNU cores sleeping in WFE. */
	mov	x6, #0x87
	msr	cnthctl_el2, x6
	msr	cntvoff_el2, xzr

	/*
	 * HCRX_EL2: let EL1 use the newer features QEMU's -cpu max advertises
	 * (TCR2_EL1, SCTLR2_EL1, FPMR, ...) instead of trapping them.  Guarded
	 * by FEAT_HCX; machines without it (Cortex-A76/A55) skip this.  Set
	 * here because with overcommit the service shares this EL2 world.
	 */
	mrs	x6, id_aa64mmfr1_el1
	ubfx	x6, x6, #40, #4
	cbz	x6, 5f
	movz	x6, #0xca00
	movk	x6, #0x00a2, lsl #16
	msr	s3_4_c1_c2_2, x6	/* HCRX_EL2 */
	isb
5:

	/* Anything that does trap to EL2 lands in Trestle's handler. */
	adrp	x6, gh_el2_vectors
	add	x6, x6, :lo12:gh_el2_vectors
	msr	vbar_el2, x6

	/* Trestle gets its own stack; the guest keeps the scratch one.
	 * SP_EL2 itself is only writable from EL3, so select it as the
	 * current stack pointer and set it with MOV SP. */
	adrp	x6, gh_el2_stack
	add	x6, x6, :lo12:gh_el2_stack
	add	x6, x6, #(16 * 1024)
	msr	spsel, #1
	mov	sp, x6

	/* Return to XNU at EL1h with DAIF masked and the scratch stack.
	 * An eret taken at EL2 uses ELR_EL2/SPSR_EL2; the target EL comes
	 * from the SPSR mode field. */
	msr	sp_el1, x2

	/*
	 * Stage 2: identity for RAM and the rest of device space, absent for
	 * Lantern's two windows.  C preserves x19/x20 (entry and boot_args),
	 * and SP_EL1 is already the guest's stack.
	 */
	bl	gh_stage2_init

	/*
	 * Build the permanent EL2 stage-1 identity map: usable RAM, this
	 * loader image and the service's low-DMA bank Normal WB inner-shareable
	 * (so EL2 atomics, LL/SC emulation and the shared Lantern mailbox/xART
	 * pages are cache-coherent with the guests), everything else Device.
	 * Caches/MMU are still off here, so the tables land in memory cleanly
	 * for every core; then turn EL2's MMU and caches on for good.
	 */
	bl	gh_el2_mmu_init
	bl	gh_lse_init
	bl	gh_el2_mmu_enable

	/*
	 * Power the secondaries on and park them at EL2.  The platform's PSCI
	 * is an SMC and an SMC at EL2 is UNDEFINED, so this has to happen here,
	 * while the EL1 MMU is off and EL1 is still ours; the parked CPU is
	 * released later, when XNU calls CPU_ON.
	 */
	bl	gh_psci_bringup_secondaries

	/*
	 * Overcommit: the service is not a core.  gh_sched_init fills both
	 * contexts and gh_sched_start runs the service *first* on this core;
	 * once it is up the scheduler hands the core to XNU, which then lends
	 * it back to the service at doorbells.
	 */
	adrp	x6, gh_overcommit
	ldr	w6, [x6, :lo12:gh_overcommit]
	cbz	w6, .Lno_overcommit

	mov	x0, x19			/* XNU entry */
	mov	x1, x20			/* XNU boot_args */
	mov	x2, x21			/* XNU stack */
	bl	gh_sched_init
	bl	gh_sched_start		/* never returns */

.Lno_overcommit:
	/* Dedicated-core path: bring the service up on its own core. */
	bl	gh_service_bringup
	/* Arm shadow MMU traps if this core lacks a 16K stage-1 walker. */
	bl	gh_shadow_boot_xnu

	adr	x6, .Lenter
	msr	elr_el2, x6
	mov	x6, #0x3c5		/* EL1h, D|A|I|F */
	msr	spsr_el2, x6
	isb
	eret

.Lenter:
	/* XNU: x0 = boot_args physical address. */
	mov	x0, x20
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x19
