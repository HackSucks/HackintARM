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
 * When core 0 is lent to the service, gatehouse sets IMO/FMO so every
 * physical interrupt is taken at EL2.  There it decides, from ICC_HPPIR1_EL1:
 *
 *   - the interrupt is XNU's: leave it pending and end the lend, so XNU gets
 *     it at EL1 as soon as the core is back;
 *   - the interrupt is the service's: acknowledge it, disable its source so a
 *     level interrupt cannot storm, record its number in the pending bitmap
 *     and raise HCR_EL2.VI.
 *
 * The guest reads the bitmap in its IRQ entry and, when it has handled the
 * interrupt, writes the acknowledge register; that clears the bit and
 * re-enables the physical source.  mask/unmask are the guest's own
 * enable/disable, and map to the distributor's enable bits.
 */
#include "gh.h"

/* Pending and guest-mask bitmaps, one bit per INTID. */
static u32 pv_pending[GH_PV_WORDS];
static u32 pv_masked[GH_PV_WORDS];
static int pv_ready;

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

/*
 * HCR_EL2.VI injects a virtual IRQ at EL1.  With the physical interface routed
 * to EL2 and no virtual CPU interface (ICH_HCR_EL2.En == 0), this is the whole
 * delivery mechanism the service needs; the pending bitmap says which
 * interrupt it is.  The bit is level, so it must drop once the guest has
 * drained the bitmap or the guest would take the IRQ forever.
 */
static void pv_set_vi(int on)
{
	u64 hcr;

	if (!pv_ready)
		return;
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
	if (on)
		hcr |= 1ull << 7;		/* VI */
	else
		hcr &= ~(1ull << 7);
	__asm__ volatile("msr hcr_el2, %0\n\tisb" :: "r"(hcr));
}

/* Enable or disable one INTID in the physical distributor/redistributor. */
void gh_pv_phys_enable(u32 id, int on)
{
	if (id < 32u) {
		volatile u32 *r = (volatile u32 *)(u64)GH_GICR0_BASE;

		r[(on ? 0x10100u : 0x10180u) / 4] = 1u << id;
	} else if (id < 1020u) {
		volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;

		d[(on ? 0x100u : 0x180u) / 4 + id / 32u] = 1u << (id % 32u);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * Is this INTID one the service may receive?  Its own SPIs come from its
 * device tree (the software distributor already parsed them), and the arch
 * timer's PPIs are the service's too.  Everything else belongs to XNU.
 */
int gh_pv_is_service(u32 intid)
{
	/*
	 * The core's PPIs belong to whoever is running: only the two guests'
	 * timers and the PMU use them, and the timer registers are swapped
	 * with the guest contexts.  The one exception is CNTHP, which is
	 * gatehouse's own lend quantum.
	 */
	if (intid >= 16u && intid <= 31u)
		return intid != GH_CNTHP_PPI;
	return gh_svgic_owns_intid(intid);
}

/*
 * The caller has already acknowledged the physical interrupt.  Disable the
 * source (so a level interrupt waits for the guest), remember it, and wake the
 * guest with a virtual IRQ.
 */
void gh_pv_post(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	gh_pv_phys_enable(intid, 0);
	pv_set(pv_pending, intid);
	if (!pv_test(pv_masked, intid))
		pv_set_vi(1);
}

/* The guest acknowledged through the "lantern,irqchip" window. */
static void pv_ack(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_clr(pv_pending, intid);
	if (!pv_test(pv_masked, intid))
		gh_pv_phys_enable(intid, 1);
	if (!pv_any_pending())
		pv_set_vi(0);
}

static void pv_mask(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_set(pv_masked, intid);
	gh_pv_phys_enable(intid, 0);
	pv_clr(pv_pending, intid);
	if (!pv_any_pending())
		pv_set_vi(0);
}

static void pv_unmask(u32 intid)
{
	if (intid >= GH_PV_WORDS * 32u)
		return;
	pv_clr(pv_masked, intid);
	gh_pv_phys_enable(intid, 1);
	if (pv_any_pending())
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
 * Start a lend: the distributor is XNU's, so a guest that reset it may have
 * cleared the configuration and enables the service needs.  Re-assert the
 * service's INTIDs, then let the guest wake on its own interrupts.
 */
void gh_pv_lend_enter(void)
{
	u32 i;

	pv_set_vi(0);
	for (i = 0; i < GH_PV_WORDS * 32u; i++) {
		if (!gh_pv_is_service(i))
			continue;
		gh_svgic_configure(i);
		if (!pv_test(pv_masked, i))
			gh_pv_phys_enable(i, 1);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

void gh_pv_lend_leave(void)
{
	pv_set_vi(0);
}

void gh_pv_init(void)
{
	u32 i;

	for (i = 0; i < GH_PV_WORDS; i++) {
		pv_pending[i] = 0;
		/*
		 * Everything starts masked.  The guest unmasks an INTID when
		 * it starts that interrupt (request_irq / enable_percpu_irq);
		 * only then is the physical source enabled.  A source the
		 * guest has not asked for must stay quiet, or gatehouse would
		 * post an interrupt the guest has no handler for and the
		 * pending bit could never be cleared.
		 */
		pv_masked[i] = 0xffffffffu;
	}
	pv_ready = 1;
	gh_log("pvirq: ready\n");
}

/* Called from the EL2 IRQ path for a service interrupt it just masked. */
void gh_pv_service_irq(u32 intid)
{
	gh_pv_post(intid);
}

