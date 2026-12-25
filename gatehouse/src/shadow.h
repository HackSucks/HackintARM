/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/shadow.h - EL2 shadow page-table layer.
 *
 * XNU programs a 16 KiB stage-1 translation.  On a core whose stage-1 walker
 * only implements 4 KiB granules, EL2 intercepts the MMU register writes and
 * TLB maintenance (HCR_EL2.TVM/TRVM/TTLB), keeps the guest's 16 KiB tables
 * read-only in stage 2, and maintains an equivalent 4 KiB shadow translation
 * for the hardware.  On a core that supports 16 KiB stage-1 translation the
 * layer is completely inactive: no traps are enabled and the guest's tables
 * are used directly.
 */
#ifndef GATEHOUSE_SHADOW_H
#define GATEHOUSE_SHADOW_H

#include "gh.h"

/* HCR_EL2 bits armed only while XNU runs in shadow mode. */
#define GH_HCR_TVM	(1ULL << 26)
#define GH_HCR_TRVM	(1ULL << 30)
#define GH_HCR_TID3	(1ULL << 18)
#define GH_HCR_TTLB	(1ULL << 25)
#define GH_HCR_SHADOW	(GH_HCR_TVM | GH_HCR_TRVM | GH_HCR_TID3 | GH_HCR_TTLB)

/* Requested by config.txt: GH_SHADOW_AUTO/FORCE/OFF (config.h). */
extern int gh_shadow_request;

/* Non-zero once the shadow path is active on this machine. */
int gh_shadow_active(void);
/* One-time detection; called from gh_stage2_init before the guest starts. */
void gh_shadow_init(void);
/* Arm HCR_EL2 traps for XNU (boot CPU or a released secondary). */
void gh_shadow_boot_xnu(void);
/* Return the HCR trap bits appropriate for the guest about to run. */
u64 gh_shadow_hcr_bits(void);

/* Overcommit context save/restore of the guest-visible MMU state. */
void gh_shadow_vcpu_save(unsigned core, struct gh_vcpu_ctx *c);
void gh_shadow_vcpu_load(unsigned core, struct gh_vcpu_ctx *c);

/*
 * Trap handlers.  Return 1 when the trap belongs to the shadow layer and
 * *ret_elr holds the PC to resume the guest at; 0 leaves it for the generic
 * handler.
 */
int gh_shadow_sysreg(u64 esr, u64 elr, u64 *regs, u64 *ret_elr);
int gh_shadow_dabt(u64 esr, u64 far, u64 hpfar, u64 elr, u64 *regs,
    u64 *ret_elr);
/* Software-step fallback for a page-table write whose syndrome was not
 * emulatable.  Returns 1 when it consumed the step. */
int gh_shadow_step_done(void);

/*
 * Mirror a write performed by the EL2 LSE emulator.  Those writes bypass the
 * stage-2 read-only protection on guest page-table pages, so when an atomic
 * instruction (for example CAS/CASL updating a PTE) touches a bound guest
 * table page, the changed descriptors must be propagated to active shadows.
 * `old_q` holds the 8-byte-aligned words covering the write range before the
 * operation.  The guest memory must already contain the new value.
 */
void gh_shadow_lse_write(u64 pa, u32 size, const u64 *old_q);

/*
 * Execute the hardware 4K TLBI(s) equivalent to one guest VA TLBI operand.
 * `guest_shift` is the guest's translation granule shift (12 or 14);
 * `all_asids`, `last_level` and `local` select the variant.  Also used by
 * pac.c's range-TLBI emulator on cores without FEAT_TLBIRANGE.
 */
void gh_shadow_tlbi_va(u64 operand, int last_level, int all_asids,
    int local, unsigned guest_shift);

#endif /* GATEHOUSE_SHADOW_H */
