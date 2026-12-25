/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/lse_core.h - pure ARMv8.1 LSE decode/operation core.
 *
 * No EL2 or CPU state here: this is shared by the guest rewriter and the
 * host tests, so every encoding and operation can be checked without a board.
 */
#ifndef GATEHOUSE_LSE_CORE_H
#define GATEHOUSE_LSE_CORE_H

#include "gh.h"

enum gh_lse_kind {
	GH_LSE_NONE = 0,
	GH_LSE_LDOP,	/* LDADD/LDCLR/LDEOR/LDSET/LDSMAX/LDSMIN/LDUMAX/LDUMIN */
	GH_LSE_SWP,	/* SWP */
	GH_LSE_CAS,	/* CAS */
	GH_LSE_CASP,	/* CASP (pair) */
};

enum gh_lse_op {
	GH_LSE_ADD = 0,
	GH_LSE_CLR = 1,
	GH_LSE_EOR = 2,
	GH_LSE_SET = 3,
	GH_LSE_SMAX = 4,
	GH_LSE_SMIN = 5,
	GH_LSE_UMAX = 6,
	GH_LSE_UMIN = 7,
};

struct gh_lse_insn {
	u8 kind;
	u8 op;		/* gh_lse_op for LDOP; 0 otherwise */
	u8 size;	/* element size in bytes: 1, 2, 4 or 8 */
	u8 acq;		/* acquire bit */
	u8 rel;		/* release bit */
	u8 pair;	/* 1 for CASP */
	u8 rs;		/* source / expected-and-old register */
	u8 rt;		/* destination / new-value register */
	u8 rn;		/* base register (31 = SP) */
};

/* Decode one LSE instruction word.  Returns 1 on a match. */
int gh_lse_decode(u32 insn, struct gh_lse_insn *out);

/* Apply a single-element LSE operation to `old` and `operand`, truncated to
 * the instruction size.  CAS/CASP are handled by the caller. */
u64 gh_lse_apply(const struct gh_lse_insn *in, u64 old, u64 operand);

/* Element mask for a decoded size. */
u64 gh_lse_mask(u32 size);

#endif
