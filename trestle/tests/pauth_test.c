// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/tests/pauth_test.c - host-side checks for the PAuth emulation.
//
// Builds against the host libc (src/pauth.c is freestanding) and covers:
//   - the impdef hash against an independently computed xxHash64-4 vector;
//   - sign -> authenticate round trips for every PAC/AUT key;
//   - wrong-key and tampered-pointer rejection;
//   - NOP and STRIP mode identities;
//   - key save/restore across a simulated vCPU switch;
//   - instruction decode and trap dispatch for the generic and HINT forms;
//   - EC 0x18 key-MSR syndrome decoding.
//
// The instruction words come from llvm-mc:
//   llvm-mc -triple=aarch64 -mattr=+pauth -show-encoding
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../include/pauth.h"

#define ESR_EC(ec) (((u64)(ec)) << 26)
#define ESR_PACTRAP ESR_EC(0x09)
#define ESR_SYSREG  ESR_EC(0x18)

#define PACIA_X1_X2   0xdac10041u
#define PACIB_X3_X4   0xdac10483u
#define PACDA_X5_X6   0xdac108c5u
#define PACDB_X7_X8   0xdac10d07u
#define AUTIA_X3_X4   0xdac11083u
#define AUTIB_X5_X6   0xdac114c5u
#define AUTDA_X7_X8   0xdac11907u
#define AUTDB_X9_X10  0xdac11d49u
#define PACGA_X17_X18_X19 0x9ad33251u
#define XPACI_X20     0xdac143f4u
#define XPACD_X21     0xdac147f5u

#define PACIASP       0xd503233fu
#define AUTIASP       0xd50323bfu
#define XPACLRI       0xd50320ffu
#define PACIA1716     0xd503211fu

static void fill_keys(trestle_pauth_vcpu *v)
{
    u32 i;

    trestle_pauth_vcpu_init(v);
    for (i = 0; i < TRESTLE_PAC_KEY_COUNT; i++)
        trestle_pauth_vcpu_set_key(v, (trestle_pac_key_id)i,
                                   0x0123456789abcdefull + i,
                                   0xfedcba9876543210ull - i);
}

static u64 sign_with(trestle_pauth_vcpu *v, trestle_pac_key_id id, u64 ptr,
                     u64 modifier, const trestle_pauth_va *va)
{
    return trestle_pauth_sign(TRESTLE_PAUTH_MODE_TRAP_EMULATE,
                              trestle_pauth_vcpu_key(v, id), ptr, modifier, va,
                              NULL);
}

static u64 auth_with(trestle_pauth_vcpu *v, trestle_pac_key_id id, u64 ptr,
                     u64 modifier, const trestle_pauth_va *va, u32 key_number,
                     int *ok)
{
    return trestle_pauth_auth(TRESTLE_PAUTH_MODE_TRAP_EMULATE,
                              trestle_pauth_vcpu_key(v, id), ptr, modifier, va,
                              key_number, ok);
}

static void test_computepac_vector(void)
{
    trestle_pac_key key;
    u64 pac;

    key.lo = 0x0123456789abcdefull;
    key.hi = 0xfedcba9876543210ull;
    pac = trestle_pauth_computepac(&key, 0xffff000000401234ull,
                                   0x0000000000002abeull);
    // Independently transcribed from qemu/include/qemu/xxhash.h
    // qemu_xxhash64_4().  This is the vector that catches a mistyped
    // prime, rotation or merge step.
    assert(pac == 0x96214600f40185bbull);

    pac = trestle_pauth_computepac(NULL, 0, 0);
    assert(pac == 0x6054adc7f17912e7ull);

    // Pointer-field insertion for the same key/pointer, checked against an
    // independent port of QEMU's pauth_addpac() (48-bit VA, TBI=0, PAuth2).
    {
        trestle_pauth_va va = trestle_pauth_va_default();
        int ok = 0;
        u64 signed_ptr = trestle_pauth_addpac(&key, 0xffff000000401234ull,
                                              0x2abe, &va);

        assert(signed_ptr == 0x69de000000401234ull);
        assert(trestle_pauth_authpac(&key, signed_ptr, 0x2abe, &va, 0,
                                     &ok) == 0xffff000000401234ull);
        assert(ok);
    }
}

static void test_caps(void)
{
    trestle_pauth_caps c;
    u64 isar1 = (2ull << 4) | (3ull << 8) | (1ull << 24);
    u64 isar2 = (1ull << 12); // APA3

    c = trestle_pauth_caps_parse(isar1, 0);
    assert(c.apa == 2 && c.api == 3 && c.gpa == 1);
    assert(c.address && c.generic && c.data);

    c = trestle_pauth_caps_parse(0, isar2);
    assert(c.apa == 0 && c.apa3 == 1);
    assert(c.address && !c.generic && !c.data);

    c = trestle_pauth_caps_parse(0, 0);
    assert(!c.address && !c.generic && !c.data);

    // The host helper must be safe on a non-AArch64 build too.
    c = trestle_pauth_caps_host();
    (void)c;
}

static void test_roundtrip_and_rejection(void)
{
    static const trestle_pac_key_id ids[] = {
        TRESTLE_PAC_KEY_APIA, TRESTLE_PAC_KEY_APIB,
        TRESTLE_PAC_KEY_APDA, TRESTLE_PAC_KEY_APDB,
    };
    trestle_pauth_va va = trestle_pauth_va_default();
    trestle_pauth_vcpu v;
    u64 ptr = 0xffff000000401234ull; // canonical high kernel pointer
    u64 modifier = 0x0000000000002abeull;
    u32 i;

    fill_keys(&v);

    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        u64 signed_ptr;
        u64 out;
        int ok = 0;

        signed_ptr = sign_with(&v, ids[i], ptr, modifier, &va);
        assert(signed_ptr != ptr);

        out = auth_with(&v, ids[i], signed_ptr, modifier, &va,
                        (ids[i] == TRESTLE_PAC_KEY_APIB ||
                         ids[i] == TRESTLE_PAC_KEY_APDB) ? 1u : 0u, &ok);
        assert(ok);
        assert(out == ptr);

        // A different key must not authenticate the signature.
        out = auth_with(&v, (ids[i] == TRESTLE_PAC_KEY_APIB) ?
                        TRESTLE_PAC_KEY_APIA : TRESTLE_PAC_KEY_APIB,
                        signed_ptr, modifier, &va, 0, &ok);
        assert(!ok);
        (void)out;

        // A tampered PAC field must not authenticate either.  Bit 60 is
        // inside the 16-bit PAC field for the default 48-bit VA/TBI=0.
        out = auth_with(&v, ids[i], signed_ptr ^ (1ull << 60), modifier, &va,
                        0, &ok);
        assert(!ok);
        (void)out;
    }

    // FEAT_PAuth1 insertion (no `pac ^= ptr`) must round-trip too.
    va.feature = 1;
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        u64 signed_ptr = sign_with(&v, ids[i], ptr, modifier, &va);
        u64 out;
        int ok = 0;

        out = auth_with(&v, ids[i], signed_ptr, modifier, &va, 0, &ok);
        assert(ok);
        assert(out == ptr);
    }

    // EPAC (feature 2) insertion must round-trip as well.
    va.feature = 2;
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        u64 signed_ptr = sign_with(&v, ids[i], ptr, modifier, &va);
        u64 out;
        int ok = 0;

        out = auth_with(&v, ids[i], signed_ptr, modifier, &va, 0, &ok);
        assert(ok);
        assert(out == ptr);
    }

    // TBI moves the PAC field to bits 54:48 and keeps bit 55 as the range
    // selector; a tagged high pointer must still round-trip.
    va = trestle_pauth_va_default();
    va.tbi = 1;
    ptr = 0xffff000000401234ull;
    for (i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        u64 signed_ptr = sign_with(&v, ids[i], ptr, modifier, &va);
        u64 out;
        int ok = 0;

        out = auth_with(&v, ids[i], signed_ptr, modifier, &va, 0, &ok);
        assert(ok);
        assert(out == ptr);
    }
}

static void test_pacga(void)
{
    trestle_pauth_vcpu v;
    trestle_pac_key *key;
    u64 x = 0xffff000000401234ull;
    u64 y = 0x000000000000beefull;
    u64 pac;

    fill_keys(&v);
    key = (trestle_pac_key *)trestle_pauth_vcpu_key(&v,
                                                     TRESTLE_PAC_KEY_APGA);
    pac = trestle_pauth_pacga(key, x, y);
    assert((pac & 0xffffffffull) == 0);
    assert(pac != 0);
    assert(trestle_pauth_verify_pacga(key, x, y, pac));
    assert(!trestle_pauth_verify_pacga(key, x, y ^ 1, pac));

    // A different key must not verify.
    assert(!trestle_pauth_verify_pacga(
        trestle_pauth_vcpu_key(&v, TRESTLE_PAC_KEY_APIA), x, y, pac));
}

static void test_modes(void)
{
    trestle_pauth_va va = trestle_pauth_va_default();
    trestle_pauth_vcpu v;
    trestle_pac_key *key;
    u64 clean = 0x0000000000401234ull;
    u64 dirty = 0x00ab000000401234ull; // bit 55 set, PAC field dirty
    u64 out;
    int ok;

    fill_keys(&v);
    key = (trestle_pac_key *)trestle_pauth_vcpu_key(&v,
                                                     TRESTLE_PAC_KEY_APIA);

    // NOP: identity, and authentication cannot fail.
    ok = 0;
    out = trestle_pauth_sign(TRESTLE_PAUTH_MODE_NOP, key, dirty, 0x1234, &va,
                             &ok);
    assert(out == dirty && ok);
    ok = 0;
    out = trestle_pauth_auth(TRESTLE_PAUTH_MODE_NOP, key, dirty, 0x1234, &va,
                             0, &ok);
    assert(out == dirty && ok);

    // STRIP: bit 55=1 means the PAC field becomes all ones.
    ok = 0;
    out = trestle_pauth_sign(TRESTLE_PAUTH_MODE_STRIP, key, dirty, 0x1234, &va,
                             &ok);
    assert(out == 0xffff000000401234ull && ok);

    // A canonical low pointer is already stripped.
    out = trestle_pauth_sign(TRESTLE_PAUTH_MODE_STRIP, key, clean, 0x1234, &va,
                             &ok);
    assert(out == clean && ok);

    // NATIVE: the module declines to emulate.
    ok = 0;
    out = trestle_pauth_sign(TRESTLE_PAUTH_MODE_NATIVE, key, clean, 0x1234,
                             &va, &ok);
    assert(out == clean && ok);
}

static void test_key_save_restore(void)
{
    trestle_pauth_vcpu a, b;
    trestle_pauth_keys saved, after;
    u32 i;

    fill_keys(&a);
    trestle_pauth_keys_zero(&saved);
    trestle_pauth_vcpu_save(&a, &saved);
    assert(saved.valid_mask == (1u << TRESTLE_PAC_KEY_COUNT) - 1u);
    assert(saved.key[TRESTLE_PAC_KEY_APDA].lo == 0x0123456789abcdefull + 2);

    trestle_pauth_vcpu_init(&b);
    assert(b.keys.key[TRESTLE_PAC_KEY_APIA].lo == 0);
    trestle_pauth_vcpu_restore(&b, &saved);

    memset(&after, 0, sizeof(after));
    trestle_pauth_vcpu_save(&b, &after);
    for (i = 0; i < TRESTLE_PAC_KEY_COUNT; i++) {
        assert(after.key[i].lo == saved.key[i].lo);
        assert(after.key[i].hi == saved.key[i].hi);
    }
    assert(after.valid_mask == saved.valid_mask);

    // Hardware access is unavailable on the host build; if it is available
    // (AArch64 host) it must at least succeed and not lose the key file.
    if (trestle_pauth_keys_read_hw(&a) == 0)
        (void)trestle_pauth_keys_write_hw(&a);
}

static void test_decode(void)
{
    static const struct {
        u32 insn;
        trestle_pauth_op op;
    } table[] = {
        { PACIA_X1_X2, TRESTLE_PAUTH_OP_PACIA },
        { PACIB_X3_X4, TRESTLE_PAUTH_OP_PACIB },
        { PACDA_X5_X6, TRESTLE_PAUTH_OP_PACDA },
        { PACDB_X7_X8, TRESTLE_PAUTH_OP_PACDB },
        { AUTIA_X3_X4, TRESTLE_PAUTH_OP_AUTIA },
        { AUTIB_X5_X6, TRESTLE_PAUTH_OP_AUTIB },
        { AUTDA_X7_X8, TRESTLE_PAUTH_OP_AUTDA },
        { AUTDB_X9_X10, TRESTLE_PAUTH_OP_AUTDB },
        { PACGA_X17_X18_X19, TRESTLE_PAUTH_OP_PACGA },
        { XPACI_X20, TRESTLE_PAUTH_OP_XPACI },
        { XPACD_X21, TRESTLE_PAUTH_OP_XPACD },
        { 0xdac1005fu, TRESTLE_PAUTH_OP_PACIA }, // PACIA xzr, x2
        { 0xdac123f0u, TRESTLE_PAUTH_OP_PACIA }, // paciza x16
        { 0xdac127f0u, TRESTLE_PAUTH_OP_PACIB }, // pacizb x16
        { 0xdac13bf0u, TRESTLE_PAUTH_OP_AUTDA }, // autdza x16
        { 0xdac103f0u, TRESTLE_PAUTH_OP_PACIA }, // pacia x16, sp
        { 0xdac12010u, TRESTLE_PAUTH_OP_NONE },  // Z bit with Rn != 31
        { PACIASP, TRESTLE_PAUTH_OP_PACIASP },
        { AUTIASP, TRESTLE_PAUTH_OP_AUTIASP },
        { XPACLRI, TRESTLE_PAUTH_OP_XPACLRI },
        { PACIA1716, TRESTLE_PAUTH_OP_PACIA1716 },
        { 0xd503215fu, TRESTLE_PAUTH_OP_PACIB1716 },
        { 0xd503219fu, TRESTLE_PAUTH_OP_AUTIA1716 },
        { 0xd50321dfu, TRESTLE_PAUTH_OP_AUTIB1716 },
        { 0xd503231fu, TRESTLE_PAUTH_OP_PACIAZ },
        { 0xd503235fu, TRESTLE_PAUTH_OP_PACIBZ },
        { 0xd503237fu, TRESTLE_PAUTH_OP_PACIBSP },
        { 0xd503239fu, TRESTLE_PAUTH_OP_AUTIAZ },
        { 0xd50323dfu, TRESTLE_PAUTH_OP_AUTIBZ },
        { 0xd50323ffu, TRESTLE_PAUTH_OP_AUTIBSP },
        { 0xd503201fu, TRESTLE_PAUTH_OP_NONE }, // NOP
        { 0xd65f0bffu, TRESTLE_PAUTH_OP_RETAA },
        { 0xd65f0fffu, TRESTLE_PAUTH_OP_RETAB },
        { 0xd69f0bffu, TRESTLE_PAUTH_OP_ERETAA },
        { 0xd69f0fffu, TRESTLE_PAUTH_OP_ERETAB },
        { 0xd71f0822u, TRESTLE_PAUTH_OP_BRAA },  // braa x1, x2
        { 0xd71f0c64u, TRESTLE_PAUTH_OP_BRAB },  // brab x3, x4
        { 0xd73f08a6u, TRESTLE_PAUTH_OP_BLRAA }, // blraa x5, x6
        { 0xd73f0ce8u, TRESTLE_PAUTH_OP_BLRAB }, // blrab x7, x8
        { 0xd61f093fu, TRESTLE_PAUTH_OP_BRAAZ }, // braaz x9
        { 0xd61f0d5fu, TRESTLE_PAUTH_OP_BRABZ }, // brabz x10
        { 0xd63f097fu, TRESTLE_PAUTH_OP_BLRAAZ },// blraaz x11
        { 0xd63f0d9fu, TRESTLE_PAUTH_OP_BLRABZ },// blrabz x12
        { 0xf82025cdu, TRESTLE_PAUTH_OP_LDRAA }, // ldraa x13, [x14, #16]
        { 0xf8ffc60fu, TRESTLE_PAUTH_OP_LDRAB }, // ldrab x15, [x16, #-32]
    };
    u32 i;

    for (i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        assert(trestle_pauth_decode(table[i].insn) == table[i].op);

    assert(strcmp(trestle_pauth_op_name(TRESTLE_PAUTH_OP_PACIASP),
                  "PACIASP") == 0);
    assert(strcmp(trestle_pauth_op_name(TRESTLE_PAUTH_OP_NONE), "NONE") == 0);
}

static void test_trap_generic(void)
{
    trestle_pauth_va va = trestle_pauth_va_default();
    trestle_pauth_vcpu v;
    trestle_pauth_ctx ctx;
    trestle_pauth_regs regs;
    u64 x[31] = { 0 };
    u64 sp = 0;
    u64 ptr = 0xffff000000401234ull;
    u64 modifier = 0x2abe;
    u64 new_pc = 0;
    trestle_pauth_result r;

    fill_keys(&v);
    ctx.mode = TRESTLE_PAUTH_MODE_TRAP_EMULATE;
    ctx.vcpu = &v;
    ctx.va = va;
    regs.x = x;
    regs.sp = &sp;

    // PACIA x1, x2
    x[1] = ptr;
    x[2] = modifier;
    r = trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIA_X1_X2, &regs, 0x1000,
                           &new_pc);
    assert(r == TRESTLE_PAUTH_EMULATED);
    assert(new_pc == 0x1004);
    assert(x[1] == sign_with(&v, TRESTLE_PAC_KEY_APIA, ptr, modifier, &va));

    // AUTIA x3, x4 authenticates the value PACIA produced.
    x[3] = x[1];
    x[4] = modifier;
    r = trestle_pauth_trap(&ctx, ESR_PACTRAP, AUTIA_X3_X4, &regs, 0x1004,
                           &new_pc);
    assert(r == TRESTLE_PAUTH_EMULATED);
    assert(x[3] == ptr);

    // PACDA x5, x6 / AUTDA x7, x8 use the data key.
    x[5] = ptr;
    x[6] = modifier;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACDA_X5_X6, &regs, 0x1008,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[5] == sign_with(&v, TRESTLE_PAC_KEY_APDA, ptr, modifier, &va));
    x[7] = x[5];
    x[8] = modifier;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, AUTDA_X7_X8, &regs, 0x100c,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[7] == ptr);

    // PACGA x17, x18, x19
    x[18] = ptr;
    x[19] = modifier;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACGA_X17_X18_X19, &regs,
                              0x1010, &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[17] == trestle_pauth_pacga(
        trestle_pauth_vcpu_key(&v, TRESTLE_PAC_KEY_APGA), ptr, modifier));

    // XPACI x20 removes the PAC field.
    x[20] = x[1];
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, XPACI_X20, &regs, 0x1014,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[20] == trestle_pauth_strip(x[1], &va));

    // A failed authentication returns AUTH_FAIL and a changed value.
    x[3] = x[1] ^ (1ull << 60);
    x[4] = modifier;
    r = trestle_pauth_trap(&ctx, ESR_PACTRAP, AUTIA_X3_X4, &regs, 0x1018,
                           &new_pc);
    assert(r == TRESTLE_PAUTH_AUTH_FAIL);

    // Bad ESR (HVC) and an unknown opcode.
    assert(trestle_pauth_trap(&ctx, ESR_EC(0x16), PACIA_X1_X2, &regs, 0,
                              &new_pc) == TRESTLE_PAUTH_BAD_ESR);
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, 0xd503201fu, &regs, 0,
                              &new_pc) == TRESTLE_PAUTH_BAD_INSN);

    // Rd = XZR (PACIA xzr, x2) discards the result but must still retire.
    x[2] = modifier;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, 0xdac1005fu, &regs, 0x101c,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(new_pc == 0x1020);

    // NATIVE declines; NOP and STRIP update as documented.
    ctx.mode = TRESTLE_PAUTH_MODE_NATIVE;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIA_X1_X2, &regs, 0,
                              &new_pc) == TRESTLE_PAUTH_NOT_HANDLED);
    ctx.mode = TRESTLE_PAUTH_MODE_NOP;
    x[1] = 0x0123456789abcdefull;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIA_X1_X2, &regs, 0,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[1] == 0x0123456789abcdefull);
    ctx.mode = TRESTLE_PAUTH_MODE_STRIP;
    x[1] = 0x00ab000000401234ull;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIA_X1_X2, &regs, 0,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[1] == 0xffff000000401234ull);
}

static void test_trap_hints_and_sp(void)
{
    trestle_pauth_va va = trestle_pauth_va_default();
    trestle_pauth_vcpu v;
    trestle_pauth_ctx ctx;
    trestle_pauth_regs regs;
    u64 x[31] = { 0 };
    u64 sp = 0x000000000000beefull;
    u64 ptr = 0xffff000000401234ull;
    u64 new_pc = 0;

    fill_keys(&v);
    ctx.mode = TRESTLE_PAUTH_MODE_TRAP_EMULATE;
    ctx.vcpu = &v;
    ctx.va = va;
    regs.x = x;
    regs.sp = &sp;

    // PACIASP signs x30 with SP as the modifier.
    x[30] = ptr;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIASP, &regs, 0x2000,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[30] == sign_with(&v, TRESTLE_PAC_KEY_APIA, ptr, sp, &va));

    // AUTIASP reverses it.
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, AUTIASP, &regs, 0x2004,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[30] == ptr);

    // XPACLRI strips x30.
    x[30] = x[30] ^ (1ull << 60);
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, XPACLRI, &regs, 0x2008,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[30] == trestle_pauth_strip(x[30], &va));

    // PACIA1716 signs x17 with x16.
    x[17] = ptr;
    x[16] = 0x55aa;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIA1716, &regs, 0x200c,
                              &new_pc) == TRESTLE_PAUTH_EMULATED);
    assert(x[17] == sign_with(&v, TRESTLE_PAC_KEY_APIA, ptr, 0x55aa, &va));

    // A SP-operand instruction without an SP pointer fails cleanly.
    regs.sp = NULL;
    x[30] = ptr;
    assert(trestle_pauth_trap(&ctx, ESR_PACTRAP, PACIASP, &regs, 0x2010,
                              &new_pc) == TRESTLE_PAUTH_BAD_REG);
}

static u64 make_sysreg_esr(u32 op0, u32 op1, u32 op2, u32 crn, u32 crm,
                           u32 rt, u32 read)
{
    u64 iss = ((u64)op0 << 20) | ((u64)op2 << 17) | ((u64)op1 << 14) |
              ((u64)crn << 10) | ((u64)rt << 5) | ((u64)crm << 1) |
              (read ? 1ull : 0ull);

    return ESR_SYSREG | iss;
}

static void test_key_msr_decode(void)
{
    trestle_pauth_key_msr k;

    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 0, 2, 1, 5, 0), &k) == TRESTLE_OK);
    assert(k.id == TRESTLE_PAC_KEY_APIA && k.hi == 0 && !k.is_read &&
           k.rt == 5);

    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 3, 2, 1, 7, 1), &k) == TRESTLE_OK);
    assert(k.id == TRESTLE_PAC_KEY_APIB && k.hi == 1 && k.is_read && k.rt == 7);

    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 0, 2, 2, 1, 0), &k) == TRESTLE_OK);
    assert(k.id == TRESTLE_PAC_KEY_APDA && k.hi == 0);

    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 3, 2, 2, 1, 0), &k) == TRESTLE_OK);
    assert(k.id == TRESTLE_PAC_KEY_APDB && k.hi == 1);

    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 1, 2, 3, 1, 0), &k) == TRESTLE_OK);
    assert(k.id == TRESTLE_PAC_KEY_APGA && k.hi == 1);

    // Not a system-register trap, and not a key register.
    assert(trestle_pauth_decode_key_msr(ESR_PACTRAP, &k) ==
           TRESTLE_ERR_INVAL);
    assert(trestle_pauth_decode_key_msr(
               make_sysreg_esr(3, 0, 0, 3, 1, 0, 0), &k) ==
           TRESTLE_ERR_NOTSUP);

    // A write updates the vCPU key file; a read returns the same half.
    {
        trestle_pauth_vcpu v;
        u64 x[31] = { 0 };
        u64 value = 0;

        fill_keys(&v);
        x[5] = 0x1122334455667788ull;
        assert(trestle_pauth_key_msr_apply(
                   &v, make_sysreg_esr(3, 0, 0, 2, 1, 5, 0), x,
                   NULL) == TRESTLE_OK);
        assert(v.keys.key[TRESTLE_PAC_KEY_APIA].lo == 0x1122334455667788ull);
        assert(trestle_pauth_key_msr_apply(
                   &v, make_sysreg_esr(3, 0, 0, 2, 1, 5, 1), x,
                   &value) == TRESTLE_OK);
        assert(value == 0x1122334455667788ull);

        x[9] = 0xaabbccddeeff0011ull;
        assert(trestle_pauth_key_msr_apply(
                   &v, make_sysreg_esr(3, 0, 3, 2, 1, 9, 0), x,
                   NULL) == TRESTLE_OK);
        assert(v.keys.key[TRESTLE_PAC_KEY_APIB].hi == 0xaabbccddeeff0011ull);
        assert((v.keys.valid_mask & (1u << TRESTLE_PAC_KEY_APIB)) != 0);

        // Rt=31 is XZR and must not index off the end of a 31-entry frame.
        assert(trestle_pauth_key_msr_apply(
                   &v, make_sysreg_esr(3, 0, 0, 2, 1, 31, 0), x,
                   NULL) == TRESTLE_OK);
        assert(v.keys.key[TRESTLE_PAC_KEY_APIA].lo == 0);
    }
}

static void test_rewrite(void)
{
    u32 out;
    trestle_pauth_rewrite_result r;

    // Register and HINT signing/authentication become NOP.
    r = trestle_pauth_rewrite(PACIA_X1_X2, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd503201fu);
    r = trestle_pauth_rewrite(PACIASP, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd503201fu);
    r = trestle_pauth_rewrite(XPACI_X20, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd503201fu);
    // paciza x16 (the Z alias form emitted by XNU)
    r = trestle_pauth_rewrite(0xdac123f0u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd503201fu);

    // Returns keep their plain form.
    r = trestle_pauth_rewrite(0xd65f0bffu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd65f03c0u);
    r = trestle_pauth_rewrite(0xd65f0fffu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd65f03c0u);
    r = trestle_pauth_rewrite(0xd69f0bffu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd69f03e0u);

    // Authenticated branches lose the authentication operand, not the branch.
    // braa x1, x2 -> br x1
    r = trestle_pauth_rewrite(0xd71f0822u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd61f0020u);
    // brab x3, x4 -> br x3
    r = trestle_pauth_rewrite(0xd71f0c64u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd61f0060u);
    // blraa x5, x6 -> blr x5
    r = trestle_pauth_rewrite(0xd73f08a6u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd63f00a0u);
    // braaz x9 -> br x9
    r = trestle_pauth_rewrite(0xd61f093fu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xd61f0120u);

    // PACGA becomes a deterministic EOR; both sides of a cookie computation
    // are rewritten, so verification still matches.
    r = trestle_pauth_rewrite(0x9ad33251u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN);
    assert((out & 0xffe0fc00u) == 0xca000000u);

    // LDRA addressing modes.
    // ldraa x13, [x14, #16] -> ldr x13, [x14, #16]
    r = trestle_pauth_rewrite(0xf82025cdu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xf94009cdu);
    // ldraa x0, [x1, #-8] -> ldur x0, [x1, #-8]
    r = trestle_pauth_rewrite(0xf87ff420u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xf85f8020u);
    // ldraa x0, [x1, #-512] has no one-instruction plain form.
    r = trestle_pauth_rewrite(0xf87c0420u, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_EMULATE);
    // A pre-index LDRA that fits the 9-bit unscaled range.
    // ldrab x15, [x16, #-32]! -> ldr x15, [x16, #-32]!
    r = trestle_pauth_rewrite(0xf8ffce0fu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_REWRITTEN && out == 0xf85e0e0fu);

    // Non-PAC words are not touched.
    r = trestle_pauth_rewrite(0xd503201fu, &out);
    assert(r == TRESTLE_PAUTH_REWRITE_NONE && out == 0xd503201fu);
}

int main(void)
{
    test_computepac_vector();
    test_caps();
    test_roundtrip_and_rejection();
    test_pacga();
    test_modes();
    test_key_save_restore();
    test_decode();
    test_trap_generic();
    test_trap_hints_and_sp();
    test_key_msr_decode();
    test_rewrite();

    printf("pauth_test: OK (impdef, roundtrip, rejection, modes, traps, rewrite)\n");
    return 0;
}