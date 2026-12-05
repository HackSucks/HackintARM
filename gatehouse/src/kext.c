// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/kext.c - Gatehouse-time kext injection.
 *
 * XNU's kernel collection (MH_FILESET) is already resolved and, under
 * Gatehouse, runs at slide 0.  A kext cannot be dropped onto the Data volume
 * and loaded later: it would be rejected as unsigned, and loading it would
 * need a live kxld.  The OpenCore model is to do at boot what iBoot did at
 * build time -- append the kext to the collection and describe it in the
 * collection's own metadata -- and this file implements exactly that:
 *
 *   1. each kext is page-aligned after the collection's last segment and its
 *      Mach-O load commands are slid to the new address;
 *   2. its chained rebases, which are in DYLD_CHAINED_PTR_ARM64E_KERNEL form
 *      (pointer_format 7, target relative to the image base), are re-encoded
 *      as the kernel-cache form the collection uses (pointer_format 8, target
 *      relative to the collection base) and re-indexed into one
 *      starts_in_segment blob covering the whole appended region;
 *   3. a top-level LC_SEGMENT_64 named __MOSCOW101 covers that region, so
 *      XNU's kernel_collection_adjust_mh_addrs() grows segHIGHESTKC to
 *      include it and arm_vm_physmap_init() maps it;
 *   4. an LC_FILESET_ENTRY per kext publishes the slice, and
 *   5. one dictionary is appended to __PRELINK_INFO so OSKext creates (and
 *      loadKernelExternalComponents starts) a kernel external component.
 *
 * The caller has already copied the collection into a buffer with room for
 * the appended region; this file edits that buffer in place.
 */
#include "gh.h"

/* Mach-O. */
#define MH_MAGIC_64              0xfeedfacf
#define MH_KEXT_BUNDLE           11
#define MH_DYLIB_IN_CACHE        0x80000000u

#define LC_SEGMENT_64            0x19
#define LC_SYMTAB                0x02
#define LC_DYSYMTAB              0x0b
#define LC_TWOLEVEL_HINTS        0x16
#define LC_CODE_SIGNATURE        0x1d
#define LC_SEGMENT_SPLIT_INFO    0x1e
#define LC_FUNCTION_STARTS       0x26
#define LC_DATA_IN_CODE          0x29
#define LC_DYLIB_CODE_SIGN_DRS   0x2b
#define LC_LINKER_OPTIMIZATION_HINT 0x2e
#define LC_DYLD_INFO             0x22
#define LC_DYLD_INFO_ONLY        0x80000022
#define LC_DYLD_EXPORTS_TRIE     0x80000033
#define LC_DYLD_CHAINED_FIXUPS   0x80000034
#define LC_FILESET_ENTRY         0x80000035

/* dyld chained-fixups.  Format 7 (ARM64E_KERNEL) is what the linker emits for
 * a standalone kext; format 8 is what the kernel collection uses. */
#define DCF_PTR_ARM64E_KERNEL    7
#define DCF_PTR_64_KERNEL_CACHE  8
#define DCF_START_NONE           0xffff
#define DCF_START_MULTI          0x8000

/* Limits.  The collection has seven top-level segments and five free start
 * slots; a kext at a time is what the header budget allows, and the region is
 * capped so the page-index array can live in .bss. */
#define KEXT_MAX                 8
#define KEXT_MAX_SEGS            16
#define KEXT_MAX_PAGES           4096

/* sizeof(kmod_info_t) is 196; round up.  start/stop are at +180/+188. */
#define GH_KMOD_INFO_SIZE        200
/* arm64e type discriminator for kern_return_t (kmod_info_t *, void *). */
#define GH_KMOD_FN_DISC          0xe4fe

/* One kext under injection. */
struct kext_seg {
	u64 vmaddr;
	u64 vmsize;
	u64 fileoff;
	u64 filesize;
};

struct kext_info {
	const u8 *data;
	u64 size;
	u64 link_base;
	u64 aligned;              /* image size, page aligned               */
	u64 file_off;             /* offset of the kext in the collection    */
	u64 vm_base;              /* its virtual address in the collection   */
	u64 kmod_off;             /* kmod_info offset from link_base         */
	u64 kmod_va;              /* kmod_info address in the collection     */
	char ident[65];           /* CFBundleIdentifier                      */
	char exec[65];            /* CFBundleExecutable                      */
	u32 nsegs;
	struct kext_seg seg[KEXT_MAX_SEGS];
};

/* page_start[] for the single appended-region fixup blob. */
static u16 g_page_start[KEXT_MAX_PAGES];

/* Scratch for gh_kext_inject(): kept off the UEFI stack, which is small. */
static struct kext_info g_kext[KEXT_MAX];
static char g_entries[8192];

/* ------------------------------------------------------------------ */
/* little-endian access (the file is not necessarily naturally aligned) */

static u16 ld16(const u8 *p)
{
	return (u16)(p[0] | ((u16)p[1] << 8));
}

static u32 ld32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) |
	    ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u64 ld64(const u8 *p)
{
	u64 v = 0;
	int i;

	for (i = 7; i >= 0; i--) {
		v = (v << 8) | p[i];
	}
	return v;
}

static void st16(u8 *p, u16 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
}

static void st32(u8 *p, u32 v)
{
	p[0] = (u8)v;
	p[1] = (u8)(v >> 8);
	p[2] = (u8)(v >> 16);
	p[3] = (u8)(v >> 24);
}

static void st64(u8 *p, u64 v)
{
	int i;

	for (i = 0; i < 8; i++) {
		p[i] = (u8)(v >> (8 * i));
	}
}

static u64 align_up(u64 x, u64 a)
{
	return (x + a - 1) & ~(a - 1);
}

/* Overlap-correct copy (gh_memcpy is memcpy, not memmove). */
static void move_bytes(u8 *dst, const u8 *src, u64 n)
{
	u64 i;

	if (dst <= src) {
		for (i = 0; i < n; i++) {
			dst[i] = src[i];
		}
	} else {
		for (i = n; i > 0; i--) {
			dst[i - 1] = src[i - 1];
		}
	}
}

/* ------------------------------------------------------------------ */
/* tiny string builder for the prelink dictionary entry */

struct sbuf {
	char *b;
	u64 n;
	u64 cap;
};

static void sb_ch(struct sbuf *s, char c)
{
	if (s->n + 1 < s->cap) {
		s->b[s->n++] = c;
	}
}

static void sb_str(struct sbuf *s, const char *str)
{
	while (*str) {
		sb_ch(s, *str++);
	}
}

static void sb_u64(struct sbuf *s, u64 v)
{
	char t[24];
	int k = 0;

	if (v == 0) {
		sb_ch(s, '0');
		return;
	}
	while (v) {
		t[k++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (k) {
		sb_ch(s, t[--k]);
	}
}

/* xnu's plist parser wants the signed 64-bit value; kernel addresses above
 * 2^63 are written as their negative two's-complement. */
static void sb_i64(struct sbuf *s, u64 v)
{
	i64 sv = (i64)v;

	if (sv < 0) {
		sb_ch(s, '-');
		sb_u64(s, 0 - (u64)sv);
	} else {
		sb_u64(s, (u64)sv);
	}
}

/* ------------------------------------------------------------------ */
/* Mach-O walking */

static const u8 *cmd_find(const u8 *base, u64 size, u32 cmd)
{
	u32 n, i;
	const u8 *p;

	if (size < 32) {
		return 0;
	}
	n = ld32(base + 16);
	p = base + 32;
	for (i = 0; i < n; i++) {
		u32 c, cs;

		if ((u64)(p - base) + 8 > size) {
			return 0;
		}
		c = ld32(p);
		cs = ld32(p + 4);
		if (cs < 8 || (u64)(p - base) + cs > size) {
			return 0;
		}
		if (c == cmd) {
			return p;
		}
		p += cs;
	}
	return 0;
}

static int seg_name_eq(const u8 *p, const char *name)
{
	int i;

	for (i = 0; i < 16; i++) {
		char a = (char)p[i];
		char b = name[i];

		if (a != b) {
			return 0;
		}
		if (a == 0) {
			return 1;
		}
	}
	return 1;
}

/* Find a top-level segment command by name. */
static const u8 *seg_find(const u8 *base, u64 size, const char *name)
{
	u32 n, i;
	const u8 *p;

	if (size < 32) {
		return 0;
	}
	n = ld32(base + 16);
	p = base + 32;
	for (i = 0; i < n; i++) {
		u32 c, cs;

		if ((u64)(p - base) + 8 > size) {
			return 0;
		}
		c = ld32(p);
		cs = ld32(p + 4);
		if (cs < 8 || (u64)(p - base) + cs > size) {
			return 0;
		}
		if (c == LC_SEGMENT_64 && cs >= 72 && seg_name_eq(p + 8, name)) {
			return p;
		}
		p += cs;
	}
	return 0;
}

/* Find the file offset of the fileset slice with the given entry id. */
static u64 fileset_slice_off(const u8 *b, u64 hdr_off, const char *id)
{
	u32 n = ld32(b + hdr_off + 16);
	const u8 *p = b + hdr_off + 32;
	u32 i;

	for (i = 0; i < n; i++) {
		u32 c = ld32(p), cs = ld32(p + 4);

		if (cs < 8) {
			return ~0ULL;
		}
		if (c == LC_FILESET_ENTRY) {
			u32 eoff = ld32(p + 24);
			const u8 *q = p + eoff;
			const char *w = id;

			while (*w && *q == (u8)*w) {
				q++;
				w++;
			}
			if (*w == 0 && *q == 0) {
				return ld64(p + 16);
			}
		}
		p += cs;
	}
	return ~0ULL;
}

/* Extend a named segment's vmsize so vmaddr + vmsize reaches end_va. */
static int seg_extend_to(u8 *img, u64 hdr_off, const char *name, u64 end_va)
{
	u32 n = ld32(img + hdr_off + 16);
	u8 *p = img + hdr_off + 32;
	u32 i;

	for (i = 0; i < n; i++) {
		u32 c = ld32(p), cs = ld32(p + 4);

		if (cs < 8) {
			return -1;
		}
		if (c == LC_SEGMENT_64 && cs >= 72 &&
		    seg_name_eq(p + 8, name)) {
			u64 vm = ld64(p + 24);

			if (end_va > vm) {
				st64(p + 32, end_va - vm);
			}
			return 0;
		}
		p += cs;
	}
	return -1;
}

/* n_value of a symbol in the kext's LC_SYMTAB, or ~0. */
static u64 sym_value(const u8 *b, u64 size, const char *want)
{
	const u8 *st = cmd_find(b, size, LC_SYMTAB);
	u32 symoff, nsyms, stroff, strsize;
	u32 i;

	if (!st) {
		return ~0ULL;
	}
	symoff = ld32(st + 8);
	nsyms = ld32(st + 12);
	stroff = ld32(st + 16);
	strsize = ld32(st + 20);
	if ((u64)symoff + (u64)nsyms * 16 > size ||
	    (u64)stroff + strsize > size) {
		return ~0ULL;
	}
	for (i = 0; i < nsyms; i++) {
		const u8 *e = b + symoff + (u64)i * 16;
		u32 strx = ld32(e);
		u64 v = ld64(e + 8);
		const char *s;
		u32 k;

		if (strx >= strsize) {
			continue;
		}
		s = (const char *)(b + stroff + strx);
		for (k = 0; want[k]; k++) {
			if (s[k] != want[k]) {
				break;
			}
		}
		if (want[k] == 0 && s[k] == 0) {
			return v;
		}
	}
	return ~0ULL;
}

/* ------------------------------------------------------------------ */
/* parse one kext */

/*
 * A kext injected here can be placed at any address, but only if it is
 * position independent.  Direct B/BL to a symbol outside the kext is
 * PC-relative and would jump delta_va past the target once the kext is
 * moved, so reject it with a clear message instead of calling into the
 * middle of the kernel.  Calls through a pointer (materialised with
 * movz/movk and stored in local data) stay correct at any address.
 */
static int kext_check_pic(const struct kext_info *k)
{
	u32 ncmds = ld32(k->data + 16);
	const u8 *p = k->data + 32;
	u32 i;

	for (i = 0; i < ncmds; i++) {
		u32 c = ld32(p);
		u32 cs = ld32(p + 4);
		u32 nsects, j;

		if (cs < 8 || (u64)(p - k->data) + cs > k->size) {
			return -1;
		}
		if (c != LC_SEGMENT_64 || cs < 72) {
			p += cs;
			continue;
		}
		nsects = ld32(p + 64);
		for (j = 0; j < nsects; j++) {
			const u8 *q = p + 72 + (u64)j * 80;
			u32 flags, off;
			u64 addr, size, m;

			if ((u64)(q - k->data) + 80 > k->size) {
				return -1;
			}
			flags = ld32(q + 64);
			if (!(flags & 0x80000400)) {
				continue;
			}
			addr = ld64(q + 32);
			size = ld64(q + 40);
			off = ld32(q + 48);
			if ((u64)off + size > k->size) {
				return -1;
			}
			for (m = 0; m + 4 <= size; m += 4) {
				u32 w = ld32(k->data + off + m);
				u32 op = (w >> 26) & 0x3f;
				i64 imm;
				u64 tgt;
				u32 s;
				int inside = 0;

				if (op != 0x05 && op != 0x25) {
					continue;
				}
				imm = (i64)(w & 0x3ffffff);
				if (imm & 0x2000000) {
					imm -= 0x4000000;
				}
				tgt = addr + m + (u64)(imm * 4);
				for (s = 0; s < k->nsegs; s++) {
					if (tgt >= k->seg[s].vmaddr &&
					    tgt < k->seg[s].vmaddr + k->seg[s].vmsize) {
						inside = 1;
						break;
					}
				}
				if (!inside) {
					gh_loghex("kext: external branch at ", addr + m);
					gh_loghex("kext: branch target    ", tgt);
					gh_log("kext: not position independent; "
					    "call through a pointer\n");
					return -1;
				}
			}
		}
		p += cs;
	}
	return 0;
}

static int parse_kext(const u8 *b, u64 size, struct kext_info *k)
{
	u32 ncmds, i;
	const u8 *p;
	u64 sym;
	u64 top;
	int have_base = 0;

	if (size < 32 || ld32(b) != MH_MAGIC_64 || ld32(b + 12) != MH_KEXT_BUNDLE) {
		gh_log("kext: not an arm64 MH_KEXT_BUNDLE\n");
		return -1;
	}
	k->data = b;
	k->size = size;
	ncmds = ld32(b + 16);
	p = b + 32;
	for (i = 0; i < ncmds; i++) {
		u32 c, cs;

		if ((u64)(p - b) + 8 > size) {
			return -1;
		}
		c = ld32(p);
		cs = ld32(p + 4);
		if (cs < 8 || (u64)(p - b) + cs > size) {
			return -1;
		}
		if (c == LC_SEGMENT_64 && cs >= 72 && k->nsegs < KEXT_MAX_SEGS) {
			struct kext_seg *s = &k->seg[k->nsegs];

			s->vmaddr = ld64(p + 24);
			s->vmsize = ld64(p + 32);
			s->fileoff = ld64(p + 40);
			s->filesize = ld64(p + 48);
			if (!have_base && s->fileoff == 0 && s->vmsize) {
				k->link_base = s->vmaddr;
				have_base = 1;
			}
			k->nsegs++;
		}
		p += cs;
	}
	if (!have_base || k->nsegs == 0) {
		gh_log("kext: no segments\n");
		return -1;
	}

	sym = sym_value(b, size, "_kmod_info");
	if (sym == ~0ULL || sym < k->link_base) {
		gh_log("kext: no _kmod_info symbol\n");
		return -1;
	}
	k->kmod_off = sym - k->link_base;

	sym = sym_value(b, size, "_gh_bundle_id");
	if (sym != ~0ULL && sym >= k->link_base) {
		u64 off = sym - k->link_base;
		u32 n = 0;

		while (off + n < size && b[off + n] && n < 64) {
			k->ident[n] = (char)b[off + n];
			n++;
		}
		k->ident[n] = 0;
	}
	if (k->ident[0] == 0) {
		gh_log("kext: no bundle id\n");
		return -1;
	}

	sym = sym_value(b, size, "_gh_executable_name");
	if (sym != ~0ULL && sym >= k->link_base) {
		u64 off = sym - k->link_base;
		u32 n = 0;

		while (off + n < size && b[off + n] && n < 64) {
			k->exec[n] = (char)b[off + n];
			n++;
		}
		k->exec[n] = 0;
	}
	if (k->exec[0] == 0) {
		/* default: the substring after the last '.', which is how
		 * com.apple.kec.* names its executable. */
		const char *dot = 0;
		const char *s;

		for (s = k->ident; *s; s++) {
			if (*s == '.') {
				dot = s;
			}
		}
		s = dot ? dot + 1 : k->ident;
		gh_strlen(s);
		{
			u32 n = 0;

			while (s[n] && n < 64) {
				k->exec[n] = s[n];
				n++;
			}
			k->exec[n] = 0;
		}
	}

	top = size;
	for (i = 0; i < k->nsegs; i++) {
		u64 t = k->seg[i].vmaddr + k->seg[i].vmsize;

		if (t > k->link_base && t - k->link_base > top) {
			top = t - k->link_base;
		}
	}
	k->aligned = align_up(top, GH_PAGE);
	if (k->aligned == 0) {
		return -1;
	}
	if (kext_check_pic(k) != 0) {
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* re-encode one kext's chained rebases into the region page index */

static u32 page_count_for(u64 total)
{
	return (u32)(total / GH_PAGE);
}

/* Insert a rebase pointer for `off` (region-relative) into the per-page chain.
 * XNU supports only one chain per page, so an arriving pointer that shares a
 * page with an existing chain is spliced into it in address order. */
static void index_fixup(u8 *region, u32 page, u32 off, u64 val)
{
	u8 *pb = region + (u64)page * GH_PAGE;
	u16 first = g_page_start[page];
	u32 next;

	if (first == DCF_START_NONE) {
		g_page_start[page] = (u16)off;
		next = 0;
	} else if (off < first) {
		next = (u32)(first - off) / 4;
		g_page_start[page] = (u16)off;
	} else {
		u32 cur = first;
		u64 cv = ld64(pb + cur);
		u32 curnext = (u32)((cv >> 51) & 0xfff);
		u32 delta;

		while (curnext != 0 && cur + curnext * 4 < off) {
			cur += curnext * 4;
			cv = ld64(pb + cur);
			curnext = (u32)((cv >> 51) & 0xfff);
		}
		delta = (off - cur) / 4;
		next = (curnext >= delta) ? (curnext - delta) : 0;
		cv = (cv & ~(0xfffULL << 51)) | ((u64)delta << 51);
		st64(pb + cur, cv);
	}

	st64(pb + off, (val & ~(0xfffULL << 51)) | ((u64)next << 51));
}

static int convert_kext_fixups(u8 *region, u64 region_start, u64 total,
    struct kext_info *k)
{
	const u8 *cf = cmd_find(k->data, k->size, LC_DYLD_CHAINED_FIXUPS);
	u32 dataoff, datasize;
	u32 starts_off, imports_count;
	const u8 *hdr, *starts;
	u32 seg_count, si;

	if (!cf) {
		gh_log("kext: no chained fixups (cannot rebase)\n");
		return -1;
	}
	dataoff = ld32(cf + 8);
	datasize = ld32(cf + 12);
	if ((u64)dataoff + 28 > k->size) {
		return -1;
	}
	hdr = k->data + dataoff;
	(void)datasize;
	if (ld32(hdr) != 0) {
		gh_loghex("kext: fixups version ", ld32(hdr));
		return -1;
	}
	starts_off = ld32(hdr + 4);
	imports_count = ld32(hdr + 16);
	if (imports_count != 0) {
		gh_log("kext: chained imports unsupported\n");
		return -1;
	}
	if ((u64)dataoff + starts_off + 4 > k->size) {
		return -1;
	}
	starts = hdr + starts_off;
	seg_count = ld32(starts);
	if (seg_count != k->nsegs) {
		gh_loghex("kext: fixup segs ", seg_count);
		gh_loghex("kext: mach segs  ", k->nsegs);
		return -1;
	}

	for (si = 0; si < seg_count; si++) {
		u32 so = ld32(starts + 4 + 4 * si);
		const u8 *sd;
		u16 ps, pf;
		u32 pc, page;
		u64 seg_off;

		if (so == 0) {
			continue;
		}
		if ((u64)dataoff + starts_off + so + 22 > k->size) {
			return -1;
		}
		sd = starts + so;
		ps = ld16(sd + 4);
		pf = ld16(sd + 6);
		seg_off = ld64(sd + 8);
		pc = ld16(sd + 20);
		if (pf != DCF_PTR_ARM64E_KERNEL) {
			gh_loghex("kext: fixup pointer format ", pf);
			return -1;
		}
		if (ps == 0) {
			return -1;
		}
		/* segment_offset is the segment's offset from the kext base,
		 * which for a 1:1 kext is its file offset. */
		for (page = 0; page < pc; page++) {
			u16 po = ld16(sd + 22 + 2 * page);
			u64 loc;

			if (po == DCF_START_NONE) {
				continue;
			}
			if (po & DCF_START_MULTI) {
				gh_log("kext: multi-start page unsupported\n");
				return -1;
			}
			loc = seg_off + (u64)page * ps + po;
			for (;;) {
				u64 v, target8, base;
				u32 next7, auth, key, div, ad, high8;
				u64 region_off, roff_in;
				u32 rpage;

				if (loc + 8 > k->size) {
					gh_log("kext: fixup past EOF\n");
					return -1;
				}
				v = ld64(k->data + loc);
				auth = (u32)((v >> 63) & 1);
				high8 = 0;
				div = 0;
				ad = 0;
				key = 0;
				if (auth) {
					target8 = v & 0xffffffffULL;
					div = (u32)((v >> 32) & 0xffff);
					ad = (u32)((v >> 48) & 1);
					key = (u32)((v >> 49) & 3);
					next7 = (u32)((v >> 51) & 0x7ff);
				} else {
					target8 = v & ((1ULL << 43) - 1);
					high8 = (u32)((v >> 43) & 0xff);
					next7 = (u32)((v >> 51) & 0x7ff);
				}
				if (high8 != 0) {
					gh_log("kext: high8 rebase unsupported\n");
					return -1;
				}
				/*
				 * kmod_info.start/stop are authenticated by
				 * OSKext::start() with the arm64e type
				 * discriminator for kern_return_t
				 * (kmod_info_t *, void *).  Kexts built without
				 * the __ptrauth qualifier encode 0 here; supply
				 * it so the call does not PAC-fault.
				 */
				if (auth && key == 0 && ad == 0 && div == 0 &&
				    (loc == k->kmod_off + 180 ||
				    loc == k->kmod_off + 188)) {
					div = 0xe4fe;
				}
				/* target becomes an offset from the collection base */
				target8 += k->file_off;
				if (target8 >= (1ULL << 30)) {
					gh_loghex("kext: target too large ", target8);
					return -1;
				}
				base = target8 | ((u64)div << 32) | ((u64)ad << 48) |
				    ((u64)key << 49) | ((u64)auth << 63);

				region_off = (k->file_off - region_start) + loc;
				if (region_off + 8 > total) {
					gh_log("kext: fixup outside region\n");
					return -1;
				}
				rpage = (u32)(region_off / GH_PAGE);
				roff_in = region_off % GH_PAGE;
				index_fixup(region, rpage, (u32)roff_in, base);

				if (next7 == 0) {
					break;
				}
				loc += (u64)next7 * 4;
			}
		}
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* relocate the embedded kext's own load commands to its new home */

static void relocate_kext(u8 *img, struct kext_info *k)
{
	u8 *kb = img + k->file_off;
	u64 delta_va = k->vm_base - k->link_base;
	u32 ncmds, i;
	u8 *p;

	/* MH_DYLIB_IN_CACHE: kernel_mach_header_is_in_fileset() and
	 * OSKext::isInFileset() both key off this. */
	st32(kb + 24, ld32(kb + 24) | MH_DYLIB_IN_CACHE);

	ncmds = ld32(kb + 16);
	p = kb + 32;
	for (i = 0; i < ncmds; i++) {
		u32 c = ld32(p);
		u32 cs = ld32(p + 4);

		if (c == LC_SEGMENT_64 && cs >= 72) {
			u32 nsects = ld32(p + 64);
			u8 *q = p + 72;
			u32 j;

			st64(p + 24, ld64(p + 24) + delta_va);
			st64(p + 40, ld64(p + 40) + k->file_off);
			for (j = 0; j < nsects; j++, q += 80) {
				u32 off = ld32(q + 48);
				u32 rel = ld32(q + 56);

				st64(q + 32, ld64(q + 32) + delta_va);
				if (off) {
					st32(q + 48, off + (u32)k->file_off);
				}
				if (rel) {
					st32(q + 56, rel + (u32)k->file_off);
				}
			}
		} else if (c == LC_SYMTAB) {
			u32 so = ld32(p + 8);
			u32 sto = ld32(p + 16);

			if (so) {
				st32(p + 8, so + (u32)k->file_off);
			}
			if (sto) {
				st32(p + 16, sto + (u32)k->file_off);
			}
		} else if (c == LC_DYSYMTAB) {
			static const u32 offs[] = { 32, 40, 48, 56, 64, 72 };
			u32 j;

			for (j = 0; j < 6; j++) {
				u32 o = ld32(p + offs[j]);

				if (o) {
					st32(p + offs[j], o + (u32)k->file_off);
				}
			}
		} else if (c == LC_DYLD_CHAINED_FIXUPS ||
		    c == LC_DYLD_EXPORTS_TRIE ||
		    c == LC_FUNCTION_STARTS || c == LC_DATA_IN_CODE ||
		    c == LC_CODE_SIGNATURE || c == LC_SEGMENT_SPLIT_INFO ||
		    c == LC_DYLIB_CODE_SIGN_DRS ||
		    c == LC_LINKER_OPTIMIZATION_HINT) {
			u32 o = ld32(p + 8);

			if (o) {
				st32(p + 8, o + (u32)k->file_off);
			}
		} else if (c == LC_DYLD_INFO || c == LC_DYLD_INFO_ONLY) {
			static const u32 offs[] = { 8, 16, 24, 32, 40 };
			u32 j;

			for (j = 0; j < 5; j++) {
				u32 o = ld32(p + offs[j]);

				if (o) {
					st32(p + offs[j], o + (u32)k->file_off);
				}
			}
		} else if (c == LC_TWOLEVEL_HINTS) {
			u32 o = ld32(p + 8);

			if (o) {
				st32(p + 8, o + (u32)k->file_off);
			}
		}
		p += cs;
	}
}

/* ------------------------------------------------------------------ */
/* public sizing/first pass */

u64 gh_kext_total(const struct gh_kext_input *kexts, u32 n)
{
	u64 total = 0;
	u32 i;

	for (i = 0; i < n; i++) {
		struct kext_info k;

		gh_memset(&k, 0, sizeof(k));
		if (parse_kext(kexts[i].data, kexts[i].size, &k) != 0) {
			return 0;
		}
		total += k.aligned;
	}
	return total;
}

/* ------------------------------------------------------------------ */

int gh_kext_inject(gh_macho *m, u8 *img, const struct gh_kext_input *kexts,
    u32 n)
{
	struct kext_info *ki = g_kext;
	u64 start_off, total, new_size, blob_off, blob_size;
	u64 region_va;
	u32 page_count, i;
	u64 linkedit_off, linkedit_size, linkedit_end;
	const u8 *text;
	u32 old_cmds, cmd_end;
	u32 add_cmds;
	char *entries = g_entries;
	struct sbuf sb;
	u64 prel_off, prel_size, xml_len, close, ins, tail_len;
	const u8 *fixcmd;
	u32 cfg_dataoff, cfg_datasize, starts_off;
	u8 *starts;
	u32 seg_count, free_slot;
	const u8 *prel_seg;

	if (n == 0 || n > KEXT_MAX) {
		return 0;
	}
	gh_memset(ki, 0, sizeof(ki));

	/* --- place the kexts after the collection --- */
	start_off = align_up(m->filesize, GH_PAGE);
	total = 0;
	for (i = 0; i < n; i++) {
		if (parse_kext(kexts[i].data, kexts[i].size, &ki[i]) != 0) {
			return -1;
		}
		ki[i].file_off = start_off + total;
		ki[i].vm_base = m->link_base + ki[i].file_off;
		ki[i].kmod_va = ki[i].vm_base + ki[i].kmod_off;
		total += ki[i].aligned;
	}
	if (total == 0 || total > (u64)KEXT_MAX_PAGES * GH_PAGE) {
		gh_log("kext: region too large\n");
		return -1;
	}
	new_size = start_off + total;
	region_va = m->link_base + start_off;

	/* --- zero the pad and copy each kext in --- */
	if (start_off > m->filesize) {
		gh_memset(img + m->filesize, 0, start_off - m->filesize);
	}
	for (i = 0; i < n; i++) {
		gh_memset(img + ki[i].file_off, 0, ki[i].aligned);
		gh_memcpy(img + ki[i].file_off, ki[i].data, ki[i].size);
	}

	/* --- convert and index the chained rebases --- */
	page_count = page_count_for(total);
	for (i = 0; i < page_count; i++) {
		g_page_start[i] = DCF_START_NONE;
	}
	for (i = 0; i < n; i++) {
		if (convert_kext_fixups(img + start_off, start_off, total,
		    &ki[i]) != 0) {
			return -1;
		}
	}

	/* --- relocate the kext load commands --- */
	for (i = 0; i < n; i++) {
		relocate_kext(img, &ki[i]);
	}

	/* --- publish the region's fixup chain in a free slot --- */
	fixcmd = cmd_find(img, m->filesize, LC_DYLD_CHAINED_FIXUPS);
	if (!fixcmd) {
		gh_log("kext: collection has no chained fixups\n");
		return -1;
	}
	cfg_dataoff = ld32(fixcmd + 8);
	cfg_datasize = ld32(fixcmd + 12);
	if ((u64)cfg_dataoff + 28 > m->filesize) {
		return -1;
	}
	starts_off = ld32(img + cfg_dataoff + 4);
	starts = img + cfg_dataoff + starts_off;
	seg_count = ld32(starts);
	free_slot = 0xffffffffu;
	for (i = 0; i < seg_count; i++) {
		if (ld32(starts + 4 + 4 * i) == 0) {
			free_slot = i;
			break;
		}
	}
	if (free_slot == 0xffffffffu) {
		gh_log("kext: no free fixup slot\n");
		return -1;
	}
	linkedit_off = 0;
	linkedit_size = 0;
	{
		const u8 *le = seg_find(img, m->filesize, "__LINKEDIT");

		if (!le) {
			gh_log("kext: no __LINKEDIT\n");
			return -1;
		}
		linkedit_off = ld64(le + 40);
		linkedit_size = ld64(le + 48);
	}
	linkedit_end = linkedit_off + linkedit_size;
	blob_off = align_up((u64)cfg_dataoff + cfg_datasize, 8);
	blob_size = 22 + (u64)page_count * 2;
	if (blob_off + blob_size > linkedit_end) {
		gh_log("kext: fixup slack exhausted\n");
		return -1;
	}
	{
		u8 *blob = img + blob_off;

		st32(blob + 0, (u32)blob_size);
		st16(blob + 4, (u16)GH_PAGE);
		st16(blob + 6, DCF_PTR_64_KERNEL_CACHE);
		st64(blob + 8, start_off);
		st32(blob + 16, 0);
		st16(blob + 20, (u16)page_count);
		for (i = 0; i < page_count; i++) {
			st16(blob + 22 + 2 * i, g_page_start[i]);
		}
	}
	st32(starts + 4 + 4 * free_slot, (u32)(blob_off - (u64)(starts - img)));

	/*
	 * Map the appended region RX.  arm_vm_init derives the kext text-exec
	 * range from both the collection's and the kernel slice's __TEXT_EXEC
	 * sizes, and maps it ROX before __DATA/__LINKEDIT (which only cover
	 * their original ranges).  Extend both so the appended pages are
	 * executable; extending __LINKEDIT instead maps them RWNX (no execute).
	 */
	{
		u64 end_va = m->link_base + new_size;
		u64 kfo;

		if (seg_extend_to(img, 0, "__TEXT_EXEC", end_va) != 0) {
			gh_log("kext: no __TEXT_EXEC to extend\n");
			return -1;
		}
		kfo = fileset_slice_off(img, 0, "com.apple.kernel");
		if (kfo != ~0ULL) {
			(void)seg_extend_to(img, kfo, "__TEXT_EXEC", end_va);
		}
	}

	/*
	 * The kext image is now in an RX region, but XNU writes kmod_info when
	 * it registers the kext (load tag, name, version, references).  Keep a
	 * writable copy in the __LINKEDIT slack (mapped RWNX) and point
	 * _PrelinkKmodInfo at it.  Its start/stop pointers need their own
	 * chained-fixup entry so kernel_collection_slide signs them.
	 */
	{
		u64 copy_off = align_up(blob_off + blob_size, 16);
		u64 page_off = blob_off & ~(GH_PAGE - 1);

		for (i = 0; i < n; i++) {
			const u8 *src = ki[i].data + ki[i].kmod_off;
			u64 sv, tv;
			u32 a, d, ad, key;
			u32 sslot, sd;
			u64 so;

			if (copy_off + GH_KMOD_INFO_SIZE > linkedit_end) {
				gh_log("kext: kmod copy past __LINKEDIT\n");
				return -1;
			}
			gh_memcpy(img + copy_off, src, GH_KMOD_INFO_SIZE);
			ki[i].kmod_va = m->link_base + copy_off;

			sv = ld64(src + 180);
			a = (u32)((sv >> 63) & 1);
			d = a ? (u32)((sv >> 32) & 0xffff) : 0;
			ad = a ? (u32)((sv >> 48) & 1) : 0;
			key = a ? (u32)((sv >> 49) & 3) : 0;
			if (a && key == 0 && ad == 0 && d == 0) {
				d = GH_KMOD_FN_DISC;
			}
			st64(img + copy_off + 180,
			    (ki[i].file_off +
			    (a ? (sv & 0xffffffffULL) :
			    (sv & ((1ULL << 43) - 1)))) |
			    ((u64)d << 32) | ((u64)ad << 48) |
			    ((u64)key << 49) | ((u64)a << 63) |
			    (2ULL << 51));

			tv = ld64(src + 188);
			a = (u32)((tv >> 63) & 1);
			d = a ? (u32)((tv >> 32) & 0xffff) : 0;
			ad = a ? (u32)((tv >> 48) & 1) : 0;
			key = a ? (u32)((tv >> 49) & 3) : 0;
			if (a && key == 0 && ad == 0 && d == 0) {
				d = GH_KMOD_FN_DISC;
			}
			st64(img + copy_off + 188,
			    (ki[i].file_off +
			    (a ? (tv & 0xffffffffULL) :
			    (tv & ((1ULL << 43) - 1)))) |
			    ((u64)d << 32) | ((u64)ad << 48) |
			    ((u64)key << 49) | ((u64)a << 63));

			sslot = 0xffffffffu;
			for (sd = 0; sd < seg_count; sd++) {
				if (ld32(starts + 4 + 4 * sd) == 0) {
					sslot = sd;
					break;
				}
			}
			if (sslot == 0xffffffffu) {
				gh_log("kext: no free fixup slot for kmod\n");
				return -1;
			}
			so = align_up(copy_off + GH_KMOD_INFO_SIZE, 8);
			if (so + 24 > linkedit_end) {
				return -1;
			}
			{
				u8 *sb = img + so;

				st32(sb + 0, 24);
				st16(sb + 4, (u16)GH_PAGE);
				st16(sb + 6, DCF_PTR_64_KERNEL_CACHE);
				st64(sb + 8, page_off);
				st32(sb + 16, 0);
				st16(sb + 20, 1);
				st16(sb + 22,
				    (u16)((copy_off - page_off) + 180));
				st32(starts + 4 + 4 * sslot,
				    (u32)(so - (u64)(starts - img)));
			}
			copy_off = align_up(copy_off + GH_KMOD_INFO_SIZE, 16);
		}
	}

	/* --- add LC_FILESET_ENTRY per kext and one __MOSCOW101 --- */
	old_cmds = ld32(img + 16);
	cmd_end = 32 + ld32(img + 20);
	add_cmds = 0;
	{
		u8 *p = img + cmd_end;
		u64 budget;

		text = seg_find(img, m->filesize, "__TEXT");
		if (!text) {
			gh_log("kext: no __TEXT\n");
			return -1;
		}
		budget = ld64(text + 32);   /* __TEXT vmsize holds the header */
		if (budget < 32) {
			return -1;
		}
		for (i = 0; i < n; i++) {
			u32 idlen = (u32)gh_strlen(ki[i].ident);
			u32 fs_size = (u32)align_up(32 + idlen + 1, 8);

			if ((u64)(p - img) + fs_size + 72 > budget) {
				gh_log("kext: load command budget exhausted\n");
				return -1;
			}
			st32(p + 0, LC_FILESET_ENTRY);
			st32(p + 4, fs_size);
			st64(p + 8, ki[i].vm_base);
			st64(p + 16, ki[i].file_off);
			st32(p + 24, 32);   /* entry_id offset */
			st32(p + 28, 0);
			gh_memcpy(p + 32, ki[i].ident, idlen);
			gh_memset(p + 32 + idlen, 0, fs_size - 32 - idlen);
			p += fs_size;
			add_cmds++;
		}
		/* one segment covering the whole appended region */
		st32(p + 0, LC_SEGMENT_64);
		st32(p + 4, 72);
		gh_memset(p + 8, 0, 16);
		gh_memcpy(p + 8, "__MOSCOW101", 11);
		st64(p + 24, region_va);
		st64(p + 32, total);
		st64(p + 40, start_off);
		st64(p + 48, total);
		st32(p + 56, 7);
		st32(p + 60, 7);
		st32(p + 64, 0);
		st32(p + 68, 0);
		p += 72;
		add_cmds++;
		st32(img + 16, old_cmds + add_cmds);
		st32(img + 20, (u32)((u64)(p - img) - 32));
	}

	/* --- append the prelink dictionaries --- */
	prel_seg = seg_find(img, m->filesize, "__PRELINK_INFO");
	if (!prel_seg) {
		gh_log("kext: no __PRELINK_INFO\n");
		return -1;
	}
	prel_off = ld64(prel_seg + 40);
	prel_size = ld64(prel_seg + 48);
	xml_len = 0;
	while (xml_len < prel_size && img[prel_off + xml_len]) {
		xml_len++;
	}
	/* the last </array> before the NUL is _PrelinkInfoDictionary's */
	close = ~0ULL;
	{
		u64 j;

		for (j = xml_len; j-- > 0;) {
			if (img[prel_off + j] == '<' &&
			    xml_len - j >= 8 &&
			    gh_memcmp(img + prel_off + j, "</array>", 8) == 0) {
				close = j;
				break;
			}
		}
	}
	if (close == ~0ULL) {
		gh_log("kext: prelink array not found\n");
		return -1;
	}

	sb.b = entries;
	sb.n = 0;
	sb.cap = sizeof(g_entries) - 1;
	for (i = 0; i < n; i++) {
		sb_str(&sb, "\t\t<dict>\n");
		sb_str(&sb, "\t\t\t<key>AppleKernelExternalComponent</key>\n");
		sb_str(&sb, "\t\t\t<true/>\n");
		sb_str(&sb, "\t\t\t<key>CFBundleExecutable</key>\n\t\t\t<string>");
		sb_str(&sb, ki[i].exec);
		sb_str(&sb, "</string>\n");
		sb_str(&sb, "\t\t\t<key>CFBundleIdentifier</key>\n\t\t\t<string>");
		sb_str(&sb, ki[i].ident);
		sb_str(&sb, "</string>\n");
		sb_str(&sb, "\t\t\t<key>CFBundleName</key>\n\t\t\t<string>");
		sb_str(&sb, ki[i].exec);
		sb_str(&sb, "</string>\n");
		sb_str(&sb, "\t\t\t<key>CFBundlePackageType</key>\n\t\t\t<string>KEXT</string>\n");
		sb_str(&sb, "\t\t\t<key>CFBundleShortVersionString</key>\n\t\t\t<string>1.0</string>\n");
		sb_str(&sb, "\t\t\t<key>CFBundleVersion</key>\n\t\t\t<string>1.0</string>\n");
		sb_str(&sb, "\t\t\t<key>OSBundleCompatibleVersion</key>\n\t\t\t<string>1.0</string>\n");
		sb_str(&sb, "\t\t\t<key>OSBundleLibraries</key>\n\t\t\t<dict>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.bsd</key><string>12.0</string>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.iokit</key><string>13.0.0</string>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.libkern</key><string>11.2</string>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.mach</key><string>11.2</string>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.private</key><string>11.2</string>\n");
		sb_str(&sb, "\t\t\t\t<key>com.apple.kpi.unsupported</key><string>11.2</string>\n");
		sb_str(&sb, "\t\t\t</dict>\n");
		sb_str(&sb, "\t\t\t<key>OSBundleRequired</key>\n\t\t\t<string>Root</string>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkBundlePath</key>\n\t\t\t<string>/System/KernelKit/System/Library/Extensions/");
		sb_str(&sb, ki[i].exec);
		sb_str(&sb, ".kext</string>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkExecutableLoadAddr</key>\n\t\t\t<integer>");
		sb_i64(&sb, ki[i].vm_base);
		sb_str(&sb, "</integer>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkExecutableRelativePath</key>\n\t\t\t<string>");
		sb_str(&sb, ki[i].exec);
		sb_str(&sb, "</string>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkExecutableSize</key>\n\t\t\t<integer>");
		sb_u64(&sb, ki[i].aligned);
		sb_str(&sb, "</integer>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkExecutableSourceAddr</key>\n\t\t\t<integer>");
		sb_i64(&sb, ki[i].vm_base);
		sb_str(&sb, "</integer>\n");
		sb_str(&sb, "\t\t\t<key>_PrelinkKmodInfo</key>\n\t\t\t<integer>");
		sb_i64(&sb, ki[i].kmod_va);
		sb_str(&sb, "</integer>\n");
		sb_str(&sb, "\t\t</dict>\n");
	}
	entries[sb.n] = 0;
	ins = prel_off + close;
	tail_len = (prel_off + xml_len + 1) - ins;   /* include the NUL */
	if (ins + sb.n + tail_len > prel_off + prel_size) {
		gh_log("kext: prelink info too small\n");
		return -1;
	}
	move_bytes(img + ins + sb.n, img + ins, tail_len);
	gh_memcpy(img + ins, entries, sb.n);

	/* --- commit the new geometry --- */
	m->filesize = new_size;
	m->text_size = new_size;

	gh_uart_puts("kext injection   : ");
	gh_uart_putdec(n);
	gh_uart_puts(" kext(s), region Va ");
	gh_uart_puthex(region_va);
	gh_uart_puts(" size ");
	gh_uart_puthex(total);
	gh_uart_puts("\n");
	return 0;
}
