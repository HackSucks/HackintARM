/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * Decode the integer loads and stores that abort with ESR_EL2.ISV == 0:
 * pre/post-indexed LDR/STR and LDP/STP.  For these the syndrome's SAS, SRT
 * and SF fields are not valid, so the instruction itself has to be read.
 */
#ifndef GH_LDST_H
#define GH_LDST_H

struct gh_ldst {
	unsigned rt, rt2, rn;
	unsigned size;		/* bytes per register: 1, 2, 4 or 8 */
	int pair, load, sign, sf;
	int writeback, post;
	long long imm;		/* byte offset */
};

static inline int gh_ldst_decode(unsigned int insn, struct gh_ldst *d)
{
	unsigned top = insn >> 30;

	d->rt = insn & 0x1fu;
	d->rn = (insn >> 5) & 0x1fu;
	d->rt2 = (insn >> 10) & 0x1fu;

	/* LDR/STR (immediate), post-index or pre-index, V == 0. */
	if ((insn & 0x3f200400u) == 0x38000400u) {
		unsigned opc = (insn >> 22) & 3u;
		int imm9 = (int)((insn >> 12) & 0x1ffu);

		if (opc >= 2u && (top == 3u || (top == 2u && opc == 3u)))
			return -1;
		d->size = 1u << top;
		d->pair = 0;
		d->load = opc != 0u;
		d->sign = opc >= 2u;
		d->sf = opc == 2u || (top == 3u && opc == 1u);
		d->writeback = 1;
		d->post = ((insn >> 11) & 1u) == 0u;
		d->imm = imm9 >= 256 ? imm9 - 512 : imm9;
		return 0;
	}

	/* LDP/STP/LDPSW, all four addressing modes, V == 0. */
	if ((insn & 0x3e000000u) == 0x28000000u) {
		unsigned mode = (insn >> 23) & 3u;
		int imm7 = (int)((insn >> 15) & 0x7fu);

		d->load = (int)((insn >> 22) & 1u);
		/* opc 01 is LDPSW (STGP as a store); 11 is unallocated. */
		if (top == 3u || (top == 1u && (!d->load || mode == 0u)))
			return -1;
		d->size = top == 2u ? 8u : 4u;
		d->pair = 1;
		d->sign = top == 1u;
		d->sf = top != 0u;
		d->writeback = mode == 1u || mode == 3u;
		d->post = mode == 1u;
		d->imm = (long long)(imm7 >= 64 ? imm7 - 128 : imm7) *
		    (long long)d->size;
		return 0;
	}
	return -1;
}

#endif
