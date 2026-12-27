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
#include "shadow.h"
#include "lse.h"
#include "lse_core.h"

#define GH_PAC_HVC_BASE     0x6800u
#define GH_PAC_HVC_MASK     0xfe00u
#define GH_PAC_HVC_MAX      512u
#define GH_PAC_HVC_QOFF     32u	/* q0 is frame u64 slot 32 (byte 256) */

/*
 * FEAT_SHA3 (ARMv8.2) is optional as well: EOR3, BCAX, RAX1 and XAR are
 * UNDEFINED on a Cortex-A76, while XNU (corecrypto, FairPlay) and arm64e
 * userland use them unconditionally.  They cannot be re-expressed in one
 * instruction, so they become an HVC and are emulated with the guest's q
 * registers, which the EL2 frame already preserves.  HVC is UNDEFINED at EL0,
 * so only kernel text can take this path; a user-mode site is counted as
 * unsupported instead of being left to fault.
 */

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
static u64 g_sha3_rewritten;
static u64 g_dot_rewritten;
static u64 g_lse_rewritten;
static u64 g_lse_undef_sites;
static u64 g_lse_unsupported;
static u64 g_undef_sites;
static u64 g_undef_emulated;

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

static int pac_has_sha3(void);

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
	return pac_rewrite_enabled(0) || pac_rewrite_enabled(1) ||
	    !gh_lse_supported();
}

/* True when some instruction may fault at EL0 and needs the kernel hook. */
int gh_pac_needs_undef_hook(void)
{
	return pac_rewrite_enabled(0) || pac_rewrite_enabled(1) ||
	    !pac_has_sha3() || !gh_lse_supported();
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

/*
 * ID_AA64PFR1_EL1.SSBS[7:4] is a level, not a flag.  1 (FEAT_SSBS, e.g.
 * Cortex-A76) has PSTATE.SSBS and MSR SSBS, #imm only; MRS/MSR of the SSBS
 * register needs 2 (FEAT_SSBS2) and is UNDEFINED below that.
 */
static u32 pac_ssbs_level(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 pfr1;

		__asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
		cached = (int)((pfr1 >> 4) & 0xfu);
	}
	return (u32)cached;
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

static int pac_has_sb(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar1;

		__asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
		/* ID_AA64ISAR1_EL1.SB[39:36]; the speculation barriers SB,
		 * SSBB and PSSBB are part of it (Armv8.5). */
		cached = ((isar1 >> 36) & 0xfu) != 0;
	}
	return cached;
}

/* Armv8.5 speculation-only barriers: no architectural effect, so NOP. */
static int pac_is_spec_barrier(u32 insn)
{
	return insn == 0xd50330ffu || insn == 0xd503309fu ||
	    insn == 0xd503349fu;
}

static int pac_has_sha3(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar0;

		__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
		/* ID_AA64ISAR0_EL1.SHA3[35:32]. */
		cached = ((isar0 >> 32) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_dotprod(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar0;

		__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
		/* ID_AA64ISAR0_EL1.DP[47:44]: signed/unsigned dot product. */
		cached = ((isar0 >> 44) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_pan(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 mmfr1;

		__asm__ volatile("mrs %0, id_aa64mmfr1_el1" : "=r"(mmfr1));
		/* ID_AA64MMFR1_EL1.PAN[23:20]. */
		cached = ((mmfr1 >> 20) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_uao(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 mmfr2;

		__asm__ volatile("mrs %0, id_aa64mmfr2_el1" : "=r"(mmfr2));
		/* ID_AA64MMFR2_EL1.UAO[7:4]. */
		cached = ((mmfr2 >> 4) & 0xfu) != 0;
	}
	return cached;
}

static int pac_has_lrcpc(void)
{
	static int cached = -1;

	if (cached < 0) {
		u64 isar1;

		__asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
		/* ID_AA64ISAR1_EL1.LRCPC[23:20]. */
		cached = ((isar1 >> 20) & 0xfu) != 0;
	}
	return cached;
}

/*
 * Decode EOR3/BCAX/RAX1/XAR.  Fields are the same four registers across the
 * three-register forms (Ra is absent from RAX1, replaced by the imm6 of XAR).
 * The masks are the ones the architecture manual gives, cross-checked against
 * the encodings this assembler emits.
 */
static int pac_sha3_decode(u32 insn, u32 *var, u32 *rd, u32 *rn, u32 *rm,
    u32 *ra, u32 *imm)
{
	*rd = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*ra = (insn >> 10) & 0x1fu;
	*rm = (insn >> 16) & 0x1fu;
	*imm = (insn >> 10) & 0x3fu;

	if ((insn & 0xffe08000u) == 0xce000000u) {
		*var = 0;			/* EOR3: d = n ^ m ^ a */
	} else if ((insn & 0xffe08000u) == 0xce200000u) {
		*var = 1;			/* BCAX: d = n ^ (m & ~a) */
	} else if ((insn & 0xffe0fc00u) == 0xce608c00u) {
		*var = 2;			/* RAX1: d = n ^ rol(m, 1) */
	} else if ((insn & 0xffe00000u) == 0xce800000u) {
		*var = 3;			/* XAR:  d = ror(n ^ m, imm6) */
	} else {
		return 0;
	}
	return 1;
}

/* q registers live in the EL2 frame; the low/high halves are read directly
 * because EL2 runs with the MMU off and a 16-byte access would have to be
 * 16-byte aligned device memory. */
static void pac_q_read(u64 *regs, u32 r, u64 *lo, u64 *hi)
{
	u64 *slot = regs + GH_PAC_HVC_QOFF + 2u * r;

	*lo = slot[0];
	*hi = slot[1];
}

static void pac_q_write(u64 *regs, u32 r, u64 lo, u64 hi)
{
	u64 *slot = regs + GH_PAC_HVC_QOFF + 2u * r;

	slot[0] = lo;
	slot[1] = hi;
}

static u64 pac_rol64(u64 v, u32 n)
{
	return (v << n) | (v >> (64u - n));
}

static u64 pac_ror64(u64 v, u32 n)
{
	return (v >> n) | (v << (64u - n));
}

static void pac_emulate_sha3(u32 var, u32 rd, u32 rn, u32 rm, u32 ra,
    u32 imm, u64 *regs)
{
	u64 nlo, nhi, mlo, mhi, alo = 0, ahi = 0, dlo, dhi;
	u32 sh = imm & 63u;

	pac_q_read(regs, rn, &nlo, &nhi);
	pac_q_read(regs, rm, &mlo, &mhi);
	if (var < 2u)
		pac_q_read(regs, ra, &alo, &ahi);

	switch (var) {
	case 0:				/* EOR3 */
		dlo = nlo ^ mlo ^ alo;
		dhi = nhi ^ mhi ^ ahi;
		break;
	case 1:				/* BCAX */
		dlo = (mlo & ~alo) ^ nlo;
		dhi = (mhi & ~ahi) ^ nhi;
		break;
	case 2:				/* RAX1 */
		dlo = pac_rol64(mlo, 1) ^ nlo;
		dhi = pac_rol64(mhi, 1) ^ nhi;
		break;
	default:			/* XAR */
		dlo = sh ? pac_ror64(nlo ^ mlo, sh) : (nlo ^ mlo);
		dhi = sh ? pac_ror64(nhi ^ mhi, sh) : (nhi ^ mhi);
		break;
	}
	pac_q_write(regs, rd, dlo, dhi);
}

/*
 * Decode the Armv8.2 dot-product family: SDOT/UDOT/USDOT (three same) and
 * SDOT/UDOT/USDOT/SUDOT (vector x indexed element).  `sn`/`sm` are 1 when the
 * corresponding input bytes are unsigned, 0 when signed.  `q` selects 2S
 * (64-bit) versus 4S (128-bit) accumulators; for lane forms `idx` selects one
 * of the four 32-bit elements (four bytes) of Vm.
 */
static int pac_dot_decode(u32 insn, u32 *sn, u32 *sm, u32 *q, u32 *lane,
    u32 *idx, u32 *rd, u32 *rn, u32 *rm)
{
	u32 u = (insn >> 29) & 1u;

	*rd = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*rm = (insn >> 16) & 0x1fu;
	*q = (insn >> 30) & 1u;

	if ((insn & 0x9fe0f400u) == 0x0e809400u) {
		u32 mixed = (insn >> 11) & 1u;

		if (mixed == 0u) {
			*sn = u;
			*sm = u;
		} else if (u == 0u) {
			*sn = 1u;		/* USDOT: unsigned x signed */
			*sm = 0u;
		} else {
			return 0;
		}
		*lane = 0u;
		*idx = 0u;
		return 1;
	}
	if ((insn & 0x9f000400u) == 0x0f000000u) {
		u32 size = (insn >> 22) & 3u;
		u32 opc = (insn >> 12) & 0xfu;

		if (size == 2u && opc == 0xeu) {
			*sn = u;
			*sm = u;
		} else if (size == 2u && opc == 0xfu && u == 0u) {
			*sn = 1u;		/* USDOT lane */
			*sm = 0u;
		} else if (size == 0u && opc == 0xfu && u == 0u) {
			*sn = 0u;		/* SUDOT lane */
			*sm = 1u;
		} else {
			return 0;
		}
		*lane = 1u;
		*idx = ((insn >> 21) & 1u) | (((insn >> 11) & 1u) << 1);
		return 1;
	}
	return 0;
}

static int pac_s8(u8 v)
{
	return (v & 0x80u) ? (int)v - 256 : (int)v;
}

static void pac_put_bytes(u8 *b, u64 lo, u64 hi)
{
	u32 i;

	for (i = 0; i < 8u; i++) {
		b[i] = (u8)(lo >> (8u * i));
		b[8u + i] = (u8)(hi >> (8u * i));
	}
}

static void pac_get_bytes(const u8 *b, u64 *lo, u64 *hi)
{
	u64 l = 0, h = 0;
	u32 i;

	for (i = 0; i < 8u; i++) {
		l |= (u64)b[i] << (8u * i);
		h |= (u64)b[8u + i] << (8u * i);
	}
	*lo = l;
	*hi = h;
}

static void pac_emulate_dot(u32 sn, u32 sm, u32 q, u32 lane, u32 idx,
    u32 rd, u32 rn, u32 rm, u64 *regs)
{
	u8 nb[16], mb[16], db[16];
	u64 nlo, nhi, mlo, mhi, dlo, dhi;
	u32 lanes = q ? 4u : 2u;
	u32 i, j;

	pac_q_read(regs, rn, &nlo, &nhi);
	pac_q_read(regs, rm, &mlo, &mhi);
	pac_q_read(regs, rd, &dlo, &dhi);
	pac_put_bytes(nb, nlo, nhi);
	pac_put_bytes(mb, mlo, mhi);
	pac_put_bytes(db, dlo, dhi);
	for (i = 0; i < lanes; i++) {
		u32 acc = (u32)db[4u * i] |
		    ((u32)db[4u * i + 1u] << 8) |
		    ((u32)db[4u * i + 2u] << 16) |
		    ((u32)db[4u * i + 3u] << 24);

		for (j = 0; j < 4u; j++) {
			u32 ni = 4u * i + j;
			u32 mi = lane ? 4u * idx + j : ni;
			int a = sn ? (int)nb[ni] : pac_s8(nb[ni]);
			int b = sm ? (int)mb[mi] : pac_s8(mb[mi]);

			acc += (u32)(a * b);
		}
		db[4u * i] = (u8)acc;
		db[4u * i + 1u] = (u8)(acc >> 8);
		db[4u * i + 2u] = (u8)(acc >> 16);
		db[4u * i + 3u] = (u8)(acc >> 24);
	}
	pac_get_bytes(db, &dlo, &dhi);
	if (!q)
		dhi = 0;
	pac_q_write(regs, rd, dlo, dhi);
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

	if (!pac_has_sb() && pac_is_spec_barrier(insn)) {
		*out = nop;
		return 1;
	}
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
	if (pac_ssbs_level() < 2) {
		if ((insn & ~0x1fu) == 0xd51b42c0u) {	/* msr ssbs, xN */
			*out = nop;
			return 1;
		}
		if ((insn & ~0x1fu) == 0xd53b42c0u) {	/* mrs xN, ssbs */
			*out = 0xaa1f03e0u | rd;	/* mov xN, xzr */
			return 1;
		}
	}
	if (pac_ssbs_level() == 0 &&
	    (insn == 0xd503403fu || insn == 0xd503413fu)) {
		*out = nop;				/* msr ssbs, #0/#1 */
		return 1;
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
	if (!pac_has_pan()) {
		/* FEAT_PAN (Armv8.1): PSTATE.PAN write/read.  Without PAN,
		 * privileged access to user pages is always allowed, so writes
		 * have no observable effect.  XNU's context-switch path asserts
		 * that PAN is enabled on entry to the context switch, so report
		 * PAN as set rather than clear. */
		if ((insn & 0xfffff0ffu) == 0xd500409fu) {
			*out = nop;			/* msr pan, #imm */
			return 1;
		}
		if ((insn & 0xffffffe0u) == 0xd5184260u) {
			*out = nop;			/* msr pan, xN */
			return 1;
		}
		if ((insn & 0xffffffe0u) == 0xd5384260u) {
			*out = 0xd2800020u | rd;	/* mov xN, #1 */
			return 1;
		}
	}
	if (!pac_has_uao()) {
		/* FEAT_UAO (Armv8.2): same story as PAN; with PAN absent the
		 * override has no observable effect. */
		if ((insn & 0xfffff0ffu) == 0xd500407fu) {
			*out = nop;			/* msr uao, #imm */
			return 1;
		}
		if ((insn & 0xffffffe0u) == 0xd5184280u) {
			*out = nop;			/* msr uao, xN */
			return 1;
		}
		if ((insn & 0xffffffe0u) == 0xd5384280u) {
			*out = 0xaa1f03e0u | rd;	/* mrs xN, uao */
			return 1;
		}
	}
	if (!pac_has_lrcpc()) {
		/* FEAT_LRCPC (Armv8.3): LDAPR is the RCpc acquire load.
		 * A full LDAR is stronger than required and is available on
		 * Armv8.0, so rewrite it in place. */
		if ((insn & 0x3ffffc00u) == 0x38bfc000u) {
			u32 size = (insn >> 30) & 3u;

			*out = 0x08dffc00u | (size << 30) |
			    (insn & 0x3ffu);
			return 1;
		}
	}
	return 0;
}

/*
 * Apple's kernel accesses IMPLEMENTATION DEFINED CRn=15 system registers
 * (e.g. `msr s3_4_c15_c1_4, x8` / `mrs x8, s3_4_c15_c1_4`) during early CPU
 * setup.  QEMU's ARM model RAZ/WIs the whole CRn=15 IMPDEF space, but real
 * Arm cores take UNDEFINED for these encodings at EL1.  None of them change
 * architectural state the guest relies on here, so preserve QEMU's behaviour:
 * writes become NOP, reads return zero.
 */
static int pac_impdef_rewrite(u32 insn, u32 *out)
{
	u32 rt = insn & 0x1fu;

	if ((insn & 0xffd00000u) != 0xd5100000u)
		return 0;
	if (((insn >> 19) & 3u) != 3u || ((insn >> 12) & 0xfu) != 15u)
		return 0;
	if (insn & (1u << 21))		/* MRS xN, S3_<op1>_C15_... */
		*out = 0xaa1f03e0u | rt;	/* mov xN, xzr */
	else
		*out = 0xd503201fu;		/* NOP */
	return 1;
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

static void pac_emulate_tlbi(u32 variant, u32 rt, u64 *regs)
{
	u64 xt = (rt == 31u) ? 0 : regs[rt];
	u64 addr = xt & ((1ull << 37) - 1);
	u32 tg = (u32)((xt >> 46) & 3u);
	u32 scale = (u32)((xt >> 44) & 3u);
	u32 num = (u32)((xt >> 39) & 0x1fu);
	u32 asid = (u32)((xt >> 48) & 0xffffu);
	/* TLBI range TG encoding: 1 = 4K, 2 = 16K, 3 = 64K. */
	unsigned page_shift = (tg >= 1 && tg <= 3) ? (10u + 2u * tg) : 12u;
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
			/* On a 4K-only core every guest 16K page is four
			 * 4K shadow entries; widen the guest TLBI to match. */
			gh_shadow_tlbi_va(operand, last, all, local,
			    page_shift);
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

/* Page rewrites and side-table allocation can race when several cores first
 * fetch different (or the same) pages.  EL2 traps have interrupts masked, so
 * a plain spin lock is enough. */
static volatile int g_pac_lock;

static void pac_lock(void)
{
	while (__atomic_exchange_n(&g_pac_lock, 1, __ATOMIC_ACQUIRE)) {
		while (__atomic_load_n(&g_pac_lock, __ATOMIC_RELAXED))
			__asm__ volatile("yield" ::: "memory");
	}
}

static void pac_unlock(void)
{
	__atomic_store_n(&g_pac_lock, 0, __ATOMIC_RELEASE);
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

	pac_lock();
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
		if (pac_compat_rewrite(insn, &repl) ||
		    pac_impdef_rewrite(insn, &repl)) {
			pac_wr32(page + off, repl);
			g_compat_rewritten++;
			changed++;
			continue;
		}

		if (!gh_lse_supported()) {
			struct gh_lse_insn lse;

			if (gh_lse_decode(insn, &lse)) {
				/*
				 * Leave every LSE instruction in place.  On
				 * Armv8.0 it raises UNDEFINED, and the kernel's
				 * undefined-instruction hook emulates it.  An
				 * EL1 site is patched to an HVC on first
				 * execution so later hits take the direct path;
				 * not rewriting pages here keeps data words in
				 * executable sections (literal pools) intact.
				 */
				g_lse_undef_sites++;
				continue;
			}
		}

		if (!pac_has_dotprod()) {
			u32 dsn, dsm, dq, dlane, didx, drd, drn, drm;

			if (pac_dot_decode(insn, &dsn, &dsm, &dq, &dlane,
			    &didx, &drd, &drn, &drm)) {
				if (!is_user && g_pac_emu_n < GH_PAC_HVC_MAX) {
					u32 idx = g_pac_emu_n++;
					u32 imm = GH_PAC_HVC_BASE | idx;

					g_pac_emu[idx].pc = vpage + off;
					g_pac_emu[idx].insn = insn;
					pac_wr32(page + off, ARM64_HVC(imm));
					g_dot_rewritten++;
					changed++;
				} else if (is_user) {
					/* Left for the EL0 undefined-instruction
					 * hook in the kernel path. */
					g_undef_sites++;
				} else {
					g_pac_unsupported++;
				}
				continue;
			}
		}

		if (!pac_has_sha3()) {
			u32 sv, srd, srn, srm, sra, simm;

			if (pac_sha3_decode(insn, &sv, &srd, &srn, &srm, &sra,
			    &simm)) {
				if (!is_user && g_pac_emu_n < GH_PAC_HVC_MAX) {
					u32 idx = g_pac_emu_n++;
					u32 imm = GH_PAC_HVC_BASE | idx;

					g_pac_emu[idx].pc = vpage + off;
					g_pac_emu[idx].insn = insn;
					pac_wr32(page + off, ARM64_HVC(imm));
					g_sha3_rewritten++;
					changed++;
				} else if (is_user) {
					/* Left for the EL0 undefined-instruction
					 * hook in the kernel path. */
					g_undef_sites++;
				} else {
					g_pac_unsupported++;
				}
				continue;
			}
		}

		r = pac_rewrite_enabled(is_user)
		    ? trestle_pauth_rewrite(insn, &repl)
		    : TRESTLE_PAUTH_REWRITE_NONE;
		if (r == TRESTLE_PAUTH_REWRITE_REWRITTEN) {
			pac_wr32(page + off, repl);
			changed++;
		} else if (r == TRESTLE_PAUTH_REWRITE_EMULATE) {
			if (is_user) {
				/* Emulated from the EL0 hook when it faults. */
				g_undef_sites++;
				continue;
			}
			if (g_pac_emu_n < GH_PAC_HVC_MAX) {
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
	if (g_pac_pages <= 16 || (g_pac_pages & 0x3ffu) == 0) {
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
		gh_uart_puts(" sha3=");
		gh_uart_puthex(g_sha3_rewritten);
		gh_uart_puts(" dot=");
		gh_uart_puthex(g_dot_rewritten);
		gh_uart_puts(" lse=");
		gh_uart_puthex(g_lse_rewritten);
		gh_uart_puts(" lseundef=");
		gh_uart_puthex(g_lse_undef_sites);
		gh_uart_puts(" lseunsup=");
		gh_uart_puthex(g_lse_unsupported);
		gh_uart_puts(" undef=");
		gh_uart_puthex(g_undef_sites);
		gh_uart_puts(" undefemu=");
		gh_uart_puthex(g_undef_emulated);
		gh_uart_putc('\n');
	}
	pac_unlock();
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

	if (gh_lse_emulate_hvc(imm, regs))
		return 1;
	if ((imm & GH_TLBI_HVC_MASK) == GH_TLBI_HVC_BASE) {
		u32 var = (imm >> 5) & 0xfu;
		u32 rt = imm & 0x1fu;

		if (var < 8u)
			pac_emulate_tlbi(var, rt, regs);
		return 1;
	}
	if ((imm & GH_PAC_HVC_MASK) != GH_PAC_HVC_BASE)
		return 0;
	imm &= 0x1ffu;
	if (imm >= g_pac_emu_n)
		return 0;
	e = &g_pac_emu[imm];
	{
		u32 dsn, dsm, dq, dlane, didx, drd, drn, drm;

		if (pac_dot_decode(e->insn, &dsn, &dsm, &dq, &dlane,
		    &didx, &drd, &drn, &drm)) {
			pac_emulate_dot(dsn, dsm, dq, dlane, didx, drd, drn,
			    drm, regs);
			return 1;
		}
	}
	{
		u32 sv, srd, srn, srm, sra, simm;

		if (pac_sha3_decode(e->insn, &sv, &srd, &srn, &srm, &sra,
		    &simm)) {
			pac_emulate_sha3(sv, srd, srn, srm, sra, simm, regs);
			return 1;
		}
	}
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
/*
 * EL0 undefined-instruction emulation.
 *
 * On a core without FEAT_SHA3 (and for the few PAC forms that cannot be
 * rewritten in place: LDRA whose immediate does not fit a plain load, and
 * PACGA with Rm=SP), the instruction raises an UNDEFINED exception at EL0.
 * HVC is not encodable at EL0, so the kernel's own undefined-instruction
 * path is used instead: patch.c replaces the single
 * `bl handle_uncategorized` in sleh_synchronous with `hvc #GH_UNDEF_HVC`.
 * On entry:
 *
 *   regs[0]  the arm_saved_state_t * the kernel was about to pass
 *   elr      the instruction after the HVC (after the original call)
 *
 * If the instruction emulates, the thread's saved PC is advanced by four and
 * EL1 resumes after the call, exactly as if the kernel handler had returned.
 * Otherwise the original handler is entered by returning to its entry with LR
 * set to the return address, preserving XNU's SIGILL path untouched.
 */
#define GH_SS_FLAVOR      0u
#define GH_SS_X           8u
#define GH_SS_FP          240u
#define GH_SS_LR          248u
#define GH_SS_SP          256u
#define GH_SS_PC          264u
#define GH_SS_CPSR        272u
#define GH_SS_FAR         280u
#define GH_SS_ESR         288u
#define GH_SAVED_STATE64  21u	/* ARM_SAVED_STATE64 */

static int pac_state_rd32(u64 state, u32 off, u32 *out)
{
	u64 pa;

	if (gh_guest_pa_el1(state + off, &pa) != 0)
		return -1;
	pac_clean_range(pa, 4);
	*out = pac_rd32(pa);
	return 0;
}

static int pac_state_rd64(u64 state, u32 off, u64 *out)
{
	u64 pa;

	if (gh_guest_pa_el1(state + off, &pa) != 0)
		return -1;
	pac_clean_range(pa, 8);
	*out = pac_rd64(pa);
	return 0;
}

static int pac_state_wr64(u64 state, u32 off, u64 v)
{
	u64 pa;
	unsigned i;

	if (gh_guest_pa_el1(state + off, &pa) != 0)
		return -1;
	pac_clean_range(pa, 8);
	for (i = 0; i < 8; i++)
		*(volatile u8 *)(pa + i) = (u8)(v >> (8 * i));
	pac_clean_range(pa, 8);
	return 0;
}

static int pac_state_reg_off(u32 r, u32 *off)
{
	if (r < 29u) {
		*off = GH_SS_X + 8u * r;
		return 0;
	}
	if (r == 29u) {
		*off = GH_SS_FP;
		return 0;
	}
	if (r == 30u) {
		*off = GH_SS_LR;
		return 0;
	}
	if (r == 31u) {
		*off = GH_SS_SP;
		return 0;
	}
	return -1;
}

static int pac_state_rdreg(u64 state, u32 r, u64 *v)
{
	u32 off;

	if (pac_state_reg_off(r, &off) != 0)
		return -1;
	return pac_state_rd64(state, off, v);
}

static int pac_state_wrreg(u64 state, u32 r, u64 v)
{
	u32 off;

	if (r == 31u)
		return 0;		/* XZR destination */
	if (pac_state_reg_off(r, &off) != 0)
		return -1;
	return pac_state_wr64(state, off, v);
}

/* Register view for the shared LSE emulation core.  Register 31 is SP when
 * read as a base register; the core never passes 31 for an operand. */
static int pac_lse_read(void *ctx, u32 r, u64 *v)
{
	u64 state = (u64)ctx;

	if (r < 31u)
		return pac_state_rdreg(state, r, v);
	if (r == 31u)
		return pac_state_rd64(state, GH_SS_SP, v);
	return -1;
}

static int pac_lse_write(void *ctx, u32 r, u64 v)
{
	if (r == 31u)
		return 0;
	return pac_state_wrreg((u64)ctx, r, v);
}

static int pac_user_rd32(u64 va, u32 *out)
{
	u64 pa;

	/* Fetching an instruction from a user page is not an EL0 data read:
	 * XNU maps user text execute-only, so AT S1E0R is denied while the
	 * page is still fetchable.  Fall back to the EL1 read translation. */
	if (gh_guest_pa_el0(va, &pa) == 0) {
		pac_clean_range(pa, 4);
		*out = pac_rd32(pa);
		return 0;
	}
	if (gh_guest_pa_el1(va, &pa) == 0) {
		pac_clean_range(pa, 4);
		*out = pac_rd32(pa);
		return 0;
	}
	return -1;
}

static int pac_kernel_rd32(u64 va, u32 *out)
{
	u64 pa;

	if ((va & 3u) || gh_guest_pa_el1(va, &pa) != 0)
		return -1;
	pac_clean_range(pa, 4);
	*out = pac_rd32(pa);
	return 0;
}

static int pac_kernel_rd64(u64 va, u64 *out)
{
	u64 v = 0;
	unsigned i;

	for (i = 0; i < 8u; i++) {
		u64 pa;

		if (gh_guest_pa_el1(va + i, &pa) != 0)
			return -1;
		pac_clean_range(pa, 1);
		v |= (u64)*(volatile u8 *)pa << (8u * i);
	}
	*out = v;
	return 0;
}

/*
 * Replace a kernel LSE instruction with the HVC that names its side-table
 * entry, once the undefined-instruction hook has emulated its first
 * execution.  Done under the rewriter lock so two cores cannot allocate
 * slots or patch the same word concurrently.
 */
static void pac_lse_lazy_patch(u64 va, u32 insn)
{
	u64 pa;
	u32 imm;

	if (gh_guest_pa_el1(va, &pa) != 0)
		return;
	pac_lock();
	pac_clean_range(pa, 4);
	if (pac_rd32(pa) == insn) {
		if (gh_lse_hvc_alloc(insn, va, &imm)) {
			pac_wr32(pa, ARM64_HVC(imm));
			pac_clean_range(pa, 4);
			pac_sync_icache();
			g_lse_rewritten++;
		} else {
			g_lse_unsupported++;
		}
	}
	pac_unlock();
}

static int pac_user_rd64(u64 va, u64 *out)
{
	u64 v = 0;
	unsigned i;

	for (i = 0; i < 8; i++) {
		u64 pa;

		if (gh_guest_pa_el0(va + i, &pa) != 0)
			return -1;
		pac_clean_range(pa, 1);
		v |= (u64)*(volatile u8 *)pa << (8 * i);
	}
	*out = v;
	return 0;
}

/*
 * The saved thread state is covered by XNU's JOP hash (PC, CPSR, LR, x16,
 * x17).  After we change the saved PC (or one of those registers), re-enter
 * EL1 at ml_sign_thread_state(state, pc, cpsr, lr, x16, x17) with LR set to
 * our continuation so the kernel recomputes and stores the hash; the call
 * returns to the instruction after the HVC, i.e. where sleh_synchronous
 * resumes after handle_uncategorized would have returned.
 */
static u64 pac_undef_resign(u64 state, u64 elr, u64 *regs)
{
	u64 pc, lr, x16, x17;
	u32 cpsr;

	/* The HVC replaced a `bl`; restore the LR value that the call would
	 * have left behind before resuming at elr. */
	regs[30] = elr;
	if (!gh_sign_thread_state_va)
		return elr;
	if (pac_state_rd64(state, GH_SS_PC, &pc) != 0 ||
	    pac_state_rd32(state, GH_SS_CPSR, &cpsr) != 0 ||
	    pac_state_rd64(state, GH_SS_LR, &lr) != 0 ||
	    pac_state_rd64(state, GH_SS_X + 8u * 16u, &x16) != 0 ||
	    pac_state_rd64(state, GH_SS_X + 8u * 17u, &x17) != 0)
		return elr;
	regs[0] = state;
	regs[1] = pc;
	regs[2] = (u64)cpsr;
	regs[3] = lr;
	regs[4] = x16;
	regs[5] = x17;
	return gh_sign_thread_state_va;
}

static u64 pac_undef_fallback(u64 pc, u32 insn, u64 elr, u64 *regs)
{
	static u32 logged;

	if (logged < 8u) {
		logged++;
		gh_uart_puts("undef: fallback pc=");
		gh_uart_puthex(pc);
		gh_uart_puts(" insn=");
		gh_uart_puthex(insn);
		gh_uart_putc('\n');
	}
	/* Recreate the `bl`: LR is the return address, and the EL1 handler
	 * is entered from its prologue as if called normally. */
	regs[30] = elr;
	return gh_undef_handler_va ? gh_undef_handler_va : elr;
}

/*
 * Resume an EL1 (kernel) context directly after emulating its faulting
 * instruction.  Early in boot XNU has TPIDR_EL1 cleared, and its normal
 * exception-return path dereferences it; restoring the saved thread state
 * straight into the EL2 trap frame avoids that path and is equivalent to the
 * instruction having executed natively.
 */
static u64 pac_kernel_resume(u64 state, u64 *regs, u64 pc)
{
	u64 v, sp;
	u32 cpsr, fpsr, fpcr;
	unsigned i;

	for (i = 0; i < 31u; i++) {
		if (pac_state_rd64(state, GH_SS_X + 8u * i, &v) != 0)
			v = 0;
		regs[i] = v;
	}
	for (i = 0; i < 32u; i++) {
		u64 lo = 0, hi = 0;

		if (pac_state_rd64(state, 320u + 16u * i, &lo) != 0)
			lo = 0;
		if (pac_state_rd64(state, 328u + 16u * i, &hi) != 0)
			hi = 0;
		regs[GH_PAC_HVC_QOFF + 2u * i] = lo;
		regs[GH_PAC_HVC_QOFF + 2u * i + 1u] = hi;
	}
	if (pac_state_rd32(state, 832u, &fpsr) != 0)
		fpsr = 0;
	if (pac_state_rd32(state, 836u, &fpcr) != 0)
		fpcr = 0;
	regs[96] = (u64)fpcr;		/* frame + 768: FPCR */
	regs[97] = (u64)fpsr;		/* frame + 776: FPSR */
	if (pac_state_rd64(state, GH_SS_SP, &sp) != 0)
		sp = 0;
	if (pac_state_rd32(state, GH_SS_CPSR, &cpsr) != 0)
		cpsr = 0x3c4u;
	if ((cpsr & 0xfu) == 4u)
		__asm__ volatile("msr sp_el0, %0" :: "r"(sp) : "memory");
	else if ((cpsr & 0xfu) == 5u)
		__asm__ volatile("msr sp_el1, %0" :: "r"(sp) : "memory");
	__asm__ volatile("msr spsr_el2, %0\n\tisb" :: "r"((u64)cpsr)
	    : "memory");
	return pc + 4;
}

static void pac_state_q_save(u64 state, u32 r, u64 *regs)
{
	u64 lo = regs[GH_PAC_HVC_QOFF + 2u * r];
	u64 hi = regs[GH_PAC_HVC_QOFF + 2u * r + 1u];

	(void)pac_state_wr64(state, 320u + 16u * r, lo);
	(void)pac_state_wr64(state, 328u + 16u * r, hi);
}

/*
 * Deliver a data abort for a user instruction that we trapped before its
 * memory access could fault.  XNU's normal synchronous-exception handler is
 * re-entered with the same saved state and a fabricated abort; when it
 * returns, the user retries the instruction and our emulator sees the page
 * that vm_fault()/COW just fixed up.  LR points at the continuation of the
 * patched `bl handle_uncategorized` so the outer sleh_synchronous unwinds
 * normally afterwards.
 */
static u64 pac_user_replay_abort(u64 state, u64 pc, u64 far, u32 esr,
    u64 elr, u64 *regs)
{
	if (!gh_sleh_synchronous_va)
		return pac_undef_fallback(pc, 0, elr, regs);
	(void)pac_state_wr64(state, GH_SS_PC, pc);
	(void)pac_state_wr64(state, GH_SS_FAR, far);
	(void)pac_state_wr64(state, GH_SS_ESR, (u64)esr);
	regs[0] = state;
	regs[1] = (u64)esr;
	regs[2] = far;
	regs[3] = 0;
	regs[30] = elr;
	return gh_sleh_synchronous_va;
}

u64 gh_emulate_user_undef(u64 elr, u64 *regs)
{
	u64 state = regs[0];
	u64 pc = 0, base, addr, val, nv, mv;
	u32 flavor, cpsr, insn = 0, rt, rn, rd;
	u32 sv, srd, srn, srm, sra, simm;
	struct gh_lse_insn lse;
	i64 off;
	int wb, is_user, is_kernel;

	if (state == 0)
		return pac_undef_fallback(pc, insn, elr, regs);
	if (pac_state_rd32(state, GH_SS_FLAVOR, &flavor) != 0 ||
	    flavor != GH_SAVED_STATE64)
		return pac_undef_fallback(pc, insn, elr, regs);
	if (pac_state_rd64(state, GH_SS_PC, &pc) != 0 ||
	    pac_state_rd32(state, GH_SS_CPSR, &cpsr) != 0)
		return pac_undef_fallback(pc, insn, elr, regs);
	/* EL0 (64-bit user) and EL1 (kernel) faults are emulated. */
	is_user = (cpsr & 0xfu) == 0u;
	is_kernel = ((cpsr & 0xfu) == 0x4u || (cpsr & 0xfu) == 0x5u) &&
	    (cpsr & (1u << 4)) == 0u;
	if (!is_user && !is_kernel)
		return pac_undef_fallback(pc, insn, elr, regs);
	if (is_user) {
		if (pac_user_rd32(pc, &insn) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
	} else {
		if (pac_kernel_rd32(pc, &insn) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
	}

	/*
	 * A core can execute a stale cached copy of an LSE instruction at a
	 * site we already rewrote to an HVC.  The UNDEF handler then reads the
	 * HVC word from memory; recover the original LSE instruction from the
	 * side table and emulate it instead of treating the HVC as unknown.
	 */
	if ((insn & 0xffe0001fu) == 0xd4000002u) {
		u32 orig;

		if (gh_lse_hvc_lookup((insn >> 5) & 0xffffu, &orig))
			insn = orig;
	}

	/* Backstop for a speculation barrier whose page was not scanned. */
	if (pac_is_spec_barrier(insn)) {
		if (is_kernel) {
			g_undef_emulated++;
			return pac_kernel_resume(state, regs, pc);
		}
		if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		g_undef_emulated++;
		return pac_undef_resign(state, elr, regs);
	}

	if (gh_lse_decode(insn, &lse)) {
		struct gh_lse_regs view;
		int lr;

		if (is_user) {
			u64 ub;
			u32 total, fsc = 0;
			u64 upa;

			if (pac_lse_read((void *)state, lse.rn, &ub) != 0)
				return pac_undef_fallback(pc, insn, elr, regs);
			total = (u32)lse.size * (lse.pair ? 2u : 1u);
			if ((ub & ((u64)total - 1ull)) != 0) {
				u32 aesr = (0x24u << 26) | (1u << 25) |
				    (1u << 6) | 0x21u;	/* alignment fault */

				return pac_user_replay_abort(state, pc, ub,
				    aesr, elr, regs);
			}
			if (gh_guest_pa_el0w_fsc(ub, &upa, &fsc) != 0) {
				u32 aesr = (0x24u << 26) | (1u << 25) |
				    (1u << 6) | (fsc & 0x3fu);

				return pac_user_replay_abort(state, pc, ub,
				    aesr, elr, regs);
			}
		}
		view.ctx = (void *)state;
		view.read = pac_lse_read;
		view.write = pac_lse_write;
		lr = gh_lse_emulate_insn(insn, &view,
		    is_user ? gh_guest_pa_el0w : gh_guest_pa_el1w,
		    is_user ? 0 : 1);
		if (lr != 1)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (is_kernel) {
			pac_lse_lazy_patch(pc, insn);
			g_undef_emulated++;
			return pac_kernel_resume(state, regs, pc);
		}
		if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		g_undef_emulated++;
		return pac_undef_resign(state, elr, regs);
	}

	{
		u32 dsn, dsm, dq, dlane, didx, drd, drn, drm;

		if (pac_dot_decode(insn, &dsn, &dsm, &dq, &dlane, &didx,
		    &drd, &drn, &drm)) {
			if (is_kernel) {
				u64 ret = pac_kernel_resume(state, regs, pc);

				pac_emulate_dot(dsn, dsm, dq, dlane, didx, drd,
				    drn, drm, regs);
				g_undef_emulated++;
				return ret;
			}
			if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
				return pac_undef_fallback(pc, insn, elr, regs);
			pac_emulate_dot(dsn, dsm, dq, dlane, didx, drd, drn,
			    drm, regs);
			pac_state_q_save(state, drd, regs);
			g_undef_emulated++;
			return pac_undef_resign(state, elr, regs);
		}
	}

	if (pac_sha3_decode(insn, &sv, &srd, &srn, &srm, &sra, &simm)) {
		if (is_kernel) {
			u64 ret = pac_kernel_resume(state, regs, pc);

			pac_emulate_sha3(sv, srd, srn, srm, sra, simm, regs);
			g_undef_emulated++;
			return ret;
		}
		if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		pac_emulate_sha3(sv, srd, srn, srm, sra, simm, regs);
		pac_state_q_save(state, srd, regs);
		g_undef_emulated++;
		return pac_undef_resign(state, elr, regs);
	}

	if (pac_ldra_decode(insn, &rt, &rn, &off, &wb) == 0) {
		if (pac_state_rdreg(state, rn, &base) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		addr = base + (u64)off;
		if ((is_user ? pac_user_rd64(addr, &val) :
		    pac_kernel_rd64(addr, &val)) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (pac_state_wrreg(state, rt, val) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (wb && pac_state_wrreg(state, rn, addr) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (is_kernel) {
			g_undef_emulated++;
			return pac_kernel_resume(state, regs, pc);
		}
		if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		g_undef_emulated++;
		return pac_undef_resign(state, elr, regs);
	}

	/* PACGA with Rm=SP: identity model turns PACGA into EOR, and SP is
	 * not XZR.  The rewriter leaves this one encoding to be emulated. */
	if ((insn & 0xffe0fc00u) == 0x9ac03000u &&
	    ((insn >> 16) & 0x1fu) == 31u) {
		rd = insn & 0x1fu;
		rn = (insn >> 5) & 0x1fu;
		if (pac_state_rdreg(state, rn, &nv) != 0 ||
		    pac_state_rdreg(state, 31u, &mv) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (pac_state_wrreg(state, rd, nv ^ mv) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		if (is_kernel) {
			g_undef_emulated++;
			return pac_kernel_resume(state, regs, pc);
		}
		if (pac_state_wr64(state, GH_SS_PC, pc + 4) != 0)
			return pac_undef_fallback(pc, insn, elr, regs);
		g_undef_emulated++;
		return pac_undef_resign(state, elr, regs);
	}

	return pac_undef_fallback(pc, insn, elr, regs);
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
