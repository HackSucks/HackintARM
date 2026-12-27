/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/el2.S - Trestle's EL2 shell.
 *
 * Trestle owns EL2 while XNU runs at EL1.  The transition itself lives in
 * jump.S, next to the cache maintenance and the XNU entry path; this file
 * holds the part that has to stay resident afterwards:
 *
 *   - the EL2 vector table;
 *   - the lower-EL synchronous handler, which is where HVC/SMC calls from
 *     XNU land (PSCI, Apple's 0xc100 platform calls, and later real traps);
 *   - a diagnostic dead end for everything that is not expected yet.
 *
 * EL2 runs with a permanent identity-mapped stage-1 table (see lse.c):
 * Normal write-back for RAM and this image, Device for MMIO.  All addresses
 * here are still physical because the map is an identity map.
 */

	.text

/*
 * Guest trap frame, shared with sched.c's vcpu_save/gh_vcpu_load:
 *
 *   0..247    x0..x30 (8 bytes each)
 *   248..255  padding
 *   256..767  q0..q31 (16 bytes each)
 *   768       FPCR
 *   776       FPSR
 *
 * The C handlers run with the guest's EL1/EL0 world live in the register
 * file, and the C compiler is free to use the FP/SIMD registers for ordinary
 * struct copies and vectorised loops.  Saving and restoring the full FP/SIMD
 * state around every lower-EL entry keeps the guest's registers intact.
 * On a guest switch vcpu_save copies the outgoing state out of these frame
 * slots and gh_vcpu_load writes the incoming guest's state into them, so the
 * epilogue below restores whichever guest we are returning to.
 */
#define GH_EL2_FRAME_SIZE	784
#define GH_EL2_FP_OFFSET	256
#define GH_EL2_FPCR_OFFSET	768
#define GH_EL2_FPSR_OFFSET	776

.macro gh_el2_save_fp
	mrs	x9, fpcr
	mrs	x10, fpsr
	str	x9, [sp, #GH_EL2_FPCR_OFFSET]
	str	x10, [sp, #GH_EL2_FPSR_OFFSET]
	stp	q0, q1, [sp, #256]
	stp	q2, q3, [sp, #288]
	stp	q4, q5, [sp, #320]
	stp	q6, q7, [sp, #352]
	stp	q8, q9, [sp, #384]
	stp	q10, q11, [sp, #416]
	stp	q12, q13, [sp, #448]
	stp	q14, q15, [sp, #480]
	stp	q16, q17, [sp, #512]
	stp	q18, q19, [sp, #544]
	stp	q20, q21, [sp, #576]
	stp	q22, q23, [sp, #608]
	stp	q24, q25, [sp, #640]
	stp	q26, q27, [sp, #672]
	stp	q28, q29, [sp, #704]
	stp	q30, q31, [sp, #736]
	/* Run the C handler with a neutral FP environment; the guest's
	 * FPCR/FPSR are restored from the frame before its instructions resume. */
	msr	fpcr, xzr
	msr	fpsr, xzr
	isb
.endm

.macro gh_el2_restore_fp
	ldr	x9, [sp, #GH_EL2_FPCR_OFFSET]
	ldr	x10, [sp, #GH_EL2_FPSR_OFFSET]
	msr	fpcr, x9
	msr	fpsr, x10
	isb
	ldp	q0, q1, [sp, #256]
	ldp	q2, q3, [sp, #288]
	ldp	q4, q5, [sp, #320]
	ldp	q6, q7, [sp, #352]
	ldp	q8, q9, [sp, #384]
	ldp	q10, q11, [sp, #416]
	ldp	q12, q13, [sp, #448]
	ldp	q14, q15, [sp, #480]
	ldp	q16, q17, [sp, #512]
	ldp	q18, q19, [sp, #544]
	ldp	q20, q21, [sp, #576]
	ldp	q22, q23, [sp, #608]
	ldp	q24, q25, [sp, #640]
	ldp	q26, q27, [sp, #672]
	ldp	q28, q29, [sp, #704]
	ldp	q30, q31, [sp, #736]
.endm

/*
 * VBAR_EL2 requires 2 KiB alignment; each of the 16 entries is 128 bytes.
 *
 * Trestle runs with HCR_EL2.E2H == 0, so the offset groups are the plain
 * (non-VHE) ones:
 *
 *   0x000  current EL with SP_EL0   (sync/IRQ/FIQ/SError)
 *   0x200  current EL with SP_ELx
 *   0x400  lower EL using AArch64
 *   0x600  lower EL using AArch32
 *
 * XNU runs at EL1/AArch64, so its HVC/SMC traps arrive at 0x400.  Do not
 * mistake this for VHE's layout, where the lower-EL group is at 0x200.
 */
	.p2align 11
	.globl gh_el2_vectors
gh_el2_vectors:
	.p2align 7
	b	gh_el2_unexpected	/* 0x000 current EL, SP0, sync */
	.p2align 7
	b	gh_el2_unexpected	/* 0x080 current EL, SP0, IRQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x100 current EL, SP0, FIQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x180 current EL, SP0, SError */
	.p2align 7
	b	gh_el2_unexpected	/* 0x200 current EL, SPx, sync */
	.p2align 7
	b	gh_el2_unexpected	/* 0x280 current EL, SPx, IRQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x300 current EL, SPx, FIQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x380 current EL, SPx, SError */
	.p2align 7
	b	gh_el2_sync		/* 0x400 lower EL AArch64, sync */
	.p2align 7
	b	gh_el2_irq		/* 0x480 lower EL AArch64, IRQ */
	.p2align 7
	b	gh_el2_fiq		/* 0x500 lower EL AArch64, FIQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x580 lower EL AArch64, SError */
	.p2align 7
	b	gh_el2_unexpected	/* 0x600 lower EL AArch32, sync */
	.p2align 7
	b	gh_el2_unexpected	/* 0x680 lower EL AArch32, IRQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x700 lower EL AArch32, FIQ */
	.p2align 7
	b	gh_el2_unexpected	/* 0x780 lower EL AArch32, SError */

/*
 * Synchronous trap from the guest.  The guest's general-purpose registers are
 * not banked, so save every one, hand the C handler the syndrome, the fault
 * addresses, the preferred return address and a pointer to the saved frame,
 * then resume the guest at the address it returns.
 *
 * Frame (16-byte aligned, 784 bytes, layout above): x0..x30 at 8-byte slots
 * 0..30, q0..q31 at 256..767, FPCR/FPSR at 768/776.
 *   ^ regs[0] is the value the handler leaves as the guest's x0; MMIO
 *     emulation indexes the same frame by the syndrome's Rt field.
 */
gh_el2_sync:
	sub	sp, sp, #GH_EL2_FRAME_SIZE
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	str	x30, [sp, #240]
	gh_el2_save_fp

	/*
	 * gh_el1_smc's stub returns by executing `hvc #0x4e00`, which arrives
	 * here as an HVC from a lower EL with the platform's PSCI result in
	 * x0.  Return to EL2 -- not to the EL1 stub's SPSR -- at the address
	 * gh_el1_smc recorded, leaving x0 as the result for its C caller.
	 * Detection happens only after the guest frame is saved, so the
	 * scratch registers below are not the live guest state.  The immediate
	 * is outside the 0x4d0N probe range and no guest uses it.
	 */
	mrs	x9, esr_el2
	ubfx	x10, x9, #26, #6		/* ESR_EL2.EC */
	cmp	x10, #0x16			/* HVC64 */
	b.ne	.Lgh_sync_call
	and	x10, x9, #0xffff		/* ISS[15:0]: HVC immediate */
	mov	x11, #0x4e00
	cmp	w10, w11
	b.ne	.Lgh_sync_call
	adrp	x10, gh_smc_resume
	add	x10, x10, :lo12:gh_smc_resume
	ldr	x10, [x10]
	msr	elr_el2, x10
	mov	x10, #0x3c9			/* EL2h, D|A|I|F */
	msr	spsr_el2, x10
	gh_el2_restore_fp
	add	sp, sp, #GH_EL2_FRAME_SIZE	/* discard the saved frame */
	eret

.Lgh_sync_call:
	mrs	x0, esr_el2
	mrs	x1, far_el2
	mrs	x2, hpfar_el2
	mrs	x3, elr_el2
	mov	x4, sp
	bl	gh_el2_trap_c
	msr	elr_el2, x0

	/*
	 * The scheduler may want another guest on this core (overcommit).  Each
	 * core keeps its own pending switch: any core may lend itself to the
	 * service, and the C side serializes the service context with a lock.
	 * If the switch is taken, it saves this guest's EL1 world and fills the
	 * frame, ELR_EL2 and SPSR_EL2 with the other's; the restore below then
	 * returns into it.
	 */
	mrs	x0, mpidr_el1
	bl	gh_core_index_of_mpidr
	mov	x2, x0
	adrp	x1, gh_switch_next
	add	x1, x1, :lo12:gh_switch_next
	ldr	x1, [x1, x2, lsl #3]
	cbz	x1, .Lgh_sync_resume
	mov	x0, sp
	bl	gh_vcpu_switch

.Lgh_sync_resume:
	gh_el2_restore_fp
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	ldr	x30, [sp, #240]
	add	sp, sp, #GH_EL2_FRAME_SIZE
	eret

/*
 * Lower-EL IRQ, taken at EL2 while the overcommit quantum routes physical
 * interrupts here.  gh_el2_irq_c decides what happens: the CNTHP timer ends
 * the service slice and switches to XNU, any other interrupt is the service's
 * own and is forwarded as a virtual IRQ.  We return into whatever frame and
 * ELR_EL2/SPSR_EL2 are current afterwards (gh_vcpu_switch updates them on a
 * switch).
 */
gh_el2_irq:
	sub	sp, sp, #GH_EL2_FRAME_SIZE
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	str	x30, [sp, #240]
	gh_el2_save_fp
	mov	x0, sp
	bl	gh_el2_irq_c
	gh_el2_restore_fp
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	ldr	x30, [sp, #240]
	add	sp, sp, #GH_EL2_FRAME_SIZE
	eret

/*
 * Lower-EL FIQ: Group 0, with HCR_EL2.FMO=1 and the virtual interface on.  Same
 * contract as the IRQ entry, but the guest may only be running with both
 * groups virtualized, so it takes the Group-0 path.
 */
gh_el2_fiq:
	sub	sp, sp, #GH_EL2_FRAME_SIZE
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	stp	x18, x19, [sp, #144]
	stp	x20, x21, [sp, #160]
	stp	x22, x23, [sp, #176]
	stp	x24, x25, [sp, #192]
	stp	x26, x27, [sp, #208]
	stp	x28, x29, [sp, #224]
	str	x30, [sp, #240]
	gh_el2_save_fp
	mov	x0, sp
	bl	gh_el2_fiq_c
	gh_el2_restore_fp
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	ldr	x30, [sp, #240]
	add	sp, sp, #GH_EL2_FRAME_SIZE
	eret

gh_el2_unexpected:
	mrs	x0, esr_el2
	mrs	x1, far_el2
	mrs	x2, elr_el2
	mrs	x3, spsr_el2
	mrs	x4, CurrentEL
	mrs	x5, hcr_el2
	bl	gh_el2_unexpected_c
1:	wfi
	b	1b


/*
 * gh_el1_smc(fn, a0, a1, a2) -> x0
 *
 * Issue one SMC from EL1, which is where the platform answers PSCI: the
 * machine's conduit is SMC (it was booted with the virtualization extensions,
 * so it owns EL2 and expects the hypervisor to forward SMC to its fake EL3),
 * and an SMC executed at EL2 is UNDEFINED.  Gatehouse calls this only during
 * the handoff, while EL1 is still unused and its MMU is off, so no EL1 context
 * needs saving: eret to a bare stub, let it SMC, and have it HVC back to EL2
 * (gh_el2_sync recognises 0x4e00).  The result the platform leaves in x0 is
 * carried straight through.
 */
	.text
	.globl gh_el1_smc
gh_el1_smc:
	adr	x9, 1f
	adrp	x10, gh_smc_resume
	add	x10, x10, :lo12:gh_smc_resume
	str	x9, [x10]
	adr	x9, .Lsmc_stub
	msr	elr_el2, x9
	mov	x9, #0x3c5			/* EL1h, D|A|I|F */
	msr	spsr_el2, x9
	isb
	eret
1:	ret
.Lsmc_stub:
	smc	#0
	hvc	#0x4e00
	b	.Lsmc_stub

/*
 * PSCI CPU_ON entry, at EL2.  The platform starts the secondary here with
 * x0 = the context Gatehouse passed (the CPU index).  Install the same EL2
 * world the boot CPU runs in, then wait for XNU's CPU_ON to name the EL1 entry
 * it wants and eret there.  The stage-2 tables are shared (gh_s2_vttbr and
 * gh_s2_vtcr); the PAC keys are the boot CPU's, sampled at release.  EL2's MMU
 * is off, so adrp/add and ldr resolve to physical addresses.
 */
	.text
	.globl gh_secondary_park
gh_secondary_park:				/* x0 = CPU index */
	mov	x19, x0

	/* Per-CPU EL2 stack, indexed by the linear core index in x19 (the
	 * PSCI context), not MPIDR: clustered MPIDRs repeat Aff0. */
	mov	x1, x19
	adrp	x2, gh_el2_stacks
	add	x2, x2, :lo12:gh_el2_stacks
	mov	x3, #(16 * 1024)
	madd	x2, x1, x3, x2
	add	x2, x2, x3
	msr	spsel, #1
	mov	sp, x2

	/* Activate the permanent EL2 identity map the boot CPU built before
	 * the first C call on this core.  The loader image is in that map, so
	 * the stack and the map globals themselves become cacheable. */
	bl	gh_el2_mmu_enable

	/* HCR_EL2: RW | API/APK | TWI | VM (stage 2 from the first insn). */
	mov	x4, #1
	lsl	x4, x4, #31
	mov	x5, #3
	lsl	x5, x5, #40
	orr	x4, x4, x5
	orr	x4, x4, #(1 << 13)
	orr	x4, x4, #(1 << 0)
	msr	hcr_el2, x4
	isb
	msr	cptr_el2, xzr
	msr	hstr_el2, xzr
	mov	x4, #0x87		/* EL1PCTEN | EL1PCEN | event stream */
	msr	cnthctl_el2, x4
	msr	cntvoff_el2, xzr

	/*
	 * HCRX_EL2: the same set jump.S programs for the boot CPU and
	 * gh_service_park for the OCC=0 service core.  A secondary that skips
	 * it leaves FEAT_MOPS (CPY and SET) undefined at EL1: the lent
	 * service's patched memcpy then takes an undefined-instruction
	 * exception on that core, and die() re-enters itself on die_lock.  It
	 * also traps the EL1 TCR2_EL1/SCTLR2_EL1/FPMR writes these cores'
	 * guests expect to make.  Guarded by FEAT_HCX like the other two
	 * sites.
	 */
	mrs	x4, id_aa64mmfr1_el1
	ubfx	x4, x4, #40, #4		/* ID_AA64MMFR1_EL1.HCX */
	cbz	x4, 9f
	movz	x4, #0xca00		/* CMOW|MSCEn|TCR2En|SCTLR2En */
	movk	x4, #0x00a2, lsl #16	/* D128En|EnIDCP128|EnFPM */
	msr	s3_4_c1_c2_2, x4	/* HCRX_EL2 */
	isb
9:

	adrp	x4, gh_el2_vectors
	add	x4, x4, :lo12:gh_el2_vectors
	msr	vbar_el2, x4

	adrp	x4, gh_s2_vttbr
	ldr	x4, [x4, :lo12:gh_s2_vttbr]
	msr	vttbr_el2, x4
	adrp	x4, gh_s2_vtcr
	ldr	x4, [x4, :lo12:gh_s2_vtcr]
	msr	vtcr_el2, x4
	isb
	/* SCTLR_EL1 is not defined after CPU_ON: enter XNU with the
	 * MMU and caches off, as the boot CPU does in jump.S. */
	msr	sctlr_el1, xzr
	isb
	tlbi	vmalls12e1is
	dsb	ish
	isb

.Lpark_wait:
	adrp	x4, gh_secondary_args
	add	x4, x4, :lo12:gh_secondary_args
	mov	x5, #24				/* sizeof(struct gh_secondary_arg) */
	madd	x4, x19, x5, x4
	add	x4, x4, #16
	ldar	x5, [x4]			/* .go */
	cbz	x5, .Lpark_wait
	dmb	ish

	/* XNU has programmed its keys on the boot CPU now; adopt them.  A CPU
	 * without FEAT_PAuth has no key registers, and writing them there is
	 * UNDEFINED. */
	adrp	x4, gh_has_pauth
	ldr	w4, [x4, :lo12:gh_has_pauth]
	cbz	w4, 8f
	adrp	x4, gh_pac_keys
	add	x4, x4, :lo12:gh_pac_keys
	ldp	x5, x6, [x4, #0]
	msr	s3_0_c2_c1_0, x5
	msr	s3_0_c2_c1_1, x6
	ldp	x5, x6, [x4, #16]
	msr	s3_0_c2_c1_2, x5
	msr	s3_0_c2_c1_3, x6
	ldp	x5, x6, [x4, #32]
	msr	s3_0_c2_c2_0, x5
	msr	s3_0_c2_c2_1, x6
	ldp	x5, x6, [x4, #48]
	msr	s3_0_c2_c2_2, x5
	msr	s3_0_c2_c2_3, x6
	ldp	x5, x6, [x4, #64]
	msr	s3_0_c2_c3_0, x5
	msr	s3_0_c2_c3_1, x6
	isb
8:

	/* Arm shadow MMU traps for XNU on this core (no-op on 16K cores). */
	bl	gh_shadow_boot_xnu

	/* XNU's EL1 entry (and the context it passed) for this CPU. */
	adrp	x4, gh_secondary_args
	add	x4, x4, :lo12:gh_secondary_args
	mov	x5, #24
	madd	x4, x19, x5, x4
	ldp	x5, x6, [x4]			/* .entry, .context */
	msr	elr_el2, x5
	mov	x0, x6
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	mov	x4, #0x3c5			/* EL1h, D|A|I|F */
	msr	spsr_el2, x4
	isb
	eret

/*
 * Overcommit handover: load the first guest's (the service's) saved context --
 * a fresh EL1 with the device tree in x0 -- and eret into it.  gh_sched_init
 * filled both contexts; from here the scheduler owns core 0.
 */
	.text
	.globl gh_sched_start
gh_sched_start:
	sub	sp, sp, #GH_EL2_FRAME_SIZE
	mov	x0, sp
	bl	gh_sched_start_frame

	gh_el2_restore_fp
	ldp	x0, x1, [sp, #0]
	ldp	x2, x3, [sp, #16]
	ldp	x4, x5, [sp, #32]
	ldp	x6, x7, [sp, #48]
	ldp	x8, x9, [sp, #64]
	ldp	x10, x11, [sp, #80]
	ldp	x12, x13, [sp, #96]
	ldp	x14, x15, [sp, #112]
	ldp	x16, x17, [sp, #128]
	ldp	x18, x19, [sp, #144]
	ldp	x20, x21, [sp, #160]
	ldp	x22, x23, [sp, #176]
	ldp	x24, x25, [sp, #192]
	ldp	x26, x27, [sp, #208]
	ldp	x28, x29, [sp, #224]
	ldr	x30, [sp, #240]
	add	sp, sp, #GH_EL2_FRAME_SIZE
	eret

/*
 * void gh_fp_frame_to_ctx(u64 *ctx_v, const u64 *frame)
 * void gh_fp_ctx_to_frame(u64 *frame, const u64 *ctx_v)
 *
 * Move q0..q31 across the trap frame's FP area (frame + 256) and a vCPU
 * context's aligned `v[64]` field.  Only caller-saved q0/q1 are touched so
 * these remain valid AAPCS64 calls from C (v8-v15 stay untouched).
 */
	.text
	.globl gh_fp_frame_to_ctx
gh_fp_frame_to_ctx:
	ldp	q0, q1, [x1, #256]
	stp	q0, q1, [x0, #0]
	ldp	q0, q1, [x1, #288]
	stp	q0, q1, [x0, #32]
	ldp	q0, q1, [x1, #320]
	stp	q0, q1, [x0, #64]
	ldp	q0, q1, [x1, #352]
	stp	q0, q1, [x0, #96]
	ldp	q0, q1, [x1, #384]
	stp	q0, q1, [x0, #128]
	ldp	q0, q1, [x1, #416]
	stp	q0, q1, [x0, #160]
	ldp	q0, q1, [x1, #448]
	stp	q0, q1, [x0, #192]
	ldp	q0, q1, [x1, #480]
	stp	q0, q1, [x0, #224]
	ldp	q0, q1, [x1, #512]
	stp	q0, q1, [x0, #256]
	ldp	q0, q1, [x1, #544]
	stp	q0, q1, [x0, #288]
	ldp	q0, q1, [x1, #576]
	stp	q0, q1, [x0, #320]
	ldp	q0, q1, [x1, #608]
	stp	q0, q1, [x0, #352]
	ldp	q0, q1, [x1, #640]
	stp	q0, q1, [x0, #384]
	ldp	q0, q1, [x1, #672]
	stp	q0, q1, [x0, #416]
	ldp	q0, q1, [x1, #704]
	stp	q0, q1, [x0, #448]
	ldp	q0, q1, [x1, #736]
	stp	q0, q1, [x0, #480]
	ret

	.globl gh_fp_ctx_to_frame
gh_fp_ctx_to_frame:
	ldp	q0, q1, [x1, #0]
	stp	q0, q1, [x0, #256]
	ldp	q0, q1, [x1, #32]
	stp	q0, q1, [x0, #288]
	ldp	q0, q1, [x1, #64]
	stp	q0, q1, [x0, #320]
	ldp	q0, q1, [x1, #96]
	stp	q0, q1, [x0, #352]
	ldp	q0, q1, [x1, #128]
	stp	q0, q1, [x0, #384]
	ldp	q0, q1, [x1, #160]
	stp	q0, q1, [x0, #416]
	ldp	q0, q1, [x1, #192]
	stp	q0, q1, [x0, #448]
	ldp	q0, q1, [x1, #224]
	stp	q0, q1, [x0, #480]
	ldp	q0, q1, [x1, #256]
	stp	q0, q1, [x0, #512]
	ldp	q0, q1, [x1, #288]
	stp	q0, q1, [x0, #544]
	ldp	q0, q1, [x1, #320]
	stp	q0, q1, [x0, #576]
	ldp	q0, q1, [x1, #352]
	stp	q0, q1, [x0, #608]
	ldp	q0, q1, [x1, #384]
	stp	q0, q1, [x0, #640]
	ldp	q0, q1, [x1, #416]
	stp	q0, q1, [x0, #672]
	ldp	q0, q1, [x1, #448]
	stp	q0, q1, [x0, #704]
	ldp	q0, q1, [x1, #480]
	stp	q0, q1, [x0, #736]
	ret

/*
 * Clean and invalidate the whole data cache by set/way, then invalidate the
 * whole instruction cache.  Ported from ARM Trusted Firmware's do_dcsw_op
 * (including the FEAT_CCIDX 24-bit NumSets / 21-bit associativity fields), so
 * the set/way operand encoding is exactly right.  Used once at the overcommit
 * handover: the outgoing guest's dirty lines are cleaned to memory and every
 * cache line is dropped, so the incoming guest (XNU) starts with no stale TLB
 * or cache state from the other guest.
 */
	.text
	.globl gh_cache_cold_reset
gh_cache_cold_reset:
	mrs	x9, clidr_el1
	ubfx	x3, x9, #24, #3		/* LOC: last cache level */
	lsl	x3, x3, #1		/* csselr level encoding */
	cbz	x3, .Lcache_ic
	mrs	x12, id_aa64mmfr2_el1
	ubfx	x12, x12, #20, #4	/* FEAT_CCIDX */
	mov	x0, x9
	mov	w8, #1
	mov	x10, xzr			/* current level */
.Lcache_level:
	add	x2, x10, x10, lsr #1
	lsr	x1, x0, x2
	and	x1, x1, #7		/* cache type at this level */
	cmp	x1, #2
	b.lo	.Lcache_next		/* <2: no data cache here */
	msr	csselr_el1, x10
	isb
	mrs	x1, ccsidr_el1
	and	x2, x1, #7
	add	x2, x2, #4		/* line-size shift */
	cbz	x12, 1f
	ubfx	x4, x1, #3, #21		/* associativity (CCIDX) */
	b	2f
1:	ubfx	x4, x1, #3, #10		/* associativity */
2:	clz	w5, w4			/* bit position of way increment */
	lsl	w9, w4, w5		/* aligned max way */
	lsl	w16, w8, w5		/* way decrement */
	orr	w9, w10, w9		/* combine level and way */
	cbz	x12, 3f
	ubfx	x6, x1, #32, #24	/* NumSets (CCIDX) */
	b	4f
3:	ubfx	w6, w1, #13, #15	/* NumSets */
4:	lsl	w17, w8, w2		/* set decrement */
	dsb	sy
.Lcache_way:
	lsl	w7, w6, w2		/* aligned max set */
.Lcache_set:
	orr	w11, w9, w7		/* level | way | set */
	dc	cisw, x11		/* clean & invalidate by set/way */
	subs	w7, w7, w17
	b.hs	.Lcache_set
	subs	x9, x9, x16
	b.hs	.Lcache_way
.Lcache_next:
	add	x10, x10, #2
	cmp	x3, x10
	b.hi	.Lcache_level
	msr	csselr_el1, xzr
	dsb	sy
	isb
.Lcache_ic:
	ic	iallu
	dsb	ish
	isb
	/* Drop every stale translation too: all stage-1 ASIDs, all stage-2
	 * VMIDs, and the current VMID's stage-1+2. */
	tlbi	alle1is
	tlbi	alle2is
	tlbi	vmalls12e1is
	dsb	ish
	isb
	ret

	.bss
	.p2align 4
	.globl gh_el2_stack
gh_el2_stack:
	.space	16 * 1024

/* One 16 KiB EL2 stack per core, indexed by the linear core index. */
	.p2align 4
	.globl gh_el2_stacks
gh_el2_stacks:
	.space	32 * 16 * 1024

/*
 * The service guest's PSCI CPU_ON entry, at EL2.  The platform starts the
 * service's core here exactly as it starts XNU's secondaries (x0 = the core
 * index).  Build the same EL2 world and eret straight into the Linux Image;
 * unlike XNU's park loop nothing releases this core later -- it *is* the
 * service, so it enters Linux immediately with x0 = the device tree.
 *
 * Differences from gh_secondary_park, both deliberate:
 *
 *   - HCR_EL2.TWI is *not* set.  XNU's WFI traps so the front-end can poll
 *     Lantern's interrupts; the service has no Lantern registers and should
 *     really sleep, so its WFI is left to halt the core until an interrupt.
 *   - The stage-2 tables are the ones gh_stage2_init already published
 *     (gh_s2_vttbr/gh_s2_vtcr), shared with XNU: same identity map, same
 *     Normal DRAM and Device elsewhere, so the service's virtio-gpu BARs and
 *     the shared XNU RAM are already reachable.  No per-guest tables yet.
 *   - PAC is enabled (API/APK) so the service's core can execute PAC freely;
 *     its keys are that core's reset keys, which is self-consistent.
 */
	.text
	.globl gh_service_park
gh_service_park:				/* x0 = core index */
	mov	x19, x0

	/* Per-CPU EL2 stack, indexed by the linear core index in x19. */
	mov	x1, x19
	adrp	x2, gh_el2_stacks
	add	x2, x2, :lo12:gh_el2_stacks
	mov	x3, #(16 * 1024)
	madd	x2, x1, x3, x2
	add	x2, x2, x3
	msr	spsel, #1
	mov	sp, x2

	/* Activate the same permanent EL2 identity map the boot CPU built. */
	bl	gh_el2_mmu_enable

	/* HCR_EL2: RW | API/APK | VM | IMO/FMO.  IMO/FMO route the service's
	 * physical interrupts to EL2, where the paravirtual controller
	 * (src/pvirq.c) masks the source and wakes the guest with HCR_EL2.VI;
	 * the service's "GIC" window is emulated at EL2.  Without IMO/FMO its
	 * interrupts go straight to EL1 and nothing ever acknowledges them,
	 * so its Linux stalls before it reaches init.  No TWI: a WFI may
	 * halt the core until an interrupt arrives. */
	mov	x4, #1
	lsl	x4, x4, #31
	mov	x5, #3
	lsl	x5, x5, #40
	orr	x4, x4, x5
	orr	x4, x4, #(1 << 0)
	orr	x4, x4, #(1 << 3)		/* HCR_EL2.IMO */
	orr	x4, x4, #(1 << 4)		/* HCR_EL2.FMO */
	msr	hcr_el2, x4
	isb
	msr	cptr_el2, xzr
	msr	hstr_el2, xzr
	mov	x4, #0x87		/* EL1PCTEN | EL1PCEN | event stream */
	msr	cnthctl_el2, x4
	msr	cntvoff_el2, xzr

	/*
	 * HCRX_EL2: enable the newer EL1 features QEMU's -cpu max advertises
	 * but gates behind FEAT_HCX (TCR2_EL1, SCTLR2_EL1, FPMR, ...).  With
	 * the enable bits clear, an EL1 write to those traps to EL2 -- which
	 * is exactly what the service's Linux does in __cpu_setup.  Guarded by
	 * ID_AA64MMFR1_EL1.HCX so a machine without FEAT_HCX (the Cortex-A76
	 * and A55 targets, ARMv8.2) is left untouched -- there the features do
	 * not exist and the guest never touches them.  This is the same set
	 * Linux's own el2_setup.h programs for its EL1 (nightly) guests.
	 */
	mrs	x4, id_aa64mmfr1_el1
	ubfx	x4, x4, #40, #4		/* ID_AA64MMFR1_EL1.HCX */
	cbz	x4, 4f
	movz	x4, #0xca00		/* CMOW|MSCEn|TCR2En|SCTLR2En */
	movk	x4, #0x00a2, lsl #16	/* D128En|EnIDCP128|EnFPM */
	msr	s3_4_c1_c2_2, x4	/* HCRX_EL2 */
	isb
4:

	adrp	x4, gh_el2_vectors
	add	x4, x4, :lo12:gh_el2_vectors
	msr	vbar_el2, x4

	adrp	x4, gh_s2_vttbr
	ldr	x4, [x4, :lo12:gh_s2_vttbr]
	msr	vttbr_el2, x4
	adrp	x4, gh_s2_vtcr
	ldr	x4, [x4, :lo12:gh_s2_vtcr]
	msr	vtcr_el2, x4
	isb
	tlbi	vmalls12e1is
	dsb	ish
	isb

	/*
	 * Open the physical CPU interface for EL2 and hand the service's
	 * interrupts to the paravirtual controller: with IMO/FMO set, a
	 * physical interrupt is taken at EL2, src/pvirq.c masks the source and
	 * raises HCR_EL2.VI, and the service's emulated distributor window (its
	 * "GIC") is how it acknowledges.  The service has no real GIC driver.
	 */
	/* Open the physical CPU interface for the service: PMR and both
	 * groups.  The register writes differ between GICv3 (ICC_* sysregs)
	 * and GICv2 (banked GICC), so that lives in a C helper. */
	bl	gh_svc_gic_open
	bl	gh_pv_lend_enter

	/* Linux arm64 boot protocol: x0 = device tree, x1..x3 = 0, MMU and
	 * D-cache off, and the preferred return address is the Image entry. */
	adrp	x4, gh_svc_entry
	ldr	x4, [x4, :lo12:gh_svc_entry]
	msr	elr_el2, x4
	adrp	x4, gh_svc_dtb
	ldr	x0, [x4, :lo12:gh_svc_dtb]
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	mov	x4, #0x3c5			/* EL1h, D|A|I|F */
	msr	spsr_el2, x4
	isb
	eret
