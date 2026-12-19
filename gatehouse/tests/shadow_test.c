/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * Host test for the granule-agnostic walker and 4K shadow emitter.
 * The property under test is the one the hypervisor relies on: walking the
 * guest's 16K tables and walking the emitted 4K tables resolve the same
 * virtual addresses to the same physical addresses and permissions.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "shadow_core.h"

#define RAM_SIZE (32u * 1024u * 1024u)
#define RAM_BASE 0x40000000ULL
#define G16 0x4000u
#define G4  0x1000u
#define G16_ENTRIES (G16 / 8u)
#define G4_ENTRIES  (G4 / 8u)

static uint8_t *ram;
static uint64_t guest_next;
static uint64_t shadow_base;
static uint8_t shadow_used[256];
static uint32_t shadow_pages;
static uint32_t shadow_frees;
static int checks;

#define CHECK(x) do { \
	checks++; \
	if (!(x)) { \
		fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); \
		exit(1); \
	} \
} while (0)

static uint64_t *pa_ptr(uint64_t pa, uint64_t n)
{
	CHECK(pa >= RAM_BASE && pa + n <= RAM_BASE + RAM_SIZE);
	return (uint64_t *)(ram + (pa - RAM_BASE));
}

static void put64(uint64_t pa, uint64_t v)
{
	uint64_t *p = pa_ptr(pa, 8);

	*p = v;
}

static uint64_t get64(uint64_t pa)
{
	return *pa_ptr(pa, 8);
}

static int mem_read(void *ctx, uint64_t pa, uint64_t *out)
{
	(void)ctx;
	if (pa < RAM_BASE || pa > RAM_BASE + RAM_SIZE - 8 || (pa & 7))
		return -1;
	*out = get64(pa);
	return 0;
}

static int mem_write(void *ctx, uint64_t pa, uint64_t v)
{
	(void)ctx;
	if (pa < RAM_BASE || pa > RAM_BASE + RAM_SIZE - 8 || (pa & 7))
		return -1;
	put64(pa, v);
	return 0;
}

static uint64_t guest_table(unsigned entries)
{
	uint64_t pa = guest_next;

	guest_next += (uint64_t)entries * 8u;
	CHECK(guest_next <= RAM_BASE + RAM_SIZE);
	memset(pa_ptr(pa, entries * 8u), 0, entries * 8u);
	return pa;
}

static uint64_t shadow_alloc(void *ctx)
{
	unsigned i;

	(void)ctx;
	for (i = 0; i < 256u; i++) {
		if (!shadow_used[i]) {
			uint64_t pa = shadow_base + (uint64_t)i * G4;

			shadow_used[i] = 1;
			shadow_pages++;
			memset(pa_ptr(pa, G4), 0, G4);
			return pa;
		}
	}
	return 0;
}

static void shadow_free(void *ctx, uint64_t pa)
{
	unsigned i;

	(void)ctx;
	CHECK(pa >= shadow_base && pa < shadow_base + 256u * G4);
	i = (unsigned)((pa - shadow_base) / G4);
	CHECK(shadow_used[i]);
	shadow_used[i] = 0;
	shadow_pages--;
	shadow_frees++;
}

static uint64_t shadow_root_alloc(void)
{
	uint64_t pa = shadow_alloc(0);

	CHECK(pa != 0);
	return pa;
}

static uint64_t gte_page(uint64_t pa, uint64_t low)
{
	return pa | low | PT_VALID | PT_TABLE;
}

static uint64_t gte_table(uint64_t pa)
{
	return pa | PT_VALID | PT_TABLE;
}

static uint64_t gte_block(uint64_t pa, uint64_t low)
{
	return pa | low | PT_VALID;
}

static uint64_t leaf_low(int *which)
{
	/* Vary AttrIndx, AP, SH, AF, NG so compares catch attribute loss. */
	static const uint64_t attrs[] = {
		PT_AF | (3ULL << 8) | (3ULL << 6) | (7ULL << 2),
		PT_AF | (2ULL << 8) | (1ULL << 6) | (1ULL << 2) | PT_NG,
		PT_AF | (1ULL << 8) | (3ULL << 6) | PT_NS,
	};
	return attrs[(unsigned)(*which)++ % 3u];
}

static int walk_cmp(const struct mmu_config *gcfg,
    const struct mmu_config *scfg, uint64_t va, int expected_valid)
{
	struct mmu_leaf g, s;

	CHECK(mmu_walk(gcfg, va, mem_read, 0, &g) == 0);
	CHECK(mmu_walk(scfg, va, mem_read, 0, &s) == 0);
	if (g.valid != expected_valid || s.valid != expected_valid) {
		fprintf(stderr, "walk %llx expected %d guest %d/%llx/%u shadow %d/%llx/%u\n",
		    (unsigned long long)va, expected_valid, g.valid,
		    (unsigned long long)g.pa, g.level, s.valid,
		    (unsigned long long)s.pa, s.level);
	}
	CHECK(g.valid == expected_valid);
	CHECK(s.valid == expected_valid);
	if (g.valid) {
		CHECK(g.pa == s.pa);
		CHECK((g.descriptor & PT_LEAF_ATTRS) ==
		    (s.descriptor & PT_LEAF_ATTRS));
		CHECK((g.descriptor & PT_LEAF_UPPER) ==
		    (s.descriptor & PT_LEAF_UPPER));
	}
	return 1;
}

static void emit_guest_range(struct shadow *sh, const struct mmu_config *gcfg,
    uint64_t start, uint64_t end)
{
	uint64_t va = start;

	while (va < end) {
		struct mmu_leaf leaf;
		uint64_t span, lo;

		CHECK(mmu_walk(gcfg, va, mem_read, 0, &leaf) == 0);
		if (!leaf.valid) {
			span = mmu_level_size(gcfg->granule_shift, leaf.level);
			va = (va & ~(span - 1ULL)) + span;
			continue;
		}
		lo = leaf.descriptor & PT_LEAF_ATTRS;
		CHECK(shadow_map(sh, leaf.base, leaf.descriptor & PT_OA_MASK &
		    ~(leaf.size - 1ULL), leaf.size, lo,
		    leaf.descriptor & PT_LEAF_UPPER) == 0);
		va = leaf.base + leaf.size;
	}
}

static void test_blocks_and_updates(void)
{
	struct mmu_config gcfg, scfg;
	struct shadow sh;
	uint64_t root, l2, l3;
	uint64_t va = 0x0040000000ULL;	/* 1GiB inside 39-bit regime */
	uint64_t block_pa = RAM_BASE;
	uint64_t page_pa = RAM_BASE + 0x00010000ULL;
	uint64_t low, page_low;
	int which = 0;

	memset(shadow_used, 0, sizeof(shadow_used));
	shadow_pages = shadow_frees = 0;
	shadow_base = RAM_BASE + 0x01800000ULL;
	guest_next = RAM_BASE + 0x00100000ULL;

	root = guest_table(G16_ENTRIES);
	l2 = guest_table(G16_ENTRIES);
	l3 = guest_table(G16_ENTRIES);
	low = leaf_low(&which);
	page_low = leaf_low(&which);

	/* Root L1 (start level for 16K, 39-bit) -> L2 -> 32MiB block. */
	put64(root + 8ULL * mmu_index(14, 1, va), gte_table(l2));
	put64(l2 + 8ULL * mmu_index(14, 2, va), gte_block(block_pa, low));

	gcfg = (struct mmu_config){ 14u, 25u, root };
	scfg = (struct mmu_config){ 12u, 25u, 0 };
	sh = (struct shadow){ 25u, shadow_root_alloc(), shadow_alloc,
	    shadow_free, mem_read, mem_write, 0 };
	scfg.root = sh.root;

	emit_guest_range(&sh, &gcfg, va, va + (32ULL << 20));

	/* The 32MiB guest block must be sixteen 2MiB shadow blocks. */
	{
		struct mmu_leaf s;

		CHECK(mmu_walk(&scfg, va, mem_read, 0, &s) == 0);
		CHECK(s.valid && s.level == 2u && s.size == (2ULL << 20));
		CHECK(s.pa == block_pa);
		CHECK(walk_cmp(&gcfg, &scfg, va + 0x1000, 1));
		CHECK(walk_cmp(&gcfg, &scfg, va + (31ULL << 20), 1));
		CHECK(walk_cmp(&gcfg, &scfg, va + (32ULL << 20), 0));
	}

	/* Replace the block with a table of sixteen 16KiB guest pages. */
	put64(l2 + 8ULL * mmu_index(14, 2, va), gte_table(l3));
	for (unsigned i = 0; i < 2048u; i++)
		put64(l3 + 8ULL * i, gte_page(page_pa + i * G16, page_low));

	CHECK(shadow_unmap(&sh, va, 32ULL << 20) == 0);
	emit_guest_range(&sh, &gcfg, va, va + (32ULL << 20));

	CHECK(walk_cmp(&gcfg, &scfg, va, 1));
	CHECK(walk_cmp(&gcfg, &scfg, va + G16 - 4, 1));
	CHECK(walk_cmp(&gcfg, &scfg, va + G16, 1));

	/* Each 16KiB guest leaf is four 4KiB shadow pages. */
	{
		struct mmu_leaf s;

		CHECK(mmu_walk(&scfg, va + 0x1000, mem_read, 0, &s) == 0);
		CHECK(s.valid && s.level == 3u && s.size == G4);
		CHECK(s.pa == page_pa + 0x1000);
	}

	/* Update one guest leaf in place (unmap+map its 16KiB range). */
	{
		uint64_t newpa = RAM_BASE + 0x00020000ULL;
		uint64_t v = va + 5 * G16;
		uint64_t newlow = leaf_low(&which);

		put64(l3 + 8ULL * mmu_index(14, 3, v),
		    gte_page(newpa, newlow | PT_PXN));
		CHECK(shadow_unmap(&sh, v, G16) == 0);
		CHECK(shadow_map(&sh, v, newpa, G16, newlow, PT_PXN) == 0);
		CHECK(walk_cmp(&gcfg, &scfg, v, 1));
		CHECK(walk_cmp(&gcfg, &scfg, v + G16 - 1, 1));
		CHECK(walk_cmp(&gcfg, &scfg, v + G16, 1));
		{
			struct mmu_leaf s;

			CHECK(mmu_walk(&scfg, v + 0x2ff0, mem_read, 0, &s) == 0);
			CHECK(s.valid && s.pa == newpa + 0x2ff0);
			CHECK((s.descriptor & PT_PXN) == PT_PXN);
		}
	}

	/* Clear one guest leaf and unmap it; neighbours stay. */
	{
		uint64_t v = va + 7 * G16;

		put64(l3 + 8ULL * mmu_index(14, 3, v), 0);
		CHECK(shadow_unmap(&sh, v, G16) == 0);
		CHECK(walk_cmp(&gcfg, &scfg, v, 0));
		CHECK(walk_cmp(&gcfg, &scfg, v + G16, 1));
	}

	/* Unmap the whole regime and ensure every shadow table was returned. */
	CHECK(shadow_unmap(&sh, 0, 1ULL << (64u - 25u)) == 0);
	{
		struct mmu_leaf s;

		CHECK(mmu_walk(&scfg, va, mem_read, 0, &s) == 0);
		CHECK(!s.valid);
	}
	/* The root itself remains; every child table has been freed. */
	CHECK(shadow_pages == 1u);
	CHECK(shadow_frees > 0u);
	shadow_free(0, sh.root);
}

static void test_partial_block_split(void)
{
	struct mmu_config scfg;
	struct shadow sh;
	uint64_t va = 0x40000000ULL;
	uint64_t pa = 0x80000000ULL;
	uint64_t low = PT_AF | (3ULL << 6) | (3ULL << 8) | PT_PXN;
	uint64_t cut = va + 0x0001234000ULL;
	struct mmu_leaf s;

	memset(shadow_used, 0, sizeof(shadow_used));
	shadow_pages = shadow_frees = 0;
	shadow_base = RAM_BASE + 0x01800000ULL;
	sh = (struct shadow){ 25u, shadow_root_alloc(), shadow_alloc,
	    shadow_free, mem_read, mem_write, 0 };
	scfg = (struct mmu_config){ 12u, 25u, sh.root };

	/* 1GiB shadow block at L1. */
	CHECK(shadow_map(&sh, va, pa, 1ULL << 30, low, PT_UXN) == 0);
	CHECK(mmu_walk(&scfg, va, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.level == 1u && s.size == (1ULL << 30));

	/* Punch a 4KiB hole inside the block: it has to split twice. */
	CHECK(shadow_unmap(&sh, cut, G4) == 0);
	CHECK(mmu_walk(&scfg, cut, mem_read, 0, &s) == 0);
	CHECK(!s.valid);
	CHECK(mmu_walk(&scfg, cut - G4, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.pa == pa + (cut - G4) - va);
	CHECK(mmu_walk(&scfg, cut + G4, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.pa == pa + (cut + G4) - va);
	CHECK(mmu_walk(&scfg, va + (1ULL << 30) - G4, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.pa == pa + (1ULL << 30) - G4);
	CHECK((s.descriptor & PT_LEAF_ATTRS) == (low & PT_LEAF_ATTRS));
	CHECK((s.descriptor & PT_LEAF_UPPER) == (PT_UXN & PT_LEAF_UPPER));

	/* Remap the hole at page granularity. */
	CHECK(shadow_map(&sh, cut, 0x90000000ULL, G4, low ^ PT_PXN,
	    PT_PXN) == 0);
	CHECK(mmu_walk(&scfg, cut, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.pa == 0x90000000ULL);
	CHECK(!(s.descriptor & PT_UXN));
	CHECK(s.descriptor & PT_PXN);

	CHECK(shadow_unmap(&sh, 0, 1ULL << (64u - 25u)) == 0);
	CHECK(shadow_pages == 1u);
	shadow_free(0, sh.root);
}

static void test_ttbr1_canonical(void)
{
	struct mmu_config gcfg, scfg;
	struct shadow sh;
	uint64_t root, l2, l3;
	uint64_t base = 0xffff800000000000ULL;	/* T1SZ=17 canonical base */
	uint64_t va = 0xfffffe0010000000ULL;
	uint64_t off = va & ((1ULL << (64u - 17u)) - 1ULL);
	uint64_t low = PT_AF | (3ULL << 6) | (3ULL << 8) | PT_PXN;
	uint64_t data = RAM_BASE + 0x00030000ULL;
	struct mmu_leaf g, s;

	memset(shadow_used, 0, sizeof(shadow_used));
	shadow_pages = shadow_frees = 0;
	shadow_base = RAM_BASE + 0x01800000ULL;
	guest_next = RAM_BASE + 0x00100000ULL;

	root = guest_table(G16_ENTRIES);
	l2 = guest_table(G16_ENTRIES);
	l3 = guest_table(G16_ENTRIES);
	put64(root + 8ULL * mmu_index(14, 1, off), gte_table(l2));
	put64(l2 + 8ULL * mmu_index(14, 2, off), gte_table(l3));
	put64(l3 + 8ULL * mmu_index(14, 3, off), gte_page(data, low));
	gcfg = (struct mmu_config){ 14u, 17u, root };
	scfg = (struct mmu_config){ 12u, 17u, 0 };
	sh = (struct shadow){ 17u, shadow_root_alloc(), shadow_alloc,
	    shadow_free, mem_read, mem_write, 0 };
	scfg.root = sh.root;

	/* Emit using the canonical VA, exactly as a root walker would. */
	CHECK(shadow_map(&sh, va, data, G16, low, PT_UXN) == 0);
	CHECK(mmu_walk(&scfg, va, mem_read, 0, &s) == 0);
	CHECK(s.valid && s.pa == data);
	CHECK(mmu_walk(&gcfg, va, mem_read, 0, &g) == 0);
	CHECK(g.valid && g.pa == data);
	CHECK((g.descriptor & PT_LEAF_ATTRS) ==
	    (s.descriptor & PT_LEAF_ATTRS));
	CHECK((s.descriptor & PT_LEAF_UPPER) == PT_UXN);

	/* Unmap also accepts the canonical address. */
	CHECK(shadow_unmap(&sh, va, G16) == 0);
	CHECK(mmu_walk(&scfg, va, mem_read, 0, &s) == 0);
	CHECK(!s.valid);
	(void)base;
	CHECK(shadow_unmap(&sh, 0, 1ULL << (64u - 17u)) == 0);
	CHECK(shadow_pages == 1u);
	shadow_free(0, sh.root);
}

int main(void)
{
	ram = calloc(1, RAM_SIZE);
	CHECK(ram != 0);
	test_blocks_and_updates();
	test_partial_block_split();
	test_ttbr1_canonical();
	free(ram);
	printf("shadow core tests: %d checks OK\n", checks);
	return 0;
}
