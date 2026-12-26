// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/fdt.c - patch a flattened device tree (FDT) in place.
 *
 * XNU reads Apple's ADT; the service guest boots Linux, which reads a real
 * FDT.  Most of that tree is machine-fixed and built once, off the boot path,
 * by gatehouse/dt/build_service_dtb.py from QEMU's own machine tree.  The few
 * values only the loader knows -- where the guest's RAM landed, and where its
 * initramfs was copied -- are patched here.  Only existing properties are
 * overwritten and their lengths must match: the template is generated with
 * placeholder values of the final width for exactly this reason, so nothing
 * moves and every pointer into the blob stays valid.
 *
 * This is deliberately not a general FDT writer.  It walks the structure
 * block, and for a property of a named node (a top-level name, or a
 * slash-separated path such as chosen/framebuffer@0), rewrites its data.
 */
#include "gh.h"

#define FDT_MAGIC       0xd00dfeedu

#define FDT_BEGIN_NODE  1u
#define FDT_END_NODE    2u
#define FDT_PROP        3u
#define FDT_NOP         4u
#define FDT_END         9u

/* FDT header fields are big-endian, at fixed offsets from the blob base. */
#define FDT_OFF_STRUCT  8u
#define FDT_OFF_STRINGS 12u
#define FDT_OFF_SIZE_STRINGS 32u
#define FDT_SIZE_STRUCT 36u

static u32 fdt_rd32(const u8 *p)
{
	return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
	       ((u32)p[2] << 8) | (u32)p[3];
}

/* The name after FDT_BEGIN_NODE is NUL-terminated and padded to 4 bytes. */
static const u8 *fdt_after_name(const u8 *p, const u8 *end)
{
	while (p < end && *p)
		p++;
	if (p >= end)
		return 0;			/* unterminated name */
	p++;				/* the NUL */
	return (const u8 *)(((u64)p + 3) & ~3ull);
}

/* Compare a property name in the strings block without trusting nameoff. */
static int fdt_streq_at(const u8 *strs, u32 size, u32 off, const char *want)
{
	u32 i;

	if (off >= size)
		return 0;
	for (i = 0; want[i]; i++) {
		if (off + i >= size || strs[off + i] != (u8)want[i])
			return 0;
	}
	return off + i < size && strs[off + i] == 0;
}

int gh_fdt_setprop_path(u8 *dt, const char *node_path, const char *prop,
    const void *val, u32 len)
{
	const u8 *hdr = dt;
	const u8 *p, *end, *strs;
	u32 total, off_struct, off_strings, size_struct, size_strings;
	u32 depth = 0;
	int in_node = 0;
	const char *comp[8];
	u32 comp_len[8];
	u32 ncomp = 0, i;
	const char *q;
	int match[10];

	if (!dt || !node_path || !prop || (!val && len) ||
	    fdt_rd32(hdr) != FDT_MAGIC)
		return -1;

	/* Split the slash-separated node path into components.  A leading or
	 * trailing slash is tolerated; an empty path means the root. */
	q = node_path;
	while (*q == '/')
		q++;
	while (*q) {
		const char *b = q;

		while (*q && *q != '/')
			q++;
		if (q > b) {
			if (ncomp >= sizeof(comp) / sizeof(comp[0]))
				return -1;
			comp[ncomp] = b;
			comp_len[ncomp] = (u32)(q - b);
			ncomp++;
		}
		while (*q == '/')
			q++;
	}
	if (!ncomp)
		return -1;

	total = fdt_rd32(hdr + 4);
	off_struct = fdt_rd32(hdr + FDT_OFF_STRUCT);
	off_strings = fdt_rd32(hdr + FDT_OFF_STRINGS);
	size_strings = fdt_rd32(hdr + FDT_OFF_SIZE_STRINGS);
	size_struct = fdt_rd32(hdr + FDT_SIZE_STRUCT);
	if (total < 40 || off_struct > total || off_strings > total ||
	    size_struct > total - off_struct ||
	    size_strings > total - off_strings)
		return -1;

	p = hdr + off_struct;
	end = p + size_struct;
	strs = hdr + off_strings;
	for (i = 0; i < sizeof(match) / sizeof(match[0]); i++)
		match[i] = 0;

	while (p + 4 <= end) {
		u32 tok = fdt_rd32(p);

		p += 4;
		if (tok == FDT_BEGIN_NODE) {
			const u8 *name = p;
			const u8 *next = fdt_after_name(p, end);
			u32 name_len = 0;
			int parent_ok = depth == 0 ? 1 : match[depth];

			if (!next || next > end)
				return -1;
			p = next;
			depth++;
			if (depth >= sizeof(match) / sizeof(match[0]))
				return -1;
			while (name[name_len])
				name_len++;
			if (depth == 1) {
				/* The root node's name is empty. */
				match[depth] = parent_ok;
			} else if (parent_ok && depth - 2 < ncomp &&
			    name_len == comp_len[depth - 2] &&
			    gh_memcmp(name, comp[depth - 2], name_len) == 0) {
				match[depth] = 1;
			} else {
				match[depth] = 0;
			}
			in_node = (depth == ncomp + 1 && match[depth]);
		} else if (tok == FDT_END_NODE) {
			if (depth)
				depth--;
			in_node = depth == ncomp + 1 && match[depth];
		} else if (tok == FDT_PROP) {
			u32 plen, nameoff;
			const u8 *data, *next;

			if (p + 8 > end)
				return -1;
			plen = fdt_rd32(p);
			nameoff = fdt_rd32(p + 4);
			data = p + 8;
			if (plen > (u64)(end - data))
				return -1;
			next = (const u8 *)(((u64)(data + plen) + 3) & ~3ull);
			if (next > end)
				return -1;
			p = next;
			if (in_node && depth == ncomp + 1 &&
			    fdt_streq_at(strs, size_strings, nameoff, prop)) {
				if (plen != len)
					return -1;
				if (len)
					gh_memcpy((void *)data, val, len);
				return 0;
			}
		} else if (tok == FDT_NOP) {
			continue;
		} else if (tok == FDT_END) {
			break;
		} else {
			return -1;
		}
	}
	return -1;
}

int gh_fdt_setprop(u8 *dt, const char *node_name, const char *prop,
    const void *val, u32 len)
{
	return gh_fdt_setprop_path(dt, node_name, prop, val, len);
}