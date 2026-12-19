/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/shadow_core.c - software walker and 4K shadow emitter.
 *
 * The shadow is always a 4K regime.  A 16K guest table indexes 11 bits per
 * level and a 4K table 9, so the two granules do not nest: 16K and 4K level
 * boundaries differ and a shadow is a re-translation.  A guest level-2 block
 * (32 MiB) becomes sixteen 2 MiB 4K-regime blocks, and a guest level-3 page
 * (16 KiB) becomes four 4 KiB pages.  The emitter uses the largest 4K
 * descriptor alignment and size allow, so blocks do not explode into pages.
 */
#include "shadow_core.h"

#define G 12u			/* the shadow is always a 4K regime */

static uint32_t index_bits(uint32_t granule_shift)
{
	return granule_shift - 3u;
}

static uint32_t level_shift(uint32_t granule_shift, uint32_t level)
{
	return granule_shift + (3u - level) * index_bits(granule_shift);
}

uint64_t mmu_level_size(uint32_t granule_shift, uint32_t level)
{
	return 1ULL << level_shift(granule_shift, level);
}

uint32_t mmu_index(uint32_t granule_shift, uint32_t level, uint64_t va)
{
	uint32_t bits = index_bits(granule_shift);

	return (uint32_t)((va >> level_shift(granule_shift, level)) &
	    ((1ULL << bits) - 1ULL));
}

int mmu_block_allowed(uint32_t granule_shift, uint32_t level)
{
	/*
	 * 4K permits 1 GiB blocks at L1 and 2 MiB at L2.  16K and 64K permit
	 * blocks only at L2: an L1 block would span 64 GiB and 4 TiB
	 * respectively, which the architecture does not encode.
	 */
	if (granule_shift == 12u)
		return level == 1u || level == 2u;
	return level == 2u;
}

int mmu_start_level(uint32_t granule_shift, uint32_t txsz)
{
	uint32_t va_bits, bits, levels;

	if (txsz > 39u || txsz < 16u)
		return -1;
	va_bits = 64u - txsz;
	if (va_bits <= granule_shift)
		return -1;
	bits = index_bits(granule_shift);
	levels = (va_bits - granule_shift + bits - 1u) / bits;
	if (levels < 1u || levels > 4u)
		return -1;
	return (int)(4u - levels);
}

int mmu_walk(const struct mmu_config *cfg, uint64_t va, mmu_read_fn read,
    void *ctx, struct mmu_leaf *out)
{
	uint32_t level, va_bits, i;
	uint64_t table, address, descriptor, size;
	int start;

	for (i = 0; i < sizeof(*out); i++)
		((uint8_t *)out)[i] = 0;
	if (!cfg || !read || !out)
		return -1;
	if (cfg->granule_shift != 12u && cfg->granule_shift != 14u &&
	    cfg->granule_shift != 16u)
		return -1;
	start = mmu_start_level(cfg->granule_shift, cfg->txsz);
	if (start < 0)
		return -1;

	table = cfg->root & PT_OA_MASK;
	va_bits = 64u - cfg->txsz;
	address = va & ((1ULL << va_bits) - 1ULL);

	for (level = (uint32_t)start; level <= 3u; level++) {
		uint64_t slot = table + 8ULL *
		    mmu_index(cfg->granule_shift, level, address);
		int is_table;

		if (read(ctx, slot, &descriptor))
			return -1;
		if (!(descriptor & PT_VALID)) {
			out->level = level;
			out->valid = 0;
			return 0;
		}
		is_table = (descriptor & PT_TABLE) && level < 3u;
		if (is_table) {
			table = descriptor & PT_OA_MASK;
			continue;
		}
		if (level == 3u) {
			if (!(descriptor & PT_TABLE)) {
				out->level = 3u;
				out->valid = 0;
				return 0;
			}
		} else if (!mmu_block_allowed(cfg->granule_shift, level)) {
			return -1;
		}
		size = mmu_level_size(cfg->granule_shift, level);
		out->descriptor = descriptor;
		out->base = address & ~(size - 1ULL);
		out->size = size;
		out->pa = (descriptor & PT_OA_MASK & ~(size - 1ULL)) |
		    (address & (size - 1ULL));
		out->level = level;
		out->valid = 1;
		return 0;
	}
	return -1;
}

static uint64_t shadow_va_mask(const struct shadow *s)
{
	return (1ULL << (64u - s->txsz)) - 1ULL;
}

static int shadow_read(const struct shadow *s, uint64_t pa, uint64_t *v)
{
	return s->read(s->ctx, pa, v);
}

static int shadow_write(const struct shadow *s, uint64_t pa, uint64_t v)
{
	return s->write(s->ctx, pa, v);
}

static uint64_t shadow_alloc(struct shadow *s)
{
	uint64_t pa = s->alloc(s->ctx);

	return pa ? (pa & PT_OA_MASK) : 0;
}

/* Descend to `level`, creating tables on the way. */
static int descend(struct shadow *s, uint32_t level, uint64_t va,
    uint64_t *table)
{
	int start = mmu_start_level(G, s->txsz);
	uint64_t current = s->root & PT_OA_MASK;
	uint32_t l;

	if (start < 0 || level < (uint32_t)start || level > 3u)
		return -1;
	va &= shadow_va_mask(s);
	for (l = (uint32_t)start; l < level; l++) {
		uint64_t slot = current + 8ULL * mmu_index(G, l, va);
		uint64_t descriptor;

		if (shadow_read(s, slot, &descriptor))
			return -1;
		if (descriptor & PT_VALID) {
			if (!(descriptor & PT_TABLE))
				return -1;	/* a block is in the way */
			current = descriptor & PT_OA_MASK;
			continue;
		}
		{
			uint64_t fresh = shadow_alloc(s);

			if (!fresh)
				return -1;
			if (shadow_write(s, slot,
			    fresh | PT_VALID | PT_TABLE))
				return -1;
			current = fresh;
		}
	}
	*table = current;
	return 0;
}

static int put(struct shadow *s, uint32_t level, uint64_t va,
    uint64_t descriptor)
{
	uint64_t table;

	if (descend(s, level, va, &table))
		return -1;
	return shadow_write(s, table + 8ULL * mmu_index(G, level, va),
	    descriptor);
}

int shadow_map(struct shadow *s, uint64_t va, uint64_t pa, uint64_t size,
    uint64_t low, uint64_t upper)
{
	uint64_t mask;

	if (!s || !s->alloc || !s->read || !s->write)
		return -1;
	if (s->txsz < 16u || s->txsz > 39u)
		return -1;
	if ((va | pa | size) & 0xfffULL)
		return -1;
	mask = shadow_va_mask(s);
	va &= mask;
	if (!size || size > (1ULL << (64u - s->txsz)) - va)
		return -1;

	/* A contiguous hint belongs to the guest granule; drop it. */
	low &= PT_LEAF_ATTRS;
	upper &= PT_LEAF_UPPER;

	while (size) {
		uint32_t level = 3u;
		uint64_t step = 1ULL << 12;
		uint64_t descriptor;
		uint32_t candidate;

		for (candidate = 1u; candidate <= 2u; candidate++) {
			uint64_t span;

			if (!mmu_block_allowed(G, candidate))
				continue;
			span = mmu_level_size(G, candidate);
			if (size >= span && !((va | pa) & (span - 1ULL))) {
				level = candidate;
				step = span;
				break;
			}
		}
		descriptor = (pa & PT_OA_MASK) | low | upper | PT_VALID;
		if (level == 3u)
			descriptor |= PT_TABLE;
		if (put(s, level, va, descriptor))
			return -1;
		va += step;
		pa += step;
		size -= step;
	}
	return 0;
}

static void free_level(struct shadow *s, uint64_t table, uint32_t level)
{
	uint32_t i;

	if (!table)
		return;
	if (level < 3u) {
		for (i = 0; i < 512u; i++) {
			uint64_t d = 0;

			if (shadow_read(s, table + 8ULL * i, &d))
				break;
			if ((d & (PT_VALID | PT_TABLE)) ==
			    (PT_VALID | PT_TABLE))
				free_level(s, d & PT_OA_MASK, level + 1u);
		}
	}
	if (s->free)
		s->free(s->ctx, table);
}

static int unmap_level(struct shadow *s, uint32_t level, uint64_t table,
    uint64_t base, uint64_t start, uint64_t end)
{
	uint64_t span = mmu_level_size(G, level);
	uint64_t table_span = span * 512ULL;
	uint64_t lo, hi;
	uint32_t first, last, i;

	if (end <= base || start >= base + table_span)
		return 0;
	lo = start > base ? start : base;
	hi = end < base + table_span ? end : base + table_span;
	first = (uint32_t)((lo - base) / span);
	last = (uint32_t)((hi - base - 1ULL) / span);

	for (i = first; i <= last; i++) {
		uint64_t entry_base = base + (uint64_t)i * span;
		uint64_t slot = table + 8ULL * i;
		uint64_t d = 0;
		int full = start <= entry_base && end >= entry_base + span;

		if (shadow_read(s, slot, &d))
			return -1;
		if (level == 3u) {
			if (d && shadow_write(s, slot, 0))
				return -1;
			continue;
		}
		if (!(d & PT_VALID))
			continue;
		if (d & PT_TABLE) {
			uint64_t child = d & PT_OA_MASK;

			if (full) {
				if (shadow_write(s, slot, 0))
					return -1;
				free_level(s, child, level + 1u);
			} else if (unmap_level(s, level + 1u, child,
			    entry_base, start, end)) {
				return -1;
			}
			continue;
		}
		/* A block descriptor. */
		if (!mmu_block_allowed(G, level))
			return -1;
		if (full) {
			if (shadow_write(s, slot, 0))
				return -1;
			continue;
		}
		{
			uint64_t fresh = shadow_alloc(s);
			uint64_t attrs = d & ~PT_OA_MASK;
			uint64_t block = d & PT_OA_MASK & ~(span - 1ULL);
			uint64_t piece = span / 512ULL;
			uint32_t n;

			if (!fresh)
				return -1;
			if (level + 1u == 3u)
				attrs |= PT_TABLE;
			for (n = 0; n < 512u; n++) {
				uint64_t pd = (block + (uint64_t)n * piece) |
				    attrs;

				if (shadow_write(s, fresh + 8ULL * n, pd))
					return -1;
			}
			if (shadow_write(s, slot,
			    fresh | PT_VALID | PT_TABLE))
				return -1;
			if (unmap_level(s, level + 1u, fresh, entry_base,
			    start, end))
				return -1;
		}
	}
	return 0;
}

int shadow_unmap(struct shadow *s, uint64_t va, uint64_t size)
{
	int start_level;
	uint64_t mask, start;

	if (!s || !s->read || !s->write)
		return -1;
	if (s->txsz < 16u || s->txsz > 39u)
		return -1;
	if ((va | size) & 0xfffULL)
		return -1;
	mask = shadow_va_mask(s);
	start = va & mask;
	if (!size || size > (1ULL << (64u - s->txsz)) - start)
		return -1;
	start_level = mmu_start_level(G, s->txsz);
	if (start_level < 0)
		return -1;
	return unmap_level(s, (uint32_t)start_level, s->root & PT_OA_MASK,
	    0, start, start + size);
}
