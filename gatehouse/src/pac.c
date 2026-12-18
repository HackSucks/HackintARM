// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/pac.c - patch FEAT_PAuth out of guest code on first fetch.
 *
 * A CPU without FEAT_PAuth treats the HINT-space PAC/AUT forms as NOPs, but
 * the register forms, RETAA/RETAB, BRAA/BLRAA and LDRA are UNDEFINED.  The
 * rewriter in Trestle turns each of them into an equivalent instruction that
 * does not sign or authenticate.  This file applies that rewriter to a 4 KiB
 * page and handles the handful of loads that need more than one instruction:
 *
 *   - The page is patched once, before it is first executed.  After that the
 *     guest runs native code; there is no per-instruction cost.
 *   - A load whose signed-immediate or writeback form does not fit one plain
 *     LDR is replaced with an HVC.  The EL2 handler emulates the load from the
 *     saved register frame and resumes at the next instruction.  This is only
 *     used for kernel text (EL1).  User code cannot execute HVC, so a user
 *     page with such an instruction is reported and left for the caller.
 *
 * The page is patched through its physical address.  EL2's MMU is off, so
 * the accesses are performed with cache maintenance on either side; the
 * guest's I-cache is invalidated on all PEs after the patch.
 */
#include "gh.h"
#include "pauth.h"

#define GH_PAC_HVC_BASE     0x6f00u
#define GH_PAC_HVC_MASK     0xff00u
#define GH_PAC_HVC_MAX      256u

/*
 * CPUs without FEAT_TLBIRANGE (for example Cortex-A76) treat the range forms
 * of TLBI as UNDEFINED.  XNU uses them unconditionally in its pmap because
 * Apple Silicon has the feature.  A range TLBI is rewritten to an HVC whose
 * immediate names the variant and the source register; EL2 expands it into
 * ordinary TLBI instructions.  This is not in the PAC namespace but shares
 * the page rewriter and the HVC dispatch.
 */
#define GH_TLBI_HVC_BASE    0x6c00u
#define GH_TLBI_HVC_MASK    0xfe00u

#define ARM64_HVC(imm)      (0xd4000002u | (((imm) & 0xffffu) << 5))

/* One instruction that could not be rewritten in place.  The HVC immediate
 * is the index into this table. */
struct gh_pac_emu {
	u64 pc;
	u32 insn;
};

static struct gh_pac_emu g_pac_emu[GH_PAC_HVC_MAX];
static u32 g_pac_emu_n;

static u64 g_pac_pages;
static u64 g_pac_rewritten;
static u64 g_pac_emulated;
static u64 g_pac_unsupported;
static u64 g_tlbi_rewritten;
static u64 g_tlbi_emulated;
static u64 g_compat_rewritten;

static int pac_has_tlbi_range(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar0;

		__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
		/* ID_AA64ISAR0_EL1.TLB[59:56]: 0 = no range invalidation. */
		cached = ((isar0 >> 56) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_pauth(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar1;

		__asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
		/* API[7:4] signs (PAC*) and APA[11:8] authenticates (AUT*,
		 * XPAC*); either one means some of the instructions this
		 * file rewrites are native. */
		cached = ((isar1 >> 4) & 0xfu) != 0 || ((isar1 >> 8) & 0xfu) != 0;
	}
	return cached;
}

/*
 * Should text executed at this privilege level be rewritten to identity?
 *
 * Auto (the default) rewrites only when the CPU cannot execute the
 * instructions itself.  On PAuth hardware the kernel must never be touched:
 * its own signed pointers are live, and mixing patched and unpatched sites
 * turns every signature into type confusion.  GH_PAC_MODE exists so the
 * isolation experiments can force one side or the other.
 */
#ifndef GH_PAC_MODE
#define GH_PAC_MODE 0	/* 0 auto, 1 all, 2 user only, 3 kernel only, 4 none */
#endif

static int pac_rewrite_enabled(int is_user)
{
	switch (GH_PAC_MODE) {
	case 1:
		return 1;
	case 2:
		return is_user;
	case 3:
		return !is_user;
	case 4:
		return 0;
	default:
		return !pac_has_pauth();
	}
}

/*
 * True when this boot replaces PAC instructions anywhere, which is what makes
 * patched, code-signed pages stop matching their CodeDirectory.  The kernel
 * patch that keeps code signing from rejecting them asks this.
 */
int gh_pac_rewriting(void)
{
	return pac_rewrite_enabled(0) || pac_rewrite_enabled(1);
}

static int pac_has_dit(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 pfr0;

		__asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
		/* ID_AA64PFR0_EL1.DIT[51:48]. */
		cached = ((pfr0 >> 48) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_ssbs(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 pfr1;

		__asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
		/* ID_AA64PFR1_EL1.SSBS[7:4]. */
		cached = ((pfr1 >> 4) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_mte(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 pfr1;

		__asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
		/* ID_AA64PFR1_EL1.MTE[11:8]; TCO is part of MTE. */
		cached = ((pfr1 >> 8) & 0xfu) != 0;
	}
	return cached;
}

/*
 * Instructions XNU executes unconditionally while restoring thread state that
 * are only defined when an optional PSTATE feature is implemented.  The
 * feature is purely a timing/speculation control, so ignoring the write and
 * reading zero preserves functional behaviour.
 */
static int pac_compat_rewrite(u32 insn, u32 *out)
{
	u32 rd = insn & 0x1fu;
	u32 nop = 0xd503201fu;

	if (!pac_has_dit()) {
		if ((insn & ~0x1fu) == 0xd51b42a0u) {	/* msr dit, xN */
			*out = nop;
			return 1;
		}
		if ((insn & ~0x1fu) == 0xd53b42a0u) {	/* mrs xN, dit */
			*out = 0xaa1f03e0u | rd;		/* mov xN, xzr */
			return 1;
		}
		if (insn == 0xd503405fu || insn == 0xd503415fu) {
			*out = nop;			/* msr dit, #0/#1 */
			return 1;
		}
	}
	if (!pac_has_ssbs()) {
		if ((insn & ~0x1fu) == 0xd51b42c0u) {	/* msr ssbs, xN */
			*out = nop;
			return 1;
		}
		if ((insn & ~0x1fu) == 0xd53b42c0u) {	/* mrs xN, ssbs */
			*out = 0xaa1f03e0u | rd;
			return 1;
		}
		if (insn == 0xd503403fu || insn == 0xd503413fu) {
			*out = nop;			/* msr ssbs, #0/#1 */
			return 1;
		}
	}
	if (!pac_has_mte()) {
		if ((insn & ~0x1fu) == 0xd51b42e0u) {	/* msr tco, xN */
			*out = nop;
			return 1;
		}
		if ((insn & ~0x1fu) == 0xd53b42e0u) {	/* mrs xN, tco */
			*out = 0xaa1f03e0u | rd;
			return 1;
		}
		if (insn == 0xd503409fu || insn == 0xd503419fu) {
			*out = nop;			/* msr tco, #0/#1 */
			return 1;
		}
	}
	return 0;
}

/*
 * Return the range-TLBI variant index and source register for a system
 * instruction word, or -1 when the word is not one of the range forms.
 * Variant bits: 0 = last-level only, 1 = all ASIDs, 2 = local (no IS).
 */
static int pac_tlbi_variant(u32 insn, u32 *rt)
{
	static const u32 bases[8] = {
		0xd5088220u,	/* rvae1is    */
		0xd50882a0u,	/* rvale1is   */
		0xd5088260u,	/* rvaae1is   */
		0xd50882e0u,	/* rvaale1is  */
		0xd5088620u,	/* rvae1      */
		0xd50886a0u,	/* rvale1     */
		0xd5088660u,	/* rvaae1     */
		0xd50886e0u,	/* rvaale1    */
	};
	u32 w = insn & ~0x1fu;
	u32 i;

	for (i = 0; i < 8; i++) {
		if (w == bases[i]) {
			*rt = insn & 0x1fu;
			return (int)i;
		}
	}
	return -1;
}

static void pac_tlbi_one(u32 variant, u64 operand)
{
	int last = (int)(variant & 1u);
	int all = (int)((variant >> 1) & 1u);
	int local = (int)((variant >> 2) & 1u);

	if (all) {
		if (last) {
			if (local)
				__asm__ volatile("tlbi vaale1, %0" :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vaale1is, %0" :: "r"(operand) : "memory");
		} else {
			if (local)
				__asm__ volatile("tlbi vaae1, %0" :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vaae1is, %0" :: "r"(operand) : "memory");
		}
	} else {
		if (last) {
			if (local)
				__asm__ volatile("tlbi vale1, %0" :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vale1is, %0" :: "r"(operand) : "memory");
		} else {
			if (local)
				__asm__ volatile("tlbi vae1, %0" :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vae1is, %0" :: "r"(operand) : "memory");
		}
	}
}

static void pac_emulate_tlbi(u32 variant, u32 rt, u64 *regs)
{
	u64 xt = (rt == 31u) ? 0 : regs[rt];
	u64 addr = xt & ((1ull << 37) - 1);
	u32 tg = (u32)((xt >> 46) & 3u);
	u32 scale = (u32)((xt >> 44) & 3u);
	u32 num = (u32)((xt >> 39) & 0x1fu);
	u32 asid = (u32)((xt >> 48) & 0xffffu);
	unsigned page_shift = (tg >= 1 && tg <= 3) ? (10u + tg) : 12u;
	unsigned sign_bit = page_shift + 37 - 1;
	u64 base = addr << page_shift;
	u64 pages = (u64)(num + 1u) << (5u * scale + 1u);
	u64 granule = 1ull << page_shift;
	int last = (int)(variant & 1u);
	int all = (int)((variant >> 1) & 1u);
	int local = (int)((variant >> 2) & 1u);
	u64 i;

	/* The RTLBI BaseADDR field holds VA[page_shift+36:page_shift]; the upper
	 * bits are the canonical sign extension. */
	if (sign_bit < 63u && ((base >> sign_bit) & 1ull))
		base |= ~((1ull << (sign_bit + 1u)) - 1ull);

	if (pages > 64u) {
		/* For a large range, a whole-ASID or full-EL1 flush is a superset
		 * and is far cheaper than millions of per-page TLBIs. */
		if (all || asid == 0) {
			if (local)
				__asm__ volatile("tlbi vmalle1" ::: "memory");
			else
				__asm__ volatile("tlbi vmalle1is" ::: "memory");
		} else {
			u64 a = (u64)asid << 48;

			if (local)
				__asm__ volatile("tlbi aside1, %0" :: "r"(a) : "memory");
			else
				__asm__ volatile("tlbi aside1is, %0" :: "r"(a) : "memory");
		}
	} else {
		for (i = 0; i < pages; i++) {
			u64 va = base + i * granule;
			u64 operand = (va >> 12) & ((1ull << 44) - 1);

			if (!all)
				operand |= (u64)asid << 48;
			pac_tlbi_one(variant, operand);
		}
	}
	__asm__ volatile("dsb ish\n\tisb" ::: "memory");

	g_tlbi_emulated++;
	if (g_tlbi_emulated <= 4u || (g_tlbi_emulated & 0x3ffu) == 0) {
		gh_uart_puts("tlbi: var=");
		gh_uart_puthex((u64)variant);
		gh_uart_puts(" asid=");
		gh_uart_puthex((u64)asid);
		gh_uart_puts(" pages=");
		gh_uart_puthex(pages);
		gh_uart_puts(" base=");
		gh_uart_puthex(base);
		gh_uart_puts(" last=");
		gh_uart_puthex((u64)last);
		gh_uart_puts(" total=");
		gh_uart_puthex(g_tlbi_emulated);
		gh_uart_putc('\n');
	}
}

/* Self-modifying code: a write to the page that contains the writing
 * instruction itself.  The store gets one hardware single step while the
 * page is writable and executable; the step trap then re-patches the page and
 * restores read-only/execute.  This is rare, but JITs can reach it. */
static u64 g_pac_step_pa[GH_MAX_CPUS];
static u64 g_pac_step_va[GH_MAX_CPUS];

static u32 pac_rd32(u64 pa)
{
	return (u32)*(volatile u32 *)pa;
}

static void pac_wr32(u64 pa, u32 v)
{
	*(volatile u32 *)pa = v;
}

static u64 pac_cache_line(void)
{
	u64 ctr;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4ull << ((ctr >> 16) & 0xf);
}

static void pac_clean_range(u64 base, u64 len)
{
	u64 line = pac_cache_line();
	u64 p;

	for (p = base & ~(line - 1); p < base + len; p += line)
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
}

static void pac_sync_icache(void)
{
	__asm__ volatile("dsb ish\n"
			 "ic ialluis\n"
			 "dsb ish\n"
			 "isb\n" ::: "memory");
}

static u64 pac_rd64(u64 pa)
{
	u64 v = 0;
	unsigned i;

	/* LDRA is naturally aligned, but byte accesses keep this correct even
	 * if a future form is not. */
	for (i = 0; i < 8; i++)
		v |= (u64)*(volatile u8 *)(pa + i) << (8 * i);
	return v;
}

static int pac_ldra_decode(u32 insn, u32 *rt, u32 *rn, i64 *off,
    int *writeback)
{
	if ((insn & 0xff200400u) != 0xf8200400u)
		return -1;
	*rt = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*off = (i64)(((insn >> 22) & 1u) << 9) |
	       (i64)((insn >> 12) & 0x1ffu);
	if (*off & 0x200)
		*off -= 0x400;
	*off *= 8;
	*writeback = (int)((insn >> 11) & 1u);
	return 0;
}

static u64 pac_get_sp_el1(void)
{
	u64 v;

	__asm__ volatile("mrs %0, sp_el1" : "=r"(v));
	return v;
}

static void pac_set_sp_el1(u64 v)
{
	__asm__ volatile("msr sp_el1, %0\n\tisb" :: "r"(v) : "memory");
}

/*
 * Patch one 4 KiB page.  `va` is the guest virtual address the page is
 * executing at; it is only used to key the HVC side table.  `is_user` says
 * whether EL0 can reach the page (HVC is not a valid EL0 instruction).
 */
int gh_pac_rewrite_page(u64 pa, u64 va, int is_user)
{
	u64 page = pa & ~0xfffull;
	u64 vpage = va & ~0xfffull;
	u32 off;
	int changed = 0;

	pac_clean_range(page, 4096);
	for (off = 0; off < 4096; off += 4) {
		u32 insn = pac_rd32(page + off);
		u32 repl;
		trestle_pauth_rewrite_result r;
		u32 tlbi_rt;

		if (!is_user && !pac_has_tlbi_range()) {
			int var = pac_tlbi_variant(insn, &tlbi_rt);

			if (var >= 0) {
				u32 imm = GH_TLBI_HVC_BASE |
				    ((u32)var << 5) | tlbi_rt;

				pac_wr32(page + off, ARM64_HVC(imm));
				g_tlbi_rewritten++;
				changed++;
				continue;
			}
		}
		if (pac_compat_rewrite(insn, &repl)) {
			pac_wr32(page + off, repl);
			g_compat_rewritten++;
			changed++;
			continue;
		}

		r = pac_rewrite_enabled(is_user)
		    ? trestle_pauth_rewrite(insn, &repl)
		    : TRESTLE_PAUTH_REWRITE_NONE;
		if (r == TRESTLE_PAUTH_REWRITE_REWRITTEN) {
			pac_wr32(page + off, repl);
			changed++;
		} else if (r == TRESTLE_PAUTH_REWRITE_EMULATE) {
			if (!is_user && g_pac_emu_n < GH_PAC_HVC_MAX) {
				u32 idx = g_pac_emu_n++;
				u32 imm = GH_PAC_HVC_BASE | idx;

				g_pac_emu[idx].pc = vpage + off;
				g_pac_emu[idx].insn = insn;
				pac_wr32(page + off, ARM64_HVC(imm));
				g_pac_emulated++;
				changed++;
			} else {
				g_pac_unsupported++;
			}
		}
	}

	if (changed) {
		pac_clean_range(page, 4096);
		pac_sync_icache();
	}

	g_pac_pages++;
	g_pac_rewritten += (u64)changed;
	if (g_pac_pages <= 8 || (g_pac_pages & 0x3ffu) == 0) {
		gh_uart_puts("pac: page ");
		gh_uart_puthex(vpage);
		gh_uart_puts(" rewrites=");
		gh_uart_puthex((u64)changed);
		gh_uart_puts(" emu=");
		gh_uart_puthex((u64)g_pac_emulated);
		gh_uart_puts(" unsupported=");
		gh_uart_puthex(g_pac_unsupported);
		gh_uart_puts(" total=");
		gh_uart_puthex(g_pac_rewritten);
		gh_uart_puts(" tlbi=");
		gh_uart_puthex(g_tlbi_rewritten);
		gh_uart_puts(" compat=");
		gh_uart_puthex(g_compat_rewritten);
		gh_uart_putc('\n');
	}
	return changed;
}

/*
 * Emulate one of the HVCs installed by gh_pac_rewrite_page().  Returns 1 when
 * the call belongs to this layer (the caller resumes at ELR), 0 otherwise.
 */
int gh_pac_emulate_hvc(u32 imm, u64 elr, u64 *regs)
{
	struct gh_pac_emu *e;
	u32 rt, rn;
	i64 off;
	int writeback;
	u64 addr, pa, val, sp;

	if ((imm & GH_TLBI_HVC_MASK) == GH_TLBI_HVC_BASE) {
		u32 var = (imm >> 5) & 0xfu;
		u32 rt = imm & 0x1fu;

		if (var < 8u)
			pac_emulate_tlbi(var, rt, regs);
		return 1;
	}
	if ((imm & GH_PAC_HVC_MASK) != GH_PAC_HVC_BASE)
		return 0;
	imm &= 0xffu;
	if (imm >= g_pac_emu_n)
		return 0;
	e = &g_pac_emu[imm];
	if (pac_ldra_decode(e->insn, &rt, &rn, &off, &writeback) != 0) {
		gh_uart_puts("pac: unsupported emulated instruction\n");
		return 1;
	}

	sp = pac_get_sp_el1();
	addr = (rn == 31u ? sp : regs[rn]) + (u64)off;

	/* The faulting HVC runs at EL1; AT S1E1R walks the guest's kernel
	 * translation regime.  A failure here means the original LDRA would
	 * have taken a translation fault, which we cannot inject from this
	 * path; report it and let the guest continue with zero. */
	if (gh_guest_pa_el1(addr, &pa) != 0) {
		gh_uart_puts("pac: cannot translate emulated load ");
		gh_uart_puthex(addr);
		gh_uart_putc('\n');
		if (rt != 31u)
			regs[rt] = 0;
		return 1;
	}
	pac_clean_range(pa & ~63ull, 1);
	val = pac_rd64(pa);
	if (rt != 31u)
		regs[rt] = val;
	if (writeback) {
		if (rn == 31u)
			pac_set_sp_el1(addr);
		else
			regs[rn] = addr;
	}
	(void)elr;

	if ((g_pac_emu_n <= 8) && (imm < 4)) {
		gh_uart_puts("pac: emulated LDRA at ");
		gh_uart_puthex(e->pc);
		gh_uart_puts(" addr=");
		gh_uart_puthex(addr);
		gh_uart_putc('\n');
	}
	return 1;
}
void gh_pac_begin_step(u64 pa, u64 va)
{
	unsigned core = gh_core_index();
	u64 spsr;

	g_pac_step_pa[core] = pa & ~0xfffull;
	g_pac_step_va[core] = va & ~0xfffull;

	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	spsr |= 1ull << 21;              /* SPSR_EL2.SS: software step */
	__asm__ volatile("msr spsr_el2, %0\n\tisb" :: "r"(spsr) : "memory");
}

void gh_pac_step_done(void)
{
	unsigned core = gh_core_index();
	u64 spsr;
	int is_user;

	if (!g_pac_step_pa[core])
		return;

	/* Same rule as the instruction abort: the guest's own PSTATE says
	 * whether the patched code is reachable from EL0. */
	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	is_user = (spsr & 0xfu) == 0;
	(void)gh_pac_rewrite_page(g_pac_step_pa[core],
	    g_pac_step_va[core], is_user);
	(void)gh_stage2_page_set(g_pac_step_pa[core], 0, 1);
	g_pac_step_pa[core] = 0;

	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	spsr &= ~(1ull << 21);
	__asm__ volatile("msr spsr_el2, %0\n\tisb" :: "r"(spsr) : "memory");
}
