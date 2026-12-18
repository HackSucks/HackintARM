// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/pauth.h - pointer authentication (FEAT_PAuth) emulation.
//
// XNU on Apple Silicon is built for arm64e: nearly every function signs and
// authenticates its frame pointer and its return address, and the kernel
// collection is full of PAC/AUT instructions.  A machine that does not expose
// FEAT_PAuth (or whose host PAuth cannot be used while Trestle owns EL2) has
// to either trap those instructions or rewrite them.  This module is the one
// place that knows what a PAC instruction means, so the trap path, a future
// rewriter, and the tests all agree.
//
// Four strategies are selectable at run time:
//
//   NATIVE        leave the instruction to the CPU.  The module does not
//                 emulate anything; the trap dispatcher reports NOT_HANDLED.
//   TRAP_EMULATE  software implementation of QEMU's pauth-impdef algorithm
//                 (xxHash64 based), with virtual keys per vCPU.
//   NOP           every PAC/AUT/XPAC instruction is a no-op.  Signing does not
//                 happen and authentication always succeeds.
//   STRIP         like NOP, but the PAC field of the value is canonicalised
//                 (the XPAC operation) instead of being left untouched.  This
//                 is the "make every pointer look unsigned" strategy.
//
// The software algorithm follows QEMU target/arm/tcg/pauth_helper.c:
//
//   pauth_computepac_impdef() = qemu_xxhash64_4(data, modifier,
//                                               key.lo, key.hi)
//   pauth_addpac() / pauth_auth() implement the pointer-field insertion and
//   extraction using TCR.TnSZ and TBI.
//
// Only the impdef algorithm and the common PAC/AUT/XPAC forms are covered.
// The architected QARMA5/QARMA3 algorithms (APA/APA3 == 2+) are a TODO; the
// capability detector reports them but the emulator refuses to pretend they
// are QEMU's impdef hash.
#ifndef TRESTLE_PAUTH_H
#define TRESTLE_PAUTH_H

#include "trestle.h"

// AES-128 key material is 128 bits.  The ARM pseudocode calls the high half
// key0 and the low half key1; `lo`/`hi` match the AP*KEYLO/HI_EL1 registers.
typedef struct {
    u64 lo;
    u64 hi;
} trestle_pac_key;

typedef enum {
    TRESTLE_PAC_KEY_APIA = 0,   // instruction, A
    TRESTLE_PAC_KEY_APIB,       // instruction, B
    TRESTLE_PAC_KEY_APDA,       // data, A
    TRESTLE_PAC_KEY_APDB,       // data, B
    TRESTLE_PAC_KEY_APGA,       // generic (PACGA)
    TRESTLE_PAC_KEY_COUNT
} trestle_pac_key_id;

// The key set of one vCPU.  `sctlr_el1` is the guest's SCTLR_EL1 snapshot:
// EnIA/EnIB/EnDA/EnDB decide whether a trapped instruction would have done
// anything at all.  `valid_mask` records which keys have been programmed.
typedef struct {
    trestle_pac_key key[TRESTLE_PAC_KEY_COUNT];
    u64             sctlr_el1;
    u32             valid_mask;
} trestle_pauth_keys;

typedef struct {
    trestle_pauth_keys keys;
} trestle_pauth_vcpu;

// The translation regime parameters that decide where the PAC field lives.
// `tsz` is TCR_EL1.TnSZ (VA bits = 64 - tsz); `tbi` is TCR_EL1.TBI0/1;
// `feature` is the QEMU ARMPauthFeature value from ID_AA64ISAR1 (1..5).
typedef struct {
    u32 tsz;
    u32 tbi;
    u8  feature;
} trestle_pauth_va;

// Capability report derived from ID_AA64ISAR1_EL1 and ID_AA64ISAR2_EL1.
// `address` is APA, `generic` is API (or APA3), `data` is GPA.
typedef struct {
    u8  apa;
    u8  api;
    u8  gpa;
    u8  apa3;
    int address;
    int generic;
    int data;
} trestle_pauth_caps;

typedef enum {
    TRESTLE_PAUTH_MODE_NATIVE = 0,
    TRESTLE_PAUTH_MODE_TRAP_EMULATE,
    TRESTLE_PAUTH_MODE_NOP,
    TRESTLE_PAUTH_MODE_STRIP,
} trestle_pauth_mode;

typedef enum {
    TRESTLE_PAUTH_OP_NONE = 0,
    // The generic (register-form) instructions.
    TRESTLE_PAUTH_OP_PACIA,
    TRESTLE_PAUTH_OP_PACIB,
    TRESTLE_PAUTH_OP_PACDA,
    TRESTLE_PAUTH_OP_PACDB,
    TRESTLE_PAUTH_OP_AUTIA,
    TRESTLE_PAUTH_OP_AUTIB,
    TRESTLE_PAUTH_OP_AUTDA,
    TRESTLE_PAUTH_OP_AUTDB,
    TRESTLE_PAUTH_OP_PACGA,
    TRESTLE_PAUTH_OP_XPACI,
    TRESTLE_PAUTH_OP_XPACD,
    // The HINT-space forms, which is what compilers actually emit.
    TRESTLE_PAUTH_OP_PACIA1716,
    TRESTLE_PAUTH_OP_PACIB1716,
    TRESTLE_PAUTH_OP_AUTIA1716,
    TRESTLE_PAUTH_OP_AUTIB1716,
    TRESTLE_PAUTH_OP_PACIAZ,
    TRESTLE_PAUTH_OP_PACIBZ,
    TRESTLE_PAUTH_OP_PACIASP,
    TRESTLE_PAUTH_OP_PACIBSP,
    TRESTLE_PAUTH_OP_AUTIAZ,
    TRESTLE_PAUTH_OP_AUTIBZ,
    TRESTLE_PAUTH_OP_AUTIASP,
    TRESTLE_PAUTH_OP_AUTIBSP,
    TRESTLE_PAUTH_OP_XPACLRI,
    // Authenticated control flow.  These are not HINT encodings: on a CPU
    // without FEAT_PAuth they are UNDEFINED, so the rewriter must replace
    // them rather than leaving them as NOPs.
    TRESTLE_PAUTH_OP_RETAA,
    TRESTLE_PAUTH_OP_RETAB,
    TRESTLE_PAUTH_OP_ERETAA,
    TRESTLE_PAUTH_OP_ERETAB,
    TRESTLE_PAUTH_OP_BRAA,
    TRESTLE_PAUTH_OP_BRAB,
    TRESTLE_PAUTH_OP_BLRAA,
    TRESTLE_PAUTH_OP_BLRAB,
    TRESTLE_PAUTH_OP_BRAAZ,
    TRESTLE_PAUTH_OP_BRABZ,
    TRESTLE_PAUTH_OP_BLRAAZ,
    TRESTLE_PAUTH_OP_BLRABZ,
    // Authenticated loads: LDRA/ LDRA B.  The op does not retain the key or
    // address form; trestle_pauth_rewrite() decodes those from the word.
    TRESTLE_PAUTH_OP_LDRAA,
    TRESTLE_PAUTH_OP_LDRAB,
} trestle_pauth_op;

typedef enum {
    TRESTLE_PAUTH_EMULATED = 0, // instruction retired; registers updated
    TRESTLE_PAUTH_AUTH_FAIL,    // AUT failed; result is poisoned/undefined
    TRESTLE_PAUTH_BAD_ESR,      // not a trapped PAC instruction (EC != 0x09)
    TRESTLE_PAUTH_BAD_INSN,     // ESR says PAC trap but the opcode is unknown
    TRESTLE_PAUTH_BAD_REG,      // Rn/Rm is SP but the caller supplied no SP
    TRESTLE_PAUTH_NOT_HANDLED,  // NATIVE: caller must execute the instruction
} trestle_pauth_result;

// The guest register frame used by the trap dispatcher.  `x` is x0..x30.
// `sp` is optional: a caller that cannot supply SP_EL1 may pass NULL, in
// which case instructions that name SP fail with BAD_REG instead of guessing.
typedef struct {
    u64 *x;
    u64 *sp;
} trestle_pauth_regs;

// Everything the trap dispatcher needs: the policy, the vCPU's keys and the
// guest's translation-regime parameters.
typedef struct {
    trestle_pauth_mode  mode;
    trestle_pauth_vcpu *vcpu;
    trestle_pauth_va    va;
} trestle_pauth_ctx;

// A trapped MSR/MRS to one of the five key pairs (ESR_EL2.EC == 0x18).  This
// is only reachable on a CPU whose fine-grained trap controls (FEAT_FGT) are
// configured to trap the key registers; otherwise Gatehouse samples the
// hardware keys with trestle_pauth_keys_read_hw().
typedef struct {
    trestle_pac_key_id id;
    u8                 hi;      // 0 = *KEYLO_EL1, 1 = *KEYHI_EL1
    u8                 is_read; // ISS.Direction: 1 = MRS
    u8                 rt;      // Rt field
} trestle_pauth_key_msr;

// A useful default: 48-bit VA, TBI off, FEAT_PAuth2 insertion.  A caller that
// knows TCR_EL1 should fill trestle_pauth_va from it instead.
trestle_pauth_va trestle_pauth_va_default(void);

// Capability detection.  The parse function is pure and testable on any host;
// the host function reads the real ID registers on AArch64 and returns zeroes
// elsewhere.
trestle_pauth_caps trestle_pauth_caps_parse(u64 isar1, u64 isar2);
trestle_pauth_caps trestle_pauth_caps_host(void);

// vCPU key file.
void              trestle_pauth_vcpu_init(trestle_pauth_vcpu *v);
void              trestle_pauth_vcpu_set_key(trestle_pauth_vcpu *v,
                                              trestle_pac_key_id id,
                                              u64 lo, u64 hi);
const trestle_pac_key *trestle_pauth_vcpu_key(const trestle_pauth_vcpu *v,
                                              trestle_pac_key_id id);
void              trestle_pauth_keys_zero(trestle_pauth_keys *k);
void              trestle_pauth_vcpu_save(const trestle_pauth_vcpu *v,
                                           trestle_pauth_keys *out);
void              trestle_pauth_vcpu_restore(trestle_pauth_vcpu *v,
                                              const trestle_pauth_keys *in);

// Hardware key access.  Return 0 on success, -1 when the host cannot read or
// write the key registers (non-AArch64 build, or FEAT_PAuth absent).
int trestle_pauth_keys_read_hw(trestle_pauth_vcpu *v);
int trestle_pauth_keys_write_hw(const trestle_pauth_vcpu *v);

// The raw QEMU impdef primitive and the pointer-field operations.
u64 trestle_pauth_computepac(const trestle_pac_key *key, u64 data,
                             u64 modifier);
u64 trestle_pauth_addpac(const trestle_pac_key *key, u64 ptr, u64 modifier,
                         const trestle_pauth_va *va);
u64 trestle_pauth_authpac(const trestle_pac_key *key, u64 ptr, u64 modifier,
                         const trestle_pauth_va *va, u32 key_number, int *ok);
u64 trestle_pauth_strip(u64 ptr, const trestle_pauth_va *va);
u64 trestle_pauth_pacga(const trestle_pac_key *key, u64 x, u64 y);
int trestle_pauth_verify_pacga(const trestle_pac_key *key, u64 x, u64 y,
                               u64 pac);

// The mode-aware wrappers.  `sign` is PAC*, `auth` is AUT*.  In NATIVE mode
// they are pass-throughs (the caller must let the CPU execute the insn); in
// NOP they are identity; in STRIP they return the stripped pointer.  `ok` is
// optional and is set to 1 for every mode except a failed TRAP_EMULATE auth.
u64 trestle_pauth_sign(trestle_pauth_mode mode, const trestle_pac_key *key,
                       u64 ptr, u64 modifier, const trestle_pauth_va *va,
                       int *ok);
u64 trestle_pauth_auth(trestle_pauth_mode mode, const trestle_pac_key *key,
                       u64 ptr, u64 modifier, const trestle_pauth_va *va,
                       u32 key_number, int *ok);

// Instruction decode.  All FEAT_PAuth encodings a compiler can emit are
// decoded, including the branch/return/load forms.  The decode table is
// asserted against llvm-mc in tests/pauth_test.c.
trestle_pauth_op trestle_pauth_decode(u32 insn);
const char      *trestle_pauth_op_name(trestle_pauth_op op);

// Rewrite one instruction for a CPU without FEAT_PAuth ("patch to identity").
//
//   REWRITTEN  *out is a semantically equivalent instruction with signing
//              removed: PAC/AUT/XPAC become NOP, RETAA/RETAB become RET,
//              BRAA/BLRAA become BR/BLR, PACGA becomes EOR, and LDRA becomes
//              an ordinary load when its addressing mode fits one instruction.
//   EMULATE    the instruction has no single-instruction identity form (a
//              large negative or writeback LDRA).  The caller must leave it
//              in place and handle the resulting undefined-instruction trap.
//   NONE       the word is not a PAC instruction; *out is unchanged.
//
// The rewrite deliberately does not inspect surrounding code.  A caller that
// rewrites a whole page must therefore restrict itself to executable text
// (data that happens to resemble a PAC opcode must be left alone).
typedef enum {
    TRESTLE_PAUTH_REWRITE_NONE = 0,
    TRESTLE_PAUTH_REWRITE_REWRITTEN,
    TRESTLE_PAUTH_REWRITE_EMULATE,
} trestle_pauth_rewrite_result;

trestle_pauth_rewrite_result trestle_pauth_rewrite(u32 insn, u32 *out);

// Trap dispatch.  `esr` is ESR_EL2, `insn` the 32-bit instruction fetched
// from the trapped PC, and `pc` the trapped PC (ELR_EL2).  On success the
// register frame is updated and *new_pc (when non-NULL) is pc + 4.  On
// AUTH_FAIL the register frame holds whatever the emulator produced (the
// recovered value, or QEMU's poison pattern for pre-PAuth2 features); the
// caller decides whether to inject EC 0x1c or continue.
//
// For a PAC trap (EC 0x09) the ISS is RES0; the opcode is therefore required.
trestle_pauth_result trestle_pauth_trap(const trestle_pauth_ctx *ctx,
                                        u64 esr, u32 insn,
                                        trestle_pauth_regs *regs, u64 pc,
                                        u64 *new_pc);

// Decode an EC 0x18 (trapped MSR/MRS) syndrome that names a key register.
trestle_status trestle_pauth_decode_key_msr(u64 esr,
                                            trestle_pauth_key_msr *out);

// Apply a decoded key MSR/MRS to a vCPU's key file.  On a write (MSR) the
// value comes from x[rt] and the vCPU key is updated; on a read (MRS) the
// requested half is returned through *value for the caller to place in its
// register frame.  This is the hook for an FEAT_FGT-based trap handler.
trestle_status trestle_pauth_key_msr_apply(trestle_pauth_vcpu *v, u64 esr,
                                           const u64 *x, u64 *value);

#endif // TRESTLE_PAUTH_H