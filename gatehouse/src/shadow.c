/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * gatehouse/src/shadow.c - incremental 16K -> 4K shadow page tables.
 *
 * XNU keeps running with its own 16K TCR/TTBR values visible in EL1.
 * HCR_EL2.TVM/TRVM route those registers through EL2, and hardware is given
 * a 4K TCR, 4K shadow roots and the same SCTLR as the guest.  The guest's
 * page-table pages are mapped read-only in stage 2: a PTE write traps to
 * EL2, is performed in guest memory, and the corresponding 4K shadow range is
 * updated incrementally.  Newly allocated tables are filled by the guest
 * while still writable and built once when attached to a protected parent.
 * Only page-table writes, MMU-register changes and TLB maintenance trap;
 * ordinary guest accesses run at full speed.
 *
 * The shadow tree and metadata live in a fixed pool in Gatehouse's image
 * (excluded from the guest's DRAM by memory.c).  Root caches are LRU-evicted
 * when the pool fills; a dirty or evicted root is rebuilt from the guest's
 * tables the next time it is activated.
 */
#include "gh.h"
#include "config.h"
#include "shadow.h"
#include "shadow_core.h"

#define SH_POOL_TABLES		16384u	/* 64 MiB of 4 KiB shadow tables */
#define SH_MAX_ROOTS		512u
#define SH_MAX_BINDINGS		32768u
#define SH_HASH_SLOTS		65536u
#define SH_HASH_MASK		(SH_HASH_SLOTS - 1u)

#define SH_GUEST_SHIFT		14u
#define SH_GUEST_PAGE		(1ULL << SH_GUEST_SHIFT)
#define SH_PAGE			0x1000ULL
#define SH_OA_MASK16		0x0000ffffffffc000ULL
#define SH_REGION_MAX		(1ULL << 47)

#define SH_FRAME_FPCR_WORD	96
#define SH_FRAME_FPSR_WORD	97

typedef signed int s32;

int gh_shadow_request = GH_SHADOW_AUTO;

static int sh_active;

static u64 sh_pool[SH_POOL_TABLES][512] __attribute__((aligned(4096)));
static u32 sh_pool_used;
static u32 sh_free_stack[SH_POOL_TABLES];
static u32 sh_free_top;
static u64 sh_empty_table[512] __attribute__((aligned(4096)));
static int sh_pool_warned;

struct sh_root {
	u64 guest_root;
	u64 shadow_root;
	u64 va_base;
	u32 txsz;
	u32 active_mask;
	u64 lru;
	u8 upper;
	u8 valid;
	u8 shadow_ready;
	u8 dirty;
};

struct sh_page {
	u64 pa;			/* 0 empty, ~0 tombstone */
	s32 head;		/* first binding index, -1 none */
};

struct sh_binding {
	u64 guest_pa;
	u64 va_base;
	u32 root_idx;
	s32 next;
	u8 level;
	u8 valid;
	u8 pad[2];
};

static struct sh_root sh_roots[SH_MAX_ROOTS];
static struct sh_page sh_pages[SH_HASH_SLOTS];
static struct sh_binding sh_bindings[SH_MAX_BINDINGS];
static u32 sh_bind_free_stack[SH_MAX_BINDINGS];
static u32 sh_bind_free_top;
static u64 sh_clock;

struct sh_vcpu {
	u64 ttbr0, ttbr1, tcr, sctlr;
	s32 root_idx[2];
	u8 inited;
	u8 enabled;
};

static struct sh_vcpu sh_vcpus[GH_MAX_CPUS];
static u8 sh_xnu_core[GH_MAX_CPUS];	/* 1 while this core runs XNU */

static u64 sh_step_pa[GH_MAX_CPUS];
static u64 sh_step_old[GH_MAX_CPUS][2048];
static u64 sh_step_mdcr[GH_MAX_CPUS];
static u64 sh_step_mdscr[GH_MAX_CPUS];
static u8 sh_step_ss[GH_MAX_CPUS];

static volatile int sh_lock;
static u64 sh_lock_daif[GH_MAX_CPUS];
static int sh_err_logs;

static void sh_lock_acquire(void)
{
	unsigned core = gh_core_index();
	u64 daif;

	__asm__ volatile("mrs %0, daif\n\tmsr daifset, #0xf"
	    : "=r"(daif) :: "memory");
	if (core < GH_MAX_CPUS)
		sh_lock_daif[core] = daif;
	while (__atomic_exchange_n(&sh_lock, 1, __ATOMIC_ACQUIRE)) {
		while (__atomic_load_n(&sh_lock, __ATOMIC_RELAXED))
			__asm__ volatile("yield" ::: "memory");
	}
}

static void sh_lock_release(void)
{
	unsigned core = gh_core_index();

	__atomic_store_n(&sh_lock, 0, __ATOMIC_RELEASE);
	if (core < GH_MAX_CPUS)
		__asm__ volatile("msr daif, %0" :: "r"(sh_lock_daif[core])
		    : "memory");
}

static void sh_err(const char *msg)
{
	if (sh_err_logs++ < 16) {
		gh_uart_puts("shadow: ");
		gh_uart_puts(msg);
		gh_uart_putc('\n');
	}
}

static void sh_dsb_ish(void)
{
	__asm__ volatile("dsb ish\nisb" ::: "memory");
}

#define SH_FLUSH_MAX	64u
static u64 sh_flush_ipas[SH_FLUSH_MAX];
static u32 sh_flush_n;

static void sh_flush_pending(void)
{
	if (!sh_flush_n)
		return;
	gh_stage2_xnu_flush_ipa_list(sh_flush_ipas, sh_flush_n);
	sh_flush_n = 0;
}

static void sh_flush_add(u64 ipa)
{
	if (sh_flush_n == SH_FLUSH_MAX)
		sh_flush_pending();
	sh_flush_ipas[sh_flush_n++] = ipa & ~(SH_PAGE - 1ULL);
}

static void sh_dc_civac(u64 pa)
{
	__asm__ volatile("dc civac, %0" :: "r"(pa) : "memory");
}

static void sh_dc_cvac(u64 pa)
{
	__asm__ volatile("dc cvac, %0" :: "r"(pa) : "memory");
}

/* Clean every cache line touched by [pa, pa+size) from the guest's caches
 * (the guest may hold table entries dirty) without invalidating lines the
 * guest will keep reading. */
static void sh_clean_guest_range(u64 pa, u64 size)
{
	u64 start = pa & ~63ULL;
	u64 end = (pa + size + 63ULL) & ~63ULL;
	u64 line;

	for (line = start; line < end; line += 64u)
		sh_dc_cvac(line);
}

static int sh_is_pool_pa(u64 pa)
{
	u64 lo = (u64)sh_pool;
	u64 hi = lo + sizeof(sh_pool);

	return pa >= lo && pa < hi;
}

static int sh_in_guest_ram(u64 pa, u64 n)
{
	u64 base = gh_memory_base();
	u64 top = gh_memory_top();

	return pa >= base && n <= top - base && pa <= top - n;
}

/* Read 8 bytes of guest physical memory, first cleaning any dirty line from
 * the guest's cache so EL2's Device view sees the guest's stores. */
static int sh_guest_read64(u64 pa, u64 *out)
{
	if ((pa & 7ULL) || !sh_in_guest_ram(pa, 8))
		return -1;
	sh_dc_cvac(pa & ~63ULL);
	__asm__ volatile("dsb ish" ::: "memory");
	*out = *(volatile u64 *)pa;
	return 0;
}

static int sh_guest_read32(u64 pa, u32 *out)
{
	if ((pa & 3ULL) || !sh_in_guest_ram(pa, 4))
		return -1;
	sh_dc_cvac(pa & ~63ULL);
	__asm__ volatile("dsb ish" ::: "memory");
	*out = *(volatile u32 *)pa;
	return 0;
}

static int sh_guest_write_bytes(u64 pa, u64 value, u32 size)
{
	u64 start, end, line;
	u32 i;

	if (!sh_in_guest_ram(pa, size))
		return -1;
	start = pa & ~63ULL;
	end = (pa + size + 63ULL) & ~63ULL;
	/* Clean and invalidate every line the store touches before editing it
	 * below the guest's caches, then invalidate again after writing so the
	 * guest refetches our new bytes. */
	for (line = start; line < end; line += 64u)
		sh_dc_civac(line);
	__asm__ volatile("dsb ish" ::: "memory");
	for (i = 0; i < size; i++)
		*(volatile u8 *)(pa + i) = (u8)(value >> (8u * i));
	for (line = start; line < end; line += 64u)
		sh_dc_civac(line);
	__asm__ volatile("dsb ish" ::: "memory");
	return 0;
}

static int sh_cb_read(void *ctx, u64 pa, u64 *out)
{
	(void)ctx;
	if (sh_is_pool_pa(pa)) {
		if (pa & 7ULL)
			return -1;
		*out = *(volatile u64 *)pa;
		return 0;
	}
	return sh_guest_read64(pa, out);
}

static int sh_cb_write(void *ctx, u64 pa, u64 value)
{
	(void)ctx;
	if (pa & 7ULL)
		return -1;
	if (!sh_is_pool_pa(pa) && !sh_in_guest_ram(pa, 8))
		return -1;
	*(volatile u64 *)pa = value;
	return 0;
}

/* Forward declarations for the pool allocator's eviction path. */
static void sh_root_clear_shadow(u32 idx);
static int sh_evict_one_root(void);

static u64 sh_cb_alloc(void *ctx)
{
	u32 idx;

	(void)ctx;
	if (sh_free_top) {
		idx = sh_free_stack[--sh_free_top];
		for (u32 i = 0; i < 512u; i++)
			((volatile u64 *)sh_pool[idx])[i] = 0;
		return (u64)sh_pool[idx];
	}
	if (sh_pool_used < SH_POOL_TABLES) {
		idx = sh_pool_used++;
		return (u64)sh_pool[idx];
	}
	for (u32 tries = 0; tries < SH_MAX_ROOTS; tries++) {
		if (!sh_evict_one_root())
			break;
		if (sh_free_top) {
			idx = sh_free_stack[--sh_free_top];
			for (u32 i = 0; i < 512u; i++)
				((volatile u64 *)sh_pool[idx])[i] = 0;
			return (u64)sh_pool[idx];
		}
	}
	if (!sh_pool_warned++) {
		sh_err("shadow table pool exhausted");
	}
	return 0;
}

static u64 sh_alloc_root_pa(void)
{
	return sh_cb_alloc(0);
}

static void sh_cb_free(void *ctx, u64 pa)
{
	u64 lo = (u64)sh_pool;
	u64 hi = lo + sizeof(sh_pool);
	u32 idx;

	(void)ctx;
	if (pa < lo || pa >= hi || ((pa - lo) & (SH_PAGE - 1ULL)))
		return;
	idx = (u32)((pa - lo) / SH_PAGE);
	if (idx >= SH_POOL_TABLES || sh_free_top >= SH_POOL_TABLES)
		return;
	sh_free_stack[sh_free_top++] = idx;
}

static struct shadow sh_make_shadow(u32 txsz, u64 root)
{
	struct shadow s;

	s.txsz = txsz;
	s.root = root;
	s.alloc = sh_cb_alloc;
	s.free = sh_cb_free;
	s.read = sh_cb_read;
	s.write = sh_cb_write;
	s.ctx = 0;
	return s;
}

static u64 sh_empty_root(void)
{
	return (u64)sh_empty_table;
}

/* ---- guest page-table metadata ------------------------------------- */

static u32 sh_hash(u64 pa)
{
	u64 h = (pa >> SH_GUEST_SHIFT) * 0x9e3779b97f4a7c15ULL;

	return (u32)((h >> 32) & SH_HASH_MASK);
}

static s32 sh_page_find(u64 pa)
{
	u32 idx = sh_hash(pa);
	u32 n;

	for (n = 0; n < SH_HASH_SLOTS; n++) {
		struct sh_page *e = &sh_pages[idx];

		if (e->pa == 0)
			return -1;
		if (e->pa == pa)
			return (s32)idx;
		idx = (idx + 1u) & SH_HASH_MASK;
	}
	return -1;
}

static s32 sh_page_get(u64 pa, int create)
{
	u32 idx = sh_hash(pa);
	u32 n;
	s32 tomb = -1;

	for (n = 0; n < SH_HASH_SLOTS; n++) {
		struct sh_page *e = &sh_pages[idx];

		if (e->pa == pa)
			return (s32)idx;
		if (e->pa == 0) {
			if (!create)
				return -1;
			if (tomb >= 0)
				idx = (u32)tomb;
			e = &sh_pages[idx];
			e->pa = pa;
			e->head = -1;
			return (s32)idx;
		}
		if (e->pa == ~0ULL && tomb < 0)
			tomb = (s32)idx;
		idx = (idx + 1u) & SH_HASH_MASK;
	}
	return -1;
}

static void sh_page_remove(u64 pa)
{
	s32 idx = sh_page_find(pa);

	if (idx < 0)
		return;
	sh_pages[idx].pa = ~0ULL;
	sh_pages[idx].head = -1;
}

static void sh_protect_page(u64 pa, int ro)
{
	u32 i;

	pa &= ~(SH_GUEST_PAGE - 1ULL);
	if (!sh_in_guest_ram(pa, SH_GUEST_PAGE) ||
	    (pa & (SH_GUEST_PAGE - 1ULL)))
		return;
	for (i = 0; i < 4u; i++) {
		u64 ipa = pa + (u64)i * SH_PAGE;
		int w = 0, x = 0;
		int rc;

		if (gh_stage2_xnu_page_state(ipa, &w, &x) != 0)
			continue;
		if (w == !ro)
			continue;
		rc = gh_stage2_xnu_page_set_noflush(ipa, !ro, x);
		if (rc == 0)
			sh_flush_add(ipa);
	}
}

static u32 sh_bind_alloc(void)
{
	if (sh_bind_free_top)
		return sh_bind_free_stack[--sh_bind_free_top];
	return SH_MAX_BINDINGS;
}

static void sh_bind_free_slot(u32 idx)
{
	if (idx < SH_MAX_BINDINGS && sh_bind_free_top < SH_MAX_BINDINGS)
		sh_bind_free_stack[sh_bind_free_top++] = idx;
}

static void sh_binding_remove(u32 bi)
{
	struct sh_binding *b = &sh_bindings[bi];
	s32 pidx;
	u64 pa;

	if (bi >= SH_MAX_BINDINGS || !b->valid)
		return;
	pa = b->guest_pa;
	pidx = sh_page_find(pa);
	if (pidx >= 0) {
		s32 *link = &sh_pages[pidx].head;

		while (*link >= 0) {
			if ((u32)*link == bi) {
				*link = b->next;
				break;
			}
			link = &sh_bindings[*link].next;
		}
	}
	b->valid = 0;
	b->guest_pa = 0;
	b->va_base = 0;
	b->root_idx = 0;
	b->level = 0;
	b->next = -1;
	sh_bind_free_slot(bi);
	if (pidx >= 0 && sh_pages[pidx].head < 0) {
		sh_page_remove(pa);
		sh_protect_page(pa, 0);
	}
}

static void sh_root_remove_bindings(u32 root_idx)
{
	u32 i;

	for (i = 0; i < SH_MAX_BINDINGS; i++) {
		if (sh_bindings[i].valid &&
		    sh_bindings[i].root_idx == root_idx)
			sh_binding_remove(i);
	}
}

static int sh_binding_add(u64 guest_pa, u32 root_idx, u32 level,
    u64 va_base)
{
	s32 pidx;
	u32 bi;
	s32 cur;

	guest_pa &= ~(SH_GUEST_PAGE - 1ULL);
	if (!sh_in_guest_ram(guest_pa, SH_GUEST_PAGE))
		return -1;
	if (level > 3u)
		return -1;
	pidx = sh_page_get(guest_pa, 1);
	if (pidx < 0)
		return -1;
	for (cur = sh_pages[pidx].head; cur >= 0;
	    cur = sh_bindings[cur].next) {
		struct sh_binding *b = &sh_bindings[(u32)cur];

		if (b->root_idx == root_idx && b->level == level &&
		    b->va_base == va_base)
			return 0;
	}
	bi = sh_bind_alloc();
	if (bi >= SH_MAX_BINDINGS) {
		if (!sh_evict_one_root())
			return -1;
		bi = sh_bind_alloc();
		if (bi >= SH_MAX_BINDINGS)
			return -1;
		pidx = sh_page_get(guest_pa, 1);
		if (pidx < 0)
			return -1;
	}
	sh_bindings[bi].guest_pa = guest_pa;
	sh_bindings[bi].va_base = va_base;
	sh_bindings[bi].root_idx = root_idx;
	sh_bindings[bi].level = (u8)level;
	sh_bindings[bi].valid = 1;
	sh_bindings[bi].next = sh_pages[pidx].head;
	sh_pages[pidx].head = (s32)bi;
	sh_protect_page(guest_pa, 1);
	return 0;
}

/* ---- root records --------------------------------------------------- */

static u64 sh_root_va_base(int upper, u32 txsz)
{
	if (!upper)
		return 0;
	return ~((1ULL << (64u - txsz)) - 1ULL);
}

static u64 sh_root_region_size(u32 txsz)
{
	return 1ULL << (64u - txsz);
}

static s32 sh_root_find(u64 guest_root, int upper, u32 txsz)
{
	u32 i;

	for (i = 0; i < SH_MAX_ROOTS; i++) {
		struct sh_root *r = &sh_roots[i];

		if (r->valid && r->guest_root == guest_root &&
		    r->upper == (u8)upper && r->txsz == txsz)
			return (s32)i;
	}
	return -1;
}

static void sh_root_clear_shadow(u32 idx)
{
	struct sh_root *r = &sh_roots[idx];

	if (!r->valid)
		return;
	if (r->shadow_root) {
		struct shadow s = sh_make_shadow(r->txsz, r->shadow_root);

		(void)shadow_unmap(&s, 0, sh_root_region_size(r->txsz));
		sh_cb_free(0, r->shadow_root);
		r->shadow_root = 0;
	}
	sh_root_remove_bindings(idx);
	r->shadow_ready = 0;
	r->dirty = 1;
}

static void sh_root_release(u32 idx)
{
	struct sh_root *r = &sh_roots[idx];

	if (!r->valid)
		return;
	sh_root_clear_shadow(idx);
	r->valid = 0;
	r->guest_root = 0;
	r->va_base = 0;
	r->txsz = 0;
	r->upper = 0;
	r->active_mask = 0;
	r->lru = 0;
}

static int sh_evict_one_root(void)
{
	s32 best = -1;
	u64 best_lru = ~0ULL;
	u32 i;

	for (i = 0; i < SH_MAX_ROOTS; i++) {
		struct sh_root *r = &sh_roots[i];

		if (!r->valid || r->active_mask || !r->shadow_root)
			continue;
		if (r->lru < best_lru) {
			best_lru = r->lru;
			best = (s32)i;
		}
	}
	if (best < 0)
		return 0;
	sh_root_release((u32)best);
	return 1;
}

static s32 sh_root_get(u64 guest_root, int upper, u32 txsz)
{
	s32 idx = sh_root_find(guest_root, upper, txsz);
	u32 i;

	if (idx >= 0)
		return idx;
	idx = -1;
	for (i = 0; i < SH_MAX_ROOTS; i++) {
		if (!sh_roots[i].valid) {
			idx = (s32)i;
			break;
		}
	}
	if (idx < 0) {
		for (i = 0; i < SH_MAX_ROOTS; i++) {
			if (sh_roots[i].active_mask == 0) {
				sh_root_release(i);
				idx = (s32)i;
				break;
			}
		}
	}
	if (idx < 0)
		return -1;
	sh_roots[idx].guest_root = guest_root;
	sh_roots[idx].shadow_root = 0;
	sh_roots[idx].va_base = sh_root_va_base(upper, txsz);
	sh_roots[idx].txsz = txsz;
	sh_roots[idx].active_mask = 0;
	sh_roots[idx].lru = ++sh_clock;
	sh_roots[idx].upper = (u8)upper;
	sh_roots[idx].valid = 1;
	sh_roots[idx].shadow_ready = 0;
	sh_roots[idx].dirty = 1;
	return idx;
}

/* ---- guest table walking / shadow updates --------------------------- */

static int sh_tcr_params(u64 tcr, int upper, u32 *txsz, u32 *shift, int *epd)
{
	u32 tg;

	if (!upper) {
		tg = (u32)((tcr >> 14) & 3u);
		*txsz = (u32)(tcr & 0x3fu);
		*epd = (int)((tcr >> 7) & 1u);
		*shift = (tg == 0u) ? 12u : (tg == 2u) ? 14u : 0u;
	} else {
		tg = (u32)((tcr >> 30) & 3u);
		*txsz = (u32)((tcr >> 16) & 0x3fu);
		*epd = (int)((tcr >> 23) & 1u);
		*shift = (tg == 2u) ? 12u : (tg == 1u) ? 14u : 0u;
	}
	return (*shift != 0u && *txsz >= 16u && *txsz <= 39u) ? 0 : -1;
}

static u32 sh_root_start(u32 txsz)
{
	int l = mmu_start_level(SH_GUEST_SHIFT, txsz);

	return l < 0 ? 3u : (u32)l;
}

static int sh_binding_attached(const struct sh_binding *b)
{
	const struct sh_root *r;
	u64 table;
	u64 va_mask;
	u32 lvl;
	s32 start;

	if (!b->valid)
		return 0;
	r = &sh_roots[b->root_idx];
	if (!r->valid || !r->shadow_ready || !r->guest_root)
		return 0;
	start = mmu_start_level(SH_GUEST_SHIFT, r->txsz);
	if (start < 0)
		return 0;
	if ((u32)start == b->level) {
		return b->guest_pa == r->guest_root &&
		    b->va_base == r->va_base;
	}
	if (b->level <= (u32)start || b->level > 3u)
		return 0;
	va_mask = (1ULL << (64u - r->txsz)) - 1ULL;
	table = r->guest_root;
	for (lvl = (u32)start; lvl < b->level; lvl++) {
		u64 d = 0;
		u64 idx = mmu_index(SH_GUEST_SHIFT, lvl,
		    b->va_base & va_mask);

		if (sh_guest_read64(table + 8ULL * idx, &d))
			return 0;
		if ((d & (PT_VALID | PT_TABLE)) != (PT_VALID | PT_TABLE))
			return 0;
		table = d & SH_OA_MASK16;
	}
	return table == b->guest_pa;
}

static void sh_sync_publish(void)
{
	sh_flush_pending();
	sh_dsb_ish();
}

static int sh_map_leaf(struct shadow *s, u64 va, u64 size, u64 desc)
{
	u64 pa = (desc & PT_OA_MASK) & ~(size - 1ULL);

	return shadow_map(s, va, pa, size, desc & PT_LEAF_ATTRS,
	    desc & PT_LEAF_UPPER);
}

static int sh_build_table(u32 root_idx, u64 table_pa, u32 level, u64 va_base);

/* Remove the binding that attached `guest_pa` at (root, level, va_base) to a
 * parent entry that is being replaced.  Looking it up by page keeps the cost
 * proportional to the bindings of that one page, not every binding in the
 * system. */
static void sh_unbind_child(u64 guest_pa, u32 root_idx, u32 level, u64 va_base)
{
	s32 pidx = sh_page_find(guest_pa & ~(SH_GUEST_PAGE - 1ULL));
	s32 cur;

	if (pidx < 0)
		return;
	cur = sh_pages[pidx].head;
	while (cur >= 0) {
		struct sh_binding *b = &sh_bindings[(u32)cur];
		s32 next = b->next;

		if (b->valid && b->root_idx == root_idx &&
		    b->level == (u8)level && b->va_base == va_base) {
			sh_binding_remove((u32)cur);
			return;
		}
		cur = next;
	}
}

static int sh_update_entry(u32 root_idx, const struct sh_binding *b, u32 idx,
    u64 desc, u64 old_desc)
{
	struct sh_root *r = &sh_roots[root_idx];
	struct shadow s;
	u64 entry_size = mmu_level_size(SH_GUEST_SHIFT, b->level);
	u64 entry_va = b->va_base + (u64)idx * entry_size;
	u64 base = r->va_base;
	u64 region = sh_root_region_size(r->txsz);
	u64 off = entry_va - base;
	int rc = 0;

	if (off >= region || entry_size > region - off)
		return 0;
	if (sh_root_start(r->txsz) == b->level &&
	    b->va_base != r->va_base)
		return 0;
	if (b->level < 3u && (old_desc & (PT_VALID | PT_TABLE)) ==
	    (PT_VALID | PT_TABLE)) {
		u64 old_child = old_desc & SH_OA_MASK16;
		u64 new_child = (desc & (PT_VALID | PT_TABLE)) ==
		    (PT_VALID | PT_TABLE) ? (desc & SH_OA_MASK16) : 0;

		if (old_child != new_child)
			sh_unbind_child(old_child, root_idx, b->level + 1u,
			    entry_va);
	}
	s = sh_make_shadow(r->txsz, r->shadow_root);
	if (shadow_unmap(&s, entry_va, entry_size))
		return -1;
	if (!(desc & PT_VALID))
		return 0;
	if (b->level < 3u) {
		if (desc & PT_TABLE) {
			u64 child = desc & SH_OA_MASK16;

			if (!sh_in_guest_ram(child, SH_GUEST_PAGE))
				return -1;
			if (sh_binding_add(child, root_idx, b->level + 1u,
			    entry_va))
				return -1;
			rc = sh_build_table(root_idx, child, b->level + 1u,
			    entry_va);
		} else if (mmu_block_allowed(SH_GUEST_SHIFT, b->level)) {
			if (sh_map_leaf(&s, entry_va, entry_size, desc))
				rc = -1;
		}
	} else if ((desc & PT_TABLE) && (desc & PT_VALID)) {
		if (sh_map_leaf(&s, entry_va, entry_size, desc))
			rc = -1;
	}
	return rc;
}

static int sh_build_table(u32 root_idx, u64 table_pa, u32 level, u64 va_base)
{
	struct sh_root *r = &sh_roots[root_idx];
	u64 entry_size = mmu_level_size(SH_GUEST_SHIFT, level);
	u32 count = 2048u;
	u32 i;

	if (level == sh_root_start(r->txsz)) {
		u64 n = sh_root_region_size(r->txsz) / entry_size;

		if (n < count)
			count = (u32)n;
	}
	/* One clean covers the whole 16 KiB guest table instead of one per
	 * entry; the EL2 load below then sees the guest's latest stores. */
	sh_clean_guest_range(table_pa, SH_GUEST_PAGE);
	__asm__ volatile("dsb ish" ::: "memory");
	for (i = 0; i < count; i++) {
		u64 d = *(volatile u64 *)(table_pa + 8ULL * i);
		u64 entry_va = va_base + (u64)i * entry_size;

		if (!(d & PT_VALID))
			continue;
		if (level < 3u && (d & PT_TABLE)) {
			u64 child = d & SH_OA_MASK16;

			if (!sh_in_guest_ram(child, SH_GUEST_PAGE))
				continue;
			if (sh_binding_add(child, root_idx, level + 1u,
			    entry_va))
				return -1;
			if (sh_build_table(root_idx, child, level + 1u,
			    entry_va))
				return -1;
		} else if (level < 3u) {
			if (!mmu_block_allowed(SH_GUEST_SHIFT, level))
				continue;
			{
				struct shadow s = sh_make_shadow(r->txsz,
				    r->shadow_root);

				if (sh_map_leaf(&s, entry_va, entry_size, d))
					return -1;
			}
		} else if (d & PT_TABLE) {
			struct shadow s = sh_make_shadow(r->txsz,
			    r->shadow_root);

			if (sh_map_leaf(&s, entry_va, entry_size, d))
				return -1;
		}
	}
	return 0;
}

static void sh_deactivate_regime(unsigned core, int upper)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	s32 ri = vc->root_idx[upper];

	if (ri >= 0 && ri < (s32)SH_MAX_ROOTS &&
	    sh_roots[ri].valid) {
		sh_roots[ri].active_mask &= ~(1u << core);
	}
	vc->root_idx[upper] = -1;
}

static void sh_deactivate_all(unsigned core)
{
	sh_deactivate_regime(core, 0);
	sh_deactivate_regime(core, 1);
}

static u64 sh_activate_root(unsigned core, int upper, u64 ttbr, u32 txsz,
    int shift)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	u64 root_pa = ttbr & SH_OA_MASK16;
	u64 top = ttbr & 0xffff000000000000ULL;
	s32 idx;
	struct sh_root *r;

	sh_deactivate_regime(core, upper);
	if (shift != 14) {
		/* Direct 4K regime: hardware uses the guest root untouched. */
		if (shift == 12)
			return ttbr;
		return sh_empty_root() | top;
	}
	if (!root_pa || !sh_in_guest_ram(root_pa, SH_GUEST_PAGE)) {
		vc->root_idx[upper] = -1;
		return sh_empty_root() | top;
	}
	idx = sh_root_get(root_pa, upper, txsz);
	if (idx < 0) {
		sh_err("no root record");
		return sh_empty_root() | top;
	}
	vc->root_idx[upper] = idx;
	r = &sh_roots[idx];
	r->active_mask |= (1u << core);
	r->lru = ++sh_clock;
	if (!r->shadow_ready || r->dirty) {
		u32 start = sh_root_start(txsz);
		struct shadow s;

		sh_root_clear_shadow((u32)idx);
		r = &sh_roots[idx];
		r->shadow_root = sh_alloc_root_pa();
		if (!r->shadow_root) {
			sh_err("could not allocate shadow root");
			return sh_empty_root() | top;
		}
		r->dirty = 0;
		r->shadow_ready = 1;
		s = sh_make_shadow(txsz, r->shadow_root);
		(void)s;
		if (sh_binding_add(root_pa, (u32)idx, start, r->va_base)) {
			sh_err("could not protect guest root");
			r->shadow_ready = 0;
			r->dirty = 1;
			sh_deactivate_regime(core, upper);
			return sh_empty_root() | top;
		}
		if (sh_build_table((u32)idx, root_pa, start, r->va_base)) {
			sh_err("shadow root build failed");
			sh_root_clear_shadow((u32)idx);
			sh_deactivate_regime(core, upper);
			return sh_empty_root() | top;
		}
		sh_sync_publish();
	}
	return (r->shadow_root & PT_OA_MASK) | top |
	    (ttbr & 1ULL);
}

/* ---- hardware MMU register access ----------------------------------- */

static u64 sh_hw_tcr(u64 guest_tcr)
{
	u64 t = guest_tcr;

	t &= ~(3ULL << 14);		/* TG0 = 0b00: 4 KiB */
	t &= ~(3ULL << 30);
	t |= (2ULL << 30);		/* TG1 = 0b10: 4 KiB */
	return t;
}

static void sh_wr_tcr(u64 v)
{
	__asm__ volatile("msr tcr_el1, %0\nisb" :: "r"(v) : "memory");
}

static void sh_wr_sctlr(u64 v)
{
	__asm__ volatile("msr sctlr_el1, %0\nisb" :: "r"(v) : "memory");
}

static void sh_wr_ttbr0(u64 v)
{
	__asm__ volatile("msr ttbr0_el1, %0\nisb" :: "r"(v) : "memory");
}

static void sh_wr_ttbr1(u64 v)
{
	__asm__ volatile("msr ttbr1_el1, %0\nisb" :: "r"(v) : "memory");
}

static void sh_local_flush(void)
{
	__asm__ volatile("dsb ish\ntlbi vmalle1\ndsb ish\nisb" ::: "memory");
}

static u64 sh_hw_ttbr_for(unsigned core, int upper, u64 ttbr)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	u32 txsz = 0, shift = 0;
	int epd = 0;
	u64 top = ttbr & 0xffff000000000000ULL;

	if (!sh_vcpus[core].inited)
		return sh_empty_root() | top;
	if (sh_tcr_params(vc->tcr, upper, &txsz, &shift, &epd) ||
	    epd) {
		sh_deactivate_regime(core, upper);
		return sh_empty_root() | top;
	}
	if (shift == 12) {
		sh_deactivate_regime(core, upper);
		return ttbr;
	}
	return sh_activate_root(core, upper, ttbr, txsz, (int)shift);
}

static void sh_write_tcr_guest(unsigned core, u64 value)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	u64 old_tcr = vc->tcr;
	int enabled = (vc->sctlr & 1ULL) != 0;
	int changed = 0;

	vc->tcr = value;
	sh_wr_tcr(sh_hw_tcr(value));
	if (!enabled)
		return;

	for (int upper = 0; upper < 2; upper++) {
		u32 otx = 0, osh = 0, ntx = 0, nsh = 0;
		int oepd = 0, nepd = 0;
		u64 ttbr = upper ? vc->ttbr1 : vc->ttbr0;
		u64 hw;
		u64 top = ttbr & 0xffff000000000000ULL;

		(void)sh_tcr_params(old_tcr, upper, &otx, &osh, &oepd);
		(void)sh_tcr_params(value, upper, &ntx, &nsh, &nepd);
		if (otx == ntx && osh == nsh && oepd == nepd)
			continue;
		changed = 1;
		sh_deactivate_regime(core, (int)upper);
		if (nepd || nsh == 0) {
			hw = sh_empty_root() | top;
		} else if (nsh == 12) {
			hw = (osh == 12) ? ttbr : (sh_empty_root() | top);
		} else {
			hw = (osh == 14) ?
			    sh_activate_root(core, (int)upper, ttbr, ntx, 14) :
			    (sh_empty_root() | top);
		}
		if (upper)
			sh_wr_ttbr1(hw);
		else
			sh_wr_ttbr0(hw);
	}
	if (changed)
		sh_local_flush();
	sh_sync_publish();
}

static void sh_write_ttbr_guest(unsigned core, int upper, u64 value)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	u64 hw;

	if (upper)
		vc->ttbr1 = value;
	else
		vc->ttbr0 = value;
	if (!(vc->sctlr & 1ULL))
		return;
	hw = sh_hw_ttbr_for(core, (int)upper, value);
	if (upper)
		sh_wr_ttbr1(hw);
	else
		sh_wr_ttbr0(hw);
	sh_sync_publish();
}

static void sh_write_sctlr_guest(unsigned core, u64 value)
{
	struct sh_vcpu *vc = &sh_vcpus[core];
	u64 old = vc->sctlr;
	int was = (old & 1ULL) != 0;
	int now = (value & 1ULL) != 0;

	vc->sctlr = value;
	if (!was && now) {
		sh_wr_tcr(sh_hw_tcr(vc->tcr));
		for (int upper = 0; upper < 2; upper++) {
			u64 ttbr = upper ? vc->ttbr1 : vc->ttbr0;
			u64 hw = sh_hw_ttbr_for(core, upper, ttbr);

			if (upper)
				sh_wr_ttbr1(hw);
			else
				sh_wr_ttbr0(hw);
		}
		sh_sync_publish();
		sh_local_flush();
		sh_wr_sctlr(value);
		__asm__ volatile("isb" ::: "memory");
	} else if (was && !now) {
		sh_wr_sctlr(value);
		__asm__ volatile("isb" ::: "memory");
		sh_deactivate_all(core);
		sh_local_flush();
	} else {
		sh_wr_sctlr(value);
		__asm__ volatile("isb" ::: "memory");
	}
}

/* ---- TLB maintenance ------------------------------------------------ */

static void sh_hw_tlbi_vmalle(int local)
{
	if (local)
		__asm__ volatile("tlbi vmalle1" ::: "memory");
	else
		__asm__ volatile("tlbi vmalle1is" ::: "memory");
}

static void sh_hw_tlbi_aside(int local, u64 operand)
{
	if (local)
		__asm__ volatile("tlbi aside1, %0" :: "r"(operand) : "memory");
	else
		__asm__ volatile("tlbi aside1is, %0" :: "r"(operand) : "memory");
}

static void sh_hw_tlbi_vae(int local, int last, int all_asids, u64 operand)
{
	if (all_asids) {
		if (last) {
			if (local)
				__asm__ volatile("tlbi vaale1, %0"
				    :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vaale1is, %0"
				    :: "r"(operand) : "memory");
		} else {
			if (local)
				__asm__ volatile("tlbi vaae1, %0"
				    :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vaae1is, %0"
				    :: "r"(operand) : "memory");
		}
	} else {
		if (last) {
			if (local)
				__asm__ volatile("tlbi vale1, %0"
				    :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vale1is, %0"
				    :: "r"(operand) : "memory");
		} else {
			if (local)
				__asm__ volatile("tlbi vae1, %0"
				    :: "r"(operand) : "memory");
			else
				__asm__ volatile("tlbi vae1is, %0"
				    :: "r"(operand) : "memory");
		}
	}
}

void gh_shadow_tlbi_va(u64 operand, int last_level, int all_asids,
    int local, unsigned guest_shift)
{
	const u64 va_mask = (1ULL << 44) - 1ULL;
	u64 keep = operand & ~va_mask;
	u64 base = operand & va_mask;
	u32 count = 1;
	u32 i;

	if (all_asids)
		keep &= (1ULL << 48) - 1ULL;	/* keep TTL, drop ASID */
	if (guest_shift == 14 && sh_active) {
		/* Each guest 16 KiB page is four 4 KiB hardware entries. */
		base &= ~3ULL;
		count = 4u;
	}
	for (i = 0; i < count; i++) {
		u64 op = keep | ((base + (u64)i) & va_mask);

		sh_hw_tlbi_vae(local, last_level, all_asids, op);
	}
}

static void sh_tlbi_range(u64 operand, u32 op2, int local)
{
	u64 asid = (operand >> 48) & 0xffffULL;
	u32 tg = (u32)((operand >> 46) & 3u);
	unsigned page_shift = (tg == 1u) ? 12u : (tg == 2u) ? 14u :
	    (tg == 3u) ? 16u : 12u;
	u32 scale = (u32)((operand >> 44) & 3u);
	u32 num = (u32)((operand >> 39) & 0x1fu);
	u64 addr = operand & ((1ULL << 37) - 1ULL);
	u64 base = addr << page_shift;
	unsigned sign_bit = page_shift + 37u - 1u;
	u64 pages = (u64)(num + 1u) << (5u * scale + 1u);
	int last = (op2 == 5u || op2 == 7u);
	int all = (op2 == 3u || op2 == 7u);
	u64 granule;
	u64 i;

	if (sign_bit < 63u && ((base >> sign_bit) & 1ULL))
		base |= ~((1ULL << (sign_bit + 1u)) - 1ULL);

	if (pages > 64u || page_shift > 14u) {
		if (all || asid == 0)
			sh_hw_tlbi_vmalle(local);
		else
			sh_hw_tlbi_aside(local, asid << 48);
		return;
	}
	granule = 1ULL << page_shift;
	for (i = 0; i < pages; i++) {
		u64 va = base + i * granule;
		u64 op = (va >> 12) & ((1ULL << 44) - 1ULL);

		if (!all)
			op |= asid << 48;
		gh_shadow_tlbi_va(op, last, all, local, page_shift);
	}
}

static int sh_handle_tlbi(u32 iss, u64 *regs)
{
	u32 op0 = (iss >> 20) & 3u;
	u32 op1 = (iss >> 14) & 7u;
	u32 crn = (iss >> 10) & 0xfu;
	u32 crm = (iss >> 1) & 0xfu;
	u32 op2 = (iss >> 17) & 7u;
	u32 rt = (iss >> 5) & 0x1fu;
	int is_read = (int)(iss & 1u);
	int local;
	u64 operand;

	if (op0 != 1u || op1 != 0u || (crn != 8u && crn != 9u) ||
	    is_read)
		return 0;
	if (!(crm == 1u || crm == 2u || crm == 3u || crm == 5u ||
	    crm == 6u || crm == 7u))
		return 0;
	local = (crm == 6u || crm == 7u);
	operand = (rt == 31u) ? 0 : regs[rt];

	if (op2 == 0u) {
		sh_hw_tlbi_vmalle(local);
		return 1;
	}
	if (op2 == 2u) {
		sh_hw_tlbi_aside(local, operand);
		return 1;
	}
	if (!(op2 == 1u || op2 == 3u || op2 == 5u || op2 == 7u))
		return 0;
	if (crm == 2u || crm == 5u || crm == 6u) {
		sh_tlbi_range(operand, op2, local);
		return 1;
	}
	{
		unsigned core = gh_core_index();
		u64 tcr = sh_vcpus[core].tcr;
		int upper = (int)((operand >> 43) & 1ULL);
		u32 txsz = 0, shift = 0;
		int epd = 0;
		int last = (op2 == 5u || op2 == 7u);
		int all = (op2 == 3u || op2 == 7u);
		unsigned gs;

		(void)sh_tcr_params(tcr, upper, &txsz, &shift, &epd);
		gs = (shift == 14u) ? 14u : 12u;
		gh_shadow_tlbi_va(operand, last, all, local, gs);
	}
	return 1;
}

/* ---- sysreg trap ---------------------------------------------------- */

static u64 sh_rd_id_reg(u32 crm, u32 op2)
{
	u64 v = 0;

	switch ((crm << 3) | op2) {
	case (0x1u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_0" : "=r"(v));
		break;
	case (0x1u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_1" : "=r"(v));
		break;
	case (0x1u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_2" : "=r"(v));
		break;
	case (0x1u << 3) | 0x3u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_3" : "=r"(v));
		break;
	case (0x1u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_4" : "=r"(v));
		break;
	case (0x1u << 3) | 0x5u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_5" : "=r"(v));
		break;
	case (0x1u << 3) | 0x6u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_6" : "=r"(v));
		break;
	case (0x1u << 3) | 0x7u:
		__asm__ volatile("mrs %0, s3_0_c0_c1_7" : "=r"(v));
		break;
	case (0x2u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_0" : "=r"(v));
		break;
	case (0x2u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_1" : "=r"(v));
		break;
	case (0x2u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_2" : "=r"(v));
		break;
	case (0x2u << 3) | 0x3u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_3" : "=r"(v));
		break;
	case (0x2u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_4" : "=r"(v));
		break;
	case (0x2u << 3) | 0x5u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_5" : "=r"(v));
		break;
	case (0x2u << 3) | 0x6u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_6" : "=r"(v));
		break;
	case (0x2u << 3) | 0x7u:
		__asm__ volatile("mrs %0, s3_0_c0_c2_7" : "=r"(v));
		break;
	case (0x3u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_0" : "=r"(v));
		break;
	case (0x3u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_1" : "=r"(v));
		break;
	case (0x3u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_2" : "=r"(v));
		break;
	case (0x3u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_4" : "=r"(v));
		break;
	case (0x3u << 3) | 0x5u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_5" : "=r"(v));
		break;
	case (0x3u << 3) | 0x6u:
		__asm__ volatile("mrs %0, s3_0_c0_c3_6" : "=r"(v));
		break;
	case (0x4u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_0" : "=r"(v));
		break;
	case (0x4u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_1" : "=r"(v));
		break;
	case (0x4u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_2" : "=r"(v));
		break;
	case (0x4u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_4" : "=r"(v));
		break;
	case (0x4u << 3) | 0x5u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_5" : "=r"(v));
		break;
	case (0x4u << 3) | 0x7u:
		__asm__ volatile("mrs %0, s3_0_c0_c4_7" : "=r"(v));
		break;
	case (0x5u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c5_0" : "=r"(v));
		break;
	case (0x5u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c5_1" : "=r"(v));
		break;
	case (0x5u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c5_2" : "=r"(v));
		break;
	case (0x5u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c5_4" : "=r"(v));
		break;
	case (0x5u << 3) | 0x5u:
		__asm__ volatile("mrs %0, s3_0_c0_c5_5" : "=r"(v));
		break;
	case (0x6u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c6_0" : "=r"(v));
		break;
	case (0x6u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c6_1" : "=r"(v));
		break;
	case (0x6u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c6_2" : "=r"(v));
		break;
	case (0x6u << 3) | 0x3u:
		__asm__ volatile("mrs %0, s3_0_c0_c6_3" : "=r"(v));
		break;
	case (0x7u << 3) | 0x0u:
		__asm__ volatile("mrs %0, s3_0_c0_c7_0" : "=r"(v));
		break;
	case (0x7u << 3) | 0x1u:
		__asm__ volatile("mrs %0, s3_0_c0_c7_1" : "=r"(v));
		break;
	case (0x7u << 3) | 0x2u:
		__asm__ volatile("mrs %0, s3_0_c0_c7_2" : "=r"(v));
		break;
	case (0x7u << 3) | 0x3u:
		__asm__ volatile("mrs %0, s3_0_c0_c7_3" : "=r"(v));
		break;
	case (0x7u << 3) | 0x4u:
		__asm__ volatile("mrs %0, s3_0_c0_c7_4" : "=r"(v));
		break;
	default:
		v = 0;
		break;
	}
	if (crm == 7u && op2 == 0u && ((v >> 20) & 0xfu) == 0u)
		v |= 1ULL << 20;	/* claim 16 KiB stage-1 */
	return v;
}

static int sh_sys_enc(u32 iss, u32 op0, u32 op1, u32 crn, u32 crm, u32 op2)
{
	return ((iss >> 20) & 3u) == op0 &&
	    ((iss >> 14) & 7u) == op1 &&
	    ((iss >> 10) & 0xfu) == crn &&
	    ((iss >> 1) & 0xfu) == crm &&
	    ((iss >> 17) & 7u) == op2;
}

static int sh_handle_passthrough(u32 iss, int is_read, u32 rt, u64 *regs)
{
	u64 v = (rt == 31u) ? 0 : regs[rt];
	int hit = 1;

	if (sh_sys_enc(iss, 3, 0, 10, 2, 0)) {		/* MAIR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, mair_el1" : "=r"(v));
		else
			__asm__ volatile("msr mair_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 10, 3, 0)) {	/* AMAIR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, amair_el1" : "=r"(v));
		else
			__asm__ volatile("msr amair_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 13, 0, 1)) {	/* CONTEXTIDR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, contextidr_el1" : "=r"(v));
		else
			__asm__ volatile("msr contextidr_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 5, 2, 0)) {	/* ESR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, esr_el1" : "=r"(v));
		else
			__asm__ volatile("msr esr_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 6, 0, 0)) {	/* FAR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, far_el1" : "=r"(v));
		else
			__asm__ volatile("msr far_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 5, 1, 0)) {	/* AFSR0_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, afsr0_el1" : "=r"(v));
		else
			__asm__ volatile("msr afsr0_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 5, 1, 1)) {	/* AFSR1_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, afsr1_el1" : "=r"(v));
		else
			__asm__ volatile("msr afsr1_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 1, 0, 2)) {	/* CPACR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, cpacr_el1" : "=r"(v));
		else
			__asm__ volatile("msr cpacr_el1, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 1, 0, 3)) {	/* SCTLR2_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, s3_0_c1_c0_3" : "=r"(v));
		else
			__asm__ volatile("msr s3_0_c1_c0_3, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 2, 0, 3)) {	/* TCR2_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, s3_0_c2_c0_3" : "=r"(v));
		else
			__asm__ volatile("msr s3_0_c2_c0_3, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 10, 2, 2)) {	/* PIRE0_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, s3_0_c10_c2_2" : "=r"(v));
		else
			__asm__ volatile("msr s3_0_c10_c2_2, %0" :: "r"(v));
	} else if (sh_sys_enc(iss, 3, 0, 10, 2, 3)) {	/* PIR_EL1 */
		if (is_read)
			__asm__ volatile("mrs %0, s3_0_c10_c2_3" : "=r"(v));
		else
			__asm__ volatile("msr s3_0_c10_c2_3, %0" :: "r"(v));
	} else {
		hit = 0;
	}
	if (!hit)
		return 0;
	if (!is_read) {
		__asm__ volatile("isb" ::: "memory");
	} else if (rt != 31u) {
		regs[rt] = v;
	}
	return 1;
}

int gh_shadow_sysreg(u64 esr, u64 elr, u64 *regs, u64 *ret_elr)
{
	u32 ec = (u32)(esr >> 26) & 0x3fu;
	u32 iss = (u32)(esr & 0x1ffffffu);
	u32 op0 = (iss >> 20) & 3u;
	u32 op1 = (iss >> 14) & 7u;
	u32 crn = (iss >> 10) & 0xfu;
	u32 op2 = (iss >> 17) & 7u;
	u32 crm = (iss >> 1) & 0xfu;
	u32 rt = (iss >> 5) & 0x1fu;
	int is_read = (int)(iss & 1u);
	unsigned core = gh_core_index();
	struct sh_vcpu *vc;
	int handled = 0;

	if (!sh_active || ec != 0x18u)
		return 0;
	sh_lock_acquire();
	vc = &sh_vcpus[core];

	if (op0 == 1u) {
		/* Trapped TLB maintenance (also nXS forms on cores without XS). */
		if (sh_handle_tlbi(iss, regs)) {
			*ret_elr = elr + 4u;
			handled = 1;
		}
		goto out;
	}
	if (op0 == 3u && op1 == 0u && crn == 0u &&
	    crm >= 1u && crm <= 7u) {
		/* HCR_EL2.TID3 traps every ID register read (ID groups 1..7).
		 * Pass the real values through, forging only the 16K granule
		 * capability in ID_AA64MMFR0_EL1. */
		if (is_read) {
			u64 v = sh_rd_id_reg(crm, op2);

			if (rt != 31u)
				regs[rt] = v;
		}
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	if (sh_sys_enc(iss, 3, 0, 1, 0, 0)) {		/* SCTLR_EL1 */
		if (is_read) {
			if (rt != 31u)
				regs[rt] = vc->sctlr;
		} else {
			u64 v = (rt == 31u) ? 0 : regs[rt];

			sh_write_sctlr_guest(core, v);
		}
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	if (sh_sys_enc(iss, 3, 0, 2, 0, 0)) {		/* TTBR0_EL1 */
		if (is_read) {
			if (rt != 31u)
				regs[rt] = vc->ttbr0;
		} else {
			sh_write_ttbr_guest(core, 0,
			    (rt == 31u) ? 0 : regs[rt]);
		}
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	if (sh_sys_enc(iss, 3, 0, 2, 0, 1)) {		/* TTBR1_EL1 */
		if (is_read) {
			if (rt != 31u)
				regs[rt] = vc->ttbr1;
		} else {
			sh_write_ttbr_guest(core, 1,
			    (rt == 31u) ? 0 : regs[rt]);
		}
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	if (sh_sys_enc(iss, 3, 0, 2, 0, 2)) {		/* TCR_EL1 */
		if (is_read) {
			if (rt != 31u)
				regs[rt] = vc->tcr;
		} else {
			sh_write_tcr_guest(core,
			    (rt == 31u) ? 0 : regs[rt]);
		}
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	if (sh_handle_passthrough(iss, is_read, rt, regs)) {
		*ret_elr = elr + 4u;
		handled = 1;
		goto out;
	}
	/* Keep the generic sysreg handler (PIR/PIRE, GIC SGI) working. */
out:
	sh_lock_release();
	return handled;
}

/* ---- PTE write trap ------------------------------------------------- */

struct sh_snap {
	u64 guest_pa;
	u64 va_base;
	u32 root_idx;
	u8 level;
};

/* Protected by sh_lock: one core snapshots at a time. */
static struct sh_snap sh_snaps[SH_MAX_BINDINGS];

static int sh_snap_bindings(u64 tpa, int *removed)
{
	s32 pidx = sh_page_find(tpa);
	u32 n = 0;
	s32 cur;

	*removed = 0;
	if (pidx < 0)
		return 0;
	cur = sh_pages[pidx].head;
	while (cur >= 0) {
		struct sh_binding *b = &sh_bindings[(u32)cur];
		s32 next = b->next;
		int attached = sh_binding_attached(b);
		struct sh_root *r;

		if (!b->valid || b->root_idx >= SH_MAX_ROOTS ||
		    !(r = &sh_roots[b->root_idx])->valid) {
			sh_binding_remove((u32)cur);
			*removed = 1;
			cur = next;
			continue;
		}
		if (r->active_mask) {
			if (attached) {
				if (n < SH_MAX_BINDINGS) {
					sh_snaps[n].guest_pa = b->guest_pa;
					sh_snaps[n].va_base = b->va_base;
					sh_snaps[n].root_idx = b->root_idx;
					sh_snaps[n].level = b->level;
					n++;
				} else {
					sh_err("too many shadow bindings");
				}
			} else {
				sh_binding_remove((u32)cur);
				*removed = 1;
			}
		} else {
			if (attached) {
				r->dirty = 1;
				r->shadow_ready = 0;
			}
			sh_binding_remove((u32)cur);
			*removed = 1;
		}
		cur = next;
	}
	return (int)n;
}

static int sh_fetch_insn(u64 elr, u32 *insn)
{
	u64 pa;

	if (gh_guest_pa_el1(elr, &pa))
		return -1;
	return sh_guest_read32(pa, insn);
}

static int sh_guest_is_simple_store(u64 elr, u32 srt, u32 sas)
{
	u32 insn;
	u32 rt;
	u32 size;

	if (sh_fetch_insn(elr, &insn))
		return 0;
	if ((insn & 0x3b000000u) != 0x39000000u)
		return 0;
	if (insn & 0x04000000u)		/* V: SIMD/FP, not a GPR store */
		return 0;
	if (insn & 0x00c00000u)		/* opc: only STR (00) is a store */
		return 0;
	rt = insn & 0x1fu;
	if (srt != 31u && rt != srt)
		return 0;
	size = 1u << ((insn >> 30) & 3u);
	if (sas > 3u || size != (1u << sas))
		return 0;
	return 1;
}

/* CAS/CASA/CASL/CASAL (32/64-bit): Rs holds the expected value and receives
 * the loaded old value, Rt is the new value, Rn is the address register. */
static int sh_decode_cas(u32 insn, u32 *rs, u32 *rt, u32 *rn, u32 *size)
{
	u32 sz;

	if ((insn & 0x3fa07c00u) != 0x08a07c00u)
		return 0;
	sz = (insn >> 30) & 3u;
	if (sz < 2u)
		return 0;
	*rs = (insn >> 16) & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*rt = insn & 0x1fu;
	*size = 1u << sz;
	return 1;
}

/* Apply a store of `size` bytes to the guest's table page and mirror every
 * affected 8-byte descriptor into the active shadow roots. */
static int sh_guest_store_updates(u64 tpa, u64 ipa, u64 value, u32 size,
    u32 ns)
{
	u32 off = (u32)(ipa - tpa);
	u32 first = off / 8u;
	u32 last = (off + size - 1u) / 8u;
	u64 old_desc[2] = { 0, 0 };
	u64 mask = (size == 8u) ? ~0ULL :
	    ((1ULL << (size * 8u)) - 1ULL);
	u32 e, i;

	if (last < first || last - first > 1u)
		return -1;
	for (e = first; e <= last; e++) {
		u64 od = 0;

		if (sh_guest_read64(tpa + 8ULL * e, &od))
			return -1;
		old_desc[e - first] = od;
	}
	if (sh_guest_write_bytes(ipa, value & mask, size))
		return -1;
	for (e = first; e <= last; e++) {
		u64 nd = 0;

		if (sh_guest_read64(tpa + 8ULL * e, &nd))
			continue;
		for (i = 0; i < ns; i++) {
			struct sh_binding sb;

			sb.guest_pa = sh_snaps[i].guest_pa;
			sb.va_base = sh_snaps[i].va_base;
			sb.root_idx = sh_snaps[i].root_idx;
			sb.next = -1;
			sb.level = sh_snaps[i].level;
			sb.valid = 1;
			sb.pad[0] = sb.pad[1] = 0;
			if (sh_update_entry(sh_snaps[i].root_idx, &sb, e,
			    nd, old_desc[e - first]))
				sh_err("shadow PTE update failed");
		}
	}
	return 0;
}

void gh_shadow_lse_write(u64 pa, u32 size, const u64 *old_q)
{
	u64 tpa, old_word;
	u32 off, first, last, e, i;
	u32 ns;
	int removed = 0;
	int dirty = 0;

	if (!sh_active || size == 0u || size > 16u || !old_q)
		return;
	tpa = pa & ~(SH_GUEST_PAGE - 1ULL);
	sh_lock_acquire();
	ns = (u32)sh_snap_bindings(tpa, &removed);
	if (removed)
		dirty = 1;
	if (ns == 0)
		goto out;
	off = (u32)(pa - tpa);
	first = off / 8u;
	last = (off + size - 1u) / 8u;
	if (last < first || last - first > 1u)
		goto out;
	for (e = first; e <= last; e++) {
		u64 nd = 0;

		if (sh_guest_read64(tpa + 8ULL * e, &nd))
			continue;
		old_word = old_q[e - first];
		if (nd == old_word)
			continue;
		for (i = 0; i < ns; i++) {
			struct sh_binding sb;

			sb.guest_pa = sh_snaps[i].guest_pa;
			sb.va_base = sh_snaps[i].va_base;
			sb.root_idx = sh_snaps[i].root_idx;
			sb.next = -1;
			sb.level = sh_snaps[i].level;
			sb.valid = 1;
			sb.pad[0] = sb.pad[1] = 0;
			if (sh_update_entry(sh_snaps[i].root_idx, &sb, e,
			    nd, old_word))
				sh_err("shadow PTE update failed");
		}
		dirty = 1;
	}
out:
	if (dirty)
		sh_sync_publish();
	sh_lock_release();
}

static void sh_arm_step(unsigned core, u64 tpa)
{
	u64 spsr, mdcr, mdscr;
	u32 i;

	sh_protect_page(tpa, 0);
	sh_clean_guest_range(tpa, SH_GUEST_PAGE);
	__asm__ volatile("dsb ish" ::: "memory");
	for (i = 0; i < 2048u; i++)
		sh_step_old[core][i] = *(volatile u64 *)(tpa + 8ULL * i);
	sh_step_pa[core] = tpa;
	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	__asm__ volatile("mrs %0, mdcr_el2" : "=r"(mdcr));
	__asm__ volatile("mrs %0, mdscr_el1" : "=r"(mdscr));
	sh_step_mdcr[core] = mdcr;
	sh_step_mdscr[core] = mdscr;
	sh_step_ss[core] = (u8)((spsr >> 21) & 1ULL);
	/* Software step is not masked by PSTATE.D; leave DAIF untouched so a
	 * guest exception in the step window cannot capture a modified D. */
	spsr |= (1ULL << 21);
	/* Software step needs both MDSCR_EL1.SS and PSTATE.SS. */
	__asm__ volatile("msr mdscr_el1, %0" :: "r"(mdscr | 1ULL));
	__asm__ volatile("msr spsr_el2, %0" :: "r"(spsr) : "memory");
	__asm__ volatile("msr mdcr_el2, %0" :: "r"(mdcr | (1ULL << 8)));
	__asm__ volatile("isb" ::: "memory");
}

/*
 * Resolve the faulting guest IPA.  HPFAR_EL2 is undefined for plain
 * permission faults on real hardware, so walk the guest's stage-1 tables
 * with AT S1E1R in that case (see lib.c's gh_fault_ipa).
 */
static u64 sh_fault_ipa(u64 esr, u64 far, u64 hpfar)
{
	u64 saved, par;

	if ((esr & 0x3c) != 0x0c || (esr & (1u << 7)))
		return ((hpfar & 0xfffffffff0ULL) << 8) | (far & 0xfffULL);
	__asm__ volatile("mrs %0, par_el1" : "=r"(saved));
	__asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1"
	    : "=r"(par) : "r"(far));
	__asm__ volatile("msr par_el1, %0" :: "r"(saved));
	if (par & 1)
		return ~0ULL;
	return (par & 0x0000fffffffff000ULL) | (far & 0xfffULL);
}

int gh_shadow_dabt(u64 esr, u64 far, u64 hpfar, u64 elr, u64 *regs,
    u64 *ret_elr)
{
	u32 ec = (u32)(esr >> 26) & 0x3fu;
	u32 iss = (u32)(esr & 0x1ffffffu);
	u64 ipa = sh_fault_ipa(esr, far, hpfar);
	u64 tpa;
	u32 ns;
	int removed = 0;
	int handled = 0;

	if (!sh_active || ec != 0x24u || !sh_xnu_core[gh_core_index()])
		return 0;
	if (!((iss >> 6) & 1u))		/* not a write */
		return 0;
	if (ipa == ~0ULL)
		return 0;
	tpa = ipa & ~(SH_GUEST_PAGE - 1ULL);
	sh_lock_acquire();

	ns = (u32)sh_snap_bindings(tpa, &removed);
	if (ns == 0) {
		/* A stale read-only table, or a page reclaim left read-only.
		 * Let the guest retry the store natively. */
		int w = 0, x = 0;

		if (removed) {
			sh_protect_page(tpa, 0);
			*ret_elr = elr;
			handled = 1;
		} else if (sh_in_guest_ram(tpa, SH_GUEST_PAGE) &&
		    gh_stage2_xnu_page_state(ipa & ~0xfffULL, &w, &x) == 0 &&
		    !w && !x) {
			sh_protect_page(tpa, 0);
			*ret_elr = elr;
			handled = 1;
		}
		goto out;
	}

	{
		u32 sas = (iss >> 22) & 3u;
		u32 srt = (iss >> 16) & 0x1fu;
		u64 size = 1ULL << sas;
		u64 value = (srt == 31u) ? 0 : regs[srt];
		u32 insn, crs = 0, crt = 0, crn = 0, csize = 0;

		if (!sh_fetch_insn(elr, &insn) &&
		    sh_decode_cas(insn, &crs, &crt, &crn, &csize) &&
		    !(ipa & ((u64)csize - 1ULL))) {
			u64 old = 0;
			int ok;

			(void)crn;
			if (csize == 8u)
				ok = sh_guest_read64(ipa, &old) == 0;
			else {
				u32 o32 = 0;

				ok = sh_guest_read32(ipa, &o32) == 0;
				old = o32;
			}
			if (ok) {
				u64 expv = (crs == 31u) ? 0 : regs[crs];
				u64 newv = (crt == 31u) ? 0 : regs[crt];

				if (csize == 4u) {
					expv &= 0xffffffffULL;
					newv &= 0xffffffffULL;
				}
				if (old == expv &&
				    sh_guest_store_updates(tpa, ipa, newv,
					csize, ns) != 0)
					ok = 0;
				if (ok) {
					if (crs != 31u)
						regs[crs] = old;
					/* The guest store/atomic would clear its
					 * local exclusive monitor. */
					__asm__ volatile("clrex" ::: "memory");
					*ret_elr = elr + 4u;
					handled = 1;
					goto out;
				}
			}
		}
		if (!(iss & (1u << 24)) || sas > 3u ||
		    !sh_guest_is_simple_store(elr, srt, sas)) {
			sh_arm_step(gh_core_index(), tpa);
			*ret_elr = elr;
			handled = 1;
			goto out;
		}
		if (sh_guest_store_updates(tpa, ipa, value, (u32)size,
		    ns) != 0) {
			sh_arm_step(gh_core_index(), tpa);
			*ret_elr = elr;
			handled = 1;
			goto out;
		}
		__asm__ volatile("clrex" ::: "memory");
		*ret_elr = elr + 4u;
		handled = 1;
	}
out:
	if (handled)
		sh_sync_publish();
	sh_lock_release();
	return handled;
}

int gh_shadow_step_done(void)
{
	unsigned core = gh_core_index();
	u64 tpa = sh_step_pa[core];
	u64 spsr;
	u32 ns;
	int removed = 0;
	int handled = 0;

	if (!sh_active || !tpa || !sh_xnu_core[core])
		return 0;
	sh_lock_acquire();
	sh_step_pa[core] = 0;
	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	spsr &= ~(1ULL << 21);
	if (sh_step_ss[core])
		spsr |= (1ULL << 21);
	__asm__ volatile("msr spsr_el2, %0" :: "r"(spsr) : "memory");
	__asm__ volatile("msr mdscr_el1, %0" :: "r"(sh_step_mdscr[core]));
	__asm__ volatile("msr mdcr_el2, %0" :: "r"(sh_step_mdcr[core]));
	__asm__ volatile("isb" ::: "memory");

	ns = (u32)sh_snap_bindings(tpa, &removed);
	if (ns) {
		sh_clean_guest_range(tpa, SH_GUEST_PAGE);
		__asm__ volatile("dsb ish" ::: "memory");
	}
	for (u32 i = 0; i < ns; i++) {
		struct sh_binding sb;
		u32 e;

		sb.guest_pa = sh_snaps[i].guest_pa;
		sb.va_base = sh_snaps[i].va_base;
		sb.root_idx = sh_snaps[i].root_idx;
		sb.next = -1;
		sb.level = sh_snaps[i].level;
		sb.valid = 1;
		sb.pad[0] = sb.pad[1] = 0;
		for (e = 0; e < 2048u; e++) {
			u64 d = *(volatile u64 *)(tpa + 8ULL * e);

			(void)sh_update_entry(sh_snaps[i].root_idx, &sb,
			    e, d, sh_step_old[core][e]);
		}
	}
	if (ns)
		sh_protect_page(tpa, 1);
	sh_sync_publish();
	sh_lock_release();
	handled = 1;
	return handled;
}

/* ---- vCPU state and initialisation --------------------------------- */

void gh_shadow_vcpu_save(unsigned core, struct gh_vcpu_ctx *c)
{
	struct sh_vcpu *vc;

	if (!sh_active || core >= GH_MAX_CPUS)
		return;
	sh_lock_acquire();
	vc = &sh_vcpus[core];
	c->ttbr0 = vc->ttbr0;
	c->ttbr1 = vc->ttbr1;
	c->tcr = vc->tcr;
	c->sctlr = vc->sctlr;
	sh_deactivate_all(core);
	vc->inited = 0;
	sh_xnu_core[core] = 0;
	sh_lock_release();
}

void gh_shadow_vcpu_load(unsigned core, struct gh_vcpu_ctx *c)
{
	struct sh_vcpu *vc;
	u64 sctlr;

	if (!sh_active || core >= GH_MAX_CPUS)
		return;
	sh_lock_acquire();
	vc = &sh_vcpus[core];
	vc->ttbr0 = c->ttbr0;
	vc->ttbr1 = c->ttbr1;
	vc->tcr = c->tcr;
	vc->sctlr = c->sctlr;
	vc->root_idx[0] = vc->root_idx[1] = -1;
	vc->inited = 1;
	sh_xnu_core[core] = 1;
	sctlr = vc->sctlr;

	/* Park with translation off while TCR/TTBR are rewritten. */
	sh_wr_sctlr(sctlr & ~1ULL);
	__asm__ volatile("isb" ::: "memory");
	sh_wr_tcr(sh_hw_tcr(vc->tcr));
	if (sctlr & 1ULL) {
		for (int upper = 0; upper < 2; upper++) {
			u64 ttbr = upper ? vc->ttbr1 : vc->ttbr0;
			u64 hw = sh_hw_ttbr_for(core, upper, ttbr);

			if (upper)
				sh_wr_ttbr1(hw);
			else
				sh_wr_ttbr0(hw);
		}
		sh_sync_publish();
		sh_local_flush();
		sh_wr_sctlr(sctlr);
	} else {
		sh_wr_ttbr0(vc->ttbr0);
		sh_wr_ttbr1(vc->ttbr1);
		sh_wr_sctlr(sctlr);
	}
	__asm__ volatile("isb" ::: "memory");
	sh_lock_release();
}

int gh_shadow_active(void)
{
	return sh_active;
}

u64 gh_shadow_hcr_bits(void)
{
	return sh_active ? GH_HCR_SHADOW : 0;
}

void gh_shadow_boot_xnu(void)
{
	unsigned core = gh_core_index();
	struct sh_vcpu *vc;
	u64 hcr, sctlr, tcr, ttbr0, ttbr1;

	if (!sh_active)
		return;
	sh_lock_acquire();
	if (core < GH_MAX_CPUS) {
		vc = &sh_vcpus[core];
		__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
		__asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
		__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
		__asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
		vc->sctlr = sctlr;
		vc->tcr = tcr;
		vc->ttbr0 = ttbr0;
		vc->ttbr1 = ttbr1;
		vc->root_idx[0] = vc->root_idx[1] = -1;
		vc->inited = 1;
		vc->enabled = 1;
		sh_xnu_core[core] = 1;
	}
	__asm__ volatile("mrs %0, hcr_el2" : "=r"(hcr));
	hcr |= GH_HCR_SHADOW;
	__asm__ volatile("msr hcr_el2, %0\nisb" :: "r"(hcr) : "memory");
	sh_lock_release();
}

void gh_shadow_init(void)
{
	u64 mmfr0 = 0;
	u32 tg16;
	u64 bin;

	if (sh_active)
		return;
	__asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
	tg16 = (u32)((mmfr0 >> 20) & 0xfu);

	if (gh_shadow_request == GH_SHADOW_OFF) {
		gh_log("shadow          : off (config)\n");
		return;
	}
	if (gh_shadow_request == GH_SHADOW_FORCE) {
		sh_active = 1;
		gh_log("shadow          : forced on (testing)\n");
	} else if (tg16 == 0u) {
		sh_active = 1;
		gh_log("shadow          : enabled (4K-only core)\n");
	} else {
		gh_log("shadow          : off (hardware walks 16K)\n");
		return;
	}

	sh_lock = 0;
	sh_flush_n = 0;
	sh_bind_free_top = 0;
	sh_free_top = 0;
	sh_pool_used = 0;
	sh_clock = 0;
	sh_err_logs = 0;
	sh_pool_warned = 0;
	for (u32 i = 0; i < SH_MAX_ROOTS; i++) {
		sh_roots[i] = (struct sh_root){ 0 };
	}
	for (u32 i = 0; i < SH_HASH_SLOTS; i++) {
		sh_pages[i].pa = 0;
		sh_pages[i].head = -1;
	}
	for (u32 i = 0; i < SH_MAX_BINDINGS; i++) {
		sh_bindings[i] = (struct sh_binding){ 0 };
		sh_bind_free_stack[i] = i;
	}
	sh_bind_free_top = SH_MAX_BINDINGS;
	for (u32 i = 0; i < SH_MAX_BINDINGS / 2u; i++) {
		u32 j = SH_MAX_BINDINGS - 1u - i;
		u32 t = sh_bind_free_stack[i];

		sh_bind_free_stack[i] = sh_bind_free_stack[j];
		sh_bind_free_stack[j] = t;
	}
	for (u32 i = 0; i < GH_MAX_CPUS; i++) {
		sh_vcpus[i] = (struct sh_vcpu){ 0 };
		sh_xnu_core[i] = 0;
		sh_vcpus[i].root_idx[0] = -1;
		sh_vcpus[i].root_idx[1] = -1;
		sh_step_pa[i] = 0;
		sh_step_mdcr[i] = 0;
		sh_step_mdscr[i] = 0;
		sh_step_ss[i] = 0;
		sh_lock_daif[i] = 0;
	}
	gh_loghex("shadow pool     : ", (u64)sh_pool);
	gh_loghex("shadow pool end : ",
	    (u64)sh_pool + sizeof(sh_pool));
	(void)bin;
}
