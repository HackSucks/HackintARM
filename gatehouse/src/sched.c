// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/sched.c - the two-guest vCPU scheduler (overcommit).
 *
 * Without overcommit the service runs on a physical core of its own (started
 * through PSCI, see el2.S).  With it, the service is not a core at all: XNU
 * and the service share whichever core lends itself, and Gatehouse switches
 * between them at the traps both already take to EL2.  That is what a real
 * machine does -- XNU keeps every core, and the service is an extra vCPU the
 * hypervisor multiplexes on top.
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

/*
 * XNU keeps one context per core.  The service is a uniprocessor guest, so it
 * has one context that migrates between cores: exactly one core may run it at
 * a time, which is what gh_svc_owner (the scheduler's service lock) enforces.
 * A core that wants the service and finds the lock held re-executes the
 * trapped access instead of switching (see gh_vcpu_switch).
 */
struct gh_vcpu_ctx gh_vc_xnu[GH_MAX_CPUS];
struct gh_vcpu_ctx gh_vc_svc;
int gh_vc_cur[GH_MAX_CPUS];
struct gh_vcpu_ctx *gh_switch_next[GH_MAX_CPUS];
static int gh_svc_owner = -1;
int gh_svc_pin_core = -1;
int gh_overcommit;
int gh_xnu_booted;
int gh_svc_ready;
int gh_xnu_first;

/*
 * With the symmetric slice on (gh_quantum_ms > 0) exactly one core
 * time-shares between XNU and the service: CNTHP preempts that core every
 * quantum, so the service is guaranteed a share even while XNU is busy.  Every
 * other core runs XNU natively on the physical GIC, un-preempted.  One core is
 * enough -- the service is a uniprocessor guest -- and it keeps the slice from
 * turning into a four-way switch storm.  `svc-pin` picks a different core.
 */
static unsigned gh_sym_core(void)
{
	return gh_svc_pin_core >= 0 ? (unsigned)gh_svc_pin_core : 0u;
}

/*
 * HVC-initiated lends (the Stevedore kext).  A kernel thread calls GH_SVC_HVC
 * and Gatehouse runs the service on that core, so the switch is taken at a
 * known kernel point instead of asynchronously.  Per core: whether this core's
 * HVC took the service lock, the PC XNU should resume at (the HVC's next
 * instruction), whether an HVC lend is in progress, and whether the service
 * parked (idle) during it.
 */
static int gh_hvc_owner[GH_MAX_CPUS];
static u64 gh_hvc_ret[GH_MAX_CPUS];
static int gh_hvc_lend[GH_MAX_CPUS];
static int gh_hvc_parked[GH_MAX_CPUS];

/* VMID 0 is XNU everywhere (the secondaries rely on it for broadcast TLBI);
 * the service gets its own, whichever core it happens to run on. */
#define GH_SVC_VMID 1ull

/*
 * A fresh virtual CPU interface for XNU under the symmetric slice: VPMR
 * allows all priorities, both groups enabled, EOI mode 0 (the guest's one
 * write drops priority and deactivates, matching the physical default).  XNU
 * overwrites these with its own ICC_* writes as it boots.  Same value the
 * first symmetric implementation used.
 */
#define GH_VMCR_DEFAULT	0xff000007ull

u64 gh_gicr_self(void)
{
	return GH_GICR0_BASE + (u64)gh_core_index() * GH_GICR_SIZE;
}

int gh_sched_guest(void)
{
	return gh_vc_cur[gh_core_index()];
}

int gh_sched_service_owner(void)
{
	return __atomic_load_n(&gh_svc_owner, __ATOMIC_ACQUIRE);
}

#define SAVE(dst, reg)  __asm__ volatile("mrs %0, " reg : "=r"(c->dst))
#define LOAD(src, reg)  __asm__ volatile("msr " reg ", %0" :: "r"(c->src))

/*
 * Trap frame layout, shared with el2.S (784 bytes): GPRs at 0..247 (words
 * 0..30), q0..q31 at 256..767, FPCR/FPSR at 768/776 (words 96/97).  The
 * EL2 vectors capture FP/SIMD on entry and restore it on exit, so the C
 * handler is free to use vector registers; a context switch must move the
 * guest's q0..q31 between the frame and the vCPU context without relying on
 * whatever the handler left in the live registers.
 */
#define GH_FRAME_FPCR_WORD 96
#define GH_FRAME_FPSR_WORD 97
extern void gh_fp_frame_to_ctx(u64 *ctx_v, const u64 *frame);
extern void gh_fp_ctx_to_frame(u64 *frame, const u64 *ctx_v);

/* FEAT_TCR2 / FEAT_S1PIE slots.  Read once: when the machine lacks FEAT_HCX
 * these registers are UNDEFINED, so their access is guarded (the same guard
 * the service's HCRX_EL2 setup uses). */
static int gh_have_tcr2;
static int gh_lr_count = 16;		/* implemented ICH_LR<n> registers */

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

/* The GICv3 virtual-interface helpers are defined below with the quantum
 * code; declared here because the context save/restore above needs them. */
static inline void ich_set_hcr(u64 v);
static inline void ich_set_vmcr(u64 v);
static inline u64 ich_elrsr(void);
static void ich_set_lr(int n, u64 v);
static inline u64 ich_get_vmcr(void);
static u64 ich_get_lr(int n);

#define HCR_IMO         (1ull << 4)
#define HCR_TWI         (1ull << 13)
#define HCR_FMO         (1ull << 3)
#define HCR_VI          (1ull << 7)
#define HCR_VF          (1ull << 6)

/*
 * The physical GIC belongs to XNU while it runs: we never touch its
 * distributor, redistributor or CPU interface.  The service instead runs with
 * a virtual CPU interface (ICH_HCR/LR), and only its own SPIs are enabled for
 * the duration of its slice.  This keeps XNU's device configuration intact
 * across a switch -- the storage bring-up survives -- and avoids pushing XNU's
 * interrupts through the four list registers this CPU implements.
 *
 * Per-guest state:
 *   XNU     - the physical ICC_* registers (CPU interface only)
 *   service - ICH_VMCR + list registers (the virtual CPU interface)
 *
 * The service's SPIs are tracked by svgic.c; only they are ever enabled in
 * the physical distributor while the service runs.
 */

static void hcr_or(u64 bits);
static void hcr_and(u64 bits);
static void cntp_arm(u32 ms);
static void cntp_disarm(void);

/* A service-only slice timer: CNTHP bounds how long the service holds a core.
 * It is armed only while the service runs, so it can never preempt XNU.  The
 * millisecond budget is a knob so a boot can run the service cooperatively
 * (no EL2 preempt at an arbitrary guest instruction) once it is lent. */
#define GH_SVC_QUANTUM_MS 2
int gh_svc_quantum_ms = GH_SVC_QUANTUM_MS;
static void svc_timer_arm(void)
{
	volatile u8 *rg = (volatile u8 *)gh_gicr_self();
	volatile u32 *g32 = (volatile u32 *)gh_gicr_self();
	u32 ms = gh_xnu_booted ? (u32)gh_svc_quantum_ms : GH_SVC_QUANTUM_MS;

	/*
	 * Before XNU is up the arm is what drives the handover poll, so it
	 * always runs; afterwards a zero budget means the service is only ever
	 * switched out at its own WFI.
	 */
	if (!ms)
		return;
	rg[0x10400 + GH_CNTHP_PPI] = 0x20;
	g32[0x10080 / 4] |= (1u << GH_CNTHP_PPI);
	g32[0x10100 / 4] = (1u << GH_CNTHP_PPI);
	cntp_arm(ms);
}

static u64 gh_rd_cntpct(void);


static void icc_save(struct gh_vcpu_ctx *c)
{
	SAVE(icc_sre, "s3_0_c12_c12_5");
	SAVE(icc_pmr, "s3_0_c4_c6_0");
	SAVE(icc_bpr1, "s3_0_c12_c12_3");
	SAVE(icc_igrpen0, "s3_0_c12_c12_6");
	SAVE(icc_igrpen1, "s3_0_c12_c12_7");
	SAVE(icc_ctlr, "s3_0_c12_c12_4");
}

static void icc_load(struct gh_vcpu_ctx *c)
{
	LOAD(icc_sre, "s3_0_c12_c12_5");
	LOAD(icc_pmr, "s3_0_c4_c6_0");
	LOAD(icc_bpr1, "s3_0_c12_c12_3");
	LOAD(icc_ctlr, "s3_0_c12_c12_4");
	LOAD(icc_igrpen0, "s3_0_c12_c12_6");
	LOAD(icc_igrpen1, "s3_0_c12_c12_7");
	__asm__ volatile("isb");
}

/* This core's redistributor (SGIs/PPIs).  It is per-core, so swapping it
 * between guests cannot disturb XNU's other cores.  Pending/active are live
 * hardware state and are never rewritten. */
static void gicr_save(struct gh_vcpu_ctx *c)
{
	volatile u32 *g = (volatile u32 *)gh_gicr_self();
	int i;

	c->gicr_ctlr = g[0x0000 / 4];
	c->gicr_igroupr0 = g[0x10080 / 4];
	c->gicr_isen0 = g[0x10100 / 4];
	for (i = 0; i < 8; i++)
		c->gicr_ipri[i] = g[(0x10400 + 4 * i) / 4];
	c->gicr_icfgr[0] = g[0x10c00 / 4];
	c->gicr_icfgr[1] = g[0x10c04 / 4];
}

static void gicr_load(struct gh_vcpu_ctx *c)
{
	volatile u32 *g = (volatile u32 *)gh_gicr_self();
	int i;

	g[0x10080 / 4] = (u32)c->gicr_igroupr0;
	for (i = 0; i < 8; i++)
		g[(0x10400 + 4 * i) / 4] = (u32)c->gicr_ipri[i];
	g[0x10c00 / 4] = (u32)c->gicr_icfgr[0];
	g[0x10c04 / 4] = (u32)c->gicr_icfgr[1];
	g[0x10100 / 4] = (u32)c->gicr_isen0;
	g[0x10180 / 4] = ~(u32)c->gicr_isen0;
	__asm__ volatile("dsb sy" ::: "memory");
	g[0x0000 / 4] = (u32)c->gicr_ctlr;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void ich_save(struct gh_vcpu_ctx *c)
{
	int i;

	c->ich_vmcr = ich_get_vmcr();
	for (i = 0; i < gh_lr_count; i++)
		c->ich_lr[i] = ich_get_lr(i);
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
	/*
	 * FP/SIMD was saved in the EL2 trap frame on entry; the C handler may
	 * have clobbered the live vector registers and FPCR/FPSR.
	 */
	c->fpcr = f[GH_FRAME_FPCR_WORD];
	c->fpsr = f[GH_FRAME_FPSR_WORD];
	SAVE(cntp_ctl, "cntp_ctl_el0");
	SAVE(cntp_cval, "cntp_cval_el0");
	SAVE(cntv_ctl, "cntv_ctl_el0");
	SAVE(cntv_cval, "cntv_cval_el0");
	SAVE(cntkctl_el1, "cntkctl_el1");
	SAVE(vttbr, "vttbr_el2");
	__asm__ volatile("mrs %0, elr_el1" : "=r"(c->elr_el1));
	__asm__ volatile("mrs %0, spsr_el1" : "=r"(c->spsr_el1));
	__asm__ volatile("mrs %0, esr_el1" : "=r"(c->esr_el1));
	__asm__ volatile("mrs %0, far_el1" : "=r"(c->far_el1));
	/*
	 * Per-guest GIC: XNU owns the physical CPU interface; the service owns
	 * the virtual one.  Neither carries the distributor/redistributor.
	 * Under the symmetric slice XNU's interface is virtual too, on the core
	 * that time-shares, so its VMCR/LRs are what have to move.
	 */
	if (c == &gh_vc_svc || (gh_quantum_ms > 0 &&
	    gh_core_index() == gh_sym_core()))
		ich_save(c);
	else
		icc_save(c);
	gicr_save(c);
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
	gh_fp_frame_to_ctx(c->v, f);
}

void gh_vcpu_load(struct gh_vcpu_ctx *c, u64 *f)
{
	int i;

	for (i = 0; i < 31; i++)
		f[i] = c->x[i];
	f[GH_FRAME_FPCR_WORD] = c->fpcr;
	f[GH_FRAME_FPSR_WORD] = c->fpsr;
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
	LOAD(cntp_ctl, "cntp_ctl_el0");
	LOAD(cntp_cval, "cntp_cval_el0");
	LOAD(cntv_ctl, "cntv_ctl_el0");
	LOAD(cntv_cval, "cntv_cval_el0");
	LOAD(cntkctl_el1, "cntkctl_el1");
	__asm__ volatile("msr elr_el1, %0" :: "r"(c->elr_el1));
	__asm__ volatile("msr spsr_el1, %0" :: "r"(c->spsr_el1));
	__asm__ volatile("msr esr_el1, %0" :: "r"(c->esr_el1));
	__asm__ volatile("msr far_el1, %0" :: "r"(c->far_el1));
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
	/*
	 * Put the incoming guest's q0..q31 in the trap frame; the EL2
	 * epilogue (or gh_sched_start) restores them immediately before eret.
	 * C code between here and that restore may freely use vector regs.
	 */
	gh_fp_ctx_to_frame(f, c->v);
	gicr_load(c);
	if (c == &gh_vc_svc) {
		/*
		 * The service has no GIC driver: gatehouse owns the physical
		 * GIC for XNU and the service receives its interrupts through
		 * the paravirtual controller (src/pvirq.c).  Open the physical
		 * CPU interface for EL2 -- gatehouse acknowledges the service's
		 * physical interrupts there, masks the source and wakes the
		 * guest with HCR_EL2.VI -- and route both groups to EL2.
		 */
		__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"(0xffull)); /* PMR */
		__asm__ volatile("msr s3_0_c12_c12_6, %0" :: "r"(1ull));  /* IGRPEN0 */
		__asm__ volatile("msr s3_0_c12_c12_7, %0" :: "r"(1ull));  /* IGRPEN1 */
		__asm__ volatile("dsb sy\n\tisb" ::: "memory");
		ich_set_hcr(0ull);		/* no virtual CPU interface */
		gh_pv_lend_enter();
		hcr_or(HCR_IMO | HCR_FMO);
		/*
		 * Trap the service's WFI: a service that has nothing to do
		 * parks there, and catching it is what makes a doorbell lend
		 * cheap -- the trapped access resumes as soon as the service
		 * sleeps instead of waiting for the whole quantum.  During the
		 * service-first boot the same trap is how the handover poll
		 * runs; gh_handover_to_xnu just refuses until the service is
		 * really up, so the WFI is skipped and the service keeps
		 * running.
		 */
		hcr_or(HCR_TWI);
		svc_timer_arm();
	} else if (gh_quantum_ms > 0 && gh_core_index() == gh_sym_core()) {
		/*
		 * Symmetric slice.  XNU's interrupts are taken at EL2 now, so
		 * its CPU interface is the virtual one: restore its VMCR and
		 * list registers and forward physical interrupts into them.
		 * CNTHP is armed so the slice ends and the service gets its
		 * share even while XNU never idles.
		 */
		u64 vmcr = c->ich_vmcr;

		if (!vmcr)
			vmcr = GH_VMCR_DEFAULT;
		__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"(0xffull)); /* PMR */
		__asm__ volatile("msr s3_0_c12_c12_6, %0" :: "r"(1ull));  /* IGRPEN0 */
		__asm__ volatile("msr s3_0_c12_c12_7, %0" :: "r"(1ull));  /* IGRPEN1 */
		__asm__ volatile("dsb sy\n\tisb" ::: "memory");
		ich_set_vmcr(vmcr);
		for (i = 0; i < gh_lr_count; i++)
			ich_set_lr(i, c->ich_lr[i]);
		ich_set_hcr(1ull);	/* En: XNU's ICC_* become virtual */
		gh_pv_lend_leave();
		hcr_or(HCR_IMO | HCR_FMO);
		hcr_or(HCR_TWI);
		__asm__ volatile("isb");
		cntp_arm((u32)gh_quantum_ms);
	} else {
		/*
		 * XNU runs natively on the physical GIC: no virtual CPU
		 * interface and no paravirtual one.  Take the service's
		 * interrupts back out of the distributor, restore the physical
		 * CPU interface XNU had, and stop the service quantum.
		 */
		hcr_and(HCR_IMO | HCR_FMO | HCR_VI | HCR_VF);
		ich_set_hcr(0ull);
		gh_pv_lend_leave();
		__asm__ volatile("isb");
		icc_load(c);
		/* Trap XNU's idle WFI so the core can be lent to the service;
		 * stop the service quantum so it cannot fire into XNU. */
		hcr_or(HCR_TWI);
		cntp_disarm();
	}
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
	/*
	 * The two guests have distinct VMIDs, so their TLB tags cannot alias and
	 * a flush is not needed.  The old `vmalls12e1is` is inner-shareable: it
	 * invalidated every other core's XNU entries on every switch -- which is
	 * both wrong for a per-core switch and, during the boot-time idle/WFI
	 * ping-pong, a continuous cross-core shootdown.  Behind a knob so it can
	 * be re-tested if an implementation ignores the VMID field.
	 */
	if (gh_switch_flush)
		__asm__ volatile("tlbi vmalls12e1is\ndsb ish\nisb" ::: "memory");
	else
		__asm__ volatile("isb" ::: "memory");
	__asm__ volatile("msr elr_el2, %0" :: "r"(c->elr));
	__asm__ volatile("msr spsr_el2, %0" :: "r"(c->spsr));
	__asm__ volatile("isb");
}

void gh_vcpu_switch(u64 *frame)
{
	struct gh_vcpu_ctx *cur, *next;
	unsigned core = gh_core_index();
	int cur_idx, next_idx;

	next = gh_switch_next[core];
	if (!next)
		return;
	gh_switch_next[core] = 0;
	cur_idx = gh_vc_cur[core];
	cur = (cur_idx == GH_VC_SVC) ? &gh_vc_svc : &gh_vc_xnu[core];
	next_idx = (next == &gh_vc_svc) ? GH_VC_SVC : GH_VC_XNU;

	/*
	 * The service is one uniprocessor guest: only one core may run its
	 * context at a time.  A core that wants it while another holds it
	 * re-executes its trapped access (the trap handler already returned
	 * ELR for a retry) and tries again after the owner yields.
	 */
	if (next_idx == GH_VC_SVC && cur_idx != GH_VC_SVC) {
		int expect = -1;

		/*
		 * Diagnostic: with a pin set, only that core takes the
		 * service.  Everyone else keeps re-executing its trapped
		 * access; the pin is meant to prove where the service's EL1
		 * world breaks, not to be a shipping mode.
		 */
		if (gh_hvc_owner[core]) {
			/* gh_svc_hvc already took the service lock. */
			gh_hvc_owner[core] = 0;
		} else if (gh_svc_pin_core >= 0 &&
		    (int)core != gh_svc_pin_core) {
			gh_quantum_rearm();
			return;
		} else if (!__atomic_compare_exchange_n(&gh_svc_owner, &expect,
		    (int)core, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			/*
			 * Another core owns the service.  With the symmetric
			 * slice the CNTHP that requested this switch is already
			 * disarmed, so re-arm it or this core stops preempting.
			 */
			gh_quantum_rearm();
			return;
		}
	}

	static int dbg;
	static u64 switches;
	if (dbg < 24) {
		dbg++;
		gh_loghex("sched: switch to ", (u64)next_idx);
		gh_loghex("sched:   from     ", (u64)cur_idx);
		gh_loghex("sched:   core     ", (u64)core);
		gh_loghex("sched:   resume   ", next->elr);
	}
	/*
	 * Rate telemetry.  The cooperative model can degenerate into a tight
	 * XNU-idle -> service-park -> XNU ping-pong; a total count makes that
	 * measured instead of guessed (the first-24 trace above cannot).
	 */
	if ((++switches & 0xfffffull) == 0)
		gh_loghex("sched: switches   ", switches);
	vcpu_save(cur, frame);
	/*
	 * An HVC-initiated lend must resume XNU just after the HVC, not at it,
	 * or the kext thread would re-run the HVC from the top.  And when the
	 * lend ends, hand the caller a status: bit 0 ran, bit 1 the service
	 * parked (idle), so the thread can sleep instead of spinning.
	 */
	if (cur_idx == GH_VC_XNU && gh_hvc_ret[core]) {
		cur->elr = gh_hvc_ret[core];
		gh_hvc_ret[core] = 0;
	}
	if (next_idx == GH_VC_XNU && cur_idx == GH_VC_SVC && gh_hvc_lend[core]) {
		gh_vc_xnu[core].x[0] = 1u | (gh_hvc_parked[core] ? 2u : 0u);
		gh_hvc_lend[core] = 0;
		gh_hvc_parked[core] = 0;
	}
	gh_vcpu_load(next, frame);
	/*
	 * The service context is fully saved now, and gh_vcpu_load(XNU) has
	 * taken the service's SPIs back out of the distributor.  Release the
	 * lock last so the next core to take the service sees both.
	 */
	if (cur_idx == GH_VC_SVC)
		__atomic_store_n(&gh_svc_owner, -1, __ATOMIC_RELEASE);
	gh_vc_cur[core] = next_idx;
	gh_sched_quantum_enter();
}

void gh_sched_start_frame(u64 *frame)
{
	unsigned core = gh_core_index();
	int cur = gh_vc_cur[core];

	gh_vcpu_load(cur == GH_VC_SVC ? &gh_vc_svc : &gh_vc_xnu[core], frame);
	gh_sched_quantum_enter();
}

/*
 * The Stevedore HVC.  XNU's kext runs a kernel thread that calls this at a
 * known point; Gatehouse lends the core to the service for a bounded slice.
 * Because the switch happens here and only here (never asynchronously), XNU is
 * saved and restored exactly where its own scheduler put the thread -- no live
 * PIR/TCR2 state or held lock is frozen mid-instruction, and a lock holder is
 * never suspended while the other cores spin.  The service yields at its WFI,
 * the CNTHP slice ends it, or a pending XNU interrupt ends it; all three come
 * back through gh_vcpu_switch, which resumes the thread just after the HVC.
 *
 * x0 out: 0 nothing ran (no service, no lock, or already the service here);
 *         1 a slice ran; bit 1 also set if the service parked (idle).
 */
u64 gh_svc_hvc(u32 imm, u64 elr, u64 *regs)
{
	unsigned core = gh_core_index();
	int expect = -1;

	(void)imm;
	regs[0] = 0;
	if (!gh_overcommit || !gh_xnu_booted || !gh_svc_ready)
		return elr + 4;
	if (gh_vc_cur[core] != GH_VC_XNU)
		return elr + 4;
	if (gh_svc_pin_core >= 0 && (int)core != gh_svc_pin_core)
		return elr + 4;
	if (!__atomic_compare_exchange_n(&gh_svc_owner, &expect, (int)core,
	    0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return elr + 4;		/* another core runs the service */
	gh_hvc_owner[core] = 1;
	gh_hvc_lend[core] = 1;
	gh_hvc_parked[core] = 0;
	gh_hvc_ret[core] = elr + 4;
	regs[0] = 1;
	gh_switch_next[core] = &gh_vc_svc;
	return elr;
}

void gh_svc_note_park(void)
{
	unsigned core = gh_core_index();

	if (gh_hvc_lend[core])
		gh_hvc_parked[core] = 1;
}
/*
 * Boot-first readiness: the service runs alone until it reaches /init's idle
 * loop.  Count its idle WFIs rather than sitting on wall-clock: the service
 * boots with few WFIs and then idle-loops, so crossing a high count means the
 * long boot is done.  A count is also robust under a debugger, where the
 * virtual clock can stall.  (Slice B signals readiness through the mailbox.)
 */
#define GH_SVC_BOOT_WFIS 3000000
static u64 gh_svc_wfis;

int gh_sched_service_booted(void)
{
	/*
	 * The service tells us it is really up: its consumer sets host_ready
	 * once both PVG devices exist.  The WFI count is only a fallback for
	 * the case where it is not consuming at all (HOST=1), and is generous
	 * because the emulated distributor makes its boot slower.
	 */
	if (gh_lantern_host_ready())
		return 1;
	return ++gh_svc_wfis > GH_SVC_BOOT_WFIS;
}

/*
 * Fill both contexts for the overcommit handover.  The service runs first (so
 * its long boot never starves XNU, and XNU is not yet relying on the core);
 * once it is ready the scheduler switches to XNU, which then owns every core
 * and lends one to the service at doorbells.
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
 * The overcommit quantum.  The service must never hold a core so long that
 * XNU's state drifts (a long slice resumes into a stack-guard fault, and it
 * starves XNU's other cores).  Arm the EL2 physical timer (CNTHP) and route
 * physical interrupts to EL2 while the service runs; the timer ends the slice
 * and hands the core back to XNU.  The service's own interrupts still arrive
 * (at EL2 now) and are forwarded as virtual IRQs, so it keeps working.  This
 * is the guest-side analogue of a hypervisor time slice -- machine-independent,
 * unlike a wall-clock delay.
 */
/*
 * The symmetric time slice.  Driving one core with a CNTHP preempt that can
 * land anywhere inside XNU was reverted once: XNU panicked early in boot when
 * the service ran concurrently.  That failure mode is what the EL2
 * register-preservation fixes since then addressed (handlers clobbered the
 * live guest's FP/SIMD, and ESR_EL1/FAR_EL1 bled between guests), so the slice
 * is re-testable.  With it on (config `quantum=N`), one core -- see
 * gh_sym_core() -- alternates between XNU (whose interrupts are forwarded
 * through the virtual CPU interface) and the service every N ms, so the
 * service gets CPU even while XNU never idles.  Every other core runs XNU
 * natively on the physical GIC.  0 keeps the cooperative model.
 */
int gh_quantum_ms = 0;                  /* symmetric preempt, off by default */
/*
 * Lend a core to the service at XNU's idle WFIs.  This is what lets the
 * service's asynchronous GPU work -- the reims worker threads -- make
 * progress when no doorbell is outstanding.  Rate-limited per core in lib.c
 * (one lend per millisecond): on every WFI it would turn idle into a switch
 * storm during boot.
 */
int gh_idle_lend = 1;
/*
 * Virtualize the GIC CPU interface for both guests: with ICH_HCR_EL2.En and
 * HCR_EL2.IMO set, a guest's ICC_* accesses are backed by ICH_VMCR/LRs, and
 * physical interrupts are injected as list registers instead of being taken
 * directly at EL1.  This is what lets XNU and the service share one physical
 * GIC without either one's interrupt configuration clobbering the other's.
 * It was the working model before the cooperative rewrite; CNTHP preemption
 * stays off (gh_quantum_ms == 0), so it is not a time slice.
 */
int gh_virtual_gic = 1;
int gh_swap_icc = 1;
int gh_swap_gicr = 1;
/*
 * Flush all stage-1/2 translations on every switch.  Off: the guests have
 * distinct VMIDs, so a flush is unnecessary, and the shared (`is`) form
 * invalidates every other core's XNU entries.
 */
int gh_switch_flush = 0;

static inline u32 icc_hppir1(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_2" : "=r"(v));
	return (u32)v;
}

static inline u32 icc_hppir0(void) __attribute__((unused));
static inline u32 icc_hppir0(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c8_2" : "=r"(v));
	return (u32)v;
}

static inline u32 icc_iar1(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c12_0" : "=r"(v));
	return (u32)v;
}

static inline u32 icc_iar0(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_0_c12_c8_0" : "=r"(v));
	return (u32)v;
}

static inline void icc_eoir0(u32 v)
{
	__asm__ volatile("msr s3_0_c12_c8_1, %0" :: "r"((u64)v));
}

static inline void icc_eoir1(u32 v)
{
	__asm__ volatile("msr s3_0_c12_c12_1, %0" :: "r"((u64)v));
}

/*
 * Poll the physical distributor and move any pending interrupt into a free
 * list register.  Called when the service traps on WFI: the guest masks IRQs
 * around WFI, so a level interrupt (the timer tick) is pending but not taken
 * at EL2 while it idles.  Injecting here, at a point the hypervisor owns, is
 * deterministic and does not depend on the guest's PSTATE.
 */
void gh_sched_inject_pending(void)
{
	int guard;

	for (guard = 0; guard < 8; guard++) {
		u32 intid = icc_hppir1();
		u64 elrsr;
		volatile u8 *g;
		u32 p, prio;
		int n;

		if (intid >= 1020u || intid < 16u)
			break;			/* nothing, or an SGI */
		elrsr = ich_elrsr();
		p = icc_iar1();
		if (p >= 1020u)
			break;
		for (n = 0; n < gh_lr_count && !(elrsr & (1ull << n)); n++)
			;
		if (n >= gh_lr_count) {
			icc_eoir1(p);
			break;
		}
		g = (volatile u8 *)(u64)(p >= 32u ? gh_gicd_base() :
		    gh_gicr_self());
		prio = g[(p >= 32u ? 0x400u : 0x10400u) + p] & 0xffu;
		ich_set_lr(n, (u64)p | ((u64)p << 32) | ((u64)prio << 48) |
		    (1ull << 60) | (1ull << 61) | (1ull << 62));
	}
	__asm__ volatile("isb");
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

static inline u64 ich_get_vmcr(void)
{
	u64 v;
	__asm__ volatile("mrs %0, s3_4_c12_c11_7" : "=r"(v));
	return v;
}

static u64 ich_get_lr(int n)
{
	u64 v = 0;

	switch (n) {
	case 0:  __asm__ volatile("mrs %0, s3_4_c12_c12_0" : "=r"(v)); break;
	case 1:  __asm__ volatile("mrs %0, s3_4_c12_c12_1" : "=r"(v)); break;
	case 2:  __asm__ volatile("mrs %0, s3_4_c12_c12_2" : "=r"(v)); break;
	case 3:  __asm__ volatile("mrs %0, s3_4_c12_c12_3" : "=r"(v)); break;
	case 4:  __asm__ volatile("mrs %0, s3_4_c12_c12_4" : "=r"(v)); break;
	case 5:  __asm__ volatile("mrs %0, s3_4_c12_c12_5" : "=r"(v)); break;
	case 6:  __asm__ volatile("mrs %0, s3_4_c12_c12_6" : "=r"(v)); break;
	case 7:  __asm__ volatile("mrs %0, s3_4_c12_c12_7" : "=r"(v)); break;
	case 8:  __asm__ volatile("mrs %0, s3_4_c12_c13_0" : "=r"(v)); break;
	case 9:  __asm__ volatile("mrs %0, s3_4_c12_c13_1" : "=r"(v)); break;
	case 10: __asm__ volatile("mrs %0, s3_4_c12_c13_2" : "=r"(v)); break;
	case 11: __asm__ volatile("mrs %0, s3_4_c12_c13_3" : "=r"(v)); break;
	case 12: __asm__ volatile("mrs %0, s3_4_c12_c13_4" : "=r"(v)); break;
	case 13: __asm__ volatile("mrs %0, s3_4_c12_c13_5" : "=r"(v)); break;
	case 14: __asm__ volatile("mrs %0, s3_4_c12_c13_6" : "=r"(v)); break;
	case 15: __asm__ volatile("mrs %0, s3_4_c12_c13_7" : "=r"(v)); break;
	}
	return v;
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
/*
 * Re-arm the preempt PPI.  It lives in the shared redistributor, so a guest's
 * GIC init can disable it; re-enabling it on every trap to EL2 keeps the
 * quantum from dying.  Cheap (three MMIO stores).
 */
void gh_quantum_rearm(void)
{
	volatile u8 *rg;
	volatile u32 *g32;
	u64 cval, now;

	if (gh_quantum_ms <= 0)
		return;
	rg = (volatile u8 *)gh_gicr_self();
	g32 = (volatile u32 *)gh_gicr_self();
	rg[0x10400 + GH_CNTHP_PPI] = 0;
	g32[0x10080 / 4] |= (1u << GH_CNTHP_PPI);
	g32[0x10100 / 4] = (1u << GH_CNTHP_PPI);
	/*
	 * If the timer already passed (its pending may have been cleared along
	 * with the enable), re-arm it so this guest's slice ends soon.
	 */
	__asm__ volatile("mrs %0, cnthp_cval_el2" : "=r"(cval));
	now = gh_rd_cntpct();
	if (cval == 0 || now >= cval)
		cntp_arm((u32)gh_quantum_ms);
}

void gh_sched_quantum_enter(void)
{
	volatile u8 *rg;
	volatile u32 *g32;

	/*
	 * The symmetric slice runs on one core only.  There the physical CPU
	 * interface is opened for EL2 (both groups), CNTHP is made deliverable
	 * whatever the guest's own masks are, and the slice is armed.  The
	 * per-guest virtual interface (XNU's ICH, the service's paravirtual
	 * one) is selected in gh_vcpu_load.  Other cores never arm anything:
	 * they run XNU natively.
	 */
	if (gh_quantum_ms <= 0)
		return;
	if (gh_core_index() != gh_sym_core())
		return;
	rg = (volatile u8 *)gh_gicr_self();
	g32 = (volatile u32 *)gh_gicr_self();

	rg[0x10400 + GH_CNTHP_PPI] = 0;			/* priority 0 */
	g32[0x10080 / 4] |= (1u << GH_CNTHP_PPI);	/* group 1 */
	g32[0x10100 / 4] = (1u << GH_CNTHP_PPI);	/* enable PPI 26 */
	__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"(0xffull)); /* PMR */
	__asm__ volatile("msr s3_0_c12_c12_6, %0" :: "r"(1ull));  /* IGRPEN0 */
	__asm__ volatile("msr s3_0_c12_c12_7, %0" :: "r"(1ull));  /* IGRPEN1 */
	__asm__ volatile("dsb sy\n\tisb" ::: "memory");
	hcr_or(HCR_IMO | HCR_FMO);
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
 * Lower-EL IRQ/FIQ, taken at EL2 with IMO/FMO=1.  Both interrupt groups are
 * virtualized: acknowledge the physical interrupt and move it into a list
 * register with the HW bit, so the guest's own ICC_IAR/EOI drive it and its
 * EOI deactivates the physical source.  Group 1 arrives on the IRQ vector,
 * Group 0 on the FIQ vector.  CNTHP (Group 1) ends a symmetric slice when one
 * is armed; with the cooperative model it never is.
 */
/* Put an interrupt we only acknowledged to inspect back into the pending
 * state, so XNU sees it when the core returns.  A level interrupt re-pends by
 * itself after its EOI; this is what makes an edge one (or an SGI) survive the
 * handoff. */
static void gh_irq_repend(u32 intid)
{
	if (intid < 32u)
		((volatile u32 *)gh_gicr_self())[0x200u / 4] = 1u << intid;
	else
		((volatile u32 *)(u64)GH_GICD_BASE)[(0x200u / 4) + intid / 32u] =
		    1u << (intid % 32u);
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * Move an already-acknowledged physical interrupt into a free list register
 * with the HW bit set, so the guest's ICC_IAR1 reads it and its EOI
 * deactivates the physical source.  Returns -1 when no LR is free.
 */
static int gh_inject_lr(u32 intid)
{
	u64 elrsr = ich_elrsr();
	volatile u8 *g;
	u32 prio;
	int n;

	for (n = 0; n < gh_lr_count && !(elrsr & (1ull << n)); n++)
		;
	if (n >= gh_lr_count)
		return -1;
	g = (volatile u8 *)(u64)(intid >= 32u ? gh_gicd_base() :
	    gh_gicr_self());
	prio = g[(intid >= 32u ? 0x400u : 0x10400u) + intid] & 0xffu;
	ich_set_lr(n, (u64)intid | ((u64)intid << 32) |
	    ((u64)prio << 48) | (1ull << 60) | (1ull << 61) | (1ull << 62));
	__asm__ volatile("isb");
	return 0;
}

static u64 gh_el2_irq_common(u64 *frame, int grp)
{
	u32 p;
	unsigned core = gh_core_index();

	/*
	 * Acknowledge first and decide from the acked number.  Reading
	 * ICC_HPPIR1_EL1 and then acking with ICC_IAR1_EL1 races with an
	 * interrupt that becomes pending in between: the two can name
	 * different INTIDs.  Acting on the stale one fed CNTHP to the
	 * paravirtual path, which both lost the quantum and disabled PPI 26.
	 */
	p = grp ? icc_iar1() : icc_iar0();
	if (p >= 1020u)
		return 0;

	/*
	 * The dedicated service core (no overcommit): every physical interrupt
	 * is the service's.  Mask the source and wake the guest through
	 * HCR_EL2.VI; the service's emulated distributor window is how it
	 * acknowledges.  There is no XNU on this core to switch to.
	 */
	if (!gh_overcommit && gh_svc_cores &&
	    gh_core_index() == gh_svc_core) {
		if (gh_pv_is_service(p))
			gh_pv_post(p);
		else
			gh_pv_silence(p);
		if (grp)
			icc_eoir1(p);
		else
			icc_eoir0(p);
		return 0;
	}

	if (grp && p == GH_CNTHP_PPI) {
		/* The lend quantum expired (or the service boot poll ticked). */
		icc_eoir1(p);
		cntp_disarm();
		if (gh_vc_cur[core] == GH_VC_SVC && !gh_xnu_booted) {
			/* Service-first: stay with it until it is really up. */
			if (!gh_handover_to_xnu()) {
				svc_timer_arm();
				return 0;
			}
		}
		gh_switch_next[core] = (gh_vc_cur[core] == GH_VC_SVC) ?
		    &gh_vc_xnu[core] : &gh_vc_svc;
		gh_vcpu_switch(frame);
		return 1;
	}

	/*
	 * Symmetric slice: XNU's interrupts are taken at EL2.  Move the
	 * physical interrupt into one of XNU's list registers; XNU's ICC_IAR1
	 * reads it from there and its EOI deactivates the physical source.
	 * With no free LR, put it back and let it re-fire.
	 */
	if (gh_quantum_ms > 0 && gh_xnu_booted &&
	    gh_vc_cur[core] == GH_VC_XNU) {
		if (gh_inject_lr(p) == 0)
			return 0;
		gh_irq_repend(p);
		if (grp)
			icc_eoir1(p);
		else
			icc_eoir0(p);
		return 0;
	}

	if (gh_xnu_booted && !gh_pv_is_service(p)) {
		/*
		 * XNU's interrupt, acknowledged only to find out whose it is.
		 * Put it back and end the lend: XNU takes it at EL1 as soon as
		 * the physical CPU interface is its again.
		 */
		gh_irq_repend(p);
		if (grp)
			icc_eoir1(p);
		else
			icc_eoir0(p);
		gh_switch_next[core] = &gh_vc_xnu[core];
		gh_vcpu_switch(frame);
		return 1;
	}

	/*
	 * The service's own (or, before XNU has booted, anything that is not
	 * CNTHP): mask the source so a level interrupt cannot storm while the
	 * guest handles it, deactivate it, and wake the guest with
	 * HCR_EL2.VI.  The guest's acknowledge unmasks it again.
	 */
	if (gh_pv_is_service(p))
		gh_pv_post(p);
	else
		gh_pv_silence(p);
	if (grp)
		icc_eoir1(p);
	else
		icc_eoir0(p);
	return 0;
}

u64 gh_el2_irq_c(u64 *frame)
{
	return gh_el2_irq_common(frame, 1);
}

u64 gh_el2_fiq_c(u64 *frame)
{
	return gh_el2_irq_common(frame, 0);
}

void gh_sched_init(u64 xnu_entry, u64 xnu_bootargs, u64 xnu_stack)
{
	struct gh_vcpu_ctx *x = &gh_vc_xnu[0];
	struct gh_vcpu_ctx *s = &gh_vc_svc;
	unsigned i;
	u64 cntkctl;

	__asm__ volatile("mrs %0, cntkctl_el1" : "=r"(cntkctl));

	/*
	 * The number of list registers the virtual CPU interface implements.
	 * Only the service runs on the virtual interface (XNU stays on the
	 * physical one), so there is nothing to enable here -- the interface is
	 * turned on when the service is loaded and off when XNU is loaded.
	 */
	/* EL2 uses the sysreg CPU interface and lets EL1 use it too. */
	__asm__ volatile("msr s3_4_c12_c9_5, %0" :: "r"(0x9ull));
	__asm__ volatile("isb");
	{
		u64 vtr;

		__asm__ volatile("mrs %0, s3_4_c12_c11_1" : "=r"(vtr));
		gh_lr_count = (int)((vtr & 0x1f) + 1);
		if (gh_lr_count < 1 || gh_lr_count > 16)
			gh_lr_count = 16;
		gh_loghex("ich listregs  : ", (u64)(vtr & 0x1f));
	}

	gh_memset(x, 0, sizeof(*x));
	x->elr = xnu_entry;
	x->spsr = 0x3c5;		/* EL1h, D|A|I|F */
	x->x[0] = xnu_bootargs;
	x->sp_el1 = xnu_stack;
	x->vttbr = gh_s2_vttbr;		/* VMID 0, as the secondaries use */
	/*
	 * XNU keeps the physical GIC.  Capture the CPU interface it inherits
	 * from the boot so the first switch back to XNU restores exactly what
	 * it had; the distributor/redistributor are never carried.
	 */
	icc_save(x);
	gicr_save(x);
	x->cntkctl_el1 = cntkctl;
	/* Open virtual PMR, groups 0/1, acknowledge-on-EOI. */
	x->ich_vmcr = (0xffull << 24) | (1ull << 9) | (1ull << 1) | (1ull << 0);

	gh_memset(s, 0, sizeof(*s));
	gicr_save(s);
	s->elr = gh_svc_entry;
	s->spsr = 0x3c5;
	s->x[0] = gh_svc_dtb;
	s->vttbr = gh_s2_vttbr_svc | (GH_SVC_VMID << 48);
	s->cntkctl_el1 = cntkctl;
	s->ich_vmcr = (0xffull << 24) | (1ull << 9) | (1ull << 1) | (1ull << 0);

	/* Every core starts as XNU; the service is only ever switched in. */
	for (i = 0; i < GH_MAX_CPUS; i++) {
		gh_vc_cur[i] = GH_VC_XNU;
		gh_switch_next[i] = 0;
	}
	gh_vc_cur[0] = gh_xnu_first ? GH_VC_XNU : GH_VC_SVC;
	/*
	 * Service-first: the boot core already owns the service context.  Set
	 * the lock to match so the first switch away releases it correctly and
	 * no secondary can take the service while boot is in progress.
	 */
	gh_svc_owner = gh_xnu_first ? -1 : 0;
	gh_xnu_booted = gh_xnu_first ? 1 : 0;
	/* XNU-first: XNU owns the cores from the start and the service is
	 * scheduled onto it at XNU's idle WFIs.  Service-first: the service
	 * runs alone until it is up, then hands the core to XNU. */
	gh_svc_ready = gh_xnu_first ? 1 : 0;
	gh_svc_wfis = 0;
	{
		u64 mmfr1;
		__asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
		gh_have_tcr2 = ((mmfr1 >> 40) & 0xf) != 0;	/* FEAT_HCX */
	}
	/*
	 * Trap only EL1 WFI (HCR_EL2.TWI): that is XNU's idle loop, the one
	 * safe point to lend a core to the service.  Do NOT set TWE -- XNU's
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
	gh_loghex("sched svc pin   : ", (u64)(u32)gh_svc_pin_core);
	/* Start with the first guest's tables; gh_vcpu_load re-asserts them. */
	__asm__ volatile("msr vttbr_el2, %0\n\tisb" ::
	    "r"(gh_xnu_first ? x->vttbr : s->vttbr));
}