// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/lse_core.c - ARMv8.1 LSE instruction decoder and ALU.
 *
 * Encodings follow the ARM ARM and are cross-checked against LLVM's
 * AArch64InstrFormats.td / AArch64InstrInfo.td:
 *
 *   CAS   SZ |001000|1|A|1|Rs |R|11111|Rn|Rt
 *   CASP  0|SZ|001000|0|A|1|Rs |R|11111|Rn|Rt
 *   SWP   SZ |111000|A|R|1|Rs |1|000|00|Rn|Rt
 *   LDOP  SZ |111000|A|R|1|Rs |0|opc|00|Rn|Rt
 *
 * SWP/LDOP use bits [23]=A, [22]=R; CAS/CASP use [22]=A, [15]=R (bit 23 is
 * the NP flag, 1 for CAS and 0 for CASP).
 */
#include "lse_core.h"

u64 gh_lse_mask(u32 size)
{
	switch (size) {
	case 1:
		return 0xffull;
	case 2:
		return 0xffffull;
	case 4:
		return 0xffffffffull;
	default:
		return ~0ull;
	}
}

int gh_lse_decode(u32 insn, struct gh_lse_insn *out)
{
	u32 sz;

	/* CAS (NP=1). */
	if ((insn & 0x3fa07c00u) == 0x08a07c00u) {
		sz = (insn >> 30) & 3u;
		out->kind = GH_LSE_CAS;
		out->op = 0;
		out->size = (u8)(1u << sz);
		out->acq = (u8)((insn >> 22) & 1u);
		out->rel = (u8)((insn >> 15) & 1u);
		out->pair = 0;
		out->rs = (u8)((insn >> 16) & 0x1fu);
		out->rn = (u8)((insn >> 5) & 0x1fu);
		out->rt = (u8)(insn & 0x1fu);
		return 1;
	}

	/* CASP (NP=0, bit31=0, size bit30: 0 = W pair, 1 = X pair). */
	if ((insn & 0xbfa07c00u) == 0x08207c00u) {
		sz = (insn >> 30) & 1u;
		out->kind = GH_LSE_CASP;
		out->op = 0;
		out->size = (u8)(sz ? 8u : 4u);
		out->acq = (u8)((insn >> 22) & 1u);
		out->rel = (u8)((insn >> 15) & 1u);
		out->pair = 1;
		out->rs = (u8)((insn >> 16) & 0x1fu);
		out->rn = (u8)((insn >> 5) & 0x1fu);
		out->rt = (u8)(insn & 0x1fu);
		return 1;
	}

	/* SWP: LDOP space with bit15=1 and opc=000. */
	if ((insn & 0x3f20fc00u) == 0x38208000u) {
		sz = (insn >> 30) & 3u;
		out->kind = GH_LSE_SWP;
		out->op = 0;
		out->size = (u8)(1u << sz);
		out->acq = (u8)((insn >> 23) & 1u);
		out->rel = (u8)((insn >> 22) & 1u);
		out->pair = 0;
		out->rs = (u8)((insn >> 16) & 0x1fu);
		out->rn = (u8)((insn >> 5) & 0x1fu);
		out->rt = (u8)(insn & 0x1fu);
		return 1;
	}

	/* LDOP family: LDOP space with bit15=0 and opc in bits [14:12]. */
	if ((insn & 0x3f208c00u) == 0x38200000u) {
		sz = (insn >> 30) & 3u;
		out->kind = GH_LSE_LDOP;
		out->op = (u8)((insn >> 12) & 7u);
		out->size = (u8)(1u << sz);
		out->acq = (u8)((insn >> 23) & 1u);
		out->rel = (u8)((insn >> 22) & 1u);
		out->pair = 0;
		out->rs = (u8)((insn >> 16) & 0x1fu);
		out->rn = (u8)((insn >> 5) & 0x1fu);
		out->rt = (u8)(insn & 0x1fu);
		return 1;
	}

	return 0;
}

static i64 lse_sext(u64 v, u32 size)
{
	u32 bits = size * 8u;

	v &= gh_lse_mask(size);
	if (bits < 64u && (v & (1ull << (bits - 1u))))
		v |= ~gh_lse_mask(size);
	return (i64)v;
}

u64 gh_lse_apply(const struct gh_lse_insn *in, u64 old, u64 operand)
{
	u64 mask = gh_lse_mask(in->size);
	u64 res;

	old &= mask;
	operand &= mask;
	switch (in->kind) {
	case GH_LSE_SWP:
		res = operand;
		break;
	case GH_LSE_LDOP:
		switch (in->op) {
		case GH_LSE_ADD:
			res = old + operand;
			break;
		case GH_LSE_CLR:
			res = old & ~operand;
			break;
		case GH_LSE_EOR:
			res = old ^ operand;
			break;
		case GH_LSE_SET:
			res = old | operand;
			break;
		case GH_LSE_SMAX:
			res = lse_sext(old, in->size) >=
			    lse_sext(operand, in->size) ? old : operand;
			break;
		case GH_LSE_SMIN:
			res = lse_sext(old, in->size) <=
			    lse_sext(operand, in->size) ? old : operand;
			break;
		case GH_LSE_UMAX:
			res = old >= operand ? old : operand;
			break;
		case GH_LSE_UMIN:
			res = old <= operand ? old : operand;
			break;
		default:
			res = old;
			break;
		}
		break;
	default:
		res = old;
		break;
	}
	return res & mask;
}
