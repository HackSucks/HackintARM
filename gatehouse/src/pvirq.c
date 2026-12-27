// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/pvirq.c - the service's paravirtual interrupt controller.
 *
 * XNU owns the physical GIC and runs with HCR_EL2.IMO/FMO clear, so its
 * interrupts go straight to EL1.  The service has no GIC driver at all: its
 * device tree carries a "lantern,irqchip" node instead, and gatehouse is the
 * only thing that ever touches the distributor on its behalf.
 *
 * When a core is lent to the service, gatehouse runs it with IMO/FMO set so
 * every physical interrupt is taken at EL2.  There it acknowledges, decides
 * whose the interrupt is from the acked INTID, and then:
 *
 *   - XNU's: put it back, leave it pending and end the lend, so XNU takes it
 *     at EL1 as soon as the core is back;
 *   - the service's: mask the source, record the number in the pending
 *     bitmap and raise HCR_EL2.VI.
 *
 * The guest reads the bitmap in its IRQ entry and writes the acknowledge
 * register when it has handled the interrupt; that clears the bit and
 * unmasks the source.  mask/unmask are the guest's own enable/disable.
 *
 * PPIs (16..31) are shared, per-core state: XNU's PMU and the two guests'
 * timers all live there.  A PPI is treated as the service's only when the
 * service has unmasked it, its enable bit is never cleared here (that would
 * take XNU's interrupt away), and the arch timer is masked through its own
 * CTL.IMASK instead of the distributor.
 */
#include "gh.h"

/* Pending and guest-mask bitmaps, one bit per INTID. */
static u32 pv_pending[GH_PV_WORDS];
static u32 pv_masked[GH_PV_WORDS];
static int pv_ready;

/* The service's SPIs, built once from its device tree. */
static u32 pv_list[GH_PV_WORDS * 32u];
static u32 pv_nlist;

/* The distributor configuration has been applied since XNU last owned it. */
static int pv_configured;

static inline int pv_test(const u32 *bm, u32 id)
{
	return (bm[id / 32u] >> (id % 32u)) & 1u;
}

static inline void pv_set(u32 *bm, u32 id)
{
	bm[id / 32u] |= 1u << (id % 32u);
}

static inline void pv_clr(u32 *bm, u32 id)
{
	bm[id / 32u] &= ~(1u << (id % 32u));
}

static int pv_any_pending(void)
{
	u32 i;

	for (i = 0; i < GH_PV_WORDS; i++)
		if (pv_pending[i])
			return 1;
	return 0;
}

/* A pending interrupt the guest has not masked: the one case VI must be up. */
static int pv_any_pending_unmasked(void)
{
	u32 i;

	for (i = 0; i < GH_PV_WORDS; i++)
		if (pv_pending[i] & ~pv_masked[i])
			return 1;
	return 0;
}

/*
 * HCR_EL2.VI injects a virtual IRQ at EL1.  With the physical interface
 * routed to EL2 and no virtual CPU interface (ICH_HCR_EL2.En == 0), this is
 * the whole delivery mechanism the service needs; the pending bitmap says
 * which interrupt it is.  The bit is level, so it must drop once the guest has
 * drained the bitmap, and must come back up when a lend starts with something
 * still pending (an XNU interrupt can have ended the previous lend before the
 * guest took it).
 */
static void pv_set_vi(int on)
{
	u64 hcr;

	if (!pv_ready)
		return;
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
	if (on)
		hcr |= 1ull << 7;
	else
		hcr &= ~(1ull << 7);
	__asm__ volatile("msr hcr_el2, %0\n\tisb" :: "r"(hcr));
}

/* Enable or disable one INTID in the physical distributor/redistributor. */
void gh_pv_phys_enable(u32 id, int on)
{
	if (id < 32u) {
		volatile u32 *r = (volatile u32 *)GH_PPI_BASE();

		r[(on ? GH_PPI_OFF(0x100u) : GH_PPI_OFF(0x180u)) / 4] =
		    1u << id;
	} else if (id < 1020u) {
		volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;

		d[(on ? 0x100u : 0x180u) / 4 + id / 32u] = 1u << (id % 32u);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static int pv_phys_enabled(u32 id)
{
	if (id < 32u)
		return (((volatile u32 *)GH_PPI_BASE())[GH_PPI_OFF(0x100u) / 4] >>
		    id) & 1u;
	return (((volatile u32 *)(u64)GH_GICD_BASE)[(0x100u / 4) + id / 32u] >>
	    (id % 32u)) & 1u;
}

/*
 * Mask or unmask the arch timer through its own control register.  Its PPI
 * enable bit is shared with XNU's timer on this core, so clearing it here
 * would stop XNU's timer too; IMASK is private to the guest whose CTL/CVAL
 * gatehouse swapped in.
 */
static void pv_timer_imask(u32 id, int on)
{
	u64 v;

	if (id == 27u) {				/* CNTV */
		__asm__ volatile("mrs %0, cntv_ctl_el0" : "=r"(v));
		v = on ? (v | 2u) : (v & ~2ull);
		__asm__ volatile("msr cntv_ctl_el0, %0\n\tisb" :: "r"(v));
	} else if (id == 30u) {				/* CNTP */
		__asm__ volatile("mrs %0, cntp_ctl_el0" : "=r"(v));
		v = on ? (v | 2u) : (v & ~2ull);
		__asm__ volatile("msr cntp_ctl_el0, %0\n\tisb" :: "r"(v));
	}
}

static void pv_mask_source(u32 id)
{
	if (id == 27u || id == 30u)
		pv_timer_imask(id, 1);
	else if (id >= 32u)
		gh_pv_phys_enable(id, 0);
	/* Other PPIs are shared: leave the source alone. */
}

static void pv_unmask_source(u32 id)
{
	if (id == 27u || id == 30u)
		pv_timer_imask(id, 0);
	else if (id >= 32u)
		gh_pv_phys_enable(id, 1);
}

/*
 * Is this INTID the service's?  SGIs are XNU's, CNTHP is gatehouse's quantum,
 * a PPI is the service's only once the service has unmasked it (the enable
 * bit alone is shared with XNU), and the SPIs come from the service's tree.
 */
int gh_pv_is_service(u32 intid)
{
	if (intid < 16u)
		return 0;
	if (intid == GH_CNTHP_PPI)
		return 0;
	if (intid < 32u)
		return !pv_test(pv_masked, intid);
	return gh_svgic_owns_intid(intid);
}

void gh_pv_post(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_mask_source(intid);
	pv_set(pv_pending, intid);
	if (!pv_test(pv_masked, intid))
		pv_set_vi(1);
}

/* Not the service's and no XNU yet: mask it and drop it. */
void gh_pv_silence(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_mask_source(intid);
}

/* The guest acknowledged through the "lantern,irqchip" window. */
static void pv_ack(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_clr(pv_pending, intid);
	if (!pv_test(pv_masked, intid))
		pv_unmask_source(intid);
	if (!pv_any_pending())
		pv_set_vi(0);
}

static void pv_mask(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_set(pv_masked, intid);
	pv_mask_source(intid);
	pv_clr(pv_pending, intid);
	if (!pv_any_pending())
		pv_set_vi(0);
}

static void pv_unmask(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_clr(pv_masked, intid);
	/*
	 * A PPI's enable bit is shared, but setting it only adds this core's
	 * use of an INTID the guest asked for; clearing is what would hurt
	 * XNU, and nothing here clears it.
	 */
	if (intid < 32u)
		gh_pv_phys_enable(intid, 1);
	pv_unmask_source(intid);
	if (pv_any_pending_unmasked())
		pv_set_vi(1);
}

int gh_pv_owns(u64 ipa)
{
	return ipa >= GH_PV_BASE && ipa < GH_PV_BASE + GH_PV_SIZE;
}

int gh_pv_mmio(u64 ipa, u32 size, int wr, u64 *val)
{
	u64 off = ipa - GH_PV_BASE;
	u32 id;

	if (size != 4u || (off & 3u))
		return 0;
	if (!wr) {
		if (off < (u64)GH_PV_WORDS * 4u)
			*val = pv_pending[off / 4u];
		else
			*val = 0;
		return 1;
	}

	id = (u32)*val;
	switch (off) {
	case GH_PV_ACK:
		pv_ack(id);
		break;
	case GH_PV_MASK:
		pv_mask(id);
		break;
	case GH_PV_UNMASK:
		pv_unmask(id);
		break;
	default:
		break;
	}
	return 1;
}

/*
 * GICC_CTLR value for the current security view.  With the Security
 * Extensions active Gatehouse runs Non-secure at EL2; the NS bank exposes
 * only EnableGrp1 at bit 0 (AckCtl/FIQEn are Secure-only).  Without them
 * (QEMU's default GICv2) EnableGrp0|EnableGrp1|AckCtl is needed.
 */
u32 gh_gicv2_gicc_ctlr(void)
{
#if GH_GIC_VERSION >= 3
	return 0;
#else
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;

	return (d[1] & (1u << 10)) ? 1u : 7u;	/* GICD_TYPER.SecurityExtn */
#endif
}

/*
 * Open the physical CPU interface for a guest that runs on the paravirtual
 * controller (the service): PMR open, both groups enabled.  Reached from
 * el2.S before the service is entered on its dedicated core.
 *
 * A GICv3 uses the ICC_* system registers; a GICv2 has only the banked,
 * memory-mapped GICC, and the ICC_* registers are UNDEFINED there, so the two
 * families are written differently.  This mirrors the service branch of
 * gh_vcpu_load().
 */
void gh_svc_gic_open(void)
{
#if GH_GIC_VERSION >= 3
	__asm__ volatile("msr s3_0_c4_c6_0, %0" :: "r"(0xffull)); /* PMR */
	__asm__ volatile("msr s3_0_c12_c12_6, %0" :: "r"(1ull));  /* IGRPEN0 */
	__asm__ volatile("msr s3_0_c12_c12_7, %0" :: "r"(1ull));  /* IGRPEN1 */
#else
	volatile u32 *g = (volatile u32 *)(u64)GH_GICC_BASE;

	g[0x0004 / 4] = 0xffu;	/* GICC_PMR */
	g[0x0008 / 4] = 0u;	/* GICC_BPR */
	/* Open the CPU interface for the current security view.  On a
	 * Non-secure GICv2 only EnableGrp1 is writable; without security
	 * extensions Gatehouse also enables Group 0 and AckCtl, which QEMU's
	 * no-security GICv2 needs for its EL2 IRQ handler. */
	g[0x0000 / 4] = gh_gicv2_gicc_ctlr();	/* GICC_CTLR */
#endif
	__asm__ volatile("dsb sy\n\tisb" ::: "memory");
}

/*
 * Start a lend.  The distributor belongs to XNU, so its configuration and
 * enables for the service's SPIs are only (re)written when XNU has owned the
 * GIC since the last time (its boot initialises everything).  After that the
 * per-lend work is a handful of enable checks, keeping the lend cheap.
 */
void gh_pv_lend_enter(void)
{
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
	u32 i;

	/*
	 * The service's SPIs are Group 1.  XNU enables Group 1 for itself, but
	 * a fresh guest's distributor is not guaranteed to have it on when the
	 * service is lent a core during early boot.  A GICv2 has a separate
	 * Group 0 enable bit too, so set both; no Group 0 source is enabled.
	 */
#if GH_GIC_VERSION >= 3
	if (!(d[0] & 1u))
		d[0] |= 1u;
#else
	if ((d[0] & 3u) != 3u)
		d[0] |= 3u;
#endif

	if (!pv_configured) {
		for (i = 0; i < pv_nlist; i++)
			gh_svgic_configure(pv_list[i]);
		for (i = 27u; i <= 30u; i++)
			gh_svgic_configure(i);
		pv_configured = 1;
	}

	for (i = 0; i < pv_nlist; i++) {
		u32 id = pv_list[i];
		int want = !pv_test(pv_masked, id);

		/*
		 * The service may be running on any core, so its physical
		 * interrupts have to follow it: route each SPI to the core
		 * holding the lend, every lend.  A distributor-level IROUTER
		 * write is enough for a level-triggered device line.
		 */
		gh_svgic_route_self(id);
		if (want != pv_phys_enabled(id))
			gh_pv_phys_enable(id, want);
	}

	/*
	 * A service interrupt can be posted and then stranded when an XNU
	 * interrupt ends the lend before the guest takes it.  Its bit is still
	 * set, so the lend must start with VI up or the service waits forever.
	 */
	if (pv_any_pending_unmasked())
		pv_set_vi(1);
}

void gh_pv_lend_leave(void)
{
	u32 i;

	pv_set_vi(0);
	/* PPIs are shared and stay enabled; only the service's SPIs go away. */
	for (i = 0; i < pv_nlist; i++)
		if (pv_phys_enabled(pv_list[i]))
			gh_pv_phys_enable(pv_list[i], 0);
}

/* XNU is about to own the GIC again; its init may rewrite the distributor. */
void gh_pv_forget_config(void)
{
	pv_configured = 0;
}

void gh_pv_init(void)
{
	u32 i;

	for (i = 0; i < GH_PV_WORDS; i++) {
		pv_pending[i] = 0;
		/*
		 * Everything starts masked.  The guest unmasks an INTID when
		 * it starts that interrupt (request_irq / enable_percpu_irq);
		 * only then is it the service's, and only then is a source
		 * enabled.  A source the guest has not asked for must stay
		 * quiet, or gatehouse could post an interrupt the guest has no
		 * handler for and whose bit could never be cleared.
		 */
		pv_masked[i] = 0xffffffffu;
	}

	pv_nlist = 0;
	for (i = 32u; i < GH_PV_WORDS * 32u; i++)
		if (gh_svgic_owns_intid(i))
			pv_list[pv_nlist++] = i;

	pv_configured = 0;
	pv_ready = 1;
	gh_loghex("pvirq: service INTIDs ", pv_nlist);
}