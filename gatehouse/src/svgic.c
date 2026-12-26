// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/svgic.c - a software GIC distributor for the co-located
 * service, modelled on KVM's vgic-v3.
 *
 * XNU owns the physical GIC: its distributor, redistributor and CPU interface
 * are never carried across a switch.  The service instead sees a *software*
 * distributor (its GICD/GICR accesses trap here and are emulated), and only
 * its own SPIs are mirrored into the physical distributor so its real virtio
 * devices can raise interrupts.  Those physical interrupts are then moved into
 * list registers by the EL2 IRQ path, which is the guest's virtual CPU
 * interface.
 *
 * The service's INTIDs come from its device tree (`interrupts` cells, type 0 =
 * SPI, GIC INTID = number + 32).  Only those INTIDs are ever written into the
 * physical distributor; everything else the service writes stays in the
 * shadow, so XNU's configuration cannot be clobbered.
 */
#include "gh.h"

#define GICD_SIZE       0x10000ull
#define GICR_SIZE       0x20000ull
#define GICR_SGI_OFF    0x10000ull

/*
 * Shadow state.  Only the registers the service's Linux actually uses are
 * modelled; anything else reads as zero and ignores writes.
 */
static u32 sv_ctlr;
static u32 sv_igroupr[GH_PV_WORDS];
static u32 sv_isen[GH_PV_WORDS];
static u32 sv_ispend[GH_PV_WORDS];
static u32 sv_isact[GH_PV_WORDS];
static u8  sv_ipri[1024];
static u32 sv_icfgr[64];
#if GH_GIC_VERSION >= 3
static u64 sv_irouter[1024];
#else
static u32 sv_itarget[256];	/* GICv2 GICD_ITARGETSR, one byte per SPI */
#endif
static u32 sv_igrpmodr[GH_PV_WORDS];

/* Core 0 redistributor shadow (PPIs/SGIs).  A GICv2 has no redistributor. */
#if GH_GIC_VERSION >= 3
static u32 sv_gicr_ctlr;
static u32 sv_gicr_waker;
static u32 sv_gicr_igroupr0;
static u32 sv_gicr_isen0;
static u32 sv_gicr_ispend0;
static u32 sv_gicr_isact0;
static u8  sv_gicr_ipri[32];
static u32 sv_gicr_icfgr[8];
#endif

/* The service's own SPI INTIDs (bit per INTID, 0..1023). */
static u32 sv_own[GH_PV_WORDS];
/* XNU's SPI enables, saved when the service is lent the core. */
static u32 xnu_isen[GH_PV_WORDS];
static int sv_ok;

#define SV_TIMER_PPI 27

/* The service and XNU share the arch-timer PPI; make sure the physical
 * redistributor has it enabled and Group 1 whichever guest programmed it. */
static void svgic_timer_on(void)
{
	volatile u32 *g = (volatile u32 *)GH_PPI_BASE();
	int i;

#if GH_GIC_VERSION >= 3
	/* Wake the redistributor: a sleeping one forwards no PPIs at all. */
	g[0x0014 / 4] &= ~(1u << 1);			/* ProcessorSleep=0 */
	__asm__ volatile("dsb sy" ::: "memory");
	for (i = 0; i < 1000 && (g[0x0014 / 4] & (1u << 2)); i++)
		;
#else
	/* GICv2 has no redistributor to wake; the banked GICD words are live. */
	(void)i;
#endif

	/* Enable every arch-timer PPI (26 hyp, 27 virt, 28 phys, 29/30
	 * secure): Linux may pick the virtual or the physical timer, and both
	 * names resolve to the same per-core PPIs. */
	u32 m = (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29) |
	    (1u << 30);

	g[GH_PPI_OFF(0x080) / 4] |= m;			/* group 1 */
	/* Priority must be below the CPU interface PMR or the interrupt is
	 * never signalled -- the GIC reset value (0xff) is masked.  The
	 * enable bits are the paravirtual driver's to set (see pvirq.c): the
	 * guest unmasks an INTID when it is ready to receive it. */
	for (i = 26; i <= 30; i++)
		((volatile u8 *)g)[GH_PPI_OFF(0x400) + i] = 0x20;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void svgic_phys_cfg(u32 id);

int gh_svgic_owns_intid(u32 id)
{
	return id < GH_PV_WORDS * 32u &&
	    (sv_own[id / 32u] & (1u << (id % 32u))) != 0;
}

/* Apply one of the service's INTIDs to the physical distributor afresh.  The
 * service's paravirtual driver does not go through this code (it never
 * programs the GIC), so this is how a lend re-asserts the service's
 * configuration after XNU has owned the distributor. */
void gh_svgic_configure(u32 id)
{
	if (!sv_ok)
		return;
	if (id < 32u) {
		volatile u32 *g = (volatile u32 *)GH_PPI_BASE();

		g[GH_PPI_OFF(0x080) / 4] |= 1u << id;		/* group 1 */
		((volatile u8 *)g)[GH_PPI_OFF(0x400) + id] = 0x20;
	} else if (gh_svgic_owns_intid(id)) {
		/* The service's SPIs are Group 1, so they arrive on the IRQ
		 * vector and become plain vIRQs in the guest. */
		sv_igroupr[id / 32u] |= 1u << (id % 32u);
		svgic_phys_cfg(id);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

static u32 be32(const u8 *p)
{
	return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
	       ((u32)p[2] << 8) | (u32)p[3];
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* Walk the service's flattened device tree and collect its SPI INTIDs. */
static void svgic_parse_dtb(const u8 *dtb, u64 size)
{
	u32 off_struct, off_strings;
	const u8 *p, *end;
	int n = 0;

	if (size < 40 || be32(dtb) != 0xd00dfeedu)
		return;
	off_struct = be32(dtb + 8);
	off_strings = be32(dtb + 12);
	if (off_struct >= size || off_strings >= size)
		return;
	p = dtb + off_struct;
	end = dtb + size;

	while (p + 4 <= end) {
		u32 tok = be32(p);

		p += 4;
		if (tok == 1) {			/* FDT_BEGIN_NODE */
			while (p < end && *p)
				p++;
			p++;
			/* Node names are padded to a 4-byte boundary. */
			p = (const u8 *)(((u64)p + 3u) & ~3ull);
		} else if (tok == 3) {		/* FDT_PROP */
			u32 len, nameoff;
			const char *name;

			if (p + 8 > end)
				break;
			len = be32(p);
			nameoff = be32(p + 4);
			p += 8;
			if (p + len > end ||
			    (u64)off_strings + nameoff >= size)
				break;
			name = (const char *)(dtb + off_strings + nameoff);
			if (streq(name, "interrupts")) {
				u32 i;

				for (i = 0; i + 12 <= len; i += 12) {
					u32 type = be32(p + i);
					u32 num = be32(p + i + 4);
					u32 intid;

					if (type != 0)	/* not an SPI */
						continue;
					intid = num + 32;
					if (intid < GH_PV_WORDS * 32u) {
						sv_own[intid / 32] |=
						    1u << (intid % 32);
						n++;
					}
				}
			}
			p += (len + 3u) & ~3u;
		} else if (tok == 2 || tok == 4) {	/* END_NODE, NOP */
			;
		} else {
			break;			/* FDT_END or garbage */
		}
	}
	gh_loghex("svgic: service SPIs ", (u64)n);
}

void gh_svgic_init(const void *dtb, u64 size)
{
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;

	svgic_parse_dtb((const u8 *)dtb, size);

	/*
	 * The service boots first, before XNU programs the distributor, so
	 * make sure Group 1 is enabled physically for its early interrupts.
	 * XNU's own GIC init will rewrite this later; it is never carried
	 * across a switch.
	 */
	#if GH_GIC_VERSION >= 3
	sv_ctlr = d[0x0000 / 4] | 1u;		/* ARE/DS + EnableGrp1 */
#else
	sv_ctlr = d[0x0000 / 4] | 3u;		/* EnableGrp0 + EnableGrp1 */
#endif
	d[0x0000 / 4] = sv_ctlr;
	gh_svgic_yield_ready();
	svgic_timer_on();
	sv_ok = 1;
}

int gh_svgic_owns(u64 ipa)
{
	int owns = (ipa >= GH_GICD_BASE && ipa < GH_GICD_BASE + GICD_SIZE);

#if GH_GIC_VERSION >= 3
	owns = owns || (ipa >= GH_GICR0_BASE && ipa < GH_GICR0_BASE + GICR_SIZE);
#endif
	return owns;
}

/* One shadow register word, read-modify-write for sub-word accesses. */
static u64 svgic_word(volatile u32 *reg, u32 byte, u32 size, int wr, u64 val)
{
	u32 mask = (size >= 4) ? 0xffffffffu : ((1u << (size * 8)) - 1u) <<
	    (byte * 8);
	u32 v = *reg;

	if (wr) {
		v = (v & ~mask) | (((u32)val << (byte * 8)) & mask);
		*reg = v;
	} else {
		v = (v >> (byte * 8)) & (mask >> (byte * 8));
	}
	return v;
}

/* Apply one service INTID's configuration to the physical distributor. */
static void svgic_phys_cfg(u32 id)
{
	volatile u8 *db = (volatile u8 *)(u64)GH_GICD_BASE;
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
	u32 w = id / 32, bit = 1u << (id % 32);
	volatile u32 *cfgr;
	u32 sh, v;

	/* priority (byte) */
	db[0x400 + id] = sv_ipri[id];
	/* group: only this INTID's bit */
	d[(0x080 + 4 * w) / 4] = (d[(0x080 + 4 * w) / 4] & ~bit) |
	    (sv_igroupr[w] & bit);
	/* security group modifier */
#if GH_GIC_VERSION >= 3
	d[(0x0d00 + 4 * w) / 4] = (d[(0x0d00 + 4 * w) / 4] & ~bit) |
	    (sv_igrpmodr[w] & bit);
#endif
	/* trigger: two bits per INTID */
	cfgr = &d[(0x0c00 + 4 * (id / 16)) / 4];
	sh = (id % 16) * 2;
	v = *cfgr;
	v = (v & ~(3u << sh)) | (sv_icfgr[id / 16] & (3u << sh));
	*cfgr = v;
	/*
	 * Routing (SPIs only).  The service is one uniprocessor guest that may
	 * be lent any core, so its device interrupts must follow it: always
	 * target the core applying this configuration.  sv_irouter keeps what
	 * the guest wrote for read-back.
	 */
	if (id >= 32) {
#if GH_GIC_VERSION >= 3
		((volatile u64 *)(u64)GH_GICD_BASE)[(0x6000 / 8) + (id - 32)] =
		    (u64)gh_core_mpidr_self();
#else
		/*
		 * GICv2 targets an SPI with ITARGETSR, one byte per SPI
		 * holding a CPU bitmask.  The service is one vCPU and may be
		 * lent any core, so point the line at the core applying it.
		 */
		((volatile u8 *)(u64)GH_GICD_BASE)[0x800 + id] =
		    (u8)(1u << gh_core_index());
#endif
	}
}

void gh_svgic_route_self(u32 id)
{
	if (id < 32u || id >= 1020u)
		return;
#if GH_GIC_VERSION >= 3
	((volatile u64 *)(u64)GH_GICD_BASE)[(0x6000 / 8) + (id - 32)] =
	    (u64)gh_core_mpidr_self();
#else
	((volatile u8 *)(u64)GH_GICD_BASE)[0x800 + id] =
	    (u8)(1u << gh_core_index());
#endif
}

int gh_svgic_mmio(u64 ipa, u32 size, int wr, u64 *val)
{
	volatile u8 *db = (volatile u8 *)(u64)GH_GICD_BASE;
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
	u64 off, base;
	u32 byte, id;

	if (!sv_ok)
		return 0;
	if (ipa >= GH_GICD_BASE && ipa < GH_GICD_BASE + GICD_SIZE) {
		base = GH_GICD_BASE;
		off = ipa - base;
#if GH_GIC_VERSION >= 3
	} else if (ipa >= GH_GICR0_BASE && ipa < GH_GICR0_BASE + GICR_SIZE) {
		base = GH_GICR0_BASE;
		off = ipa - base;
#endif
	} else {
		return 0;
	}

#if GH_GIC_VERSION >= 3
	if (base == GH_GICR0_BASE) {
		/* ---- redistributor (core 0): shadow only ---- */
		if (off >= GICR_SGI_OFF) {
			u64 s = off - GICR_SGI_OFF;

			if (s < 0x80) {			/* IGROUPR0 */
				*val = svgic_word(&sv_gicr_igroupr0, s & 3,
				    size, wr, *val);
				if (wr)
					((volatile u32 *)(u64)GH_GICR0_BASE)
					    [0x10080 / 4] = sv_gicr_igroupr0;
				return 1;
			}
			if (s >= 0x100 && s < 0x180) {	/* ISENABLER0 */
				*val = svgic_word(&sv_gicr_isen0,
				    (s - 0x100) & 3, size, wr, *val);
				if (wr) {
					((volatile u32 *)(u64)GH_GICR0_BASE)
					    [0x10100 / 4] = sv_gicr_isen0;
					svgic_timer_on();
				}
				return 1;
			}
			if (s >= 0x180 && s < 0x200) {	/* ICENABLER0 */
				if (wr) {
					u32 m = (u32)(((*val) & 0xffffffffu) <<
					    (((s - 0x180) & 3) * 8));
					sv_gicr_isen0 &= ~m;
					((volatile u32 *)(u64)GH_GICR0_BASE)
					    [0x10180 / 4] = m;
				}
				*val = 0;
				return 1;
			}
			if (s >= 0x200 && s < 0x280) {	/* ISPENDR0 */
				*val = svgic_word(&sv_gicr_ispend0,
				    (s - 0x200) & 3, size, wr, *val);
				return 1;
			}
			if (s >= 0x280 && s < 0x300) {	/* ICPENDR0 */
				if (wr)
					sv_gicr_ispend0 &= ~((u32)*val);
				return 1;
			}
			if (s >= 0x300 && s < 0x380) {	/* ISACTIVER0 */
				*val = svgic_word(&sv_gicr_isact0,
				    (s - 0x300) & 3, size, wr, *val);
				return 1;
			}
			if (s >= 0x380 && s < 0x400) {	/* ICACTIVER0 */
				if (wr)
					sv_gicr_isact0 &= ~((u32)*val);
				return 1;
			}
			if (s >= 0x400 && s < 0x420) {	/* IPRIORITYR0 */
				u32 b = (u32)(s - 0x400);
				u32 i;

				if (wr) {
					for (i = 0; i < size; i++) {
						sv_gicr_ipri[b + i] =
						    (u8)(*val >> (8 * i));
						((volatile u8 *)
						    (u64)GH_GICR0_BASE)
						    [0x10400 + b + i] =
						    sv_gicr_ipri[b + i];
					}
					return 1;
				}
				{
					u64 v = 0;
					for (i = 0; i < size; i++)
						v |= (u64)sv_gicr_ipri[b + i]
						    << (8 * i);
					*val = v;
				}
				return 1;
			}
			if (s >= 0xc00 && s < 0xc20) {	/* ICFGR0/1 */
				u32 idx = (u32)(s - 0xc00) / 4;

				*val = svgic_word(&sv_gicr_icfgr[idx],
				    (u32)(s & 3), size, wr, *val);
				return 1;
			}
		}
		if (off == 0x0000) {			/* GICR_CTLR */
			*val = svgic_word(&sv_gicr_ctlr, 0, size, wr, *val);
			return 1;
		}
		if (off == 0x0014) {			/* GICR_WAKER */
			if (wr)
				sv_gicr_waker = (u32)*val;
			/* ChildrenAsleep=0: the core is awake. */
			*val = sv_gicr_waker & ~4u;
			return 1;
		}
		if (off == 0x0004) {			/* GICR_IIDR */
			*val = ((volatile u32 *)(u64)GH_GICR0_BASE)[1];
			return 1;
		}
		if (off == 0xffe8) {			/* GICR_PIDR2 */
			*val = ((volatile u32 *)(u64)GH_GICR0_BASE)[0xffe8 / 4];
			return 1;
		}
		if (off == 0x0008 || off == 0x000c) {	/* GICR_TYPER */
			u64 t = *(volatile u64 *)(u64)(GH_GICR0_BASE + 0x0008);

			t |= 1ull << 4;		/* Last: one redistributor */
			if (size == 8)
				*val = t;
			else if (off == 0x0008)
				*val = (u32)t;
			else
				*val = (u32)(t >> 32);
			return 1;
		}
		*val = 0;
		return 1;
	}
#endif /* GH_GIC_VERSION >= 3 */

#if GH_GIC_VERSION < 3
	(void)base;		/* GICv2 has no redistributor to dispatch to */
#endif

	/* ---- distributor (SPIs) ---- */
	if (off == 0x0004 || off == 0x0008 || off == 0xffe8) {
		*val = d[off / 4];		/* TYPER / IIDR / PIDR2 */
		return 1;
	}
	if (off == 0x0000) {			/* CTLR */
		if (wr) {
			sv_ctlr = (u32)*val;
			/* Before XNU takes over, the physical group must be
			 * enabled for the service's own early interrupts. */
			if (!gh_xnu_booted)
				d[0] = sv_ctlr;
		}
		*val = sv_ctlr;
		return 1;
	}

	byte = (u32)(off & 3);
	if (off >= 0x0080 && off < 0x0100) {		/* IGROUPR */
		u32 nw = (u32)((off - 0x0080) >> 2);

		if (wr) {
			u32 newv = (u32)(sv_igroupr[nw] &
			    ~(0xffffffffu << (byte * 8)));
			newv |= ((u32)*val << (byte * 8)) &
			    (0xffffffffu << (byte * 8));
			sv_igroupr[nw] = newv;
			/* mirror only the service's own bits */
			d[(0x080 + 4 * nw) / 4] =
			    (d[(0x080 + 4 * nw) / 4] & ~sv_own[nw]) |
			    (sv_igroupr[nw] & sv_own[nw]);
		} else {
			*val = (sv_igroupr[nw] >> (byte * 8)) &
			    ((size >= 4) ? 0xffffffffu :
			     ((1u << (size * 8)) - 1u));
		}
		return 1;
	}
	if (off >= 0x0100 && off < 0x0180) {		/* ISENABLER */
		u32 nw = (u32)((off - 0x0100) >> 2);

		if (wr) {
			u32 m = (u32)((*val & 0xffffffffu) << (byte * 8));
			sv_isen[nw] |= m;
			{
				u32 own = sv_own[nw];
				u32 en = m & own;
				if (en)
					d[(0x0100 + 4 * nw) / 4] = en;
			}
		} else {
			*val = sv_isen[nw] >> (byte * 8);
		}
		return 1;
	}
	if (off >= 0x0180 && off < 0x0200) {		/* ICENABLER */
		u32 nw = (u32)((off - 0x0180) >> 2);

		if (wr) {
			u32 m = (u32)((*val & 0xffffffffu) << (byte * 8));
			sv_isen[nw] &= ~m;
			d[(0x0180 + 4 * nw) / 4] = m & sv_own[nw];
		}
		*val = 0;
		return 1;
	}
	if (off >= 0x0200 && off < 0x0280) {		/* ISPENDR */
		u32 nw = (u32)((off - 0x0200) >> 2);

		if (wr) {
			u32 m = (u32)((*val & 0xffffffffu) << (byte * 8));
			sv_ispend[nw] |= m;
			/* a software-set SPI must actually fire */
			d[(0x0200 + 4 * nw) / 4] = m & sv_own[nw];
		} else {
			*val = (sv_ispend[nw] | d[(0x0200 + 4 * nw) / 4]) >>
			    (byte * 8);
		}
		return 1;
	}
	if (off >= 0x0280 && off < 0x0300) {		/* ICPENDR */
		u32 nw = (u32)((off - 0x0280) >> 2);

		if (wr) {
			u32 m = (u32)((*val & 0xffffffffu) << (byte * 8));
			sv_ispend[nw] &= ~m;
			d[(0x0280 + 4 * nw) / 4] = m & sv_own[nw];
		}
		*val = 0;
		return 1;
	}
	if (off >= 0x0300 && off < 0x0380) {		/* ISACTIVER */
		u32 nw = (u32)((off - 0x0300) >> 2);

		*val = svgic_word(&sv_isact[nw], byte, size, wr, *val);
		return 1;
	}
	if (off >= 0x0380 && off < 0x0400) {		/* ICACTIVER */
		u32 nw = (u32)((off - 0x0380) >> 2);

		if (wr)
			sv_isact[nw] &= ~((u32)*val);
		*val = 0;
		return 1;
	}
	if (off >= 0x0400 && off < 0x0800) {		/* IPRIORITYR */
		u32 b = (u32)(off - 0x400);
		u32 i;

		if (wr) {
			for (i = 0; i < size; i++) {
				id = b + i;
				sv_ipri[id] = (u8)(*val >> (8 * i));
				if (id < GH_PV_WORDS * 32u &&
				    (sv_own[id / 32] & (1u << (id % 32))))
					db[0x400 + id] = sv_ipri[id];
			}
			return 1;
		}
		{
			u64 v = 0;
			for (i = 0; i < size; i++)
				v |= (u64)sv_ipri[b + i] << (8 * i);
			*val = v;
		}
		return 1;
	}
	if (off >= 0x0c00 && off < 0x0d00) {		/* ICFGR */
		u32 idx = (u32)((off - 0x0c00) >> 2);

		if (wr) {
			u32 v = svgic_word(&sv_icfgr[idx], (u32)(off & 3),
			    size, wr, *val);
			(void)v;
			/* mirror the two-bit fields for the own INTIDs */
			{
				u32 lo = idx * 16, k;
				volatile u32 *cf = &d[(0x0c00 + 4 * idx) / 4];

				for (k = 0; k < 16; k++) {
					u32 i2 = lo + k;

					if (i2 < GH_PV_WORDS * 32u &&
					    (sv_own[i2 / 32] &
					     (1u << (i2 % 32)))) {
						u32 sh = k * 2;
						*cf = (*cf & ~(3u << sh)) |
						    (sv_icfgr[idx] & (3u << sh));
					}
				}
			}
		} else {
			*val = svgic_word(&sv_icfgr[idx], (u32)(off & 3),
			    size, 0, 0);
		}
		return 1;
	}
	if (off >= 0x0d00 && off < 0x0d80) {		/* IGRPMODR */
		u32 nw = (u32)((off - 0x0d00) >> 2);

		if (wr) {
			sv_igrpmodr[nw] = (u32)*val;
#if GH_GIC_VERSION >= 3
			d[(0x0d00 + 4 * nw) / 4] =
			    (d[(0x0d00 + 4 * nw) / 4] & ~sv_own[nw]) |
			    (sv_igrpmodr[nw] & sv_own[nw]);
#endif
		}
		*val = 0;
		return 1;
	}
	#if GH_GIC_VERSION >= 3
	if (off >= 0x6000 && off < 0x8000) {		/* IROUTER */
		u32 idx = (u32)((off - 0x6000) >> 3);

		if (wr) {
			sv_irouter[idx] = *val;
			if (idx < 1024) {
				id = idx + 32;
				if (id < GH_PV_WORDS * 32u &&
				    (sv_own[id / 32] & (1u << (id % 32))))
					((volatile u64 *)(u64)GH_GICD_BASE)
					    [(0x6000 / 8) + idx] = *val;
			}
		} else {
			*val = sv_irouter[idx];
		}
		return 1;
	}
#else
	if (off >= 0x0800 && off < 0x0c00) {		/* ITARGETSR */
		u32 idx = (u32)(off - 0x0800);

		if (wr) {
			u32 k;

			sv_itarget[idx / 4] = svgic_word(
			    &sv_itarget[idx / 4], idx & 3, size, wr, *val);
			for (k = 0; k < size && idx + k < 1024; k++) {
				u32 i2 = idx + k;

				if (sv_own[i2 / 32] &
				    (1u << (i2 % 32)))
					((volatile u8 *)(u64)GH_GICD_BASE)
					    [0x800 + i2] =
					    (u8)(sv_itarget[(idx + k) / 4] >>
					    (8 * ((idx + k) & 3)));
			}
			*val = 0;
			return 1;
		}
		*val = svgic_word(&sv_itarget[idx / 4], idx & 3, size, 0, 0);
		return 1;
	}
#endif

	*val = 0;
	return 1;
}

/* The service is about to run: mask XNU's SPIs, enable and configure ours. */
void gh_svgic_lend(void)
{
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
	int i;

	for (i = 0; i < (int)GH_PV_WORDS; i++)
		xnu_isen[i] = d[(0x0100 + 4 * i) / 4];
	for (i = 0; i < (int)GH_PV_WORDS; i++)
		d[(0x0180 + 4 * i) / 4] = 0xffffffffu;

	for (i = 32; i < (int)(GH_PV_WORDS * 32u); i++) {
		u32 bit = 1u << (i % 32);

		if (!(sv_own[i / 32] & bit))
			continue;
		svgic_phys_cfg((u32)i);
	}
	for (i = 0; i < (int)GH_PV_WORDS; i++) {
		u32 en = sv_isen[i] & sv_own[i];

		if (en)
			((volatile u32 *)(u64)GH_GICD_BASE)
			    [(0x0100 + 4 * i) / 4] = en;
	}
	svgic_timer_on();
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The service yielded: disable ours, restore XNU's enables (union with any a
 * secondary enabled during the slice), so no enable write is lost. */
void gh_svgic_yield(void)
{
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
	u32 now[GH_PV_WORDS];
	int i;

	for (i = 0; i < (int)GH_PV_WORDS; i++)
		now[i] = d[(0x0100 + 4 * i) / 4];
	for (i = 0; i < (int)GH_PV_WORDS; i++) {
		u32 dis = sv_isen[i] & sv_own[i];

		if (dis)
			d[(0x0180 + 4 * i) / 4] = dis;
	}
	for (i = 0; i < (int)GH_PV_WORDS; i++) {
		u32 en = xnu_isen[i] | (now[i] & ~sv_own[i]);

		if (en)
			d[(0x0100 + 4 * i) / 4] = en;
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Before the service's first run: nothing was lent yet. */
void gh_svgic_yield_ready(void)
{
	int i;

	for (i = 0; i < (int)GH_PV_WORDS; i++)
		xnu_isen[i] = 0;
}