// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/pauth.c - FEAT_PAuth emulation (see include/pauth.h).
//
// The software PAC primitive is a direct port of the pieces QEMU uses for
// its pauth-impdef implementation:
//
//   qemu/target/arm/tcg/pauth_helper.c  pauth_computepac_impdef()
//   qemu/include/qemu/xxhash.h          qemu_xxhash64_4()
//
// QEMU's pauth_addpac()/pauth_auth() then place that 64-bit result in the
// pointer's PAC field, honouring TCR.TnSZ/TBI and the ID_AA64ISAR1
// authentication feature level.  We reproduce those operations, including
// the "two ranges" bit 55 handling, because a kernel pointer signed by the
// guest and a pointer signed by us must agree bit for bit.
//
// Deliberately not implemented here:
//   - the architected QARMA5/QARMA3 algorithms (APA/APA3 >= 2);
//   - branch-authenticating instructions (BRAA/BLRAA/RETAA/ERETAA), whose
//     emulation also has to redirect control flow;
//   - combined authentication/fault instructions and EC 0x1c injection
//     policy.  The dispatcher reports AUTH_FAIL and leaves that choice to
//     the EL2 trap handler.

#include "pauth.h"

#include <stddef.h>

#define PAUTH_ESR_EC_SHIFT      26
#define PAUTH_ESR_EC_MASK       0x3fu
#define PAUTH_ESR_EC_PACTRAP    0x09u
#define PAUTH_ESR_EC_SYSREG     0x18u

#define PAUTH_XXH_PRIME64_1     0x9E3779B185EBCA87ull
#define PAUTH_XXH_PRIME64_2     0xC2B2AE3D27D4EB4Full
#define PAUTH_XXH_PRIME64_3     0x165667B19E3779F9ull
#define PAUTH_XXH_PRIME64_4     0x85EBCA77C2B2AE63ull
#define PAUTH_XXH_PRIME64_5     0x27D4EB2F165667C5ull
#define PAUTH_XXHASH_SEED       1ull

#define PAUTH_PAC_FEATURE_1             1u
#define PAUTH_PAC_FEATURE_EPAC          2u
#define PAUTH_PAC_FEATURE_2             3u

// ---------------------------------------------------------------------------
// Small freestanding bit helpers (QEMU's bitops.h equivalents).
// ---------------------------------------------------------------------------

static u64 pauth_mask(unsigned start, unsigned len)
{
    if (len == 0 || start >= 64)
        return 0;
    if (len >= 64 - start)
        return ~0ull << start;
    return ((1ull << len) - 1) << start;
}

static u64 pauth_extract64(u64 v, unsigned start, unsigned len)
{
    if (len == 0)
        return 0;
    return (v >> start) & pauth_mask(0, len);
}

static u64 pauth_sextract64(u64 v, unsigned start, unsigned len)
{
    u64 out;

    if (len == 0 || len > 64)
        return 0;
    out = pauth_extract64(v, start, len);
    if (len < 64 && (out & (1ull << (len - 1))))
        out |= ~pauth_mask(0, len);
    return out;
}

static u64 pauth_deposit64(u64 dst, unsigned start, unsigned len, u64 src)
{
    if (len == 0)
        return dst;
    return (dst & ~pauth_mask(start, len)) |
           ((src & pauth_mask(0, len)) << start);
}

static u64 pauth_rol64(u64 v, unsigned n)
{
    if (n == 0)
        return v;
    return (v << n) | (v >> (64 - n));
}

// ---------------------------------------------------------------------------
// pauth-impdef: xxHash64 over (data, modifier, key.lo, key.hi).
// ---------------------------------------------------------------------------

static u64 pauth_xxh64_round(u64 acc, u64 input)
{
    return pauth_rol64(acc + input * PAUTH_XXH_PRIME64_2, 31) *
           PAUTH_XXH_PRIME64_1;
}

static u64 pauth_xxh64_mergeround(u64 acc, u64 val)
{
    return (acc ^ pauth_xxh64_round(0, val)) * PAUTH_XXH_PRIME64_1 +
           PAUTH_XXH_PRIME64_4;
}

static u64 pauth_xxh64_avalanche(u64 h)
{
    h ^= h >> 33;
    h *= PAUTH_XXH_PRIME64_2;
    h ^= h >> 29;
    h *= PAUTH_XXH_PRIME64_3;
    h ^= h >> 32;
    return h;
}

static u64 pauth_xxhash64_4(u64 a, u64 b, u64 c, u64 d)
{
    u64 v1 = PAUTH_XXHASH_SEED + PAUTH_XXH_PRIME64_1 + PAUTH_XXH_PRIME64_2;
    u64 v2 = PAUTH_XXHASH_SEED + PAUTH_XXH_PRIME64_2;
    u64 v3 = PAUTH_XXHASH_SEED;
    u64 v4 = PAUTH_XXHASH_SEED - PAUTH_XXH_PRIME64_1;
    u64 h;

    v1 = pauth_xxh64_round(v1, a);
    v2 = pauth_xxh64_round(v2, b);
    v3 = pauth_xxh64_round(v3, c);
    v4 = pauth_xxh64_round(v4, d);

    h = pauth_rol64(v1, 1) + pauth_rol64(v2, 7) +
        pauth_rol64(v3, 12) + pauth_rol64(v4, 18);
    h = pauth_xxh64_mergeround(h, v1);
    h = pauth_xxh64_mergeround(h, v2);
    h = pauth_xxh64_mergeround(h, v3);
    h = pauth_xxh64_mergeround(h, v4);
    return pauth_xxh64_avalanche(h);
}

u64 trestle_pauth_computepac(const trestle_pac_key *key, u64 data, u64 modifier)
{
    if (key == NULL)
        return pauth_xxhash64_4(data, modifier, 0, 0);
    // QEMU: qemu_xxhash64_4(data, modifier, key.lo, key.hi).
    return pauth_xxhash64_4(data, modifier, key->lo, key->hi);
}

u64 trestle_pauth_pacga(const trestle_pac_key *key, u64 x, u64 y)
{
    return trestle_pauth_computepac(key, x, y) & 0xffffffff00000000ull;
}

int trestle_pauth_verify_pacga(const trestle_pac_key *key, u64 x, u64 y,
                               u64 pac)
{
    u64 want = trestle_pauth_pacga(key, x, y);

    return ((want ^ pac) & 0xffffffff00000000ull) == 0;
}

// ---------------------------------------------------------------------------
// Parameter handling.
// ---------------------------------------------------------------------------

trestle_pauth_va trestle_pauth_va_default(void)
{
    trestle_pauth_va va;

    va.tsz = 16;            // 48-bit VA, the common EL1 TTBR1 setup
    va.tbi = 0;
    va.feature = PAUTH_PAC_FEATURE_2;
    return va;
}

// Normalise a caller-supplied configuration.  A zero/insane field falls back
// to the default rather than producing a mask with a negative width.
static void pauth_va_get(const trestle_pauth_va *va, u32 *tsz, u32 *tbi,
                         u32 *feature)
{
    *tsz = 16;
    *tbi = 0;
    *feature = PAUTH_PAC_FEATURE_2;

    if (va != NULL) {
        if (va->tsz >= 1 && va->tsz <= 64)
            *tsz = va->tsz;
        *tbi = va->tbi ? 1 : 0;
        if (va->feature >= PAUTH_PAC_FEATURE_1 && va->feature <= 5)
            *feature = va->feature;
    }
}

// QEMU pauth_original_ptr(): restore the address bits above the PAC field
// from the "two ranges" selector in bit 55.
u64 trestle_pauth_strip(u64 ptr, const trestle_pauth_va *va)
{
    u32 tsz, tbi, feature;
    unsigned bot_bit, top_bit;
    u64 mask;

    pauth_va_get(va, &tsz, &tbi, &feature);
    TRESTLE_UNUSED(feature);

    bot_bit = 64 - tsz;
    top_bit = 64 - 8 * tbi;
    mask = pauth_mask(bot_bit, top_bit - bot_bit);

    if (pauth_extract64(ptr, 55, 1))
        return ptr | mask;
    return ptr & ~mask;
}

u64 trestle_pauth_addpac(const trestle_pac_key *key, u64 ptr, u64 modifier,
                         const trestle_pauth_va *va)
{
    u32 tsz, tbi, feature;
    unsigned bot_bit, top_bit;
    u64 pac, ext, ext_ptr, test;

    pauth_va_get(va, &tsz, &tbi, &feature);
    bot_bit = 64 - tsz;
    top_bit = 64 - 8 * tbi;

    // If tagged pointers are in use, the address's extension bit is bit 55;
    // otherwise it is bit 63.
    ext = pauth_sextract64(ptr, tbi ? 55 : 63, 1);

    // Build a pointer with known-good extension bits before hashing.
    ext_ptr = pauth_deposit64(ptr, bot_bit, top_bit - bot_bit, ext);
    pac = trestle_pauth_computepac(key, ext_ptr, modifier);

    // If the incoming pointer's extension bits are not a clean sign
    // extension, corrupt the PAC as the architecture requires.
    test = pauth_sextract64(ptr, bot_bit, top_bit - bot_bit);
    if (test != 0 && test != ~0ull) {
        if (feature >= PAUTH_PAC_FEATURE_2) {
            // No action for PAuth2 and later.
        } else if (feature == PAUTH_PAC_FEATURE_EPAC) {
            pac = 0;
        } else {
            pac ^= pauth_mask(top_bit - 2, 1);
        }
    }

    // Preserve the upper/lower range selector at bit 55, and insert the PAC.
    if (feature >= PAUTH_PAC_FEATURE_2)
        pac ^= ptr;

    if (tbi) {
        ptr &= ~pauth_mask(bot_bit, 55 - bot_bit + 1);
        pac &= pauth_mask(bot_bit, 54 - bot_bit + 1);
    } else {
        ptr &= pauth_mask(0, bot_bit);
        pac &= ~(pauth_mask(55, 1) | pauth_mask(0, bot_bit));
    }
    ext &= pauth_mask(55, 1);
    return pac | ext | ptr;
}

u64 trestle_pauth_authpac(const trestle_pac_key *key, u64 ptr, u64 modifier,
                          const trestle_pauth_va *va, u32 key_number, int *ok)
{
    u32 tsz, tbi, feature;
    unsigned bot_bit, top_bit;
    u64 orig_ptr, pac, cmp_mask, result, expect;
    int good;

    pauth_va_get(va, &tsz, &tbi, &feature);
    bot_bit = 64 - tsz;
    top_bit = 64 - 8 * tbi;

    orig_ptr = trestle_pauth_strip(ptr, va);
    pac = trestle_pauth_computepac(key, orig_ptr, modifier);

    // The comparison mask is the PAC field without bit 55.
    cmp_mask = pauth_mask(bot_bit, top_bit - bot_bit) & ~pauth_mask(55, 1);

    // Authoritative verification: signing the recovered pointer must
    // reproduce the value we were given.  QEMU's own pauth_auth() only
    // faults when FPAC is present, so the fault policy belongs to the caller.
    expect = trestle_pauth_addpac(key, orig_ptr, modifier, va);
    good = (expect == ptr);
    if (ok != NULL)
        *ok = good;

    if (feature >= PAUTH_PAC_FEATURE_2) {
        // Return the recovered pointer and let a failed comparison show up
        // as a non-canonical result (QEMU's PauthFeat_2 behaviour).
        result = ptr ^ (pac & cmp_mask);
        return result;
    }

    if (good)
        return orig_ptr;

    // Pre-PAuth2 QEMU poisons the two bits at 61 (or 53 with TBI) so a
    // failed authentication cannot silently become a usable pointer.
    result = (u64)((key_number & 1u) << 1) |
             (u64)((key_number & 1u) ^ 1u);
    return pauth_deposit64(orig_ptr, tbi ? 53 : 61, 2, result);
}

// ---------------------------------------------------------------------------
// Mode-aware wrappers.
// ---------------------------------------------------------------------------

u64 trestle_pauth_sign(trestle_pauth_mode mode, const trestle_pac_key *key,
                       u64 ptr, u64 modifier, const trestle_pauth_va *va,
                       int *ok)
{
    if (ok != NULL)
        *ok = 1;

    switch (mode) {
    case TRESTLE_PAUTH_MODE_TRAP_EMULATE:
        return trestle_pauth_addpac(key, ptr, modifier, va);
    case TRESTLE_PAUTH_MODE_STRIP:
        return trestle_pauth_strip(ptr, va);
    case TRESTLE_PAUTH_MODE_NATIVE:
    case TRESTLE_PAUTH_MODE_NOP:
    default:
        return ptr;
    }
}

u64 trestle_pauth_auth(trestle_pauth_mode mode, const trestle_pac_key *key,
                       u64 ptr, u64 modifier, const trestle_pauth_va *va,
                       u32 key_number, int *ok)
{
    if (ok != NULL)
        *ok = 1;

    switch (mode) {
    case TRESTLE_PAUTH_MODE_TRAP_EMULATE:
        return trestle_pauth_authpac(key, ptr, modifier, va, key_number, ok);
    case TRESTLE_PAUTH_MODE_STRIP:
        return trestle_pauth_strip(ptr, va);
    case TRESTLE_PAUTH_MODE_NATIVE:
    case TRESTLE_PAUTH_MODE_NOP:
    default:
        return ptr;
    }
}

// ---------------------------------------------------------------------------
// Capability detection.
// ---------------------------------------------------------------------------

trestle_pauth_caps trestle_pauth_caps_parse(u64 isar1, u64 isar2)
{
    trestle_pauth_caps caps;

    caps.apa = (u8)((isar1 >> 4) & 0xfu);
    caps.api = (u8)((isar1 >> 8) & 0xfu);
    caps.gpa = (u8)((isar1 >> 24) & 0xfu);
    caps.apa3 = (u8)((isar2 >> 12) & 0xfu);

    caps.address = caps.apa != 0 || caps.apa3 != 0;
    caps.generic = caps.api != 0;
    caps.data = caps.gpa != 0;
    return caps;
}

trestle_pauth_caps trestle_pauth_caps_host(void)
{
#if defined(__aarch64__)
    u64 isar1;

    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
    // ID_AA64ISAR2_EL1 is not readable on every ARMv8.3 CPU, so only ISAR1
    // is sampled here.  The parse helper still accepts ISAR2 for callers
    // that know the register exists.
    return trestle_pauth_caps_parse(isar1, 0);
#else
    trestle_pauth_caps caps;

    caps.apa = caps.api = caps.gpa = caps.apa3 = 0;
    caps.address = caps.generic = caps.data = 0;
    return caps;
#endif
}

// ---------------------------------------------------------------------------
// vCPU key file and hardware access.
// ---------------------------------------------------------------------------

void trestle_pauth_keys_zero(trestle_pauth_keys *k)
{
    u32 i;

    if (k == NULL)
        return;
    for (i = 0; i < TRESTLE_PAC_KEY_COUNT; i++) {
        k->key[i].lo = 0;
        k->key[i].hi = 0;
    }
    k->sctlr_el1 = 0;
    k->valid_mask = 0;
}

void trestle_pauth_vcpu_init(trestle_pauth_vcpu *v)
{
    if (v == NULL)
        return;
    trestle_pauth_keys_zero(&v->keys);
}

void trestle_pauth_vcpu_set_key(trestle_pauth_vcpu *v, trestle_pac_key_id id,
                                u64 lo, u64 hi)
{
    if (v == NULL || id >= TRESTLE_PAC_KEY_COUNT)
        return;
    v->keys.key[id].lo = lo;
    v->keys.key[id].hi = hi;
    v->keys.valid_mask |= 1u << (u32)id;
}

const trestle_pac_key *trestle_pauth_vcpu_key(const trestle_pauth_vcpu *v,
                                              trestle_pac_key_id id)
{
    static const trestle_pac_key zero_key = { 0, 0 };

    if (v == NULL || id >= TRESTLE_PAC_KEY_COUNT)
        return &zero_key;
    return &v->keys.key[id];
}

void trestle_pauth_vcpu_save(const trestle_pauth_vcpu *v,
                             trestle_pauth_keys *out)
{
    if (v == NULL || out == NULL)
        return;
    *out = v->keys;
}

void trestle_pauth_vcpu_restore(trestle_pauth_vcpu *v,
                                const trestle_pauth_keys *in)
{
    if (v == NULL || in == NULL)
        return;
    v->keys = *in;
}

int trestle_pauth_keys_read_hw(trestle_pauth_vcpu *v)
{
#if defined(__aarch64__)
    if (v == NULL)
        return -1;
    __asm__ volatile(
        "mrs %0, s3_0_c2_c1_0\n\t"   // APIAKEYLO_EL1
        "mrs %1, s3_0_c2_c1_1\n\t"   // APIAKEYHI_EL1
        "mrs %2, s3_0_c2_c1_2\n\t"   // APIBKEYLO_EL1
        "mrs %3, s3_0_c2_c1_3\n\t"   // APIBKEYHI_EL1
        "mrs %4, s3_0_c2_c2_0\n\t"   // APDAKEYLO_EL1
        "mrs %5, s3_0_c2_c2_1\n\t"   // APDAKEYHI_EL1
        "mrs %6, s3_0_c2_c2_2\n\t"   // APDBKEYLO_EL1
        "mrs %7, s3_0_c2_c2_3\n\t"   // APDBKEYHI_EL1
        "mrs %8, s3_0_c2_c3_0\n\t"   // APGAKEYLO_EL1
        "mrs %9, s3_0_c2_c3_1"       // APGAKEYHI_EL1
        : "=r"(v->keys.key[TRESTLE_PAC_KEY_APIA].lo),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APIA].hi),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APIB].lo),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APIB].hi),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APDA].lo),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APDA].hi),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APDB].lo),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APDB].hi),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APGA].lo),
          "=r"(v->keys.key[TRESTLE_PAC_KEY_APGA].hi));
    v->keys.valid_mask = (1u << TRESTLE_PAC_KEY_COUNT) - 1u;
    return 0;
#else
    TRESTLE_UNUSED(v);
    return -1;
#endif
}

int trestle_pauth_keys_write_hw(const trestle_pauth_vcpu *v)
{
#if defined(__aarch64__)
    if (v == NULL)
        return -1;
    __asm__ volatile(
        "msr s3_0_c2_c1_0, %0\n\t"
        "msr s3_0_c2_c1_1, %1\n\t"
        "msr s3_0_c2_c1_2, %2\n\t"
        "msr s3_0_c2_c1_3, %3\n\t"
        "msr s3_0_c2_c2_0, %4\n\t"
        "msr s3_0_c2_c2_1, %5\n\t"
        "msr s3_0_c2_c2_2, %6\n\t"
        "msr s3_0_c2_c2_3, %7\n\t"
        "msr s3_0_c2_c3_0, %8\n\t"
        "msr s3_0_c2_c3_1, %9\n\t"
        "isb"
        :
        : "r"(v->keys.key[TRESTLE_PAC_KEY_APIA].lo),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APIA].hi),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APIB].lo),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APIB].hi),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APDA].lo),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APDA].hi),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APDB].lo),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APDB].hi),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APGA].lo),
          "r"(v->keys.key[TRESTLE_PAC_KEY_APGA].hi)
        : "memory");
    return 0;
#else
    TRESTLE_UNUSED(v);
    return -1;
#endif
}

// ---------------------------------------------------------------------------
// Instruction decode.
// ---------------------------------------------------------------------------

// Generic (register-form) PAC/AUT/XPAC are data-processing one-source
// encodings with Rd[4:0], Rn[9:5].  Bit 13 selects the "Z" alias form
// (PACIA Xd, XZR -> PACIZA), whose Rn field is fixed to 31.  With bit 13
// clear, Rn=31 means SP rather than XZR.  PACGA additionally has Rm[20:16].
#define PAUTH_MASK_RD_RN    0xfffffc00u
#define PAUTH_MASK_RD_ONLY  0xffffffe0u
#define PAUTH_MASK_RD_RN_RM 0xffe0fc00u
#define PAUTH_BIT_Z         0x00002000u
#define PAUTH_RN_MASK       0x000003e0u
#define PAUTH_RN_SP         0x000003e0u

// LDRA's immediate is a signed 10-bit value split around the fixed bit 21
// (bit 22 is the sign, bits 20:12 are the magnitude); bit 11 is the writeback
// flag.  The key is bit 23.
#define PAUTH_MASK_LDRA     0xff200400u
#define PAUTH_LDRA_A        0xf8200400u
#define PAUTH_LDRA_B        0xf8a00400u

trestle_pauth_op trestle_pauth_decode(u32 insn)
{
    // HINT-space forms first: these are exact 32-bit encodings.
    switch (insn) {
    case 0xd503211fu: return TRESTLE_PAUTH_OP_PACIA1716;
    case 0xd503215fu: return TRESTLE_PAUTH_OP_PACIB1716;
    case 0xd503219fu: return TRESTLE_PAUTH_OP_AUTIA1716;
    case 0xd50321dfu: return TRESTLE_PAUTH_OP_AUTIB1716;
    case 0xd503231fu: return TRESTLE_PAUTH_OP_PACIAZ;
    case 0xd503233fu: return TRESTLE_PAUTH_OP_PACIASP;
    case 0xd503235fu: return TRESTLE_PAUTH_OP_PACIBZ;
    case 0xd503237fu: return TRESTLE_PAUTH_OP_PACIBSP;
    case 0xd503239fu: return TRESTLE_PAUTH_OP_AUTIAZ;
    case 0xd50323bfu: return TRESTLE_PAUTH_OP_AUTIASP;
    case 0xd50323dfu: return TRESTLE_PAUTH_OP_AUTIBZ;
    case 0xd50323ffu: return TRESTLE_PAUTH_OP_AUTIBSP;
    case 0xd50320ffu: return TRESTLE_PAUTH_OP_XPACLRI;
    default:
        break;
    }

    {
        u32 fam = insn & PAUTH_MASK_RD_RN;

        if ((fam & PAUTH_BIT_Z) && (insn & PAUTH_RN_MASK) == PAUTH_RN_SP)
            fam &= ~PAUTH_BIT_Z;   // the Z alias: PACIA Xd, XZR
        switch (fam) {
        case 0xdac10000u: return TRESTLE_PAUTH_OP_PACIA;
        case 0xdac10400u: return TRESTLE_PAUTH_OP_PACIB;
        case 0xdac10800u: return TRESTLE_PAUTH_OP_PACDA;
        case 0xdac10c00u: return TRESTLE_PAUTH_OP_PACDB;
        case 0xdac11000u: return TRESTLE_PAUTH_OP_AUTIA;
        case 0xdac11400u: return TRESTLE_PAUTH_OP_AUTIB;
        case 0xdac11800u: return TRESTLE_PAUTH_OP_AUTDA;
        case 0xdac11c00u: return TRESTLE_PAUTH_OP_AUTDB;
        default:
            break;
        }
    }

    switch (insn & PAUTH_MASK_RD_ONLY) {
    case 0xdac143e0u: return TRESTLE_PAUTH_OP_XPACI;
    case 0xdac147e0u: return TRESTLE_PAUTH_OP_XPACD;
    default:
        break;
    }

    if ((insn & PAUTH_MASK_RD_RN_RM) == 0x9ac03000u)
        return TRESTLE_PAUTH_OP_PACGA;

    // Authenticated returns.  These are exact encodings because they have no
    // register operands.
    switch (insn) {
    case 0xd65f0bffu: return TRESTLE_PAUTH_OP_RETAA;
    case 0xd65f0fffu: return TRESTLE_PAUTH_OP_RETAB;
    case 0xd69f0bffu: return TRESTLE_PAUTH_OP_ERETAA;
    case 0xd69f0fffu: return TRESTLE_PAUTH_OP_ERETAB;
    default: break;
    }

    // BRAA/BRAB/BLRAA/BLRAB Xn, Xm.  Bit 21 selects link, bit 10 selects the
    // B key, bits 9:5 are Xn and bits 4:0 are Xm.
    switch (insn & PAUTH_MASK_RD_RN) {
    case 0xd71f0800u: return TRESTLE_PAUTH_OP_BRAA;
    case 0xd71f0c00u: return TRESTLE_PAUTH_OP_BRAB;
    case 0xd73f0800u: return TRESTLE_PAUTH_OP_BLRAA;
    case 0xd73f0c00u: return TRESTLE_PAUTH_OP_BLRAB;
    default: break;
    }

    // The Z forms have no Xm: bits 4:0 are fixed to 31.
    switch (insn & 0xfffffc1fu) {
    case 0xd61f081fu: return TRESTLE_PAUTH_OP_BRAAZ;
    case 0xd61f0c1fu: return TRESTLE_PAUTH_OP_BRABZ;
    case 0xd63f081fu: return TRESTLE_PAUTH_OP_BLRAAZ;
    case 0xd63f0c1fu: return TRESTLE_PAUTH_OP_BLRABZ;
    default: break;
    }

    // The A/B key is bit 23, which the mask deliberately ignores; identify the
// family first, then read the key.
    if ((insn & PAUTH_MASK_LDRA) == PAUTH_LDRA_A) {
        return (insn & 0x00800000u) ? TRESTLE_PAUTH_OP_LDRAB
                                    : TRESTLE_PAUTH_OP_LDRAA;
    }

    return TRESTLE_PAUTH_OP_NONE;
}

const char *trestle_pauth_op_name(trestle_pauth_op op)
{
    switch (op) {
    case TRESTLE_PAUTH_OP_PACIA:     return "PACIA";
    case TRESTLE_PAUTH_OP_PACIB:     return "PACIB";
    case TRESTLE_PAUTH_OP_PACDA:     return "PACDA";
    case TRESTLE_PAUTH_OP_PACDB:     return "PACDB";
    case TRESTLE_PAUTH_OP_AUTIA:     return "AUTIA";
    case TRESTLE_PAUTH_OP_AUTIB:     return "AUTIB";
    case TRESTLE_PAUTH_OP_AUTDA:     return "AUTDA";
    case TRESTLE_PAUTH_OP_AUTDB:     return "AUTDB";
    case TRESTLE_PAUTH_OP_PACGA:     return "PACGA";
    case TRESTLE_PAUTH_OP_XPACI:     return "XPACI";
    case TRESTLE_PAUTH_OP_XPACD:     return "XPACD";
    case TRESTLE_PAUTH_OP_PACIA1716: return "PACIA1716";
    case TRESTLE_PAUTH_OP_PACIB1716: return "PACIB1716";
    case TRESTLE_PAUTH_OP_AUTIA1716: return "AUTIA1716";
    case TRESTLE_PAUTH_OP_AUTIB1716: return "AUTIB1716";
    case TRESTLE_PAUTH_OP_PACIAZ:    return "PACIAZ";
    case TRESTLE_PAUTH_OP_PACIBZ:    return "PACIBZ";
    case TRESTLE_PAUTH_OP_PACIASP:   return "PACIASP";
    case TRESTLE_PAUTH_OP_PACIBSP:   return "PACIBSP";
    case TRESTLE_PAUTH_OP_AUTIAZ:    return "AUTIAZ";
    case TRESTLE_PAUTH_OP_AUTIBZ:    return "AUTIBZ";
    case TRESTLE_PAUTH_OP_AUTIASP:   return "AUTIASP";
    case TRESTLE_PAUTH_OP_AUTIBSP:   return "AUTIBSP";
    case TRESTLE_PAUTH_OP_XPACLRI:   return "XPACLRI";
    case TRESTLE_PAUTH_OP_RETAA:     return "RETAA";
    case TRESTLE_PAUTH_OP_RETAB:     return "RETAB";
    case TRESTLE_PAUTH_OP_ERETAA:    return "ERETAA";
    case TRESTLE_PAUTH_OP_ERETAB:    return "ERETAB";
    case TRESTLE_PAUTH_OP_BRAA:      return "BRAA";
    case TRESTLE_PAUTH_OP_BRAB:      return "BRAB";
    case TRESTLE_PAUTH_OP_BLRAA:     return "BLRAA";
    case TRESTLE_PAUTH_OP_BLRAB:     return "BLRAB";
    case TRESTLE_PAUTH_OP_BRAAZ:     return "BRAAZ";
    case TRESTLE_PAUTH_OP_BRABZ:     return "BRABZ";
    case TRESTLE_PAUTH_OP_BLRAAZ:    return "BLRAAZ";
    case TRESTLE_PAUTH_OP_BLRABZ:    return "BLRABZ";
    case TRESTLE_PAUTH_OP_LDRAA:     return "LDRAA";
    case TRESTLE_PAUTH_OP_LDRAB:     return "LDRAB";
    case TRESTLE_PAUTH_OP_NONE:
    default:                         return "NONE";
    }
}

// ---------------------------------------------------------------------------
// Patch-to-identity rewriter.
// ---------------------------------------------------------------------------

#define PAUTH_ARM64_NOP     0xd503201fu
#define PAUTH_ARM64_RET     0xd65f03c0u
#define PAUTH_ARM64_ERET    0xd69f03e0u
#define PAUTH_ARM64_BR      0xd61f0000u
#define PAUTH_ARM64_BLR     0xd63f0000u

// Plain 64-bit loads.
#define PAUTH_ARM64_LDR_IMM 0xf9400000u
#define PAUTH_ARM64_LDUR    0xf8400000u
#define PAUTH_ARM64_LDR_PRE 0xf8400c00u
#define PAUTH_ARM64_EOR     0xca000000u

static u32 pauth_plain_ldr(u32 rt, u32 rn, s64 off)
{
    if (off >= 0 && off <= 32760 && (off & 7) == 0)
        return PAUTH_ARM64_LDR_IMM | ((u32)(off >> 3) << 10) |
               (rn << 5) | rt;
    if (off >= -256 && off <= 255)
        return PAUTH_ARM64_LDUR | (((u32)off & 0x1ffu) << 12) |
               (rn << 5) | rt;
    return 0;
}

static u32 pauth_plain_ldr_pre(u32 rt, u32 rn, s64 off)
{
    if (off >= -256 && off <= 255)
        return PAUTH_ARM64_LDR_PRE | (((u32)off & 0x1ffu) << 12) |
               (rn << 5) | rt;
    return 0;
}

trestle_pauth_rewrite_result trestle_pauth_rewrite(u32 insn, u32 *out)
{
    trestle_pauth_op op;
    u32 rd, rn, rm, key;
    s64 off;
    u32 repl;

    if (out == NULL)
        return TRESTLE_PAUTH_REWRITE_NONE;
    *out = insn;

    op = trestle_pauth_decode(insn);
    if (op == TRESTLE_PAUTH_OP_NONE)
        return TRESTLE_PAUTH_REWRITE_NONE;

    switch (op) {
    case TRESTLE_PAUTH_OP_PACIA:
    case TRESTLE_PAUTH_OP_PACIB:
    case TRESTLE_PAUTH_OP_PACDA:
    case TRESTLE_PAUTH_OP_PACDB:
    case TRESTLE_PAUTH_OP_AUTIA:
    case TRESTLE_PAUTH_OP_AUTIB:
    case TRESTLE_PAUTH_OP_AUTDA:
    case TRESTLE_PAUTH_OP_AUTDB:
    case TRESTLE_PAUTH_OP_XPACI:
    case TRESTLE_PAUTH_OP_XPACD:
    case TRESTLE_PAUTH_OP_PACIA1716:
    case TRESTLE_PAUTH_OP_PACIB1716:
    case TRESTLE_PAUTH_OP_AUTIA1716:
    case TRESTLE_PAUTH_OP_AUTIB1716:
    case TRESTLE_PAUTH_OP_PACIAZ:
    case TRESTLE_PAUTH_OP_PACIBZ:
    case TRESTLE_PAUTH_OP_PACIASP:
    case TRESTLE_PAUTH_OP_PACIBSP:
    case TRESTLE_PAUTH_OP_AUTIAZ:
    case TRESTLE_PAUTH_OP_AUTIBZ:
    case TRESTLE_PAUTH_OP_AUTIASP:
    case TRESTLE_PAUTH_OP_AUTIBSP:
    case TRESTLE_PAUTH_OP_XPACLRI:
        // Signing and authentication become identity.  The Z/SP HINT forms
        // are already NOPs on a no-PAuth CPU, but rewriting them keeps the
        // in-memory text uniform and makes the result auditable.
        *out = PAUTH_ARM64_NOP;
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_PACGA:
        // PACGA has no authenticating counterpart; software uses its result
        // as a 64-bit integrity tag (for example a stack cookie).  EOR is a
        // deterministic replacement, and because both the producer and the
        // verifier are rewritten the same way, round trips still match.
        // Rm=31 is SP in PACGA but XZR in EOR, so that one encoding is left
        // for trap emulation.
        rm = (insn >> 16) & 0x1fu;
        if (rm == 31u)
            return TRESTLE_PAUTH_REWRITE_EMULATE;
        *out = PAUTH_ARM64_EOR | (rm << 16) |
               (((insn >> 5) & 0x1fu) << 5) | (insn & 0x1fu);
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_RETAA:
    case TRESTLE_PAUTH_OP_RETAB:
        *out = PAUTH_ARM64_RET;
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_ERETAA:
    case TRESTLE_PAUTH_OP_ERETAB:
        *out = PAUTH_ARM64_ERET;
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_BRAA:
    case TRESTLE_PAUTH_OP_BRAB:
    case TRESTLE_PAUTH_OP_BRAAZ:
    case TRESTLE_PAUTH_OP_BRABZ:
        rn = (insn >> 5) & 0x1fu;
        *out = PAUTH_ARM64_BR | (rn << 5);
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_BLRAA:
    case TRESTLE_PAUTH_OP_BLRAB:
    case TRESTLE_PAUTH_OP_BLRAAZ:
    case TRESTLE_PAUTH_OP_BLRABZ:
        rn = (insn >> 5) & 0x1fu;
        *out = PAUTH_ARM64_BLR | (rn << 5);
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    case TRESTLE_PAUTH_OP_LDRAA:
    case TRESTLE_PAUTH_OP_LDRAB:
        rd = insn & 0x1fu;
        rn = (insn >> 5) & 0x1fu;
        // Bit 22 is the sign of the 10-bit scaled immediate; bit 21 is
        // fixed one and must not become part of the value.
        off = (s64)(((insn >> 22) & 1u) << 9) |
              (s64)((insn >> 12) & 0x1ffu);
        if (off & 0x200)
            off -= 0x400;
        off *= 8;
        key = (insn >> 23) & 1u; // A/B; both become a plain load
        TRESTLE_UNUSED(key);
        repl = ((insn >> 11) & 1u) ? pauth_plain_ldr_pre(rd, rn, off)
                                   : pauth_plain_ldr(rd, rn, off);
        if (repl == 0)
            return TRESTLE_PAUTH_REWRITE_EMULATE;
        *out = repl;
        return TRESTLE_PAUTH_REWRITE_REWRITTEN;

    default:
        return TRESTLE_PAUTH_REWRITE_NONE;
    }
}

// Describe the operands of a decoded instruction.  Register index -1 means
// SP; -2 means the architectural zero register used by the Z hint forms;
// 31 as a destination means XZR (write ignored).
typedef struct {
    int               rd;
    int               rn;
    int               rm;
    trestle_pac_key_id key;
    int               is_auth;
    int               is_xpac;
    int               is_pacga;
} pauth_desc;

static int pauth_describe(trestle_pauth_op op, u32 insn, pauth_desc *d)
{
    d->rd = d->rn = d->rm = 31;
    d->key = TRESTLE_PAC_KEY_APIA;
    d->is_auth = 0;
    d->is_xpac = 0;
    d->is_pacga = 0;

    switch (op) {
    case TRESTLE_PAUTH_OP_PACIA:
    case TRESTLE_PAUTH_OP_PACIB:
    case TRESTLE_PAUTH_OP_PACDA:
    case TRESTLE_PAUTH_OP_PACDB:
    case TRESTLE_PAUTH_OP_AUTIA:
    case TRESTLE_PAUTH_OP_AUTIB:
    case TRESTLE_PAUTH_OP_AUTDA:
    case TRESTLE_PAUTH_OP_AUTDB:
        d->rd = (int)(insn & 0x1fu);
        // The Z alias encodes XZR as Rn with bit 13 set; the ordinary form
        // is SP-capable, so Rn=31 with bit 13 clear means SP.
        if ((insn & PAUTH_BIT_Z) && ((insn >> 5) & 0x1fu) == 0x1fu)
            d->rn = -2; // XZR
        else
            d->rn = ((insn >> 5) & 0x1fu) == 0x1fu ? -1
                                                    : (int)((insn >> 5) & 0x1fu);
        break;
    case TRESTLE_PAUTH_OP_PACGA:
        d->rd = (int)(insn & 0x1fu);
        d->rn = (int)((insn >> 5) & 0x1fu); // Rn=31 is XZR
        // Rm is SP-capable; Rm=31 means SP.
        d->rm = ((insn >> 16) & 0x1fu) == 0x1fu ? -1
                                                 : (int)((insn >> 16) & 0x1fu);
        d->key = TRESTLE_PAC_KEY_APGA;
        d->is_pacga = 1;
        return 0;
    case TRESTLE_PAUTH_OP_XPACI:
    case TRESTLE_PAUTH_OP_XPACD:
        d->rd = (int)(insn & 0x1fu);
        d->is_xpac = 1;
        return 0;
    case TRESTLE_PAUTH_OP_PACIA1716:
    case TRESTLE_PAUTH_OP_PACIB1716:
    case TRESTLE_PAUTH_OP_AUTIA1716:
    case TRESTLE_PAUTH_OP_AUTIB1716:
        d->rd = 17;
        d->rn = 16;
        break;
    case TRESTLE_PAUTH_OP_PACIAZ:
    case TRESTLE_PAUTH_OP_PACIBZ:
        d->rd = 30;
        d->rn = -2; // XZR
        break;
    case TRESTLE_PAUTH_OP_PACIASP:
    case TRESTLE_PAUTH_OP_PACIBSP:
        d->rd = 30;
        d->rn = -1; // SP
        break;
    case TRESTLE_PAUTH_OP_AUTIAZ:
    case TRESTLE_PAUTH_OP_AUTIBZ:
        d->rd = 30;
        d->rn = -2;
        break;
    case TRESTLE_PAUTH_OP_AUTIASP:
    case TRESTLE_PAUTH_OP_AUTIBSP:
        d->rd = 30;
        d->rn = -1;
        break;
    case TRESTLE_PAUTH_OP_XPACLRI:
        d->rd = 30;
        d->is_xpac = 1;
        return 0;
    case TRESTLE_PAUTH_OP_NONE:
    default:
        return -1;
    }

    switch (op) {
    case TRESTLE_PAUTH_OP_PACIB:
    case TRESTLE_PAUTH_OP_AUTIB:
    case TRESTLE_PAUTH_OP_PACIB1716:
    case TRESTLE_PAUTH_OP_AUTIB1716:
    case TRESTLE_PAUTH_OP_PACIBZ:
    case TRESTLE_PAUTH_OP_PACIBSP:
    case TRESTLE_PAUTH_OP_AUTIBZ:
    case TRESTLE_PAUTH_OP_AUTIBSP:
        d->key = TRESTLE_PAC_KEY_APIB;
        break;
    case TRESTLE_PAUTH_OP_PACDA:
    case TRESTLE_PAUTH_OP_AUTDA:
        d->key = TRESTLE_PAC_KEY_APDA;
        break;
    case TRESTLE_PAUTH_OP_PACDB:
    case TRESTLE_PAUTH_OP_AUTDB:
        d->key = TRESTLE_PAC_KEY_APDB;
        break;
    default:
        d->key = TRESTLE_PAC_KEY_APIA;
        break;
    }

    switch (op) {
    case TRESTLE_PAUTH_OP_AUTIA:
    case TRESTLE_PAUTH_OP_AUTIB:
    case TRESTLE_PAUTH_OP_AUTDA:
    case TRESTLE_PAUTH_OP_AUTDB:
    case TRESTLE_PAUTH_OP_AUTIA1716:
    case TRESTLE_PAUTH_OP_AUTIB1716:
    case TRESTLE_PAUTH_OP_AUTIAZ:
    case TRESTLE_PAUTH_OP_AUTIBZ:
    case TRESTLE_PAUTH_OP_AUTIASP:
    case TRESTLE_PAUTH_OP_AUTIBSP:
        d->is_auth = 1;
        break;
    default:
        break;
    }
    return 0;
}

static int pauth_reg_read(const trestle_pauth_regs *regs, int idx, u64 *out)
{
    if (idx == -2) {
        *out = 0;
        return 0;
    }
    if (idx == -1) {
        if (regs->sp == NULL)
            return -1;
        *out = *regs->sp;
        return 0;
    }
    if (idx < 0 || idx > 31 || regs->x == NULL)
        return -1;
    *out = (idx == 31) ? 0 : regs->x[idx]; // XZR
    return 0;
}

static void pauth_reg_write(trestle_pauth_regs *regs, int idx, u64 value)
{
    // 31 is XZR for the destination.
    if (idx >= 0 && idx <= 30 && regs->x != NULL)
        regs->x[idx] = value;
}

trestle_pauth_result trestle_pauth_trap(const trestle_pauth_ctx *ctx,
                                        u64 esr, u32 insn,
                                        trestle_pauth_regs *regs, u64 pc,
                                        u64 *new_pc)
{
    trestle_pauth_op op;
    const trestle_pac_key *key;
    pauth_desc d;
    u64 a, b, result;
    int ok;
    u32 ec;

    ec = (u32)(esr >> PAUTH_ESR_EC_SHIFT) & PAUTH_ESR_EC_MASK;
    if (ec != PAUTH_ESR_EC_PACTRAP)
        return TRESTLE_PAUTH_BAD_ESR;

    op = trestle_pauth_decode(insn);
    if (op == TRESTLE_PAUTH_OP_NONE || pauth_describe(op, insn, &d) != 0)
        return TRESTLE_PAUTH_BAD_INSN;

    if (ctx == NULL || regs == NULL)
        return TRESTLE_PAUTH_BAD_REG;

    if (ctx->mode == TRESTLE_PAUTH_MODE_NATIVE)
        return TRESTLE_PAUTH_NOT_HANDLED;

    if (ctx->mode == TRESTLE_PAUTH_MODE_NOP) {
        if (new_pc != NULL)
            *new_pc = pc + 4;
        return TRESTLE_PAUTH_EMULATED;
    }

    // Read the source operands before writing the destination: PACIA Xd, Xn
    // may name the same register for both, and the architecture uses the old
    // value for the hash input.
    if (d.is_pacga) {
        if (pauth_reg_read(regs, d.rn, &a) != 0 ||
            pauth_reg_read(regs, d.rm, &b) != 0)
            return TRESTLE_PAUTH_BAD_REG;
    } else if (!d.is_xpac) {
        if (pauth_reg_read(regs, d.rd, &a) != 0 ||
            pauth_reg_read(regs, d.rn, &b) != 0)
            return TRESTLE_PAUTH_BAD_REG;
    } else {
        if (pauth_reg_read(regs, d.rd, &a) != 0)
            return TRESTLE_PAUTH_BAD_REG;
        b = 0;
    }

    key = trestle_pauth_vcpu_key(ctx->vcpu, d.key);

    if (ctx->mode == TRESTLE_PAUTH_MODE_STRIP) {
        // Signing and authentication both stop mattering; the pointer is
        // canonicalised.  PACGA's output is an authentication code rather
        // than a pointer, so strip it to zero.
        result = d.is_pacga ? 0 : trestle_pauth_strip(a, &ctx->va);
        pauth_reg_write(regs, d.rd, result);
        if (new_pc != NULL)
            *new_pc = pc + 4;
        return TRESTLE_PAUTH_EMULATED;
    }

    // TRAP_EMULATE.
    if (d.is_pacga) {
        result = trestle_pauth_pacga(key, a, b);
    } else if (d.is_xpac) {
        result = trestle_pauth_strip(a, &ctx->va);
    } else if (d.is_auth) {
        u32 key_number = (d.key == TRESTLE_PAC_KEY_APIB ||
                          d.key == TRESTLE_PAC_KEY_APDB) ? 1u : 0u;

        result = trestle_pauth_authpac(key, a, b, &ctx->va, key_number, &ok);
        pauth_reg_write(regs, d.rd, result);
        if (new_pc != NULL)
            *new_pc = pc + 4;
        return ok ? TRESTLE_PAUTH_EMULATED : TRESTLE_PAUTH_AUTH_FAIL;
    } else {
        result = trestle_pauth_addpac(key, a, b, &ctx->va);
    }

    pauth_reg_write(regs, d.rd, result);
    if (new_pc != NULL)
        *new_pc = pc + 4;
    return TRESTLE_PAUTH_EMULATED;
}

// ---------------------------------------------------------------------------
// Trapped key MSR/MRS (EC 0x18).
// ---------------------------------------------------------------------------
//
// ISS fields, ARM ESR_ELx for a trapped AArch64 MSR/MRS:
//   ISREAD [0], CRM [4:1], RT [9:5], CRN [13:10],
//   OP1 [16:14], OP2 [19:17], OP0 [21:20].
// The key registers are S3_0_C2_C1_0..3 (APIA/APIB), C2_C2_0..3
// (APDA/APDB) and C2_C3_0..1 (APGA), which is also the layout Gatehouse's
// gh_pac_keys[] already uses.
trestle_status trestle_pauth_decode_key_msr(u64 esr, trestle_pauth_key_msr *out)
{
    u32 iss, op0, op1, op2, crn, crm, rt;

    if (out == NULL)
        return TRESTLE_ERR_INVAL;
    if (((u32)(esr >> PAUTH_ESR_EC_SHIFT) & PAUTH_ESR_EC_MASK) !=
        PAUTH_ESR_EC_SYSREG)
        return TRESTLE_ERR_INVAL;

    iss = (u32)esr & 0x1ffffffu;
    op0 = (iss >> 20) & 0x3u;
    op2 = (iss >> 17) & 0x7u;
    op1 = (iss >> 14) & 0x7u;
    crn = (iss >> 10) & 0xfu;
    rt = (iss >> 5) & 0x1fu;
    crm = (iss >> 1) & 0xfu;

    if (op0 != 3 || op1 != 0 || crn != 2)
        return TRESTLE_ERR_NOTSUP;

    switch (crm) {
    case 1: // APIAKEYLO/HI, APIBKEYLO/HI
        if (op2 <= 1) {
            out->id = TRESTLE_PAC_KEY_APIA;
            out->hi = (u8)op2;
        } else if (op2 <= 3) {
            out->id = TRESTLE_PAC_KEY_APIB;
            out->hi = (u8)(op2 - 2);
        } else {
            return TRESTLE_ERR_NOTSUP;
        }
        break;
    case 2: // APDAKEYLO/HI, APDBKEYLO/HI
        if (op2 <= 1) {
            out->id = TRESTLE_PAC_KEY_APDA;
            out->hi = (u8)op2;
        } else if (op2 <= 3) {
            out->id = TRESTLE_PAC_KEY_APDB;
            out->hi = (u8)(op2 - 2);
        } else {
            return TRESTLE_ERR_NOTSUP;
        }
        break;
    case 3: // APGAKEYLO/HI
        if (op2 <= 1) {
            out->id = TRESTLE_PAC_KEY_APGA;
            out->hi = (u8)op2;
        } else {
            return TRESTLE_ERR_NOTSUP;
        }
        break;
    default:
        return TRESTLE_ERR_NOTSUP;
    }

    out->is_read = (u8)(iss & 1u);
    out->rt = (u8)rt;
    return TRESTLE_OK;
}

trestle_status trestle_pauth_key_msr_apply(trestle_pauth_vcpu *v, u64 esr,
                                           const u64 *x, u64 *value)
{
    trestle_pauth_key_msr k;
    trestle_pac_key *key;
    trestle_status st;

    if (v == NULL || x == NULL)
        return TRESTLE_ERR_INVAL;

    st = trestle_pauth_decode_key_msr(esr, &k);
    if (st != TRESTLE_OK)
        return st;

    key = &v->keys.key[k.id];
    if (k.is_read) {
        if (value == NULL)
            return TRESTLE_ERR_INVAL;
        if (k.rt != 31) // Rt=31 is XZR: the value is discarded.
            *value = k.hi ? key->hi : key->lo;
        return TRESTLE_OK;
    }

    if (k.hi)
        key->hi = (k.rt == 31) ? 0 : x[k.rt]; // Rt=31 reads as XZR.
    else
        key->lo = (k.rt == 31) ? 0 : x[k.rt];
    v->keys.valid_mask |= 1u << (u32)k.id;
    return TRESTLE_OK;
}