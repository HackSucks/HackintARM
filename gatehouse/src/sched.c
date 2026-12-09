// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/sched.c - the two-guest vCPU scheduler (overcommit).
 *
 * Without overcommit the service runs on a physical core of its own (started
 * through PSCI, see el2.S).  With it, the service is not a core at all: XNU
 * and the service share core 0, and Gatehouse switches between them at the
 * traps both already take to EL2.  That is what a real machine does -- XNU
 * keeps every core, and the service is an extra vCPU the hypervisor
 * multiplexes on top.
 *
 * A switch has to preserve everything a guest owns at EL1, because both use
 * the one register bank: the GPRs (already saved in the trap frame), SP_EL0/
 * SP_EL1, the return PC/PSTATE, the MMU controls (SCTLR/TTBR0/TTBR1/TCR/
 * MAIR/AMAIR/CONTEXTIDR/VBAR), CPACR/MDSCR, the thread pointers, FP/SIMD
 * (FPCR/FPSR and q0..q31), the physical timer (CNTP), the PAC keys, and the
 * stage-2 VTTBR.  The two guests share the stage-2 *tables* but get distinct
 * VMIDs, so their TLB entries never alias (all XNU cores keep VMID 0).
 *
 * Switching happens only at a trap's normal return (both guests are at EL1),
 * never mid-EL2-handler, so a single per-core EL2 stack suffices.
 */
#include "gh.h"

struct gh_vcpu_ctx gh_vc[2];
int gh_vc_cur = GH_VC_XNU;
struct gh_vcpu_ctx *gh_switch_next;
int gh_overcommit;
int gh_xnu_booted;
int gh_svc_ready;
int gh_xnu_first;

/* VMID 0 is XNU everywhere (the secondaries rely on it for broadcast TLBI);
 * the service, which only ever runs on core 0, gets its own. */
#define GH_SVC_VMID 1ull

#define SAVE(dst, reg)  __asm__ volatile("mrs %0, " reg : "=r"(c->dst))
#define LOAD(src, reg)  __asm__ volatile("msr " reg ", %0" :: "r"(c->src))

#define SAVE_FP(dst)							\
	__asm__ volatile(						\
	    "stp q0,q1,[%0,#0]\n\tstp q2,q3,[%0,#32]\n\t"		\
	    "stp q4,q5,[%0,#64]\n\tstp q6,q7,[%0,#96]\n\t"		\
	    "stp q8,q9,[%0,#128]\n\tstp q10,q11,[%0,#160]\n\t"		\
	    "stp q12,q13,[%0,#192]\n\tstp q14,q15,[%0,#224]\n\t"		\
	    "stp q16,q17,[%0,#256]\n\tstp q18,q19,[%0,#288]\n\t"		\
	    "stp q20,q21,[%0,#320]\n\tstp q22,q23,[%0,#352]\n\t"		\
	    "stp q24,q25,[%0,#384]\n\tstp q26,q27,[%0,#416]\n\t"		\
	    "stp q28,q29,[%0,#448]\n\tstp q30,q31,[%0,#480]\n\t"		\
	    :: "r"(dst) : "memory")

#define LOAD_FP(src)							\
	__asm__ volatile(						\
	    "ldp q0,q1,[%0,#0]\n\tldp q2,q3,[%0,#32]\n\t"		\
	    "ldp q4,q5,[%0,#64]\n\tldp q6,q7,[%0,#96]\n\t"		\
	    "ldp q8,q9,[%0,#128]\n\tldp q10,q11,[%0,#160]\n\t"		\
	    "ldp q12,q13,[%0,#192]\n\tldp q14,q15,[%0,#224]\n\t"		\
	    "ldp q16,q17,[%0,#256]\n\tldp q18,q19,[%0,#288]\n\t"		\
	    "ldp q20,q21,[%0,#320]\n\tldp q22,q23,[%0,#352]\n\t"		\
	    "ldp q24,q25,[%0,#384]\n\tldp q26,q27,[%0,#416]\n\t"		\
	    "ldp q28,q29,[%0,#448]\n\tldp q30,q31,[%0,#480]\n\t"		\
	    :: "r"(src) : "memory")

/* FEAT_TCR2 / FEAT_S1PIE slots.  Read once: when the machine lacks FEAT_HCX
 * these registers are UNDEFINED, so their access is guarded (the same guard
 * the service's HCRX_EL2 setup uses). */
static int gh_have_tcr2;

static inline u64 rd_pir_el1(void)
{ u64 v; __asm__ volatile("mrs %0, s3_0_c10_c2_3" : "=r"(v)); return v; }
static inline void wr_pir_el1(u64 v)
{ __asm__ volatile("msr s3_0_c10_c2_3, %0" :: "r"(v)); }
static inline u64 rd_pire0_el1(void)
{ u64 v; __asm__ volatile("mrs %0, s3_0_c10_c2_2" : "=r"(v)); return v; }
static inline void wr_pire0_el1(u64 v)
{ __asm__ volatile("msr s3_0_c10_c2_2, %0" :: "r"(v)); }
static inline u64 rd_tcr2_el1(void)
{ u64 v; __asm__ volatile("mrs %0, s3_0_c2_c0_3" : "=r"(v)); return v; }
static inline void wr_tcr2_el1(u64 v)
{ __asm__ volatile("msr s3_0_c2_c0_3, %0" :: "r"(v)); }
static inline u64 rd_sctlr2_el1(void)
{ u64 v; __asm__ volatile("mrs %0, s3_0_c1_c0_3" : "=r"(v)); return v; }
static inline void wr_sctlr2_el1(u64 v)
{ __asm__ volatile("msr s3_0_c1_c0_3, %0" :: "r"(v)); }

static void gic_save_core(struct gh_vcpu_ctx *c)
{
	volatile u32 *g = (volatile u32 *)(u64)GH_GICR0_BASE;
	int i;

	SAVE(icc_sre, "s3_0_c12_c12_5");
	SAVE(icc_pmr, "s3_0_c4_c6_0");
	SAVE(icc_bpr1, "s3_0_c12_c12_3");
	SAVE(icc_igrpen0, "s3_0_c12_c12_6");
	SAVE(icc_igrpen1, "s3_0_c12_c12_7");
	SAVE(icc_ctlr, "s3_0_c12_c12_4");
	/*
	 * ICC_AP0R1..3 / ICC_AP1R1..3 are not accessible from EL2 on this CPU
	 * (they belong to EL3), and the active-priority registers are only
	 * non-zero inside an interrupt handler -- a switch point is a WFI in an
	 * idle loop, so they are zero and need not be carried.
	 */
	c->gicr_ctlr = g[0x0000 / 4];
	c->gicr_igroupr0 = g[0x0080 / 4];
	c->gicr_isen0 = g[0x0100 / 4];
	c->gicr_ispend0 = g[0x0200 / 4];
	c->gicr_isact0 = g[0x0300 / 4];
	for (i = 0; i < 8; i++)
		c->gicr_ipri[i] = g[(0x0400 + 4 * i) / 4];
	c->gicr_icfgr[0] = g[0x0c00 / 4];
	c->gicr_icfgr[1] = g[0x0c04 / 4];
	{
		volatile u32 *d = (volatile u32 *)(u64)gh_gicd_base();
		c->gicd_ctlr = d[0x0000 / 4];
		for (i = 0; i < 8; i++) {
			c->gicd_igroupr[i] = d[(0x0080 + 4 * i) / 4];
			c->gicd_isen[i] = d[(0x0100 + 4 * i) / 4];
			c->gicd_ispend[i] = d[(0x0200 + 4 * i) / 4];
			c->gicd_isact[i] = d[(0x0300 + 4 * i) / 4];
		}
		for (i = 0; i < 64; i++)
			c->gicd_ipri[i] = d[(0x0400 + 4 * i) / 4];
		for (i = 0; i < 16; i++)
			c->gicd_icfgr[i] = d[(0x0c00 + 4 * i) / 4];
	}
}

static void gic_load_core(struct gh_vcpu_ctx *c)
{
	volatile u32 *g = (volatile u32 *)(u64)GH_GICR0_BASE;
	int i;

	LOAD(icc_sre, "s3_0_c12_c12_5");
	LOAD(icc_pmr, "s3_0_c4_c6_0");
	LOAD(icc_bpr1, "s3_0_c12_c12_3");
	LOAD(icc_ctlr, "s3_0_c12_c12_4");
	g[0x0080 / 4] = (u32)c->gicr_igroupr0;
	for (i = 0; i < 8; i++)
		g[(0x0400 + 4 * i) / 4] = (u32)c->gicr_ipri[i];
	g[0x0c00 / 4] = (u32)c->gicr_icfgr[0];
	g[0x0c04 / 4] = (u32)c->gicr_icfgr[1];
	g[0x0100 / 4] = (u32)c->gicr_isen0;
	g[0x0180 / 4] = ~(u32)c->gicr_isen0;
	g[0x0200 / 4] = (u32)c->gicr_ispend0;
	g[0x0280 / 4] = ~(u32)c->gicr_ispend0;
	g[0x0300 / 4] = (u32)c->gicr_isact0;
	g[0x0380 / 4] = ~(u32)c->gicr_isact0;
	g[0x0000 / 4] = (u32)c->gicr_ctlr;
	__asm__ volatile("dsb sy" ::: "memory");
	{
		volatile u32 *d = (volatile u32 *)(u64)gh_gicd_base();
		for (i = 0; i < 8; i++) {
			d[(0x0080 + 4 * i) / 4] = c->gicd_igroupr[i];
			d[(0x0100 + 4 * i) / 4] = c->gicd_isen[i];
			d[(0x0180 + 4 * i) / 4] = ~c->gicd_isen[i];
			d[(0x0200 + 4 * i) / 4] = c->gicd_ispend[i];
			d[(0x0280 + 4 * i) / 4] = ~c->gicd_ispend[i];
			d[(0x0300 + 4 * i) / 4] = c->gicd_isact[i];
			d[(0x0380 + 4 * i) / 4] = ~c->gicd_isact[i];
		}
		for (i = 0; i < 64; i++)
			d[(0x0400 + 4 * i) / 4] = c->gicd_ipri[i];
		for (i = 0; i < 16; i++)
			d[(0x0c00 + 4 * i) / 4] = c->gicd_icfgr[i];
		__asm__ volatile("dsb sy" ::: "memory");
		d[0x0000 / 4] = c->gicd_ctlr;
	}
	LOAD(icc_igrpen0, "s3_0_c12_c12_6");
	LOAD(icc_igrpen1, "s3_0_c12_c12_7");
	__asm__ volatile("isb");
}

static void vcpu_save(struct gh_vcpu_ctx *c, u64 *f)
{
	int i;

	__asm__ volatile("mrs %0, elr_el2" : "=r"(c->elr));
	__asm__ volatile("mrs %0, spsr_el2" : "=r"(c->spsr));
	for (i = 0; i < 31; i++)
		c->x[i] = f[i];
	__asm__ volatile("mrs %0, sp_el0" : "=r"(c->sp_el0));
	__asm__ volatile("mrs %0, sp_el1" : "=r"(c->sp_el1));
	SAVE(sctlr, "sctlr_el1");
	SAVE(ttbr0, "ttbr0_el1");
	SAVE(ttbr1, "ttbr1_el1");
	SAVE(tcr, "tcr_el1");
	SAVE(mair, "mair_el1");
	SAVE(amair, "amair_el1");
	SAVE(contextidr, "contextidr_el1");
	SAVE(vbar, "vbar_el1");
	SAVE(cpacr, "cpacr_el1");
	SAVE(mdscr, "mdscr_el1");
	SAVE(tpidr_el0, "tpidr_el0");
	SAVE(tpidr_el1, "tpidr_el1");
	SAVE(tpidrro_el0, "tpidrro_el0");
	SAVE(fpcr, "fpcr");
	SAVE(fpsr, "fpsr");
	SAVE(cntp_ctl, "cntp_ctl_el0");
	SAVE(cntp_cval, "cntp_cval_el0");
	SAVE(cntv_ctl, "cntv_ctl_el0");
	SAVE(cntv_cval, "cntv_cval_el0");
	__asm__ volatile("mrs %0, elr_el1" : "=r"(c->elr_el1));
	__asm__ volatile("mrs %0, spsr_el1" : "=r"(c->spsr_el1));
	gic_save_core(c);
	if (gh_have_tcr2) {
		c->pir_el1 = rd_pir_el1();
		c->pire0_el1 = rd_pire0_el1();
		c->tcr2_el1 = rd_tcr2_el1();
		c->sctlr2_el1 = rd_sctlr2_el1();
	}
	__asm__ volatile("mrs %0, s3_0_c2_c1_0" : "=r"(c->pac[0]));
	__asm__ volatile("mrs %0, s3_0_c2_c1_1" : "=r"(c->pac[1]));
	__asm__ volatile("mrs %0, s3_0_c2_c1_2" : "=r"(c->pac[2]));
	__asm__ volatile("mrs %0, s3_0_c2_c1_3" : "=r"(c->pac[3]));
	__asm__ volatile("mrs %0, s3_0_c2_c2_0" : "=r"(c->pac[4]));
	__asm__ volatile("mrs %0, s3_0_c2_c2_1" : "=r"(c->pac[5]));
	__asm__ volatile("mrs %0, s3_0_c2_c2_2" : "=r"(c->pac[6]));
	__asm__ volatile("mrs %0, s3_0_c2_c2_3" : "=r"(c->pac[7]));
	__asm__ volatile("mrs %0, s3_0_c2_c3_0" : "=r"(c->pac[8]));
	__asm__ volatile("mrs %0, s3_0_c2_c3_1" : "=r"(c->pac[9]));
	SAVE_FP(c->v);
}

void gh_vcpu_load(struct gh_vcpu_ctx *c, u64 *f)
{
	int i;

	for (i = 0; i < 31; i++)
		f[i] = c->x[i];
	__asm__ volatile("msr sp_el0, %0" :: "r"(c->sp_el0));
	__asm__ volatile("msr sp_el1, %0" :: "r"(c->sp_el1));
	LOAD(sctlr, "sctlr_el1");
	LOAD(ttbr0, "ttbr0_el1");
	LOAD(ttbr1, "ttbr1_el1");
	LOAD(tcr, "tcr_el1");
	LOAD(mair, "mair_el1");
	LOAD(amair, "amair_el1");
	LOAD(contextidr, "contextidr_el1");
	LOAD(vbar, "vbar_el1");
	LOAD(cpacr, "cpacr_el1");
	LOAD(mdscr, "mdscr_el1");
	LOAD(tpidr_el0, "tpidr_el0");
	LOAD(tpidr_el1, "tpidr_el1");
	LOAD(tpidrro_el0, "tpidrro_el0");
	LOAD(fpcr, "fpcr");
	LOAD(fpsr, "fpsr");
	LOAD(cntp_ctl, "cntp_ctl_el0");
	LOAD(cntp_cval, "cntp_cval_el0");
	LOAD(cntv_ctl, "cntv_ctl_el0");
	LOAD(cntv_cval, "cntv_cval_el0");
	__asm__ volatile("msr elr_el1, %0" :: "r"(c->elr_el1));
	__asm__ volatile("msr spsr_el1, %0" :: "r"(c->spsr_el1));
	__asm__ volatile("msr s3_0_c2_c1_0, %0" :: "r"(c->pac[0]));
	__asm__ volatile("msr s3_0_c2_c1_1, %0" :: "r"(c->pac[1]));
	__asm__ volatile("msr s3_0_c2_c1_2, %0" :: "r"(c->pac[2]));
	__asm__ volatile("msr s3_0_c2_c1_3, %0" :: "r"(c->pac[3]));
	__asm__ volatile("msr s3_0_c2_c2_0, %0" :: "r"(c->pac[4]));
	__asm__ volatile("msr s3_0_c2_c2_1, %0" :: "r"(c->pac[5]));
	__asm__ volatile("msr s3_0_c2_c2_2, %0" :: "r"(c->pac[6]));
	__asm__ volatile("msr s3_0_c2_c2_3, %0" :: "r"(c->pac[7]));
	__asm__ volatile("msr s3_0_c2_c3_0, %0" :: "r"(c->pac[8]));
	__asm__ volatile("msr s3_0_c2_c3_1, %0" :: "r"(c->pac[9]));
	LOAD_FP(c->v);
	gic_load_core(c);
	if (gh_have_tcr2) {
		wr_pir_el1(c->pir_el1);
		wr_pire0_el1(c->pire0_el1);
		wr_tcr2_el1(c->tcr2_el1);
		wr_sctlr2_el1(c->sctlr2_el1);
	}
	/*
	 * Start the incoming guest with no stale translations.  The outgoing
	 * guest's stage-1 entries share this core, and without distinct VMIDs
	 * (the implementation may use 16-bit VMIDs, where the 8-bit field is
	 * RES0) they could alias the incoming guest's addresses.  Switching is
	 * rare, so a full stage-1+2 flush for the current VMID is fine.
	 */
	__asm__ volatile("msr vttbr_el2, %0" :: "r"(c->vttbr));
	__asm__ volatile("tlbi vmalls12e1is\ndsb ish\nisb" ::: "memory");
	__asm__ volatile("msr elr_el2, %0" :: "r"(c->elr));
	__asm__ volatile("msr spsr_el2, %0" :: "r"(c->spsr));
	__asm__ volatile("isb");
}

void gh_vcpu_switch(u64 *frame)
{
	struct gh_vcpu_ctx *cur, *next;

	if (!gh_switch_next)
		return;
	static int dbg;
	next = gh_switch_next;
	gh_switch_next = 0;
	cur = &gh_vc[gh_vc_cur];
	if (dbg < 8) {
		dbg++;
		gh_loghex("sched: switch to ", next == &gh_vc[GH_VC_SVC] ? 1 : 0);
		gh_loghex("sched:   from     ", gh_vc_cur);
	}
	vcpu_save(cur, frame);
	gh_vcpu_load(next, frame);
	if (next == &gh_vc[GH_VC_SVC])
		gh_sched_quantum_enter();
	else
		gh_sched_quantum_leave();
	gh_vc_cur = (next == &gh_vc[GH_VC_SVC]) ? GH_VC_SVC : GH_VC_XNU;
}

void gh_sched_start_frame(u64 *frame)
{
	gh_vcpu_load(&gh_vc[gh_vc_cur], frame);
}

/*
 * Boot-first readiness: the service runs alone until it reaches /init's idle
 * loop.  Count its idle WFIs rather than sitting on wall-clock: the service
 * boots with few WFIs and then idle-loops, so crossing a high count means the
 * long boot is done.  A count is also robust under a debugger, where the
 * virtual clock can stall.  (Slice B signals readiness through the mailbox.)
 */
#define GH_SVC_BOOT_WFIS 200000
static u64 gh_svc_wfis;

int gh_sched_service_booted(void)
{
	return ++gh_svc_wfis > GH_SVC_BOOT_WFIS;
}

/*
 * Fill both contexts for the overcommit handover.  The service runs first (so
 * its long boot never starves XNU, and XNU is not yet relying on core 0); once
 * it is ready the scheduler switches to XNU, which then owns core 0 and only
 * lends it to the service at doorbells.
 */
static u64 gh_rd_cntpct(void)
{
	u64 v;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static u64 gh_rd_cntfrq(void)
{
	u64 v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

/*
 * The overcommit quantum.  The service must never hold core 0 so long that
 * XNU's state drifts (a long slice resumes into a stack-guard fault, and it
 * starves XNU's other cores).  Arm the EL2 physical timer (CNTHP) and route
 * physical interrupts to EL2 while the service runs; the timer ends the slice
 * and hands the core back to XNU.  The service's own interrupts still arrive
 * (at EL2 now) and are forwarded as virtual IRQs, so it keeps working.  This
 * is the guest-side analogue of a hypervisor time slice -- machine-independent,
 * unlike a wall-clock delay.
 */
#define HCR_IMO         (1ull << 4)
#define HCR_VI          (1ull << 7)
#define GH_CNTHP_PPI    26u             /* EL2 physical timer (QEMU virt PPI) */
int gh_quantum_ms = 5;                  /* bounded service slice; 0 disables */

static inline u32 icc_hppir1(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_2" : "=r"(v));
	return (u32)v;
}

static inline u32 icc_iar1(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_0" : "=r"(v));
	return (u32)v;
}

static inline void icc_eoir1(u32 v)
{
	__asm__ volatile("msr s3_0_c12_c12_1, %0" :: "r"((u64)v));
}

/*
 * GICv3 virtual CPU interface.  With ICH_HCR_EL2.En=1 the guest's EL1 ICC_*
 * accesses are backed by ICH_VMCR_EL2 and the ICH_LR<n> list registers, so a
 * physical interrupt is moved into an LR and the guest's own EOI deactivates
 * it (HW bit).  That is what lets a level-triggered interrupt wait for the
 * guest to unmask without re-firing at EL2 -- HCR_EL2.VI alone cannot.
 */
static inline void ich_set_hcr(u64 v)
{
	__asm__ volatile("msr s3_4_c12_c11_0, %0" :: "r"(v));
}

static inline void ich_set_vmcr(u64 v)
{
	__asm__ volatile("msr s3_4_c12_c11_7, %0" :: "r"(v));
}

static inline u64 ich_elrsr(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_4_c12_c11_5" : "=r"(v));
	return v;
}

static void ich_set_lr(int n, u64 v)
{
	switch (n) {
	case 0:  __asm__ volatile("msr s3_4_c12_c12_0, %0" :: "r"(v)); break;
	case 1:  __asm__ volatile("msr s3_4_c12_c12_1, %0" :: "r"(v)); break;
	case 2:  __asm__ volatile("msr s3_4_c12_c12_2, %0" :: "r"(v)); break;
	case 3:  __asm__ volatile("msr s3_4_c12_c12_3, %0" :: "r"(v)); break;
	case 4:  __asm__ volatile("msr s3_4_c12_c12_4, %0" :: "r"(v)); break;
	case 5:  __asm__ volatile("msr s3_4_c12_c12_5, %0" :: "r"(v)); break;
	case 6:  __asm__ volatile("msr s3_4_c12_c12_6, %0" :: "r"(v)); break;
	case 7:  __asm__ volatile("msr s3_4_c12_c12_7, %0" :: "r"(v)); break;
	case 8:  __asm__ volatile("msr s3_4_c12_c13_0, %0" :: "r"(v)); break;
	case 9:  __asm__ volatile("msr s3_4_c12_c13_1, %0" :: "r"(v)); break;
	case 10: __asm__ volatile("msr s3_4_c12_c13_2, %0" :: "r"(v)); break;
	case 11: __asm__ volatile("msr s3_4_c12_c13_3, %0" :: "r"(v)); break;
	case 12: __asm__ volatile("msr s3_4_c12_c13_4, %0" :: "r"(v)); break;
	case 13: __asm__ volatile("msr s3_4_c12_c13_5, %0" :: "r"(v)); break;
	case 14: __asm__ volatile("msr s3_4_c12_c13_6, %0" :: "r"(v)); break;
	case 15: __asm__ volatile("msr s3_4_c12_c13_7, %0" :: "r"(v)); break;
	}
}

static void hcr_or(u64 bits)
{
	u64 h;
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(h));
	h |= bits;
	__asm__ volatile("msr hcr_el2, %0\n\tisb" :: "r"(h));
}

static void hcr_and(u64 bits)
{
	u64 h;
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(h));
	h &= ~bits;
	__asm__ volatile("msr hcr_el2, %0\n\tisb" :: "r"(h));
}

static void cntp_arm(u32 ms)
{
	u64 cval = gh_rd_cntpct() + (gh_rd_cntfrq() / 1000ull) * (u64)ms;

	__asm__ volatile("msr cnthp_cval_el2, %0" :: "r"(cval));
	__asm__ volatile("msr cnthp_ctl_el2, %0" :: "r"(1ull));   /* ENABLE */
	__asm__ volatile("isb");
}

static void cntp_disarm(void)
{
	__asm__ volatile("msr cnthp_ctl_el2, xzr\n\tmsr cnthp_cval_el2, xzr\n\tisb");
}

/*
 * Enter the service slice: make CNTHP (PPI 26) deliverable whatever the
 * service's own masks are, open the CPU interface, route physical IRQs to EL2
 * and arm the quantum.
 */
void gh_sched_quantum_enter(void)
{
	volatile u8 *rg;
	volatile u32 *g32;

	if (gh_quantum_ms <= 0)
		return;
	rg = (volatile u8 *)(u64)GH_GICR0_BASE;
	g32 = (volatile u32 *)(u64)GH_GICR0_BASE;

	rg[0x0400 + GH_CNTHP_PPI] = 0;			/* priority 0 */
	g32[0x0080 / 4] |= (1u << GH_CNTHP_PPI);	/* group 1 */
	g32[0x0100 / 4] = (1u << GH_CNTHP_PPI);		/* enable */
	__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"(0xffull)); /* PMR */
	__asm__ volatile("msr s3_0_c12_c12_7, %0" :: "r"(1ull));  /* IGRPEN1 */
	__asm__ volatile("dsb sy\n\tisb" ::: "memory");
	/*
	 * Enable the virtual CPU interface: VPMR allows all priorities, groups
	 * 0/1 enabled, acknowledge-on-EOI mode so the guest's ICV_EOIR
	 * deactivates the LR and (HW bit) the physical interrupt.
	 */
	ich_set_vmcr((0xffull << 24) | (1ull << 2) | (1ull << 1) | (1ull << 0));
	ich_set_hcr(1ull);		/* En */
	__asm__ volatile("isb");
	hcr_or(HCR_IMO);
	if (gh_quantum_ms > 0)
		cntp_arm((u32)gh_quantum_ms);
}

/* Leave the service slice: stop the timer, take physical IRQs back to EL1. */
void gh_sched_quantum_leave(void)
{
	if (gh_quantum_ms <= 0)
		return;
	ich_set_hcr(0);			/* restore the guest's physical ICC_* */
	cntp_disarm();
	hcr_and(HCR_IMO | HCR_VI);
	__asm__ volatile("isb");
}

/*
 * Lower-EL IRQ, taken at EL2 while the service runs with IMO=1.  CNTHP ends
 * the slice (switch straight back to XNU); any other interrupt is the
 * service's, so raise the virtual IRQ and let the guest take it.  Returns into
 * whichever frame is current.
 */
u64 gh_el2_irq_c(u64 *frame)
{
	u32 intid = icc_hppir1();

	if (intid == GH_CNTHP_PPI) {
		icc_eoir1(icc_iar1());
		cntp_disarm();
	}
	/*
	 * The quantum expired, or XNU is signalling this core (an SGI -- its
	 * IPIs go to core 0).  Hand the core straight back to XNU either way:
	 * the SGI is left pending (not acknowledged) so XNU takes it on resume,
	 * which its SMP rendezvous depends on.
	 */
	if (intid == GH_CNTHP_PPI || intid < 16u) {
		gh_sched_quantum_leave();
		gh_switch_next = &gh_vc[GH_VC_XNU];
		gh_vcpu_switch(frame);
		return 1;
	}
	if (intid < 1020u) {
		/*
		 * The service's own interrupt: move the physical interrupt into a
		 * list register.  The virtual CPU interface asserts it for the
		 * guest only when its priority mask allows, the physical line stays
		 * held (so it does not re-fire at EL2), and the guest's EOI
		 * deactivates it through the HW bit.
		 */
		u64 elrsr = ich_elrsr();
		u32 p = icc_iar1();
		int n;

		if (p >= 1020u)
			return 0;
		for (n = 0; n < 16 && !(elrsr & (1ull << n)); n++)
			;
		if (n < 16) {
			volatile u8 *g = (volatile u8 *)(u64)(p >= 32u ?
			    gh_gicd_base() : GH_GICR0_BASE);
			u64 prio = g[0x400 + p] & 0xffu;

			/* state=pending, HW, group 1, physical == virtual INTID */
			ich_set_lr(n, (u64)p | ((u64)p << 32) |
			    (prio << 48) | (1ull << 60) | (1ull << 61) |
			    (1ull << 62));
			__asm__ volatile("isb");
		} else {
			icc_eoir1(p);	/* no free list register */
		}
	}
	return 0;
}

void gh_sched_init(u64 xnu_entry, u64 xnu_bootargs, u64 xnu_stack)
{
	struct gh_vcpu_ctx *x = &gh_vc[GH_VC_XNU];
	struct gh_vcpu_ctx *s = &gh_vc[GH_VC_SVC];

	gh_memset(x, 0, sizeof(*x));
	x->elr = xnu_entry;
	x->spsr = 0x3c5;		/* EL1h, D|A|I|F */
	x->x[0] = xnu_bootargs;
	x->sp_el1 = xnu_stack;
	x->vttbr = gh_s2_vttbr;		/* VMID 0, as the secondaries use */
	/*
	 * XNU keeps this core, so capture the GIC per-core state it inherits
	 * from the boot: the first switch back then restores exactly what the
	 * guest already had.  The service's copy stays cleared and its Linux
	 * programmes its own.
	 */
	gic_save_core(x);

	gh_memset(s, 0, sizeof(*s));
	s->elr = gh_svc_entry;
	s->spsr = 0x3c5;
	s->x[0] = gh_svc_dtb;
	s->vttbr = gh_s2_vttbr | (GH_SVC_VMID << 48);

	gh_vc_cur = gh_xnu_first ? GH_VC_XNU : GH_VC_SVC;
	gh_xnu_booted = gh_xnu_first ? 1 : 0;
	/* XNU-first: XNU owns core 0 from the start and the service is
	 * scheduled onto it at XNU's idle WFIs.  Service-first: the service
	 * runs alone until it is up, then hands the core to XNU. */
	gh_svc_ready = gh_xnu_first ? 1 : 0;
	gh_switch_next = 0;
	gh_svc_wfis = 0;
	{
		u64 mmfr1;
		__asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
		gh_have_tcr2 = ((mmfr1 >> 40) & 0xf) != 0;	/* FEAT_HCX */
	}
	/*
	 * Trap only EL1 WFI (HCR_EL2.TWI): that is XNU's idle loop, the one
	 * safe point to lend core 0 to the service.  Do NOT set TWE -- XNU's
	 * spinlocks wait with WFE, and preempting the guest inside a lock
	 * critical section (while its other cores wait on that lock) corrupts
	 * it.  With WFE untrapped those waits run natively and only a genuine
	 * idle reaches the scheduler.
	 */
	{
		u64 hcr;
		__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
		hcr |= 1ull << 13;	/* TWI */
		hcr &= ~(1ull << 14);	/* not TWE */
		__asm__ volatile("msr hcr_el2, %0\n\tisb" :: "r"(hcr));
	}
	gh_loghex("sched xnu entry : ", xnu_entry);
	gh_loghex("sched svc entry : ", gh_svc_entry);
	gh_loghex("sched svc vttbr : ", s->vttbr);
	/* Load the service's VTTBR at handover; its tables are gh_s2_vttbr's. */
	__asm__ volatile("msr vttbr_el2, %0\n\tisb" :: "r"(s->vttbr));
}