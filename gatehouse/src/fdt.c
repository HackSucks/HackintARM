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
 * block, and for a property of a named top-level node, rewrites its data.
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
#define FDT_SIZE_STRUCT 36u

static u32 fdt_rd32(const u8 *p)
{
	return ((u32)p[0] << 24) | ((u32)p[1] << 16) |
	       ((u32)p[2] << 8) | (u32)p[3];
}

static int fdt_streq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return *a == *b;
}

/* The name after FDT_BEGIN_NODE is NUL-terminated and padded to 4 bytes. */
static const u8 *fdt_after_name(const u8 *p, const u8 *end)
{
	while (p < end && *p)
		p++;
	p++;				/* the NUL */
	return (const u8 *)(((u64)p + 3) & ~3ull);
}

int gh_fdt_setprop(u8 *dt, const char *node_name, const char *prop,
    const void *val, u32 len)
{
	const u8 *hdr = dt;
	const u8 *p, *end, *strs;
	u32 depth = 0;
	int in_node = 0;

	if (!dt || fdt_rd32(hdr) != FDT_MAGIC)
		return -1;

	p = hdr + fdt_rd32(hdr + FDT_OFF_STRUCT);
	end = p + fdt_rd32(hdr + FDT_SIZE_STRUCT);
	strs = hdr + fdt_rd32(hdr + FDT_OFF_STRINGS);

	while (p + 4 <= end) {
		u32 tok = fdt_rd32(p);

		p += 4;
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;

			p = fdt_after_name(p, end);
			depth++;
			/* The root is itself a node (depth 1, empty name), so
			 * the top-level nodes -- whose properties we patch -- are
			 * at depth 2.  A deeper child's properties are not ours. */
			in_node = (depth == 2) &&
			    fdt_streq(name, node_name);
		} else if (tok == FDT_END_NODE) {
			if (depth)
				depth--;
			in_node = 0;
		} else if (tok == FDT_PROP) {
			u32 plen, nameoff;
			const u8 *data;

			if (p + 8 > end)
				return -1;
			plen = fdt_rd32(p);
			nameoff = fdt_rd32(p + 4);
			data = p + 8;
			p = (const u8 *)(((u64)(data + plen) + 3) & ~3ull);
			if (p > end)
				return -1;
			if (in_node &&
			    fdt_streq((const char *)(strs + nameoff), prop)) {
				if (plen != len)
					return -1;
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