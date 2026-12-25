/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/lse.h - EL2-side ARMv8.1 LSE compatibility.
 *
 * A CPU without FEAT_LSE (Cortex-A72 / Raspberry Pi 4) treats the LSE
 * atomic instructions as UNDEFINED.  Kernel text is rewritten on first fetch
 * to an HVC; user text is left in place and reaches EL2 through the kernel's
 * undefined-instruction hook.  Both paths emulate the operation with LL/SC
 * against a temporary cacheable EL2 identity mapping of guest RAM, so the
 * read-modify-write is atomic and cache-coherent with the guest.
 */
#ifndef GATEHOUSE_LSE_H
#define GATEHOUSE_LSE_H

#include "gh.h"

/* Register access used by the emulation core.  read(31) returns the stack
 * pointer for a base register; operand/destination register 31 is treated
 * as XZR/WZR by the caller and never passed here. */
struct gh_lse_regs {
	void *ctx;
	int (*read)(void *ctx, u32 r, u64 *v);
	int (*write)(void *ctx, u32 r, u64 v);
};

/* True when the CPU implements FEAT_LSE (ID_AA64ISAR0_EL1.Atomic != 0). */
int gh_lse_supported(void);

/* Build the EL2 identity map used by the LL/SC emulation.  Called once at
 * handoff while EL2's own MMU and caches are off. */
void gh_lse_init(void);

/* Allocate/reuse an HVC side-table entry for a kernel LSE instruction.
 * Returns 1 and fills *imm when successful. */
int gh_lse_hvc_alloc(u32 insn, u64 pc, u32 *imm);

/* Handle one of the LSE HVCs.  Returns 1 if `imm` belongs to this layer. */
int gh_lse_emulate_hvc(u32 imm, u64 *regs);

/* Look up the original LSE instruction for an LSE HVC immediate.  Used when
 * a core executes a stale cached LSE opcode at a site already patched to HVC
 * and the kernel reports UNDEFINED while memory holds the HVC. */
int gh_lse_hvc_lookup(u32 imm, u32 *insn);

/* Emulate a decoded LSE instruction against an arbitrary register view and
 * a write-permission-checking VA->PA translator.  `mirror_shadow` must be
 * non-zero for kernel (EL1) instructions whose target may be a guest
 * page-table page protected by the 16K->4K shadow layer.  Returns 1 on
 * success, 0 if the word is not LSE, -1 if the operation could not be
 * performed (fault, alignment or state access failure). */
int gh_lse_emulate_insn(u32 insn, const struct gh_lse_regs *regs,
    int (*translate)(u64 va, u64 *pa), int mirror_shadow);

#endif
