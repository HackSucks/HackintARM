// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/lse.c - ARMv8.1 LSE atomics on ARMv8.0 cores.
 *
 * Detection is by feature, not CPU id: ID_AA64ISAR0_EL1.Atomic[23:20] is
 * zero when FEAT_LSE is absent.  Cortex-A72 (Pi 4/CM4) and other Armv8.0
 * cores are the target.
 *
 * Kernel text (EL1) gets each LSE instruction replaced by an HVC with a
 * side-table index.  User text (EL0) cannot execute HVC, so it is left in
 * place: the CPU raises UNDEFINED, XNU enters its undefined-instruction
 * handler, and patch.c routes that through HVC #GH_UNDEF_HVC to
 * gh_emulate_user_undef(), which calls back into this module.
 *
 * The atomic itself is an LL/SC (LDXR/STXR or LDXP/STXP) loop.  EL2 normally
 * runs with its MMU and caches off, which makes every access Device-nGnRnE;
 * exclusives are only architecturally guaranteed for Normal memory.  Around
 * the loop we therefore enable a small EL2 stage-1 identity map in which the
 * guest RAM window is Normal write-back, inner-shareable, and turn EL2's
 * data cache on.  The EL2 image itself stays Device, so its stacks/globals
 * are not cached; guest RAM accesses become coherent with the guest's own
 * cacheable mappings.  The map and MMU are restored before returning.
 */
#include "gh.h"
#include "lse.h"
#include "lse_core.h"
#include "shadow.h"

#define GH_LSE_HVC_BASE		0x8000u
#define GH_LSE_HVC_MAX		0x6000u	/* 0x8000..0xdfff */
#define GH_LSE_HASH_BITS	15u
#define GH_LSE_HASH_SIZE	(1u << GH_LSE_HASH_BITS)
#define GH_LSE_HASH_MASK	(GH_LSE_HASH_SIZE - 1u)

static u32 g_lse_hvc_insn[GH_LSE_HVC_MAX];
static u64 g_lse_hvc_pc[GH_LSE_HVC_MAX];
static u32 g_lse_hvc_n;
static u32 g_lse_hash[GH_LSE_HASH_SIZE];	/* index + 1, 0 empty */
static u32 g_lse_emulated;
static u32 g_lse_failed;

/* ---- EL2 stage-1 identity map -------------------------------------- */

#define LSE_MMU_ENTRIES		512u
#define LSE_MMU_MAX_L2		8u
#define LSE_MMU_MAX_L3		16u

#define LSE_DESC_BLOCK		1ull
#define LSE_DESC_PAGE		3ull
#define LSE_DESC_TABLE		3ull
#define LSE_AF			(1ull << 10)
#define LSE_SH_INNER		(3ull << 8)
#define LSE_ATTR_NORMAL		(1ull << 2)	/* MAIR index 1 */
#define LSE_NORMAL		(LSE_AF | LSE_SH_INNER | LSE_ATTR_NORMAL)
#define LSE_DEVICE		(LSE_AF)	/* MAIR index 0 */

static u64 g_lse_l1[LSE_MMU_ENTRIES] __attribute__((aligned(4096)));
static u64 g_lse_l2[LSE_MMU_MAX_L2][LSE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static u64 g_lse_l3[LSE_MMU_MAX_L3][LSE_MMU_ENTRIES]
    __attribute__((aligned(4096)));
static u32 g_lse_l2_used;
static u32 g_lse_l3_used;

/* 1 = fully inside guest RAM, 0 = fully outside, -1 = mixed. */
static int lse_range_kind(u64 lo, u64 size)
{
	u64 rb = gh_memory_base();
	u64 rt = gh_memory_top();

	if (lo + size <= lo)
		return 0;
	if (lo >= rb && lo + size <= rt)
		return 1;
	if (lo + size <= rb || lo >= rt)
		return 0;
	return -1;
}

static int lse_fill_l3(u64 base, u64 *tbl)
{
	u32 i;

	for (i = 0; i < LSE_MMU_ENTRIES; i++) {
		u64 pa = base + (u64)i * 4096ull;
		int k = lse_range_kind(pa, 4096ull);

		tbl[i] = pa | (k == 1 ? LSE_NORMAL : LSE_DEVICE) |
		    LSE_DESC_PAGE;
	}
	return 0;
}

static int lse_fill_l2(u64 base, u64 *tbl)
{
	u32 i;

	for (i = 0; i < LSE_MMU_ENTRIES; i++) {
		u64 pa = base + (u64)i * (2ull << 20);
		int k = lse_range_kind(pa, 2ull << 20);

		if (k == 1) {
			tbl[i] = pa | LSE_NORMAL | LSE_DESC_BLOCK;
		} else if (k == 0) {
			tbl[i] = pa | LSE_DEVICE | LSE_DESC_BLOCK;
		} else {
			u64 *l3;

			if (g_lse_l3_used >= LSE_MMU_MAX_L3)
				return -1;
			l3 = g_lse_l3[g_lse_l3_used++];
			lse_fill_l3(pa, l3);
			tbl[i] = ((u64)l3 & ~0xfffull) | LSE_DESC_TABLE;
		}
	}
	return 0;
}

static int lse_build_mmu(void)
{
	u32 i;

	g_lse_l2_used = 0;
	g_lse_l3_used = 0;
	for (i = 0; i < LSE_MMU_ENTRIES; i++) {
		u64 pa = (u64)i * (1ull << 30);
		int k = lse_range_kind(pa, 1ull << 30);

		if (k == 1) {
			g_lse_l1[i] = pa | LSE_NORMAL | LSE_DESC_BLOCK;
		} else if (k == 0) {
			g_lse_l1[i] = pa | LSE_DEVICE | LSE_DESC_BLOCK;
		} else {
			u64 *l2;

			if (g_lse_l2_used >= LSE_MMU_MAX_L2)
				return -1;
			l2 = g_lse_l2[g_lse_l2_used++];
			if (lse_fill_l2(pa, l2) != 0)
				return -1;
			g_lse_l1[i] = ((u64)l2 & ~0xfffull) | LSE_DESC_TABLE;
		}
	}
	return 0;
}

static u32 lse_ps_field(void)
{
	u64 mmfr0;
	u32 ps;

	__asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	ps = (u32)(mmfr0 & 0xfu);
	if (ps > 5u)
		ps = 5u;		/* 48-bit is plenty for our IPA space */
	if (ps == 0u)
		ps = 1u;		/* 36-bit minimum for a useful map */
	return ps;
}

static void lse_mmu_program(void)
{
	u64 mair = 0x000000000000ff00ull;	/* 0: Device, 1: Normal WB */
	u64 tcr = 25ull |			/* 39-bit VA, 4K granule */
	    (1ull << 8) | (1ull << 10) |	/* WBWA table walks */
	    (3ull << 12) |			/* Inner Shareable */
	    ((u64)lse_ps_field() << 16) |
	    (1ull << 23) | (1ull << 31);	/* RES1 */
	u64 ttbr = (u64)g_lse_l1;

	__asm__ volatile(
	    "msr mair_el2, %0\n\t"
	    "msr tcr_el2, %1\n\t"
	    "msr ttbr0_el2, %2\n\t"
	    "isb"
	    :: "r"(mair), "r"(tcr), "r"(ttbr) : "memory");
}

static void lse_mmu_enter(void)
{
	u64 sctlr;

	lse_mmu_program();
	__asm__ volatile("dsb ish\n\tmrs %0, sctlr_el2"
	    : "=r"(sctlr) :: "memory");
	sctlr |= 1ull | 4ull;		/* M | C */
	__asm__ volatile("msr sctlr_el2, %0\n\tisb"
	    :: "r"(sctlr) : "memory");
}

static void lse_mmu_leave(void)
{
	u64 sctlr;

	__asm__ volatile("dsb ish\n\tmrs %0, sctlr_el2"
	    : "=r"(sctlr) :: "memory");
	sctlr &= ~4ull;			/* C off first */
	__asm__ volatile("msr sctlr_el2, %0\n\tisb"
	    :: "r"(sctlr) : "memory");
	sctlr &= ~1ull;			/* then M off */
	__asm__ volatile("msr sctlr_el2, %0\n\tisb"
	    :: "r"(sctlr) : "memory");
}

/* ---- atomic primitives --------------------------------------------- */

static u64 lse_load_bytes(volatile void *p, u32 size)
{
	switch (size) {
	case 1:
		return __atomic_load_n((volatile u8 *)p, __ATOMIC_RELAXED);
	case 2:
		return __atomic_load_n((volatile u16 *)p, __ATOMIC_RELAXED);
	case 4:
		return __atomic_load_n((volatile u32 *)p, __ATOMIC_RELAXED);
	default:
		return __atomic_load_n((volatile u64 *)p, __ATOMIC_RELAXED);
	}
}

/* Strong compare-exchange; retries only on spurious exclusive failures.
 * On failure *expected is updated with the observed old value.  All LSE
 * variants use acquire-release here: stronger ordering than a relaxed LSE
 * instruction is permitted and avoids generating four variants. */
static int lse_cas_bytes(volatile void *p, u32 size, u64 *expected, u64 newv)
{
	int ok;

	switch (size) {
	case 1: {
		u8 e = (u8)*expected;

		ok = __atomic_compare_exchange_n((volatile u8 *)p, &e,
		    (u8)newv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		*expected = e;
		return ok;
	}
	case 2: {
		u16 e = (u16)*expected;

		ok = __atomic_compare_exchange_n((volatile u16 *)p, &e,
		    (u16)newv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		*expected = e;
		return ok;
	}
	case 4: {
		u32 e = (u32)*expected;

		ok = __atomic_compare_exchange_n((volatile u32 *)p, &e,
		    (u32)newv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		*expected = e;
		return ok;
	}
	default: {
		u64 e = *expected;

		ok = __atomic_compare_exchange_n((volatile u64 *)p, &e,
		    newv, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		*expected = e;
		return ok;
	}
	}
}

/* 128-bit CASP: compare both halves, store both only if equal.  A failed
 * compare must not write memory (the guest may have it read-only until the
 * compare succeeds), so this is hand-written rather than a 128-bit C CAS.
 * The whole exclusive region is one asm block: no compiler spill between
 * LDXP and STXP can disturb the monitor. */
static __attribute__((noinline)) int lse_casp128(u64 pa, u64 exp_lo,
    u64 exp_hi, u64 new_lo, u64 new_hi, u64 *old_lo, u64 *old_hi)
{
	u64 lo, hi, fail, matched;

	__asm__ volatile(
	    "1:\n\t"
	    "ldaxp %[lo], %[hi], [%[pa]]\n\t"
	    "cmp %[lo], %[exp_lo]\n\t"
	    "b.ne 2f\n\t"
	    "cmp %[hi], %[exp_hi]\n\t"
	    "b.ne 2f\n\t"
	    "stlxp %w[fail], %[new_lo], %[new_hi], [%[pa]]\n\t"
	    "cbnz %w[fail], 1b\n\t"
	    "mov %w[matched], #1\n\t"
	    "b 3f\n\t"
	    "2:\n\t"
	    "clrex\n\t"
	    "mov %w[matched], #0\n\t"
	    "3:"
	    : [lo] "=&r"(lo), [hi] "=&r"(hi), [fail] "=&r"(fail),
	      [matched] "=&r"(matched)
	    : [pa] "r"(pa), [exp_lo] "r"(exp_lo), [exp_hi] "r"(exp_hi),
	      [new_lo] "r"(new_lo), [new_hi] "r"(new_hi)
	    : "cc", "memory");
	*old_lo = lo;
	*old_hi = hi;
	return (int)(matched & 1u);
}

/* ---- emulation ----------------------------------------------------- */

static int lse_operand(const struct gh_lse_regs *regs, u32 r, u64 *out)
{
	*out = 0;
	if (r == 31u)
		return 0;
	return regs->read(regs->ctx, r, out);
}

static void lse_clean_range(u64 pa, u32 size)
{
	u64 line = pa & ~63ull;
	u64 end = (pa + (u64)size + 63ull) & ~63ull;

	for (; line < end; line += 64ull)
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
}

int gh_lse_emulate_insn(u32 insn, const struct gh_lse_regs *regs,
    int (*translate)(u64 va, u64 *pa), int mirror_shadow)
{
	struct gh_lse_insn d;
	u64 base = 0, pa = 0;
	u64 rsval, rtval, rsval2 = 0, rtval2 = 0;
	u64 mask, old = 0, old_hi = 0;
	u64 old_q[2] = { 0, 0 };
	u32 total;
	int ok;

	if (!gh_lse_decode(insn, &d))
		return 0;
	if (regs->read(regs->ctx, d.rn, &base) != 0)
		return -1;
	total = (u32)d.size * (d.kind == GH_LSE_CASP ? 2u : 1u);
	if ((base & ((u64)total - 1ull)) != 0)
		return -1;
	if (translate(base, &pa) != 0)
		return -1;

	mask = gh_lse_mask(d.size);
	if (lse_operand(regs, d.rs, &rsval) != 0 ||
	    lse_operand(regs, d.rt, &rtval) != 0)
		return -1;
	if (d.kind == GH_LSE_CASP) {
		if ((d.rs & 1u) || (d.rt & 1u))
			return -1;
		if (lse_operand(regs, (u32)d.rs + 1u, &rsval2) != 0 ||
		    lse_operand(regs, (u32)d.rt + 1u, &rtval2) != 0)
			return -1;
	}

	lse_mmu_enter();
	if (mirror_shadow) {
		u64 first_q = pa & ~7ull;
		u64 end = pa + (u64)total - 1ull;
		u32 nq = (u32)(((end & ~7ull) - first_q) / 8ull) + 1u;
		u32 qi;

		for (qi = 0; qi < nq && qi < 2u; qi++)
			old_q[qi] = __atomic_load_n(
			    (volatile u64 *)(first_q + 8ull * qi),
			    __ATOMIC_RELAXED);
	}
	switch (d.kind) {
	case GH_LSE_CAS:
		old = rsval & mask;
		ok = lse_cas_bytes((volatile void *)pa, d.size, &old,
		    rtval & mask);
		(void)ok;
		old &= mask;
		break;

	case GH_LSE_CASP:
		if (d.size == 4u) {
			/* A 32-bit pair is one atomic 64-bit little-endian
			 * value: Rs low word at [Rn], Rs+1 high word. */
			u64 exp = (rsval & 0xffffffffull) |
			    ((rsval2 & 0xffffffffull) << 32);
			u64 nv = (rtval & 0xffffffffull) |
			    ((rtval2 & 0xffffffffull) << 32);

			old = exp;
			ok = lse_cas_bytes((volatile void *)pa, 8, &old, nv);
			(void)ok;
			old_hi = old >> 32;
			old &= 0xffffffffull;
		} else {
			(void)lse_casp128(pa, rsval, rsval2, rtval,
			    rtval2, &old, &old_hi);
		}
		break;

	case GH_LSE_SWP:
	case GH_LSE_LDOP: {
		u64 expected = lse_load_bytes((volatile void *)pa, d.size);

		for (;;) {
			u64 cur = expected & mask;
			u64 nv = gh_lse_apply(&d, cur, rsval) & mask;

			if (lse_cas_bytes((volatile void *)pa, d.size,
			    &expected, nv)) {
				old = cur;
				break;
			}
		}
		break;
	}

	default:
		lse_mmu_leave();
		return -1;
	}
	/* Clean and invalidate the touched line(s) before restoring EL2's
	 * uncached Device view, so the guest and any uncached path see the
	 * new value at the point of coherency. */
	lse_clean_range(pa, total);
	lse_mmu_leave();
	if (mirror_shadow)
		gh_shadow_lse_write(pa, total, old_q);

	if (d.kind == GH_LSE_CAS) {
		if (d.rs != 31u && regs->write(regs->ctx, d.rs, old) != 0)
			g_lse_failed++;
	} else if (d.kind == GH_LSE_CASP) {
		if (d.rs != 31u &&
		    regs->write(regs->ctx, d.rs, old) != 0)
			g_lse_failed++;
		if ((u32)d.rs + 1u != 31u &&
		    regs->write(regs->ctx, (u32)d.rs + 1u, old_hi) != 0)
			g_lse_failed++;
	} else {
		if (d.rt != 31u && regs->write(regs->ctx, d.rt, old) != 0)
			g_lse_failed++;
	}
	g_lse_emulated++;
	return 1;
}

/* ---- kernel HVC side table ----------------------------------------- */

static u32 lse_hash_slot(u32 insn)
{
	u32 h = insn * 2654435761u;

	return (h >> (32u - GH_LSE_HASH_BITS)) & GH_LSE_HASH_MASK;
}

int gh_lse_hvc_alloc(u32 insn, u64 pc, u32 *imm)
{
	u32 idx = lse_hash_slot(insn);
	u32 probes;

	for (probes = 0; probes < GH_LSE_HASH_SIZE; probes++) {
		u32 slot = g_lse_hash[idx];

		if (slot == 0u) {
			u32 i;

			if (g_lse_hvc_n >= GH_LSE_HVC_MAX)
				return 0;
			i = g_lse_hvc_n++;
			g_lse_hvc_insn[i] = insn;
			g_lse_hvc_pc[i] = pc;
			g_lse_hash[idx] = i + 1u;
			*imm = GH_LSE_HVC_BASE + i;
			return 1;
		}
		if (g_lse_hvc_insn[slot - 1u] == insn) {
			*imm = GH_LSE_HVC_BASE + slot - 1u;
			return 1;
		}
		idx = (idx + 1u) & GH_LSE_HASH_MASK;
	}
	return 0;
}

struct lse_kernel_ctx {
	u64 *regs;
};

static int lse_kernel_read(void *ctx, u32 r, u64 *v)
{
	struct lse_kernel_ctx *k = (struct lse_kernel_ctx *)ctx;

	if (r < 31u) {
		*v = k->regs[r];
		return 0;
	}
	if (r == 31u) {
		u64 spsr;

		__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
		if ((spsr & 0xfu) == 4u)
			__asm__ volatile("mrs %0, sp_el0" : "=r"(*v));
		else
			__asm__ volatile("mrs %0, sp_el1" : "=r"(*v));
		return 0;
	}
	return -1;
}

static int lse_kernel_write(void *ctx, u32 r, u64 v)
{
	struct lse_kernel_ctx *k = (struct lse_kernel_ctx *)ctx;

	if (r < 31u) {
		k->regs[r] = v;
		return 0;
	}
	return 0;
}

int gh_lse_hvc_lookup(u32 imm, u32 *insn)
{
	u32 idx;

	if (imm < GH_LSE_HVC_BASE || imm >= GH_LSE_HVC_BASE + GH_LSE_HVC_MAX)
		return 0;
	idx = imm - GH_LSE_HVC_BASE;
	if (idx >= g_lse_hvc_n)
		return 0;
	*insn = g_lse_hvc_insn[idx];
	return 1;
}

int gh_lse_emulate_hvc(u32 imm, u64 *regs)
{
	struct lse_kernel_ctx kctx;
	struct gh_lse_regs view;
	u32 idx, insn;
	int r;

	if (imm < GH_LSE_HVC_BASE || imm >= GH_LSE_HVC_BASE + GH_LSE_HVC_MAX)
		return 0;
	idx = imm - GH_LSE_HVC_BASE;
	if (idx >= g_lse_hvc_n)
		return 0;

	insn = g_lse_hvc_insn[idx];
	kctx.regs = regs;
	view.ctx = &kctx;
	view.read = lse_kernel_read;
	view.write = lse_kernel_write;
	r = gh_lse_emulate_insn(insn, &view, gh_guest_pa_el1w, 1);
	if (r <= 0) {
		static u32 logged;

		g_lse_failed++;
		if (logged++ < 16u) {
			gh_uart_puts("lse: kernel emulate failed pc=");
			gh_uart_puthex(g_lse_hvc_pc[idx]);
			gh_uart_puts(" insn=");
			gh_uart_puthex(insn);
			gh_uart_puts(" failed=");
			gh_uart_puthex(g_lse_failed);
			gh_uart_putc('\n');
		}
	} else if (g_lse_emulated <= 4u) {
		gh_uart_puts("lse: emulated kernel pc=");
		gh_uart_puthex(g_lse_hvc_pc[idx]);
		gh_uart_puts(" insn=");
		gh_uart_puthex(insn);
		gh_uart_putc('\n');
	}
	return 1;
}

/* ---- feature probe and init ---------------------------------------- */

int gh_lse_supported(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar0;

		__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
		/* ID_AA64ISAR0_EL1.Atomic[23:20]: 0 = no LSE. */
		cached = ((isar0 >> 20) & 0xfu) != 0u;
	}
	return cached;
}

void gh_lse_init(void)
{
	if (gh_lse_supported()) {
		gh_log("lse             : native\n");
		return;
	}
	if (lse_build_mmu() != 0) {
		gh_log("lse             : no memory for EL2 map; unsupported\n");
		return;
	}
	gh_log("lse             : emulated (no FEAT_LSE)\n");
}
