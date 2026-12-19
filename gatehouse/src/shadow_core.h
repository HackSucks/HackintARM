/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/shadow_core.h - software AArch64 stage-1 walker and 4K shadow
 * emitter.
 *
 * A 4K-only core cannot walk XNU's 16K stage-1 tables.  EL2 therefore keeps
 * the guest's 16K tables out of the hardware: it walks them in software and
 * emits an equivalent 4K translation for the hardware to use.  The walker and
 * emitter are granule-agnostic so the shadow can be checked by walking what it
 * produced and comparing with the source.
 *
 * Nothing here touches hardware or EL2 state: memory is reached through
 * callbacks, so the same code runs inside Gatehouse and in host tests.
 */
#ifndef GATEHOUSE_SHADOW_CORE_H
#define GATEHOUSE_SHADOW_CORE_H

#include <stdint.h>

/* Descriptor bits shared by every level and granule. */
#define PT_VALID      (1ULL << 0)
#define PT_TABLE      (1ULL << 1)      /* levels 0-2: table; level 3: page */
#define PT_ATTRINDX   (7ULL << 2)
#define PT_NS         (1ULL << 5)
#define PT_AP         (3ULL << 6)
#define PT_SH         (3ULL << 8)
#define PT_AF         (1ULL << 10)
#define PT_NG         (1ULL << 11)
#define PT_CONTIG     (1ULL << 52)
#define PT_PXN        (1ULL << 53)
#define PT_UXN        (1ULL << 54)

/* Low attributes a leaf carries to its shadow copies unchanged. */
#define PT_LEAF_ATTRS (PT_ATTRINDX | PT_NS | PT_AP | PT_SH | PT_AF | PT_NG)
#define PT_LEAF_UPPER (PT_PXN | PT_UXN)

/* 48-bit output address field (4 KiB granular). */
#define PT_OA_MASK    0x0000fffffffff000ULL

struct mmu_config {
	uint32_t granule_shift;	/* 12, 14 or 16 */
	uint32_t txsz;		/* T0SZ or T1SZ */
	uint64_t root;		/* table base PA */
};

struct mmu_leaf {
	uint64_t descriptor;	/* the leaf as found */
	uint64_t pa;		/* resolved output address for va */
	uint64_t base;		/* start of the mapped region */
	uint64_t size;		/* region size: page or block */
	uint32_t level;		/* level the leaf was found at */
	int valid;
};

/* Read 8 bytes of guest physical memory.  Non-zero aborts the walk. */
typedef int (*mmu_read_fn)(void *ctx, uint64_t pa, uint64_t *out);

int mmu_block_allowed(uint32_t granule_shift, uint32_t level);
int mmu_start_level(uint32_t granule_shift, uint32_t txsz);
uint32_t mmu_index(uint32_t granule_shift, uint32_t level, uint64_t va);
uint64_t mmu_level_size(uint32_t granule_shift, uint32_t level);
int mmu_walk(const struct mmu_config *cfg, uint64_t va, mmu_read_fn read,
    void *ctx, struct mmu_leaf *out);

struct shadow {
	uint32_t txsz;		/* same VA width as the guest regime */
	uint64_t root;		/* 4K root table PA, already zeroed */

	/* A zeroed, 4K-aligned table, or 0 when none is left. */
	uint64_t (*alloc)(void *ctx);
	/* Optional: return a table to the allocator. */
	void (*free)(void *ctx, uint64_t pa);
	int (*read)(void *ctx, uint64_t pa, uint64_t *out);
	int (*write)(void *ctx, uint64_t pa, uint64_t value);
	void *ctx;
};

/*
 * Map [va, va+size) -> pa carrying the guest leaf's low and upper attribute
 * bits.  va, pa and size must be 4K aligned.  Any existing mapping in the
 * range must have been unmapped first.  Indices are relative to the regime's
 * VA width, so a canonical TTBR1 address is accepted as well as its offset.
 */
int shadow_map(struct shadow *s, uint64_t va, uint64_t pa, uint64_t size,
    uint64_t low, uint64_t upper);

/*
 * Remove every shadow mapping in [va, va+size).  Blocks are split down as
 * needed so a 4K subrange can be changed without disturbing its neighbours.
 * Missing tables and empty slots are fine.
 */
int shadow_unmap(struct shadow *s, uint64_t va, uint64_t size);

#endif /* GATEHOUSE_SHADOW_CORE_H */
