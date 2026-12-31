// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/patch.c - deliberate deviations from the shipped XNU image.
 *
 * Gatehouse owns exactly one place where the kernel is *changed* on the way in:
 * here.  Every entry is a named, auditable fixup with a comment explaining why
 * it is needed and why it is safe, so that the loader stays honest about the
 * fact that it is not running the kernel byte-for-byte as shipped.
 *
 * Load *completion* is not a deviation and does not belong here: resolving
 * LC_DYLD_CHAINED_FIXUPS (what iBoot/dyld do for every Mach-O) lives in
 * fixups.c, and copying the segments lives in macho.c.  If you want to know
 * how Gatehouse departs from Apple's build, this file is the whole answer.
 */
#include "gh.h"

#define ARM64_NOP 0xd503201fu

/* arm64e function furniture and a couple of one-instruction bodies. */
#define ARM64_BTI_C	0xd503245fu	/* "bti c": only a direct branch may land */
#define ARM64_PACIBSP	0xd503237fu	/* sign LR with the B key and SP */
#define ARM64_RETAB	0xd65f0fffu	/* authenticate LR (B key, SP) and return */
#define ARM64_MOV_W0_0	0x52800000u	/* "mov w0, #0" */
#define ARM64_HVC(imm)	(0xd4000002u | (((u32)(imm) & 0xffffu) << 5))
#define ARM64_MOV_W15_0	0x2a1f03efu	/* "mov w15, wzr" */
#define PAGE_MASK	(~(u64)0xfff)	/* 4 KiB page base (~int would truncate) */

/* EL1 addresses used by the EL0 undefined-instruction hook. */
u64 gh_undef_handler_va;
u64 gh_sign_thread_state_va;
u64 gh_sleh_synchronous_va;

static u32 rd32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static void wr32(u8 *p, u32 v)
{
	p[0] = (u8)(v & 0xff);
	p[1] = (u8)((v >> 8) & 0xff);
	p[2] = (u8)((v >> 16) & 0xff);
	p[3] = (u8)((v >> 24) & 0xff);
}

/* Linear 4-byte-aligned search for a little-endian instruction pattern. */
static u64 find_pattern(const u8 *base, u64 size, const u32 *pat, u32 n)
{
	u64 i;

	if (size < (u64)n * 4) {
		return (u64)-1;
	}
	for (i = 0; i + (u64)n * 4 <= size; i += 4) {
		u32 j;
		for (j = 0; j < n; j++) {
			if (rd32(base + i + j * 4) != pat[j]) {
				break;
			}
		}
		if (j == n) {
			return i;
		}
	}
	return (u64)-1;
}

/*
 * Apple VM platform hypercalls on a machine that does not answer them.
 *
 * The vmapple kernel calls up to EL2 with hvc #0 to ask its host for things
 * only a virtualisation host can give it.  The ids live in Apple's own
 * 0xc100____ space:
 *
 *	0xc1000000	PAC_INIT_KEY_STATE	(once, at the top of common_start:
 *						the host picks the kernel's
 *						pointer-signing keys)
 *	0xc1000001	default ROP/JOP pids	(inlined at every site that reads
 *						them)
 *	0xc1000003/4	publish a vcpu's state to the host
 *	0xc1000005	guest feature query
 *
 * and every one of them treats "no answer" as fatal by branching to itself:
 *
 *	hvc	#0
 *	cbnz	x0, .			; spin forever unless the host accepted
 *
 * EL2 on this machine is PSCI, which answers every function id it does not
 * know with NOT_SUPPORTED (-1), so all 19 sites wedge -- common_start never
 * even reaches the point where the kernel starts.  None of the values carried
 * here has to be agreed with anyone: the kernel primes its own keys, caches
 * them in its own globals and then only ever signs and authenticates its own
 * pointers with them, so their reset values are self-consistent; the
 * context/feature calls are "tell the host" calls whose only consequence for
 * the guest is a cached copy of what it said.
 *
 * We therefore neutralise exactly the wedge -- the branch to self after the
 * trap -- and leave the hvc in place: the trap costs nothing, the call sites
 * stay recognisable, and a machine that does have an AVP host still reaches
 * it.
 *
 * The rule is deliberately narrow: an hvc whose x0 is built from a 0xc100
 * halfword within the four instructions before it, followed by a branch to
 * itself.  PSCI's CPU_OFF and CPU_DEFAULT_SUSPEND (0x84000002/0xc400000e)
 * also end in a parking loop, but there the CPU is meant never to come back,
 * which is correct behaviour and must not be touched.
 */
#define ARM64_HVC0 0xd4000002u

/* "movz|movk wN|xN, #imm16, lsl #shift"? */
static int mov_imm(u32 insn, u32 *imm16, u32 *shift)
{
	if ((insn & 0xff800000u) != 0x52800000u &&	/* movz w */
	    (insn & 0xff800000u) != 0x72800000u &&	/* movk w */
	    (insn & 0xff800000u) != 0xd2800000u &&	/* movz x */
	    (insn & 0xff800000u) != 0xf2800000u) {	/* movk x */
		return 0;
	}
	*imm16 = (insn >> 5) & 0xffffu;
	*shift = ((insn >> 21) & 3u) * 16u;
	return 1;
}

/* Does one of the four instructions before this hvc build an 0xc100 id? */
static int avp_call_id(const u8 *img, u64 at)
{
	u32 k;

	for (k = 1; k <= 4; k++) {
		u32 imm16, shift;

		if (mov_imm(rd32(img + at - 4 * k), &imm16, &shift) &&
		    imm16 == 0xc100u) {
			return 1;
		}
	}
	return 0;
}

/*
 * A branch to itself: "b ." (B with a zero displacement) or "cbz/cbnz
 * wN|xN, ." (conditional, zero 19-bit displacement).  Nothing can leave such
 * a loop, which is what makes these sites wedges rather than retries.
 */
static int is_self_branch(u32 insn)
{
	if ((insn & 0xfc000000u) == 0x14000000u) {	/* B */
		return (insn & 0x03ffffffu) == 0u;
	}
	if ((insn & 0x7f000000u) == 0x34000000u ||	/* CBZ  w/x */
	    (insn & 0x7f000000u) == 0x35000000u) {	/* CBNZ w/x */
		return ((insn >> 5) & 0x7ffffu) == 0u;
	}
	return 0;
}

static int patch_apple_hypercalls(u8 *img, u64 span)
{
	u64 i;
	u32 sites = 0;

	for (i = 16; i + 8 <= span; i += 4) {
		if (rd32(img + i) != ARM64_HVC0) {
			continue;
		}
		if (!avp_call_id(img, i)) {
			continue;
		}
		if (!is_self_branch(rd32(img + i + 4))) {
			continue;
		}
		wr32(img + i + 4, ARM64_NOP);
		sites++;
	}

	gh_loghex("vm platform hypercall wedges neutralised: ", sites);

	return (int)sites;
}

/*
 * IOPCIDevice::extendedFindPCICapability() capability-search fast path.
 *
 * macOS 27 answers PCI capability lookups for a device out of a per-device
 * capability dictionary that IOPCIBridge::constructCapabilitiesDict() builds.
 * The dictionary is keyed by capability *symbol*, and every capability a
 * virtio-pci device exposes shares one symbol -- all five carry capability ID
 * 0x09 (common / notify / isr / device / pci-cfg) -- so the dictionary collapses
 * to a single entry and the fast path hands back the same capability whatever
 * offset it is given.  AppleVirtIOPCITransport::start() walks a device's vendor
 * capabilities with extendedFindPCICapability(9, &offset) until the call
 * reports none left, so the walk never terminates: the transport never
 * registers, no IOMedia appears and there is no root device.
 *
 * This is not specific to virtio, nor to any machine -- any device that exposes
 * more than one capability with the same ID trips it -- so the deviation lives
 * here, in the loader, and every target gets it.
 *
 * The site is three instructions:
 *
 *	ldr	x8, [x21, #160]		; IOPCIDevice::reserved
 *	ldr	x9, [x8, #472]		; reserved->capability dictionary (may be NULL)
 *	cbz	x9, <search>		; no dictionary: take the reference search
 *
 * Replacing the conditional branch with an unconditional one sends every
 * lookup through the reference config-space search -- the path Apple itself
 * takes whenever the dictionary is absent -- which walks the PCI capability
 * list in config space, iterates correctly and terminates.
 */
static int patch_apple_pci_capability_search(u8 *img, u64 span)
{
	static const u32 site[] = { 0xf94052a8u, 0xf940ed09u };
	u64 off = find_pattern(img, span, site, 2);
	u32 cbz, imm;

	if (off == (u64)-1) {
		return 0;
	}
	/* The next instruction must be "cbz x9, <search>". */
	cbz = rd32(img + off + 8);
	if ((cbz & 0xff00001fu) != 0xb4000009u) {
		return 0;
	}
	/*
	 * cbz reaches +/-1 MiB with a 19-bit immediate and b reaches +/-128 MiB
	 * with a 26-bit one, both scaled by 4 and measured from the same
	 * address, so the branch displacement carries over unchanged.
	 */
	imm = (cbz >> 5) & 0x7ffffu;
	if (imm & 0x40000u) {
		imm |= 0xfff80000u;			/* sign-extend 19 -> 32 */
	}
	wr32(img + off + 8, 0x14000000u | (imm & 0x03ffffffu));	/* b <search> */
	gh_loghex("PCI capability search on the reference path: ", 1);

	return 1;
}

/*
 * PCIe INTx line numbering on a four-line root complex.
 *
 * AppleVirtualPlatformPCIEInterruptResolver::resolvePCIInterrupt() turns a
 * PCIe device's interrupt into a GIC id as "interrupt-base + line".  That is
 * correct for Apple's virtual platform, where the root complex gives every
 * slot its own line, but a standard PCIe root complex has four INTx lines and
 * swizzles (slot + pin) % 4.  QEMU virt's pcie node only decodes slots 0..3
 * (interrupt-map-mask = <0x1800 ...>) and aliases slot 4+ back onto line 0,
 * so a device in slot 4 or higher -- exactly where a second or third virtio
 * device lands -- is armed on a GIC id the host never raises: the device is
 * enumerated, no interrupt arrives, and its driver never starts.  That is
 * why the OOBE reported no mouse even though the tablet was on the bus.
 *
 *	resolvePCIInterrupt(...):
 *	  ...
 *	  mov	x20, x2			; the device's line, straight from the argument
 *	  ...
 *	  cmp	w0, #4			; interrupt type
 *	  b.ne	<error>
 *	  ...
 *	  mov	w23, #0
 *	  ldr	w8, [x0]		; interrupt-base (e.g. 35)
 *	  add	w8, w8, w20		; + line
 *	  str	w8, [x19]		; *out
 *
 * The ldr/add/str triple is unique in the collection; the "mov x20, x2" that
 * captures the line sits a fixed distance before it.  Replace *that* with
 * "and w20, w2, #3", so the stored id folds the line into the four a standard
 * root complex offers while the type check and every error path stay put.
 * $mask is (lines - 1) for the machine, a power-of-two-1; on a machine whose
 * lines are already unique (mask >= slots) the fold is a no-op, and on a
 * four-line root complex it is exactly the difference between a device whose
 * interrupt arrives and one that is simply dead.
 */
static int patch_apple_pcie_intx_swizzle(u8 *img, u64 span, u32 mask)
{
	static const u32 site[] = { 0xb9400008u, 0x0b140108u, 0xb9000268u };
	u64 off = find_pattern(img, span, site, 3);
	u64 mov;
	u32 rd;

	if (off == (u64)-1 || off < 0xac) {
		return 0;
	}
	/* The load is preceded by "mov w23, #0" (the success return). */
	if (rd32(img + off - 4) != 0x52800017u) {
		return 0;
	}
	/* 0x2c bytes earlier: "cmp w0, #4" then "b.ne <error>". */
	if (rd32(img + off - 0x2c) != 0x7100101fu ||
	    (rd32(img + off - 0x28) & 0xff00001fu) != 0x54000001u) {
		return 0;
	}
	/* The line argument is captured 0xac bytes earlier. */
	mov = off - 0xac;
	if (rd32(img + mov) != 0xaa0203f4u) {	/* mov x20, x2 */
		return 0;
	}
	/* and w20, w2, #mask  (0x12000000 | (mask << 10) | (2 << 5) | 20) */
	rd = 0x12000000u | ((mask & 0xfffu) << 10) | (2u << 5) | 20u;
	wr32(img + mov, rd);
	gh_loghex("PCIe INTx folded (and w20, w2, mask): ", mask);
	return 1;
}

/*
 * Drop the guest's AVP MSI-frame "valid" bit check.
 *
 * AppleVirtualPlatformPCIEMSIController.cpp:64 reads the type register at
 * frame+8 and requires a "valid" bit (bit 31) before it trusts the frame:
 *
 *	init():
 *	  ldr	w8, [x0, #8]		; type register
 *	  tbz	w8, #31, <assert>	; AVP "valid" bit
 *	  ...
 *	  ubfx	w2, w8, #16, #13	; the SPI base
 *	  and	w1, w8, #0x1fff		; the count
 *	  ...
 *	  bl	<build the frame's state>
 *
 * A standard SBSA/GICv2m frame -- which both QEMU's arm-gicv2m and Trestle's
 * PCIe model provide -- publishes
 *
 *	type = ((base_spi + 32) << 16) | num_spi
 *
 * with bit 31 RES0 and the SPI base in the *high* field, which is exactly the
 * field the driver already reads as the base (w2).  So the layout needs no
 * translation at all: only the valid-bit check has to go, or the driver
 * asserts on every SBSA frame.  (An earlier revision also swapped the two
 * fields.  That is wrong -- it makes the driver allocate SPIs below the frame's
 * accepted range, so the host silently drops every MSI: the guest's virtio
 * input driver then never sees a completion interrupt and stops refilling its
 * event queue, and clicks stop reaching the guest.)
 *
 * The ldr/tbz pair is unique in the collection.
 */
static int patch_apple_msi_frame_typer(u8 *img, u64 span)
{
	static const u32 site[] = { 0xb9400808u, 0x36f80468u };
	u64 off = find_pattern(img, span, site, 2);

	if (off == (u64)-1) {
		return 0;
	}
	if (rd32(img + off + 0x10) != 0x53107102u ||	/* ubfx w2, w8,#16,#13 */
	    rd32(img + off + 0x14) != 0x12003101u) {	/* and  w1, w8,#0x1fff */
		return 0;
	}
	wr32(img + off + 4, 0xd503201fu);	/* nop the AVP valid-bit check */
	gh_loghex("MSI frame valid-bit check dropped: ", 1);
	return 1;
}

/*
 * Root-volume authentication when the root was not attested by the host.
 *
 * macOS 27 on Apple Virtual platforms treats the root filesystem as an
 * *authenticated* volume.  iBoot forwards the sealed root hash to the kernel
 * in the device tree (system-volume-auth-blob, root-snapshot-name) and
 * bsd_init() insists on it:
 *
 *	IOSecureBSDRoot(rootdevice);				bsd_init.c:916
 *	...
 *	require_rootauth = !imageboot_desired();
 *	if (require_rootauth) {
 *		autherr = VNOP_IOCTL(rootvnode, FSIOC_KERNEL_ROOTAUTH,
 *		    NULL, 0, vfs_context_kernel());
 *		if (autherr) panic("rootvp not authenticated after mounting");
 *	}
 *
 * Both halves of that contract are missing here for the same reason -- the
 * root did not come from Apple's boot chain -- so both deviations live here
 * and every target gets them.
 *
 *   - IOSecureBSDRoot() asks the platform expert to vouch for the root with
 *     callPlatformFunction("SecureRootName", ...).  That is a *host* service:
 *     on Apple's own hypervisor the host attests the root volume it handed
 *     the guest.  Nothing on the guest side can answer it, the dispatch never
 *     returns, and the boot stops in bsd_init() without printing anything.
 *
 *   - APFS answers FSIOC_KERNEL_ROOTAUTH out of is_root_hash_
 *     authentication_required(), which is true for any release-build System
 *     volume ("Root Volume, root hash authentication is required").  With no
 *     iBoot-forwarded root hash and no ARV snapshot on the medium, nothing
 *     could ever satisfy it: the volume mounts and the kernel panics.
 *
 * So: the single "bl <IOSecureBSDRoot>" in bsd_init() becomes a nop, and
 * is_root_hash_authentication_required() is made to return false -- the same
 * statement the kernel logs ("root hash authentication is required"), negated,
 * because without host attestation there is no root hash to check.  The
 * consequence to be honest about: a kernel patched this way cannot detect a
 * tampered root volume.
 *
 * Neither edit hardcodes an address.  Both functions are found by a C string
 * they build ("SecureRootName", "is_root_hash_authentication_required"), then
 * the adrp+add pair that materialises it, then the enclosing function entry,
 * and the locators verify the shape of everything they touch.
 */

/*
 * A kernel collection is loaded as a flat 1:1 image of its VA window, so a
 * file offset and the address the code will run at differ by one constant
 * (segment vmaddr - fileoff).  Gatehouse never relies on that, but the
 * locators below must decode pc-relative operands, which needs a real
 * address.  Return the constant only if every segment agrees on it, so an
 * image with a different layout is left alone rather than mis-patched.
 */
static u64 kc_link_delta(const gh_macho *m)
{
	u64 delta = (u64)-1;
	u32 i;

	for (i = 0; i < m->nsegs; i++) {
		const gh_segment *s = &m->segs[i];
		u64 d;

		if (s->filesize == 0) {
			continue;			/* __bss-like */
		}
		d = s->vmaddr - s->fileoff;
		if (delta == (u64)-1) {
			delta = d;
		} else if (delta != d) {
			return (u64)-1;
		}
	}
	return delta;
}

/* Offset of a NUL-terminated string in the image, or (u64)-1. */
static u64 find_cstring(const u8 *img, u64 span, const char *s)
{
	u64 n = gh_strlen(s);
	u64 i;

	for (i = 0; i + n < span; i++) {
		if (img[i] != (u8)s[0]) {
			continue;
		}
		if (gh_memcmp(img + i, s, n) == 0 && img[i + n] == 0) {
			return i;
		}
	}
	return (u64)-1;
}

/*
 * Find the "adrp xN, <page>; add xN, xN, #<off>" pair that materialises a
 * given address.  Apple's compiler emits the two back to back, which is what
 * makes a string reference a usable function locator.
 */
static u64 find_adrp_add(const u8 *img, u64 span, u64 delta, u64 target)
{
	u64 i;

	for (i = 0; i + 8 <= span; i += 4) {
		u32 insn = rd32(img + i);
		i64 imm;
		u64 page;
		u32 add, imm12;

		if ((insn & 0x9f000000u) != 0x90000000u) {	/* ADRP */
			continue;
		}
		imm = (i64)((((u64)(insn >> 5) & 0x7ffffu) << 2) |
		    ((insn >> 29) & 3u));
		if (imm & (1 << 20)) {
			imm -= (1 << 21);			/* sign-extend */
		}
		page = ((delta + i) & PAGE_MASK) + (u64)(imm << 12);
		if (page != (target & PAGE_MASK)) {
			continue;
		}
		add = rd32(img + i + 4);
		if ((add & 0x7f000000u) != 0x11000000u ||	/* ADD (immediate) */
		    (add & 0x80000000u) == 0u ||		/* 64-bit form */
		    ((add >> 22) & 3u) != 0u ||			/* no shift */
		    (add & 0x1fu) != ((add >> 5) & 0x1fu)) {	/* same register */
			continue;
		}
		imm12 = (add >> 10) & 0xfffu;
		if (page + imm12 == target) {
			return i;
		}
	}
	return (u64)-1;
}

/*
 * Walk back from a reference to the enclosing function's entry: the nearest
 * "pacibsp" (every function in the collection is arm64e and opens with the
 * B-key pair), including a preceding "bti c" when it has one.
 */
static u64 find_function_entry(const u8 *img, u64 ref)
{
	u64 e;

	if (ref < 4) {
		return (u64)-1;
	}
	for (e = ref; e >= 4; e -= 4) {
		if (rd32(img + e) == ARM64_PACIBSP) {
			break;
		}
	}
	if (e < 4) {
		return (u64)-1;
	}
	if (rd32(img + e - 4) == ARM64_BTI_C) {
		e -= 4;
	}
	return e;
}

/* Count "bl" sites that land on a function; record up to `max` of them. */
static u32 find_bl_callers(const u8 *img, u64 span, u64 delta, u64 func,
    u64 *out, u32 max)
{
	u64 i;
	u32 n = 0;

	for (i = 0; i + 4 <= span; i += 4) {
		u32 insn = rd32(img + i);
		i64 imm;

		if ((insn & 0xfc000000u) != 0x94000000u) {	/* BL */
			continue;
		}
		imm = (i64)(insn & 0x03ffffffu);
		if (imm & (1 << 25)) {
			imm -= (1 << 26);			/* sign-extend */
		}
		if ((u64)((i64)(delta + i) + (imm << 2)) == func) {
			if (out && n < max) {
				out[n] = i;
			}
			n++;
		}
	}
	return n;
}

/* Resolve an exact symbol from the collection's LC_SYMTAB tables. */
static u64 find_symbol_offset(const gh_macho *m, const char *name, u64 *va_out)
{
	u64 delta = kc_link_delta(m);
	u64 va;

	if (delta == (u64)-1) {
		return (u64)-1;
	}
	if (gh_macho_lookup_symbol(m, name, &va) != 0 || va < delta ||
	    va - delta >= m->filesize) {
		return (u64)-1;
	}
	if (va_out) {
		*va_out = va;
	}
	return va - delta;
}

/*
 * Replace a predicate's body with "return false", leaving its BTI landing pad
 * in place.  The stub re-signs the link register with the same B-key/SP pair
 * the real prologue would have used, so it can return through the caller's
 * frame without ever touching SP.
 */
static void write_pretend_false(u8 *img, u64 entry)
{
	u64 at = entry;

	if (rd32(img + at) == ARM64_BTI_C) {
		at += 4;
	}
	wr32(img + at, ARM64_MOV_W0_0);
	wr32(img + at + 4, ARM64_PACIBSP);
	wr32(img + at + 8, ARM64_RETAB);
}

static int patch_apple_root_auth(u8 *img, u64 span, const gh_macho *m)
{
	u64 delta = kc_link_delta(m);
	u64 str, ref, fn, calls[4];
	int applied = 0;

	if (delta == (u64)-1) {
		return 0;
	}

	/* 1. bsd_init()'s call to IOSecureBSDRoot(). */
	str = find_cstring(img, span, "SecureRootName");
	if (str != (u64)-1) {
		ref = find_adrp_add(img, span, delta, delta + str);
		fn = (ref == (u64)-1) ? (u64)-1 : find_function_entry(img, ref);
		if (fn != (u64)-1 &&
		    find_bl_callers(img, span, delta, delta + fn, calls, 4) == 1) {
			wr32(img + calls[0], ARM64_NOP);
			gh_loghex("host root attestation bypassed: ", 1);
			applied++;
		}
	}

	/* 2. APFS's root-hash requirement, answered "no". */
	str = find_cstring(img, span, "is_root_hash_authentication_required");
	if (str != (u64)-1) {
		ref = find_adrp_add(img, span, delta, delta + str);
		fn = (ref == (u64)-1) ? (u64)-1 : find_function_entry(img, ref);
		if (fn != (u64)-1 && rd32(img + fn) == ARM64_BTI_C &&
		    rd32(img + fn + 4) == ARM64_PACIBSP) {
			write_pretend_false(img, fn);
			gh_loghex("root hash authentication relaxed: ", 1);
			applied++;
		}
	}

	return applied;
}

/*
 * Diagnostic handover: run a different program as PID 1.
 *
 * XNU's load_init_program() execs one path -- "/sbin/launchd" in a release
 * kernel -- and no boot-arg or device tree property changes it.  On a machine
 * whose root volume is not (yet) a complete macOS install, that leaves the
 * boot wherever launchd stops, with no way to look around, and the first thing
 * a bring-up needs is a shell.  Linux has init= for exactly this; Gatehouse
 * only edits the image when the caller asks it to (main.c's gh_init=<path>),
 * and never touches the shipped default.
 *
 * The locator proves the byte string it rewrites is the one
 * load_init_program() is about to exec, without hardcoding an address:
 *
 *	1. "load_init_program: attempting to load %s" is the format string of
 *	   the printf() immediately before that exec, and the compiler
 *	   materialises both it and the path argument with the usual
 *	   "adrp xN, <page>; add xN, xN, #<off>" pair, back to back:
 *
 *		adrp	x20, <page>		; the path
 *		add	x20, x20, #<off>
 *		str	x20, [sp]		; argv[0]
 *		adrp	x0, <page>		; the format string
 *		add	x0, x0, #<off>
 *		bl	printf
 *		mov	x0, x20
 *		bl	load_init_program_at_path
 *
 *	   so the path is the adrp+add pair eight bytes before the format
 *	   string's, and the format string itself must be referenced exactly
 *	   once (a second reference means the shape is not what we expect).
 *	2. what that pair resolves to must look like the thing we are about to
 *	   overwrite: a NUL-terminated absolute path in the image.
 *	3. the replacement must fit in the space the shipped path occupies
 *	   (14 bytes plus its NUL), so the strings that follow it -- the kernel
 *	   uses the neighbours too -- are never disturbed.
 *
 * Any deviation from that shape and the image is left alone rather than
 * half-patched.
 */
static const char init_fmt[] =
    "load_init_program: attempting to load %s\n";

/* Decode "adrp xN, <page>"; return the page address, or (u64)-1. */
static u64 adrp_page(const u8 *img, u64 at, u64 delta, u32 *reg)
{
	u32 insn = rd32(img + at);
	i64 imm;

	if ((insn & 0x9f000000u) != 0x90000000u) {
		return (u64)-1;
	}
	imm = (i64)((((u64)(insn >> 5) & 0x7ffffu) << 2) | ((insn >> 29) & 3u));
	if (imm & (1 << 20)) {
		imm -= (1 << 21);
	}
	*reg = insn & 0x1fu;
	return ((delta + at) & PAGE_MASK) + (u64)(imm << 12);
}

/* Decode the "add xN, xN, #imm" that pairs with it; return the address. */
static u64 adrp_add_target(const u8 *img, u64 at, u64 page, u32 reg)
{
	u32 insn = rd32(img + at);

	if ((insn & 0x7f000000u) != 0x11000000u ||	/* ADD (immediate) */
	    (insn & 0x80000000u) == 0u ||		/* 64-bit form */
	    ((insn >> 22) & 3u) != 0u ||			/* no shift */
	    (insn & 0x1fu) != reg ||			/* destination ... */
	    ((insn >> 5) & 0x1fu) != reg) {		/* ... and source */
		return (u64)-1;
	}
	return page + ((insn >> 10) & 0xfffu);
}

int gh_patch_init_program(u8 *img, u64 span, const gh_macho *m,
    const char *path)
{
	u64 delta = kc_link_delta(m);
	u64 fstr, first = (u64)-1, page, str = (u64)-1;
	u64 i, k, n, orig, hits;
	u32 refs = 0, reg;

	if (delta == (u64)-1 || path == 0 || path[0] != '/') {
		return 0;
	}
	n = gh_strlen(path);

	/* The format string must exist and be referenced exactly once. */
	fstr = find_cstring(img, span, init_fmt);
	if (fstr == (u64)-1) {
		return 0;
	}
	for (i = 0; i + 8 <= span; i += 4) {
		u32 r;

		page = adrp_page(img, i, delta, &r);
		if (page == (u64)-1) {
			continue;
		}
		if (adrp_add_target(img, i + 4, page, r) == delta + fstr) {
			refs++;
			if (first == (u64)-1) {
				first = i;
			}
		}
	}
	if (refs != 1) {
		return 0;
	}

	/*
	 * The path is materialised by its own adrp+add just ahead of the
	 * format string's -- with the argv[0] store between the two pairs --
	 * so walk back over the instructions preceding the format reference
	 * and keep the pair that really does resolve to a NUL-terminated
	 * absolute path.  Exactly one of them may, or the shape is not the one
	 * this patch was written against.
	 */
	for (hits = 0, k = 1; k <= 6 && first >= 4 * k; k++) {
		u64 at = first - 4 * k, cand, off;

		page = adrp_page(img, at, delta, &reg);
		if (page == (u64)-1) {
			continue;
		}
		cand = adrp_add_target(img, at + 4, page, reg);
		if (cand == (u64)-1 || cand < delta) {
			continue;
		}
		off = cand - delta;
		if (off >= span || img[off] != '/') {
			continue;
		}
		for (orig = 0; off + orig < span && img[off + orig] != 0 &&
		    orig < 256; orig++) {
		}
		if (orig == 0 || orig == 256) {
			continue;
		}
		hits++;
		str = cand;
	}
	if (hits != 1) {
		return 0;
	}
	i = str - delta;				/* image offset of the path */
	for (orig = 0; i + orig < span && img[i + orig] != 0 &&
	    orig < 256; orig++) {
	}

	/* The replacement has to fit in the space the shipped path occupies,
	 * so the strings that follow it are never disturbed. */
	if (n > orig) {
		return 0;
	}

	gh_memcpy(img + i, path, n + 1);

	return 1;
}

/*
 * gh_patch_init_argument - choose what PID 1 gets as its one argument.
 *
 * load_init_program_at_path() copies the init program's path to the scratch
 * page as argv[0], and -- only when RB_SINGLE is set -- a second string as
 * argv[1].  XNU ships that second string as "-s" and bounds it to three
 * characters ("cmp xN, #4"), so a shell starts with nowhere to read from:
 * PID 1 is created without file descriptors, and "-s" means "read a script
 * from stdin".
 *
 * A rescue shell wants a path there instead.  "sh /dev/console" makes the
 * shell open the console itself and read its commands from it, which is the
 * only way to reach a prompt without a descriptor of our own; the first line
 * typed can then be "exec >/dev/console 2>&1" and the rest of the session is
 * ordinary.  So re-point the argument's adrp+add at the replacement string
 * and widen the bound to fit it.  Nothing else about init changes.
 *
 * Locator: the "add xN, x0, #1; cmp xN, #4" pair that bounds the argument is
 * unique in the whole collection (it is the only place that bounds a strlen
 * result to four).  That comparison is not a bespoke length check: it is the
 * inlined __copyout_chk() test for the copyout() of the "-s" literal, whose
 * compile-time object size is three.  The string about to be copied is the
 * adrp+add pair in the window just before it, and must read "-s"; anything
 * else is a shape this patch does not understand, and it refuses.
 *
 * The replacement cannot be one of the kernel's own strings: the image has no
 * NUL-terminated "/dev/console" (the one that exists is inside a packed
 * string table), so the caller reserves a slot for it in the loaded window,
 * outside the image, and passes its offset.  This writes the bytes too, so
 * there is a single place that decides what PID 1 receives.
 */
int gh_patch_init_argument(u8 *img, u64 span, u64 win, const gh_macho *m,
    const char *arg, u64 arg_off)
{
	u64 delta = kc_link_delta(m);
	u64 site = (u64)-1, pair = (u64)-1, i, n;
	u32 reg = 0, pair_reg = 0, w;
	int found = 0;

	if (delta == (u64)-1 || arg == 0 || arg[0] != '/') {
		return 0;
	}
	n = gh_strlen(arg);
	if (n == 0 || n + 1 > 0xfffu) {
		return 0;
	}
	/* The string goes after the image and stays inside the window. */
	if (arg_off < span || arg_off + n + 1 > win) {
		return 0;
	}

	/* The one "add xN, x0, #1; cmp xN, #4" in the image. */
	for (i = 0; i + 8 <= span; i += 4) {
		u32 a = rd32(img + i);
		u32 c = rd32(img + i + 4);
		u32 r;

		if ((a & 0xffc00000u) != 0x91000000u ||	/* add (immediate) */
		    ((a >> 5) & 0x1fu) != 0u ||		/* from x0 ... */
		    ((a >> 10) & 0xfffu) != 1u) {	/* ... plus one */
			continue;
		}
		r = a & 0x1fu;
		if (r == 31 || (c & 0xffc00000u) != 0xf1000000u ||	/* cmp */
		    (c & 0x1fu) != 31u ||			/* xzr */
		    ((c >> 5) & 0x1fu) != r ||
		    ((c >> 10) & 0xfffu) != 4u) {
			continue;
		}
		if (site != (u64)-1) {
			return 0;
		}
		site = i;
	}
	if (site == (u64)-1) {
		return 0;
	}

	/* ... and the "-s" its result is about to be bounds-checked against. */
	i = site;
	while (i >= 4 && site - i < 96) {
		u64 page, t, hit;

		i -= 4;
		page = adrp_page(img, i, delta, &reg);
		if (page == (u64)-1) {
			continue;
		}
		t = adrp_add_target(img, i + 4, page, reg);
		if (t == (u64)-1 || t < delta) {
			continue;
		}
		hit = t - delta;
		if (hit + 3 > span || img[hit] != '-' || img[hit + 1] != 's' ||
		    img[hit + 2] != 0) {
			continue;
		}
		if (found) {
			return 0;
		}
		found = 1;
		pair = i;
		pair_reg = reg;
	}
	if (!found) {
		return 0;
	}

	/* The replacement has to be in the image, and unambiguous. */
	gh_memcpy(img + arg_off, arg, n + 1);

	/* Re-point "adrp xN, <page>; add xN, xN, #<off>" at it. */
	{
		i64 off = (i64)((delta + arg_off) & PAGE_MASK) -
		    (i64)((delta + pair) & PAGE_MASK);
		u32 pages;

		if (off & 0xfff) {
			return 0;
		}
		off >>= 12;
		if (off < -(1 << 20) || off >= (1 << 20)) {
			return 0;
		}
		pages = (u32)(off & 0x1fffff);
		w = 0x90000000u | (((pages >> 2) & 0x7ffffu) << 5) |
		    ((pages & 3u) << 29) | pair_reg;
		wr32(img + pair, w);
		w = 0x91000000u | (((u32)((delta + arg_off) & 0xfff)) << 10) |
		    (pair_reg << 5) | pair_reg;
		wr32(img + pair + 4, w);
	}

	/*
	 * Widen the bound to the replacement's length plus its NUL, plus one:
	 * this is the inlined __copyout_chk() test, which panics when
	 * "chk_size < len", and the compiler turned that into
	 * "cmp len, #chk_size + 1; b.hs panic".
	 */
	w = rd32(img + site + 4);
	w = (w & ~0xffc00u) | ((u32)(n + 2) << 10);
	wr32(img + site + 4, w);

	return 1;
}

/*
 * image4 "ignition blob" sysctl.
 *
 * macOS 27 runs the Darwin Ignition Sequence before the first user process
 * reaches main().  Its configuration step opens with
 *
 *	sysctlbyname("security.mac.img4.ignition_blob", ...)
 *
 * which AppleImage4 answers by asking the SEP for an Image4 blob and waiting
 * for the answer (_darwin_trap_ignition_get_blob spins on a completion flag
 * before it can copy the blob out).  There is no SEP behind this platform, so
 * the answer never comes: the sysctl never returns, and since PID 1 is the only
 * user process, userland stops dead before launchd ever runs.  The same call is
 * the first thing every later process makes, so every one of them hangs there
 * too.
 *
 * A machine where the blob genuinely is not available returns ENOENT from the
 * handler, and dyld has an explicit path for that: it logs "ignition blob not
 * available" and continues with the reduced attestation this platform can offer
 * anyway.  We reach that path by taking the leaf out of the sysctl tree, which
 * makes the name lookup itself fail with ENOENT.  The name is a single string
 * literal referenced exactly once, by the sysctl_oid that registers the node, so
 * renaming it cannot disturb the handler, the Mach trap that serves the same
 * blob, or any other sysctl.
 */
static int patch_apple_image4_ignition_sysctl(u8 *img, u64 span)
{
	static const char name[] = "ignition_blob";
	const u64 n = sizeof(name) - 1;
	u64 hits = 0, off = 0, i;

	for (i = 1; i + n + 1 <= span; i++) {
		if (img[i - 1] != 0 || img[i + n] != 0) {
			continue;
		}
		if (gh_memcmp(img + i, name, n) != 0) {
			continue;
		}
		hits++;
		off = i;
	}
	if (hits != 1) {
		gh_log("ignition blob: sysctl leaf not unique, left alone\n");
		return 0;
	}
	img[off + n - 1] = 'x';		/* "ignition_blob" -> "ignition_blox" */
	gh_loghex("image4 ignition-blob sysctl masked at ", off);
	return 1;
}

/*
 * Let a crashing process leave a core behind.
 *
 * XNU asks the MAC framework before it writes a core, and AMFI's
 * core_dump_policy() answers EPERM for anything it does not recognise as
 * entitled.  On a bring-up guest that answer is the difference between a
 * crash that explains itself and one that does not: the process aborts,
 * nothing is written, and the reason string is gone with its address space.
 * The deny path is a single "mov w0, #1" right after the printf() that says
 * "AMFI: Denying core dump for pid %d (%s)"; the allow paths return 0.  The
 * locator follows the format string to that printf and rewrites only the
 * answer, leaving the policy, the message and every other MAC decision as
 * shipped.
 *
 * This is a diagnostic, not a security posture: it makes every process's
 * core eligible, which is exactly what a bring-up wants and exactly what
 * must be reverted (or gated on an opt-in) before this machine is anything
 * but a development target.
 */
static int patch_amfi_core_dump(u8 *img, u64 span, const gh_macho *m)
{
	static const char fmt[] = "AMFI: Denying core dump for pid %d (%s)";
	u64 delta = kc_link_delta(m);
	u64 str, ref, at;

	if (delta == (u64)-1) {
		return 0;
	}
	str = find_cstring(img, span, fmt);
	if (str == (u64)-1) {
		gh_uart_puts("core dump: AMFI message not found\n");
		return 0;
	}
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1) {
		gh_uart_puts("core dump: AMFI message reference not found\n");
		return 0;
	}
	/*
	 *	adrp	x0, <page>		; the message
	 *	add	x0, x0, #<off>
	 *	bl	printf
	 *	mov	w0, #1			; "denied"
	 */
	at = ref + 12;
	if (at + 4 > span ||
	    (rd32(img + ref + 8) & 0xfc000000u) != 0x94000000u ||
	    rd32(img + at) != 0x52800020u) {
		gh_uart_puts("core dump: AMFI shape unexpected, left alone\n");
		return 0;
	}
	wr32(img + at, ARM64_MOV_W0_0);
	gh_loghex("AMFI core-dump policy allows dumps: ", 1);
	return 1;
}

/*
 * Do not let AMFI ask the platform for the AppleKeyStore service table.
 *
 * AMFI calls callPlatformFunction("AKSKernelServices") (AKS_services()).  In
 * this environment that dispatch enters AppleVPKeyStore, which takes its
 * IOCommandGate and then sleeps on an AppleARMPlatform mutex, so the key-store
 * work-loop gate stays held.  powerd then blocks opening the key store
 * (MKBDeviceUnlockedSinceBoot -> aks_get_lock_state -> IOServiceOpen), so it
 * never services com.apple.PowerManagement.control, and loginwindow blocks in
 * SLSSetLoginwindowConnection -> SLSUpdateSystemActivityWithLocation ->
 * IOHIDPostEvent.  No session/UI is ever created; the screen stays black.
 *
 * AMFI already handles a failed lookup ("unable to get AKSKernelServices" /
 * "const kks_services_t *AKS_services()"), so answer the call as failed
 * instead of dispatching it.  The call is an authenticated indirect call right
 * after the "AKSKernelServices" string is turned into an OSSymbol, followed by
 * "cbz w0"; rewrite that one instruction to "mov w0, #1" and the cbz takes
 * AMFI's error path.  The locator verifies the shape and leaves anything else
 * alone.
 */
static int patch_amfi_aks_services(u8 *img, u64 span, const gh_macho *m)
{
	static const char name[] = "AKSKernelServices";
	u64 delta = kc_link_delta(m);
	u64 str, ref, at, q;

	if (delta == (u64)-1) {
		return 0;
	}
	str = find_cstring(img, span, name);
	if (str == (u64)-1) {
		gh_uart_puts("aks: string not found\n");
		return 0;
	}
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1) {
		gh_uart_puts("aks: reference not found\n");
		return 0;
	}
	for (at = ref; at + 8 <= span && at < ref + 0x100; at += 4) {
		/* BLRAA Xt, Xn: the authenticated indirect call. */
		if ((rd32(img + at) & 0xfffffc00u) != 0xd73f0800u) {
			continue;
		}
		/* It is followed by "cbz w0, <success path>". */
		if ((rd32(img + at + 4) & 0xff00001fu) != 0x34000000u) {
			continue;
		}
		wr32(img + at, 0x52800020u);	/* mov w0, #1 */
		/*
		 * The shipped failure path then authenticates the cached-
		 * services global (never populated here) with autda, which
		 * PAC-panics on the NULL pointer: ldr x16, [x19]; autda x16,
		 * x17; xpacd; cmp; brk.  Skip that check and go straight to
		 * the epilogue, which returns the (zero) loaded pointer.
		 */
		for (q = at + 4; q + 4 <= span && q < at + 0xa0; q += 4) {
			if (rd32(img + q) == 0xdac11a30u &&
			    rd32(img + q - 12) == 0xf9400270u) {
				wr32(img + q, 0x14000006u);	/* b +0x18 */
				break;
			}
		}
		gh_loghex("AMFI AKSKernelServices -> fail: ", 1);
		return 1;
	}
	gh_uart_puts("aks: call shape unexpected, left alone\n");
	return 0;
}

/*
 * Do not wait on the host "SecureRoot" platform function.
 *
 * AppleVPKeyStore implements callPlatformFunction("AKSKernelServices") by
 * calling callPlatformFunction("SecureRoot") inside its command-gate action.
 * "SecureRoot" is a host service (like "SecureRootName"): no provider is
 * registered in this environment, and AppleARMPE::callPlatformFunction spins
 * on a completion flag waiting for one.  While it spins it holds the key-store
 * gate, so powerd's aks_get_lock_state -> IOServiceOpen blocks, powerd stops
 * servicing com.apple.PowerManagement.control, and loginwindow blocks in
 * SLSSetLoginwindowConnection -> SLSUpdateSystemActivityWithLocation.
 *
 * The call sites ignore the result (they release the symbol and continue), so
 * skip the dispatch: NOP the authenticated indirect call that
 * IOPlatformExpert::callPlatformFunction is invoked through.  It is found by
 * the "SecureRoot" string, its adrp+add, and the "movk x16, #0x988" PAC
 * modifier that immediately precedes the blraa.  The AppleARMPE comparison of
 * the same name uses a different modifier and is left alone.
 */
static int patch_apple_secure_root(u8 *img, u64 span, const gh_macho *m)
{
	static const char name[] = "SecureRoot";
	const u64 len = sizeof(name) - 1;
	u64 delta = kc_link_delta(m);
	u64 i, ref, q;
	int sites = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	for (i = 0; i + len < span; i++) {
		if (img[i] != (u8)name[0]) {
			continue;
		}
		if (gh_memcmp(img + i, name, len) != 0 || img[i + len] != 0) {
			continue;
		}
		ref = find_adrp_add(img, span, delta, delta + i);
		if (ref == (u64)-1) {
			continue;
		}
		for (q = ref + 4; q + 8 <= span && q < ref + 0x120; q += 4) {
			if ((rd32(img + q) & 0xfffffc00u) != 0xd73f0800u) {
				continue;	/* not BLRAA */
			}
			if (rd32(img + q - 4) != 0xf2e13110u &&
			    (rd32(img + q - 4) & 0xffffffe0u) != 0xf2e13100u) {
				continue;	/* not the callPlatformFunction PAC */
			}
			wr32(img + q, ARM64_NOP);
			sites++;
			break;
		}
	}
	gh_loghex("vm platform SecureRoot calls skipped: ", (u64)sites);
	return sites;
}

/*
 * Boot probes for the display swap path.
 *
 * The guest has a paravirtual display but never presents a frame.  The first
 * question is whether WindowServer submits a swap at all, and if so how far
 * the guest's IOMobileFramebuffer/AppleParavirtDisplay path gets before it
 * stops.  Each site below is a prologue `mov` whose only effect is a register
 * copy; replacing it with `hvc #0x4d0N` traps to Gatehouse (lib.c emulates
 * the copy and resumes).  A probe changes nothing observable to the guest and
 * can be removed once the path is understood.
 */
static int patch_probe(u8 *img, u64 span, const char *name,
		       const u32 *pat, u32 n, u32 target_off, u32 expected,
		       u32 imm)
{
	u64 off = find_pattern(img, span, pat, n);
	u64 at;

	if (off == (u64)-1) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" pattern not found\n");
		return 0;
	}
	at = off + target_off;
	if (at + 4 > span) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" outside image\n");
		return 0;
	}
	if (rd32(img + at) != expected) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" unexpected instruction, left alone\n");
		return 0;
	}
	wr32(img + at, 0xd4000002u | ((imm & 0xffffu) << 5));
	gh_uart_puts("probe: ");
	gh_uart_puts(name);
	gh_uart_puts(" armed\n");
	return 1;
}

static int patch_probe_symbol(u8 *img, u64 span, const gh_macho *m,
    const char *name, const char *symbol, u32 target, u32 mask,
    u32 window, u32 imm)
{
	u64 fn = find_symbol_offset(m, symbol, 0);
	u64 off, hit = (u64)-1;
	u32 hits = 0;

	if (fn == (u64)-1) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" symbol not found\n");
		return 0;
	}
	for (off = 0; off < window && fn + off + 4 <= span; off += 4) {
		if ((rd32(img + fn + off) & mask) != (target & mask)) {
			continue;
		}
		if (hits == 0) {
			hit = fn + off;
		}
		hits++;
	}
	if (hits != 1) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(hits ? " target ambiguous\n" :
		    " target not found\n");
		return 0;
	}
	wr32(img + hit, ARM64_HVC(imm));
	gh_uart_puts("probe: ");
	gh_uart_puts(name);
	gh_uart_puts(" armed\n");
	return 1;
}

static int patch_probe_va(u8 *img, u64 span, const gh_macho *m,
    const char *name, u64 va, u32 expected, u32 imm)
{
	u64 off;

	if (va < m->link_base || va - m->link_base + 4 > span) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" outside image\n");
		return 0;
	}
	off = va - m->link_base;
	if (rd32(img + off) != expected) {
		gh_uart_puts("probe: ");
		gh_uart_puts(name);
		gh_uart_puts(" unexpected instruction, left alone\n");
		return 0;
	}
	wr32(img + off, ARM64_HVC(imm));
	gh_uart_puts("probe: ");
	gh_uart_puts(name);
	gh_uart_puts(" armed\n");
	return 1;
}

/*
 * The default-fb helper stores width/height/flag back into the object at
 * the gate, so those `this` offsets have to move with the structure.  Read
 * them out of create_default_fb_surface() instead of assuming one build's
 * layout: the prologue loads w20/w21 from two adjacent words, and the gate
 * loads an 8-bit flag whose offset is materialised just before the load.
 */
static void discover_fb_offsets(const u8 *img, u64 span, const gh_macho *m)
{
	static const char symbol[] =
	    "__ZN25IOMobileFramebufferLegacy25create_default_fb_surfaceEv";
	u64 fn = find_symbol_offset(m, symbol, 0);
	u64 i;

	if (fn == (u64)-1) {
		return;
	}
	for (i = 0; i + 8 <= 0x80 && fn + i + 8 <= span; i += 4) {
		u32 a = rd32(img + fn + i);
		u32 b = rd32(img + fn + i + 4);
		u32 aw, bw;

		if ((a & 0xffc003ffu) != 0xb9400014u ||
		    (b & 0xffc003ffu) != 0xb9400015u) {
			continue;
		}
		aw = ((a >> 10) & 0xfffu) * 4;
		bw = ((b >> 10) & 0xfffu) * 4;
		if (bw == aw + 4) {
			gh_fb_off_w = aw;
			gh_fb_off_h = bw;
			break;
		}
	}
	for (i = 8; i + 8 <= 0x100 && fn + i + 8 <= span; i += 4) {
		u32 mz, imm16, shift;

		if (rd32(img + fn + i) != 0x39400108u ||	/* ldrb w8,[x8] */
		    (rd32(img + fn + i + 4) & 0xfff8001fu) != 0x36000008u) {
			continue;
		}
		mz = rd32(img + fn + i - 8);
		if ((mz & 0xff800000u) == 0x52800000u &&	/* movz w8 */
		    (mz & 0x1fu) == 8 &&
		    mov_imm(mz, &imm16, &shift) && shift == 0) {
			gh_fb_off_flag = imm16;
			break;
		}
	}
}

static int patch_swap_probes(u8 *img, u64 span, const gh_macho *m)
{
	/* build_userspace_exit_reason */
	static const u32 exit_reason[] = {
	    0xd503237fu, 0xd101c3ffu, 0xa90267fau, 0xa9035ff8u,
	    0xa90457f6u, 0xa9054ff4u, 0xa9067bfdu, 0x910183fdu,
	    0xaa0503f7u, 0xaa0403f8u, 0xaa0303f5u, 0xaa0203f4u,
	    0xaa0003f6u,
	};
	int applied = 0;

	discover_fb_offsets(img, span, m);
	applied += patch_probe_symbol(img, span, m, "swap_submit",
	    "__ZN25IOMobileFramebufferLegacy11swap_submitEP12IOMFBSwapRecP12IOUserClientPj",
	    0xaa0103f6u, 0xffffffffu, 0x40, 0x4d01u);
	applied += patch_probe_symbol(img, span, m, "swap_queue",
	    "__ZN25IOMobileFramebufferLegacy10swap_queueEP18IOMFBSwapIORequest",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d02u);
	applied += patch_probe_symbol(img, span, m, "swap_begin_gated",
	    "__ZN20AppleParavirtDisplay16swap_begin_gatedEv",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d03u);
	applied += patch_probe_symbol(img, span, m, "swap_complete_gated",
	    "__ZN25IOMobileFramebufferLegacy19swap_complete_gatedEb",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d04u);
	applied += patch_probe_symbol(img, span, m,
	    "program_hardware_swap_gated",
	    "__ZN20AppleParavirtDisplay27program_hardware_swap_gatedEP9IOSurface",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d05u);
	applied += patch_probe_symbol(img, span, m, "uc_swap_start",
	    "__ZN29IOMobileFramebufferUserClient10swap_startEPj",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d06u);
	applied += patch_probe_symbol(img, span, m, "uc_swap_submit",
	    "__ZN29IOMobileFramebufferUserClient11swap_submitEP12IOMFBSwapRecj",
	    0xaa0003f4u, 0xffffffffu, 0x40, 0x4d07u);
	applied += patch_probe_symbol(img, span, m, "note_vbl_ISR",
	    "__ZN25IOMobileFramebufferLegacy12note_vbl_ISREj",
	    0xaa0103f5u, 0xffffffffu, 0x40, 0x4d08u);
	applied += patch_probe_symbol(img, span, m,
	    "swapping_client_did_start",
	    "__ZN25IOMobileFramebufferLegacy25swapping_client_did_startEP29IOMobileFramebufferUserClient",
	    0xaa0003f3u, 0xffffffffu, 0x40, 0x4d09u);
	applied += patch_probe_symbol(img, span, m, "iomfb_swap_start",
	    "__ZN25IOMobileFramebufferLegacy10swap_startEPjP12IOUserClient",
	    0xaa0103f3u, 0xffffffffu, 0x40, 0x4d0au);
	applied += patch_probe_symbol(img, span, m, "uc_externalMethod",
	    "__ZN29IOMobileFramebufferUserClient14externalMethodEjP31IOExternalMethodArgumentsOpaque",
	    0xaa0203f4u, 0xffffffffu, 0x40, 0x4d0bu);
	applied += patch_probe_symbol(img, span, m, "pvg_start_hw_block",
	    "____ZN20AppleParavirtDisplay14start_hardwareEv_block_invoke",
	    0xaa0003f4u, 0xffffffffu, 0x40, 0x4d0cu);
	/*
	 * Why does a process abort?  build_userspace_exit_reason() receives
	 * the reason string of every abort_with_payload(); probe 27 prints it.
	 */
	applied += patch_probe(img, span, "build_userspace_exit_reason",
			       exit_reason,
			       (u32)(sizeof(exit_reason) / 4), 0x30,
			       0xaa0003f6u, 0x4d1bu);
	/*
	 * Signal delivery probe on _thread_issignal (the original pattern
	 * anchor; probe 28 logs SIGABRT deliveries).
	 */
	applied += patch_probe_symbol(img, span, m, "threadsignal",
	    "_thread_issignal", 0xd503237fu, 0xffffffffu, 0x10, 0x4d1cu);
	/*
	 * The three create_default_fb_surface probes are located through the
	 * function symbol, then matched to their instruction shape inside the
	 * body so prologue growth and changed branch distances do not matter.
	 * Arm the two later sites before rewriting the gate.
	 */
	applied += patch_probe_symbol(img, span, m,
	    "create_default_fb_surface_obj",
	    "__ZN25IOMobileFramebufferLegacy25create_default_fb_surfaceEv",
	    0xb40006d6u, 0xffffffffu, 0x180, 0x4d19u);
	applied += patch_probe_symbol(img, span, m, "create_default_fb_region",
	    "__ZN25IOMobileFramebufferLegacy25create_default_fb_surfaceEv",
	    0xb4000280u, 0xffffffffu, 0x180, 0x4d1au);
	/*
	 * The gate itself: `tbz w8, #0` on this[0x1cc0].  The handler (lib.c,
	 * probe 24) logs the real gate inputs and, where they are zero,
	 * supplies them; the cmp/ccmp/b.eq that follows then sees non-zero
	 * width/height and the default framebuffer is built.
	 */
	applied += patch_probe_symbol(img, span, m, "create_default_fb_force",
	    "__ZN25IOMobileFramebufferLegacy25create_default_fb_surfaceEv",
	    0x36000008u, 0xfff8001fu, 0x80, 0x4d18u);

	/*
	 * Temporary path probes for the early kernel-collection code on page
	 * 0xfffffe000a88b000 (freeze right after this page is rewritten on
	 * Pi 5).  Each replaces a simple instruction with HVC and lib.c
	 * emulates it, returning to the next instruction (or branch target).
	 */
	applied += patch_probe_va(img, span, m, "kpage_entry",
	    0xfffffe000a88b468ull, 0xaa0003f3u, 0x4d0du);
	applied += patch_probe_va(img, span, m, "kpage_fallback",
	    0xfffffe000a88b580ull, 0xaa1603e0u, 0x4d0eu);
	applied += patch_probe_va(img, span, m, "kpage_fileset",
	    0xfffffe000a88b5a8ull, 0xcb0e02d4u, 0x4d0fu);
	applied += patch_probe_va(img, span, m, "kpage_cmdscan",
	    0xfffffe000a88b5f0ull, 0x8b0802cdu, 0x4d10u);
	applied += patch_probe_va(img, span, m, "kpage_loop",
	    0xfffffe000a88bb24ull, 0xd2800008u, 0x4d11u);
	applied += patch_probe_va(img, span, m, "kpage_branch",
	    0xfffffe000a88bc54ull, 0x1400011du, 0x4d12u);
	applied += patch_probe_va(img, span, m, "kpage_next",
	    0xfffffe000a88c0c8ull, 0xb4ffa9acu, 0x4d13u);
	applied += patch_probe_va(img, span, m, "kpage_nofileset",
	    0xfffffe000a88b5fcull, 0x52800020u, 0x4d14u);
	applied += patch_probe_va(img, span, m, "kpage_a0d8",
	    0xfffffe000a0d8d48ull, 0x5280000du, 0x4d15u);
	applied += patch_probe_va(img, span, m, "kpage_a0d8_loop",
	    0xfffffe000a0d8d98ull, 0x110005adu, 0x4d16u);
	applied += patch_probe_va(img, span, m, "kpage_a0d8_exit",
	    0xfffffe000a0d9228ull, 0xb4000042u, 0x4d20u);
	applied += patch_probe_va(img, span, m, "kpage_a0d8_ret",
	    0xfffffe000a0d9280ull, 0xd65f03c0u, 0x4d21u);
	applied += patch_probe_va(img, span, m, "kpage_after_a0d8",
	    0xfffffe000a88b644ull, 0xaa1503e0u, 0x4d22u);
	applied += patch_probe_va(img, span, m, "kpage_a6d7_enter",
	    0xfffffe000a6d7900ull, 0xaa0003f3u, 0x4d23u);
	applied += patch_probe_va(img, span, m, "kpage_a6d7_ret",
	    0xfffffe000a6d7a20ull, 0xd65f03c0u, 0x4d24u);
	applied += patch_probe_va(img, span, m, "kpage_after_a6d7",
	    0xfffffe000a88b64cull, 0xd0fe8a08u, 0x4d25u);
	applied += patch_probe_va(img, span, m, "kpage_after_loop",
	    0xfffffe000a88b724ull, 0xb0fe8134u, 0x4d26u);
	applied += patch_probe_va(img, span, m, "kpage_after_memset",
	    0xfffffe000a88b764ull, 0xd0002208u, 0x4d27u);
	applied += patch_probe_va(img, span, m, "kpage_after_hvc",
	    0xfffffe000a88b80cull, 0xd0fe8588u, 0x4d28u);
	applied += patch_probe_va(img, span, m, "kpage_after_actlr",
	    0xfffffe000a88b85cull, 0x9276f900u, 0x4d29u);
	applied += patch_probe_va(img, span, m, "kpage_after_cpufn",
	    0xfffffe000a88b864ull, 0x52800028u, 0x4d2au);
	applied += patch_probe_va(img, span, m, "kpage_cpufn_br",
	    0xfffffe000a88b890ull, 0x350000a8u, 0x4d2bu);
	applied += patch_probe_va(img, span, m, "kpage_before_call",
	    0xfffffe000a88b8c8ull, 0x528001c8u, 0x4d2cu);
	applied += patch_probe_va(img, span, m, "kpage_pre_a0e5",
	    0xfffffe000a88b8dcull, 0xd503201fu, 0x4d2du);
	applied += patch_probe_va(img, span, m, "kpage_post_a0e5",
	    0xfffffe000a88b8e4ull, 0xd0fe8588u, 0x4d2eu);
	applied += patch_probe_va(img, span, m, "kpage_post_9f0c",
	    0xfffffe000a88b9f4ull, 0xb0ffc310u, 0x4d2fu);
	applied += patch_probe_va(img, span, m, "kpage_post_a0ec",
	    0xfffffe000a88ba2cull, 0xb0fe3ea1u, 0x4d30u);
	applied += patch_probe_va(img, span, m, "kpage_post_a0a6",
	    0xfffffe000a88ba4cull, 0x52800200u, 0x4d31u);
	applied += patch_probe_va(img, span, m, "kpage_call1",
	    0xfffffe000a88ba54ull, 0x97f0be6du, 0x4d32u);
	applied += patch_probe_va(img, span, m, "kpage_call2",
	    0xfffffe000a88ba58ull, 0x97ffd982u, 0x4d33u);
	applied += patch_probe_va(img, span, m, "kpage_call3",
	    0xfffffe000a88ba5cull, 0x97dd0b90u, 0x4d34u);
	applied += patch_probe_va(img, span, m, "kpage_call4",
	    0xfffffe000a88ba60ull, 0x97e1270du, 0x4d35u);
	applied += patch_probe_va(img, span, m, "kpage_call5",
	    0xfffffe000a88ba64ull, 0x97dbfc56u, 0x4d36u);
	applied += patch_probe_va(img, span, m, "kpage_post_calls",
	    0xfffffe000a88ba6cull, 0xd0fe4101u, 0x4d37u);
	applied += patch_probe_va(img, span, m, "kpage_post_pan",
	    0xfffffe000a88bdf8ull, 0xd0fe42a1u, 0x4d38u);
	applied += patch_probe_va(img, span, m, "kpage_post_cfg1",
	    0xfffffe000a88be18ull, 0xb0fe3ea1u, 0x4d39u);
	applied += patch_probe_va(img, span, m, "kpage_post_cfg2",
	    0xfffffe000a88be38ull, 0xb0fe3ea1u, 0x4d3au);
	applied += patch_probe_va(img, span, m, "kpage_post_cfg3",
	    0xfffffe000a88be60ull, 0xd0fe8129u, 0x4d3bu);
	applied += patch_probe_va(img, span, m, "kpage_post_daec",
	    0xfffffe000a88bea4ull, 0xd0fe8a08u, 0x4d3cu);
	applied += patch_probe_va(img, span, m, "kpage_post_a83c",
	    0xfffffe000a88bec8ull, 0xaa0003f3u, 0x4d3du);
	applied += patch_probe_va(img, span, m, "kpage_post_c908",
	    0xfffffe000a88bf08ull, 0x90fe8734u, 0x4d3eu);
	applied += patch_probe_va(img, span, m, "kpage_post_c09c",
	    0xfffffe000a88c024ull, 0xb0ffc110u, 0x4d3fu);
	applied += patch_probe_va(img, span, m, "kpage_post_d92c",
	    0xfffffe000a88c060ull, 0x90fe8588u, 0x4d40u);
	applied += patch_probe_va(img, span, m, "kpage_before_loop",
	    0xfffffe000a88c0acull, 0x52805688u, 0x4d41u);
	applied += patch_probe_va(img, span, m, "kpage_sme_cpacr",
	    0xfffffe000a88c38cull, 0x9266f508u, 0x4d42u);
	applied += patch_probe_va(img, span, m, "kpage_sme_smcr",
	    0xfffffe000a88c3a8ull, 0x52800068u, 0x4d43u);
	applied += patch_probe_va(img, span, m, "kpage_sme_rdsvl",
	    0xfffffe000a88c3b4ull, 0x12003d08u, 0x4d44u);
#if GH_MACHINE_BOARD || defined(GH_TRACE_PROBES)
	/* Temporary secondary-boot x25/x26 trace (board builds only). */
	applied += patch_probe_va(img, span, m, "tr_ecpu",
	    0xfffffe0008ad3274ull, 0xaa0003f3u, 0x4d50u);
	applied += patch_probe_va(img, span, m, "tr_pdst",
	    0xfffffe0009f8bd50ull, 0xaa0003f3u, 0x4d51u);
	applied += patch_probe_va(img, span, m, "tr_hvc",
	    0xfffffe0009f8bf5cull, 0xd53b4228u, 0x4d52u);
	applied += patch_probe_va(img, span, m, "tr_lkpre",
	    0xfffffe0009f8bf7cull, 0xf0006460u, 0x4d53u);
	applied += patch_probe_va(img, span, m, "tr_assert",
	    0xfffffe0009f8bfa0ull, 0x52800021u, 0x4d54u);
	applied += patch_probe_va(img, span, m, "tr_unlkpre",
	    0xfffffe0009f8bfd4ull, 0xf0006460u, 0x4d55u);
	applied += patch_probe_va(img, span, m, "tr_splx",
	    0xfffffe0009f8bfe0ull, 0xaa1403e0u, 0x4d56u);
	applied += patch_probe_va(img, span, m, "tr_endpre",
	    0xfffffe0009f8bfecull, 0x94052b57u, 0x4d57u);
	applied += patch_probe_va(img, span, m, "tr_cbz",
	    0xfffffe0009f8bff8ull, 0xb4000114u, 0x4d58u);
	applied += patch_probe_va(img, span, m, "tr_cb",
	    0xfffffe0009f8c00cull, 0xd73f0911u, 0x4d59u);
	applied += patch_probe_va(img, span, m, "tr_cbnext",
	    0xfffffe0009f8c014ull, 0xb5ffff54u, 0x4d5au);
	applied += patch_probe_va(img, span, m, "tr_ret",
	    0xfffffe0009f8c21cull, 0x14000042u, 0x4d5bu);
	applied += patch_probe_va(img, span, m, "tr_unlock",
	    0xfffffe0009f8c324ull, 0x52800028u, 0x4d5cu);
	applied += patch_probe_va(img, span, m, "tr_mp68",
	    0xfffffe000a0d6d68ull, 0xaa1303e0u, 0x4d5du);
	applied += patch_probe_va(img, span, m, "tr_mp70",
	    0xfffffe000a0d6d70ull, 0x93407e88u, 0x4d5eu);
	applied += patch_probe_va(img, span, m, "tr_mpa0",
	    0xfffffe000a0d6da0ull, 0xaa1303e0u, 0x4d5fu);
	applied += patch_probe_va(img, span, m, "tr_mpac",
	    0xfffffe000a0d6dacull, 0x540000a1u, 0x4d60u);
	applied += patch_probe_va(img, span, m, "tr_vtop",
	    0xfffffe000a0d5c44ull, 0xaa0003e2u, 0x4d61u);
#endif
	applied += patch_probe_va(img, span, m, "panic",
	    0xfffffe000a87d194ull, 0xd503237fu, 0x4dc8u);

	return applied;
}
/*
 * XART host state (see gh.h).  The SEP/EAN is absent, so
 * AppleVirtualPlatformXART::load()/save() cannot reach the native EAN.
 * Rather than stub them to a no-op success, replace the EAN entry points
 * they use with hypercalls to Gatehouse, which serves them from the
 * reserved xART window (gh_xart_state_init).  load()/save() keep their real
 * parse and serialize logic; only the storage I/O is redirected, and the
 * seed blob persists across boots in the window the co-located service
 * mirrors to durable storage.
 */
static int patch_xart_host(u8 *img, u64 span, const gh_macho *m)
{
	static const struct {
		const char *symbol;
		u32 imm;
	} sites[] = {
		{ "__ZN24AppleVirtualPlatformXART3eanEv",
		  GH_XART_HVC | 0u },	/* ean()        */
		{ "__ZN12AppleNVMeEAN10eanGetSizeEj",
		  GH_XART_HVC | 1u },	/* eanGetSize() */
		{ "__ZN12AppleNVMeEAN7eanReadEjPvj",
		  GH_XART_HVC | 2u },	/* eanRead()    */
		{ "__ZN12AppleNVMeEAN8eanWriteEjPvj",
		  GH_XART_HVC | 3u },	/* eanWrite()   */
		{ "__ZN12AppleNVMeEAN7eanSwapEjj",
		  GH_XART_HVC | 4u },	/* eanSwap()    */
	};
	int i, n = 0;

	for (i = 0; i < (int)(sizeof(sites) / sizeof(sites[0])); i++) {
		u64 fo = find_symbol_offset(m, sites[i].symbol, 0);

		if (fo == (u64)-1) {
			gh_uart_puts("xart: symbol missing, left alone: ");
			gh_uart_puts(sites[i].symbol);
			gh_uart_puts("\n");
			continue;
		}
		if (fo + 8 > span ||
		    rd32(img + fo) != ARM64_BTI_C ||
		    rd32(img + fo + 4) != ARM64_PACIBSP) {
			gh_uart_puts("xart: entry shape unexpected, left alone\n");
			continue;
		}
		wr32(img + fo, 0xd4000002u |
		    ((sites[i].imm & 0xffffu) << 5));	/* hvc #imm */
		wr32(img + fo + 4, 0xd65f03c0u);	/* ret */
		n++;
	}
	gh_loghex("xart: EAN entry points -> hypercall: ", (u64)n);
	return n ? 1 : 0;
}

/*
 * The user keybag unlocks through AppleKeyStore's software-seed path because
 * this machine has no SEP/EAN, so safe_xart_is_supported() is false and the
 * escrow stash was never created.  After a successful group unlock
 * AppleVPKeyStore nevertheless asks to delete that stash.  The destroy path
 * requires the stash to be xart-backed and panics with "invalid
 * configuration" (operations_stash.c:809) when it is not:
 *
 *	bl	_stash_is_subject_to_xart
 *	tbz	w0, #0, <panic>		; .cold.1
 *	... xart invalidate + fv destroy ...
 * <cleanup>:
 *	...
 *	ret
 *
 * A stash that was never created needs no teardown, so route the "not subject
 * to xart" case to the normal cleanup/return instead of the panic.  The calls
 * it skips (_xart_invalidate_stash, _fv_stash_destroy) both return 0
 * unconditionally; skipping them is the honest no-op, not a stubbed success.
 */
static int patch_stash_destroy_guard(u8 *img, u64 span, const gh_macho *m)
{
	static const char symbol[] = "_stash_is_subject_to_xart";
	u64 delta = kc_link_delta(m);
	u64 fn, calls[4], fo, cleanup, rel;
	u32 n, i;

	if (delta == (u64)-1) {
		return 0;
	}
	fn = find_symbol_offset(m, symbol, 0);
	if (fn == (u64)-1) {
		gh_uart_puts("stash destroy: symbol not found, left alone\n");
		return 0;
	}
	n = find_bl_callers(img, span, delta, delta + fn, calls, 4);
	for (i = 0; i < n; i++) {
		fo = calls[i] + 4;	/* instruction after the call */
		if (fo + 4 > span ||
		    (rd32(img + fo) & 0xfff8001fu) != 0x36000000u) {
			continue;	/* not "tbz w0, #0, <panic>" */
		}
		cleanup = (u64)-1;
		for (rel = 0; rel < 0x80 && fo + rel + 4 <= span; rel += 4) {
			if (rd32(img + fo + rel) == 0x92800008u) {
				cleanup = fo + rel;	/* mov x8, #-1 */
				break;
			}
		}
		if (cleanup == (u64)-1) {
			continue;
		}
		rel = cleanup - fo;
		if (rel == 0 || (rel & 3) || rel >= (1u << 20)) {
			continue;
		}
		wr32(img + fo, 0x34000000u |
		    (((u32)(rel >> 2) & 0x7ffffu) << 5));	/* cbz w0 */
		gh_loghex("stash destroy: no-xart delete is a no-op: ", 1);
		return 1;
	}
	gh_uart_puts("stash destroy: shape unexpected, left alone\n");
	return 0;
}

/*
 * Give the emulated AES engine physical addresses instead of DART IOVAs.
 *
 * AppleS8000AES looks up the DART mapper in start() and stores it at self+0x1b8
 * (a `str x0,[x20,#440]` immediately before the "using DART Mapper" log), then
 * creates every IODMACommand with it.  The mapper turns each buffer's physical
 * segments into IOVAs in the 0x08xxxxxx window.  This machine has no DART
 * hardware, so that window is meaningless to Gatehouse and the "engine" reads
 * nothing (the key store gets zeros back).  Storing NULL into that field makes
 * IODMACommand take its no-mapper path, so gen64IOVMSegments returns the
 * physical segment, which Gatehouse's AES/XART model can actually read/write.
 */
static int patch_apple_s8000aes_mapper(u8 *img, u64 span, const gh_macho *m)
{
	static const char name[] =
	    "AppleS8000AES::start: using DART Mapper: %p\n";
	u64 delta = kc_link_delta(m);
	u64 str, ref, at;
	u32 insn;

	if (delta == (u64)-1) {
		return 0;
	}
	str = find_cstring(img, span, name);
	if (str == (u64)-1) {
		gh_uart_puts("aes mapper: string not found\n");
		return 0;
	}
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1) {
		gh_uart_puts("aes mapper: reference not found\n");
		return 0;
	}
	/* The mapper store precedes that adrp by 0xc bytes. */
	if (ref < 0xc) {
		return 0;
	}
	at = ref - 0xc;
	insn = rd32(img + at);
	if (insn != 0xf900de80u) {	/* str x0, [x20,#440] */
		gh_loghex("aes mapper: store unexpected: ", insn);
		return 0;
	}
	wr32(img + at, 0xf900de9fu);	/* str xzr, [x20,#440] */
	gh_uart_puts("aes: DART mapper disabled (physical DMA)\n");
	return 1;
}

/*
 * Probe the AES data buffers' real physical addresses.
 *
 * IOAESAccelerator::performAES(IOMemoryDescriptor*, IOMemoryDescriptor*, ...)
 * calls IOMemoryDescriptor::getPhysicalAddress() for src and dst and then
 * branch-tests the result's page alignment.  Log x0 immediately after each
 * call (probe 30 emulates the displaced `sub w8,w8,#1`).  Comparing these
 * with the DPA in the later AES command word gives the DPA->PA delta the
 * engine model must apply.
 */
static int patch_aes_pa_probe(u8 *img, u64 span, const gh_macho *m)
{
	static const char symbol[] =
	    "__ZN16IOAESAccelerator10performAESEP18IOMemoryDescriptorS1_yP7IOAESIV14IOAESOperationP12IOAESKeyDatayyPFvPviES7_";
	u64 fn = find_symbol_offset(m, symbol, 0);
	u64 i;
	int n = 0;

	if (fn == (u64)-1) {
		gh_uart_puts("aes: performAES symbol not found\n");
		return 0;
	}
	/* Each getPhysicalAddress return is followed by ldr w8,[x19,#176];
	 * sub w8,w8,#1; tst x0,x8.  Probe the sub in both instances. */
	for (i = 0; i + 12 <= 0x800 && fn + i + 12 <= span; i += 4) {
		if (rd32(img + fn + i) != 0xb940b268u ||
		    rd32(img + fn + i + 4) != 0x51000508u ||
		    rd32(img + fn + i + 8) != 0xea08001fu) {
			continue;
		}
		wr32(img + fn + i + 4, 0xd4000002u | (0x4d1eu << 5));
		n++;
	}
	if (n) {
		gh_loghex("aes: PA probe armed: ", (u64)n);
	}
	return n ? 1 : 0;
}

/*
 * GICv2 machines: make pexpert's pe_fiq a GICv2 initialiser.
 *
 * pe_init_fiq() (pexpert/arm64/pe_fiq.c) is XNU's early GICv3 driver.  It
 * walks the GICR redistributor frames (GICR_TYPER affinity match, GICR_WAKER
 * wake, GICR_ISENABLER0), then programs the GICv3 system registers
 * (ICC_SRE_EL1, ICC_BPR0_EL1, ICC_PMR_EL1, ICC_CTLR_EL1, ICC_IGRPEN0_EL1).
 * A GICv2 machine has neither redistributors nor those system registers: the
 * ICC_* encodings are UNDEFINED at EL1 on a GIC-400, and EL2 cannot trap an
 * unimplemented sysreg, so the guest really has to use GICv2.
 *
 * The kernel already carries a GICv2 driver -- the AppleARMGIC kext's v2
 * variant, selected by the device tree's "ARM,gicv2" -- and it is entirely
 * memory-mapped.  Only this early function is GICv3-locked, so replace it:
 * keep its mapping of the tree's two regions (GICD and GICC on a v2 machine),
 * skip the GICR walk/wake/SGI block, and program the GICC and GICD registers
 * instead of the ICC_* interface.
 *
 * The mapped bases are already in the globals the function fills in before the
 * point we redirect from, so the stub needs no machine constants and is the
 * same on every GICv2 machine.  Only GICv2 paths are touched; Gatehouse is
 * built for one machine, and on a GICv3 machine this is compiled out.
 */
/*
 * Small AArch64 instruction encoders/decoders shared by the GICv2 fixups and
 * the CPU-feature patches below.  They only cover the handful of forms those
 * patches emit or inspect.
 */
static u64 gh_rd64(const u8 *p)
{
	u64 v = 0;
	u32 i;

	for (i = 0; i < 8; i++)
		v |= (u64)p[i] << (8 * i);
	return v;
}

/* Decode an ADRP's page target (VA). */
static u64 gh_adrp_target(u64 pc, u32 insn)
{
	u64 imm = (u64)(((insn >> 29) & 3u) | (((insn >> 5) & 0x7ffffu) << 2));

	if (imm & (1ull << 20))
		imm -= (1ull << 21);
	return (pc & ~0xfffull) + (imm << 12);
}

/* Encode "adrp <rd>, <target page>". */
static u32 gh_mk_adrp(u64 pc, u64 target, u32 rd)
{
	i64 imm = (((i64)(target & ~0xfffull)) - (i64)(pc & ~0xfffull)) >> 12;
	u32 immlo = (u32)imm & 3u;
	u32 immhi = ((u32)(imm >> 2)) & 0x7ffffu;

	return 0x90000000u | (immlo << 29) | (immhi << 5) | rd;
}

/* Encode "b <target>". */
static u32 gh_mk_b(u64 pc, u64 target)
{
	i64 d = ((i64)target - (i64)pc) >> 2;

	return 0x14000000u | ((u32)d & 0x03ffffffu);
}

/* Encode "bl <target>". */
static u32 gh_mk_bl(u64 pc, u64 target)
{
	i64 d = ((i64)target - (i64)pc) >> 2;

	return 0x94000000u | ((u32)d & 0x03ffffffu);
}

/* Encode "b.<cond> <target>". */
static u32 gh_mk_bcond(u32 cond, u64 pc, u64 target)
{
	i64 d = ((i64)target - (i64)pc) >> 2;

	return 0x54000000u | (((u32)d & 0x7ffffu) << 5) | (cond & 0xfu);
}

/* Encode "cbz/cbnz xRt, <target>" (64-bit register form). */
static u32 gh_mk_cbz_x(u32 rt, u64 pc, u64 target, int nonzero)
{
	i64 d = ((i64)target - (i64)pc) >> 2;

	return (nonzero ? 0xb5000000u : 0xb4000000u) |
	    (((u32)d & 0x7ffffu) << 5) | (rt & 0x1fu);
}

/* Encode "cbz/cbnz wRt, <target>" (32-bit register form). */
static u32 gh_mk_cbz_w(u32 rt, u64 pc, u64 target, int nonzero)
{
	i64 d = ((i64)target - (i64)pc) >> 2;

	return (nonzero ? 0x35000000u : 0x34000000u) |
	    (((u32)d & 0x7ffffu) << 5) | (rt & 0x1fu);
}

/* Encode "adr <rd>, <target>". */
static u32 gh_mk_adr(u64 pc, u64 target, u32 rd)
{
	i64 d = (i64)target - (i64)pc;
	u32 immlo = (u32)d & 3u;
	u32 immhi = ((u32)(d >> 2)) & 0x7ffffu;

	return 0x10000000u | (immlo << 29) | (immhi << 5) | rd;
}

/* Encode "add xRd, xRn, #imm12". */
static u32 gh_mk_add_imm(u32 rd, u32 rn, u32 imm)
{
	return 0x91000000u | ((imm & 0xfffu) << 10) | ((rn & 0x1fu) << 5) |
	    (rd & 0x1fu);
}

/* Decode "str x0, [xRn, #imm]" (64-bit unsigned immediate) to imm. */
static int gh_str_x0_imm(u32 insn, u32 rn, u32 *off)
{
	if ((insn & 0xffc00000u) != 0xf9000000u ||
	    (insn & 0x1fu) != 0 || ((insn >> 5) & 0x1fu) != rn)
		return 0;
	*off = ((insn >> 10) & 0xfffu) * 8u;
	return 1;
}

/* Encode "ldr xRt, [xRn, #off]" (64-bit unsigned immediate). */
static u32 gh_mk_ldr_x(u32 rt, u32 rn, u32 off)
{
	return 0xf9400000u | ((off / 8u) << 10) | (rn << 5) | rt;
}

/* Encode "ldr wRt, [xRn, #off]" (32-bit unsigned immediate). */
static u32 gh_mk_ldr_w(u32 rt, u32 rn, u32 off)
{
	return 0xb9400000u | ((off / 4u) << 10) | (rn << 5) | rt;
}

/* Encode "str wRt, [xRn, #off]" (32-bit unsigned immediate). */
static u32 gh_mk_str_w(u32 rt, u32 rn, u32 off)
{
	return 0xb9000000u | ((off / 4u) << 10) | (rn << 5) | rt;
}

/* Decode a B/BL's target VA. */
static u64 gh_bl_target(u64 pc, u32 insn)
{
	i64 d = (i64)(insn & 0x03ffffffu);

	if (d & (1ll << 25))
		d -= 1ll << 26;
	return (u64)((i64)pc + (d << 2));
}

/* Decode "ldr xRt, [xRn, #imm]" if it is the 64-bit unsigned form. */
static int gh_dec_ldr_x(u32 insn, u32 *rt, u32 *rn, u32 *off)
{
	if ((insn & 0xffc00000u) != 0xf9400000u)
		return 0;
	*rt = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*off = ((insn >> 10) & 0xfffu) * 8u;
	return 1;
}

/* Decode "add xRd, xRn, #imm12" if it is the 64-bit immediate form. */
static int gh_dec_add_imm_x(u32 insn, u32 *rd, u32 *rn, u32 *imm)
{
	if ((insn & 0xff000000u) != 0x91000000u ||
	    ((insn >> 22) & 3u) != 0u)
		return 0;
	*rd = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*imm = (insn >> 10) & 0xfffu;
	return 1;
}

#if GH_GIC_VERSION == 2

/*
 * True when the GICv2 has the Security Extensions enabled.  Gatehouse runs
 * Non-secure at EL2 under TF-A on the Pi, so all SGIs/PPIs (including the
 * arch-timer PPI 27) are Group 1 and are delivered as IRQ, never FIQ; a
 * Non-secure guest cannot write GICD_IGROUPR to move them to Group 0.
 * QEMU's GICv2 without secure=on reports SecurityExtn=0 and keeps the
 * original Group 0/FIQ path.
 */
static int gicv2_ns(void)
{
	volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;

	return (d[1] & (1u << 10)) != 0;	/* GICD_TYPER.SecurityExtn */
}

/*
 * On a Non-secure GICv2, XNU's timer interrupt arrives at sleh_irq() as a
 * normal Group 1 IRQ, not at sleh_fiq().  The early PPI 27 enabled by
 * pe_init_fiq can fire before IOPlatformExpert has published the interrupt
 * handler sleh_irq calls at entry+0x20, and later AppleARMGICv2 just acks
 * and EOIs the unhandled PPI 27.  In both cases rtclock_intr() never runs.
 *
 * Redirect sleh_irq after its common IRQ prologue to a small trampoline in
 * the dead GICR-walk block that pe_fiq leaves unused.  It reads GICC_HPPIR
 * (without acking anything); if PPI 27 is pending it acks GICC_IAR, calls
 * rtclock_intr(), writes GICC_EOIR and rejoins sleh_irq after the external
 * handler call.  Any other interrupt replays the displaced ADRP and takes
 * the normal external-handler path unchanged.
 */
static int patch_irq_timer_gicv2(u8 *img, u64 span, u64 delta, u64 fn,
    u64 fiq, u64 gp_page, u32 gicc_off)
{
	u64 calls[16];
	u32 n, i;
	u64 entry = (u64)-1;
	u64 prologue_off, rt_va, rt_off, tp;
	u64 global_page;
	u32 normal = 14; /* instruction index of normal-path trampoline */

	if (fiq < 4 || (rd32(img + fiq - 4) & 0xfc000000u) != 0x94000000u)
		return 0;
	prologue_off = gh_bl_target(delta + fiq - 4, rd32(img + fiq - 4)) -
	    delta;
	if (prologue_off >= span)
		return 0;

	n = find_bl_callers(img, span, delta, delta + prologue_off, calls,
	    (u32)(sizeof(calls) / sizeof(calls[0])));
	for (i = 0; i < n; i++) {
		u64 e;

		if (calls[i] == fiq - 4)
			continue;		/* sleh_fiq itself */
		e = find_function_entry(img, calls[i]);
		if (e == (u64)-1 || calls[i] != e + 0x14)
			continue;
		if (rd32(img + e + 0x00) != ARM64_PACIBSP ||
		    rd32(img + e + 0x10) != 0x52800061u ||	/* mov w1,#3 */
		    rd32(img + e + 0x40) != 0xd73f0910u ||	/* blraa x8,x16 */
		    rd32(img + e + 0x44) != 0xd538d093u)	/* mrs x19,tpidr */
			continue;
		entry = e;
		break;
	}
	if (entry == (u64)-1 || entry + 0x1c >= span)
		return 0;

	/*
	 * sleh_irq reaches the registered IOPlatformExpert interrupt handler
	 * at entry+0x20 (adrp/ldr x0 global, ldr x16,[x0], ...).  A Non-secure
	 * GICv2 delivers the early timer PPI 27 as Group 1 IRQ, often before
	 * IOPlatformExpert has published that global, so the IRQ must be
	 * recovered *before* the global load.  The adrp at entry+0x18 is
	 * displaced; the normal path replays it and rejoins at entry+0x1c.
	 */
	if ((rd32(img + entry + 0x18) & 0x9f000000u) != 0x90000000u ||
	    (rd32(img + entry + 0x1c) & 0xffc00000u) != 0xf9400000u)
		return 0;
	global_page = gh_adrp_target(delta + entry + 0x18,
	    rd32(img + entry + 0x18));

	/* sleh_fiq's call to rtclock_intr() is at fiq+0x14. */
	if ((rd32(img + fiq + 0x14) & 0xfc000000u) != 0x94000000u)
		return 0;
	rt_va = gh_bl_target(delta + fiq + 0x14, rd32(img + fiq + 0x14));
	rt_off = rt_va - delta;
	if (rt_off >= span || rd32(img + rt_off) != ARM64_PACIBSP)
		return 0;

	tp = fn + 0x110;
	if (tp + 16u * 4u > fn + 0x1f8)
		return 0;

	/*
	 * tramp:
	 *   read GICC_HPPIR; if it is PPI 27, ack IAR, call rtclock_intr(),
	 *   EOI and rejoin sleh_irq after the external-handler call.
	 *   Otherwise replay the displaced ADRP and take the normal path.
	 */
	wr32(img + tp + 0 * 4, gh_mk_adrp(delta + tp + 0 * 4, gp_page, 19));
	wr32(img + tp + 1 * 4, gh_mk_ldr_x(19, 19, gicc_off));
	wr32(img + tp + 2 * 4, gh_mk_ldr_w(9, 19, 0x18));	/* HPPIR */
	wr32(img + tp + 3 * 4, 0x710ffd3fu);	/* cmp w9, #1023 */
	/* Spurious: nothing to ack, rejoin without calling a handler. */
	wr32(img + tp + 4 * 4, 0x54000000u | ((13u - 4u) << 5)); /* b.eq */
	wr32(img + tp + 5 * 4, 0x71006d3fu);	/* cmp w9, #27 */
	wr32(img + tp + 6 * 4, 0x54000001u |
	    ((normal - 6u) << 5));		/* b.ne normal */
	wr32(img + tp + 7 * 4, gh_mk_ldr_w(20, 19, 0x0c));	/* IAR */
	wr32(img + tp + 8 * 4, 0x71006e9fu);	/* cmp w20, #27 */
	wr32(img + tp + 9 * 4, 0x54000001u |
	    ((normal - 9u) << 5));		/* b.ne normal */
	wr32(img + tp + 10 * 4, 0x52800020u);	/* mov w0, #1 */
	wr32(img + tp + 11 * 4, gh_mk_bl(delta + tp + 11 * 4, rt_va));
	wr32(img + tp + 12 * 4, gh_mk_str_w(20, 19, 0x10));	/* EOIR */
	wr32(img + tp + 13 * 4, gh_mk_b(delta + tp + 13 * 4,
	    delta + entry + 0x44));
	/* normal path: replay displaced ADRP x8, global_page; b entry+0x1c */
	wr32(img + tp + normal * 4, gh_mk_adrp(delta + tp + normal * 4,
	    global_page, 8));
	wr32(img + tp + (normal + 1) * 4, gh_mk_b(delta + tp +
	    (normal + 1) * 4, delta + entry + 0x1c));

	/* Redirect sleh_irq after the common IRQ prologue into the trampoline. */
	wr32(img + entry + 0x18, gh_mk_b(delta + entry + 0x18, delta + tp));
	return 1;
}

/*
 * XNU's early FIQ vector (the "pe_fiq" FIQ handler) acks and deactivates its
 * Group 0 interrupt through ICC_IAR0_EL1 / ICC_EOIR0_EL1.  Those system
 * registers do not exist on a GICv2 -- the CPU interface is memory-mapped --
 * and EL2 cannot trap an unimplemented sysreg, so the kernel has to be taught
 * to use GICC there.
 *
 * The handler keeps the acked INTID in x20 and tpidr_el1 in x19, and x8 is
 * free at both access sites.  Replace each sysreg access with a branch to a
 * trampoline that reads the mapped GICC base out of the global pe_init_fiq()
 * already stores at [x22,#1792] and issues the memory-mapped GICC_IAR/EOIR.
 * The trampolines live in the GICR-walk block that patch_pe_fiq_gicv2() skips
 * (fn+0xe0), which is dead code in the same executable text and within branch
 * range of the handler.
 *
 * Returns 1 if the handler was found and patched, 0 otherwise (a later build
 * moved it; then refuse rather than corrupt).
 */
static int patch_fiq_gicv2(u8 *img, u64 span, u64 delta, u64 fn)
{
	u64 o, fiq = (u64)-1, fbase, gp_page, tp1, tp2;
	u32 gicc_off;

	for (o = 0; o + 0x28 <= span; o += 4) {
		if (rd32(img + o) == 0xd538c814u &&		/* mrs x20,icc_iar0_el1 */
		    rd32(img + o + 0x04) == 0xd538d093u &&	/* mrs x19,tpidr_el1 */
		    rd32(img + o + 0x08) == 0xf940ce68u &&	/* ldr x8,[x19,#408] */
		    rd32(img + o + 0x20) == 0xd518c834u &&	/* msr icc_eoir0_el1,x20 */
		    rd32(img + o + 0x24) == 0xd5033fdfu) {	/* isb */
			fiq = o;
			break;
		}
	}
	if (fiq == (u64)-1)
		return 0;

	/*
	 * The mapped GICC base is stored into x22 by the STR at fn+0xcc;
	 * x22's page was loaded by the ADRP at fn+0x28.  The global's offset
	 * within that page moved between kernel builds (1792 in 27.0, 160 in
	 * 27.3), so read it out of the instruction rather than hard-coding it.
	 */
	if ((rd32(img + fn + 0x28) & 0x9f000000u) != 0x90000000u ||
	    !gh_str_x0_imm(rd32(img + fn + 0xcc), 22, &gicc_off))
		return 0;
	gp_page = gh_adrp_target(delta + fn + 0x28, rd32(img + fn + 0x28));

	fbase = delta + fiq;
	tp1 = delta + fn + 0xe0;
	tp2 = tp1 + 20;

	if (tp2 + 16 > delta + fn + 0x1f8)
		return 0;

	/* tramp 1: IAR -> x20, restore x19 = tpidr, back to the handler. */
	wr32(img + fn + 0xe0 + 0x00, gh_mk_adrp(tp1, gp_page, 8));
	wr32(img + fn + 0xe0 + 0x04, gh_mk_ldr_x(8, 8, gicc_off));
	wr32(img + fn + 0xe0 + 0x08, 0xb9400d14u);	/* ldr w20,[x8,#0xc] GICC_IAR */
	wr32(img + fn + 0xe0 + 0x0c, 0xd538d093u);	/* mrs x19, tpidr_el1 */
	wr32(img + fn + 0xe0 + 0x10, gh_mk_b(tp1 + 0x10, fbase + 0x08));

	/* tramp 2: EOI x20, back to the handler's isb. */
	wr32(img + fn + 0xf4 + 0x00, gh_mk_adrp(tp2, gp_page, 8));
	wr32(img + fn + 0xf4 + 0x04, gh_mk_ldr_x(8, 8, gicc_off));
	wr32(img + fn + 0xf4 + 0x08, 0xb9001114u);	/* str w20,[x8,#0x10] GICC_EOIR */
	wr32(img + fn + 0xf4 + 0x0c, gh_mk_b(tp2 + 0x0c, fbase + 0x24));

	/* Redirect the two sysreg accesses into the trampolines. */
	wr32(img + fiq + 0x00, gh_mk_b(fbase, tp1));
	wr32(img + fiq + 0x20, gh_mk_b(fbase + 0x20, tp2));

	/* Non-secure GICv2 delivers the timer as Group 1 IRQ, not FIQ. */
	if (gicv2_ns()) {
		if (patch_irq_timer_gicv2(img, span, delta, fn, fiq,
		    gp_page, gicc_off))
			gh_log("gicv2: NS timer routed through IRQ path\n");
		else
			gh_log("gicv2: NS timer IRQ patch shape unexpected\n");
	}

	return 1;
}

static int patch_pe_fiq_gicv2(u8 *img, u64 span, const gh_macho *m)
{
	/*
	 * Instructions are verified with llvm-mc.  At the stub entry x21 and
	 * x22 still hold the two global-page addresses the function computed
	 * in its prologue; [x21,#GICD_off] is the mapped GICD base and
	 * [x22,#GICC_off] the mapped second region (GICC on a v2 ADT).  The
	 * offsets differ between kernel builds, so they are decoded from the
	 * function's stores below and patched into the stub.
	 */
	static const u32 stub[] = {
		0xf94382c8u,	/* ldr  x8, [x22, #GICC_off]  (patched) */
		0x52800169u,	/* mov  w9, #0xb          EnGrp0|EnGrp1|FIQEn (NS: EnGrp1) */
		0xb9000109u,	/* str  w9, [x8]          GICC_CTLR */
		0x52801fe9u,	/* mov  w9, #0xff */
		0xb9000509u,	/* str  w9, [x8, #4]      GICC_PMR */
		0xb900091fu,	/* str  wzr, [x8, #8]     GICC_BPR */
		0xf9437ea8u,	/* ldr  x8, [x21, #1784]  GICD base */
		0x529fffe9u,	/* movz w9, #0xffff */
		0x72b03fe9u,	/* movk w9, #0x81ff, lsl #16   w9 = 0x81ffffff */
		0xb9008109u,	/* str  w9, [x8, #0x80]   IGROUPR0: PPIs 25-30 Group 0 (ignored NS) */
		0x52a10009u,	/* mov  w9, #0x8000000    PPI 27 */
		0xb9010109u,	/* str  w9, [x8, #0x100]  ISENABLER0: enable PPI 27 */
		0xb940010au,	/* ldr  w10, [x8]         GICD_CTLR */
		0x3200054au,	/* orr  w10, w10, #3      EnableGrp0|EnableGrp1 */
		0xb900010au,	/* str  w10, [x8] */
		0xd503201fu,	/* nop (was msr ICC_IGRPEN0_EL1) */
	};
	u64 delta = kc_link_delta(m);
	u64 str, ref, fn, from, to;
	i64 disp;
	u32 i, gicd_off, gicc_off;

	if (delta == (u64)-1)
		return 0;
	str = find_cstring(img, span, "pe_init_fiq");
	if (str == (u64)-1)
		return 0;
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1)
		return 0;
	fn = find_function_entry(img, ref);
	if (fn == (u64)-1)
		return 0;

	/*
	 * Refuse an image that is not the one this was written for rather
	 * than corrupting it: the GICR walk is entered from the MPIDR read at
	 * +0xd8, and the ICC_* block starts with "mrs x8, icc_sre_el1" at
	 * +0x1f8.  A newer build can move them; then this patch simply does
	 * not apply and the GICv2 boot is not attempted blind.
	 */
	if (rd32(img + fn + 0xd8) != 0xd53800a8u ||	/* mrs x8, mpidr_el1 */
	    rd32(img + fn + 0x1f8) != 0xd538cca8u) {	/* mrs x8, icc_sre_el1 */
		return 0;
	}

	/*
	 * The two mapGICMemory results are stored into the globals at
	 * fn+0xac (x21 -> GICD base) and fn+0xcc (x22 -> GICC base).  Decode
	 * their offsets so the stub works across kernel builds.
	 */
	if (!gh_str_x0_imm(rd32(img + fn + 0xac), 21, &gicd_off) ||
	    !gh_str_x0_imm(rd32(img + fn + 0xcc), 22, &gicc_off))
		return 0;

	/* Skip the GICR walk/wake/SGI block and land on the stub. */
	from = fn + 0xd8;
	to = fn + 0x1f8;
	disp = (i64)(to - from);
	wr32(img + from, 0x14000000u | ((u32)(disp >> 2) & 0x03ffffffu));

	for (i = 0; i < (u32)(sizeof(stub) / sizeof(stub[0])); i++)
		wr32(img + to + 4 * i, stub[i]);
	/* Patch the GICC/GICD global-offset loads for this kernel build. */
	wr32(img + to + 0 * 4, gh_mk_ldr_x(8, 22, gicc_off));
	wr32(img + to + 6 * 4, gh_mk_ldr_x(8, 21, gicd_off));

	/* Also teach the early FIQ vector to use the memory-mapped GICC. */
	patch_fiq_gicv2(img, span, delta, fn);

	return 1;
}

/*
 * AppleARMGICv2's distributor setup uses absolute addresses.
 *
 * The shipped v2 driver has two methods that program GICD_IPRIORITYR and
 * GICD_ITARGETSR:
 *
 *   initSharedInterface()  clears the SPI priority and target bytes
 *   initBankedInterface()  clears the per-CPU SGI/PPI priority and target bytes
 *
 * Both dereference 0x400/0x408/0x800/0x808 as if the distributor were mapped
 * at virtual address zero, then use the real mapped base at [this,#208] for
 * the GICD_CTLR write (and [this,#216] for the GICC).  On a normal kernel the
 * first store faults at 0x408; there is no mapping at VA 0.  The mapped base
 * is already in [this,#208] (filled in by mapGICMemory), so the intent is
 * clear: use it for those registers too.
 *
 * The replacement stubs are exact fits for the two methods' code slots and
 * keep the same BTI landing pad.  They initialize SPIs 32..N-1 (priorities 0,
 * targets all CPUs, Group 1), clear the first eight SGI/PPI priorities and
 * targets, and set:
 *
 *   GICD_CTLR = 3   EnableGrp0 | EnableGrp1
 *   GICC_CTLR = 15  EnableGrp0 | EnableGrp1 | AckCtl | FIQEn
 *
 * The driver was written for a single-group GICv2 (bits 0/1 are just the
 * enable bit when security extensions are absent).  On GIC-400 with security
 * extensions Gatehouse and XNU run Non-secure, so GICC_CTLR bit 0 aliases
 * EnableGrp1 and the other bits are ignored: the timer PPI 27 is Group 1 and
 * arrives as an IRQ, recovered by patch_irq_timer_gicv2().  Without security
 * extensions (QEMU's default) both groups and FIQEn are enabled and the
 * original Group 0/FIQ timer path is kept.  Writing the original 1 would
 * disable Group 1, which is the "horrible side effect" this avoids.
 *
 * Only GICv2 builds patch this; on GICv3 the v2 class is never bound.
 */
static int patch_armgicv2(u8 *img, u64 span)
{
	/* AppleARMGICv2::initSharedInterface() original prologue/loop. */
	static const u32 shared_sig[] = {
		0xd503245fu,	/* bti c */
		0xb940a808u,	/* ldr w8, [x0, #168] */
		0x11000d08u,	/* add w8, w8, #3 */
		0x7100911fu,	/* cmp w8, #0x24 */
		0x54000223u,	/* b.cc */
		0x53027d08u,	/* lsr w8, w8, #2 */
		0x52800109u,	/* mov w9, #8 */
		0xcb080129u,	/* sub x9, x9, x8 */
		0x5280810au,	/* mov w10, #0x408 */
		0xb800155fu,	/* str wzr, [x10], #1 */
	};
	static const u32 shared_stub[] = {
		0xd503245fu,	/* bti c */
		0xb940a808u,	/* ldr w8, [x0, #168] */
		0xf9406809u,	/* ldr x9, [x0, #208]  GICD base */
		0x11000d0au,	/* add w10, w8, #3 */
		0x53027d4au,	/* lsr w10, w10, #2 */
		0x1280000du,	/* mov w13, #-1 */
		0x7100214au,	/* subs w10, w10, #8 */
		0x540000e9u,	/* b.ls skip1 */
		0x9110812bu,	/* add x11, x9, #0x420  IPRIORITYR[32] */
		0x9120812cu,	/* add x12, x9, #0x820  ITARGETSR[32] */
		0xb800457fu,	/* loop1: str wzr, [x11], #4 */
		0xb800458du,	/* str w13, [x12], #4 */
		0x7100054au,	/* subs w10, w10, #1 */
		0x54ffffa1u,	/* b.ne loop1 */
		0x11007d0au,	/* skip1: add w10, w8, #0x1f */
		0x53057d4au,	/* lsr w10, w10, #5 */
		0x7100054au,	/* subs w10, w10, #1 */
		0x540000a9u,	/* b.ls skip2 */
		0x9102112bu,	/* add x11, x9, #0x84  IGROUPR[1] */
		0xb800456du,	/* loop2: str w13, [x11], #4 */
		0x7100054au,	/* subs w10, w10, #1 */
		0x54ffffc1u,	/* b.ne loop2 */
		0x5280006au,	/* skip2: mov w10, #3 */
		0xb900012au,	/* str w10, [x9]  GICD_CTLR */
		0xd65f03c0u,	/* ret */
	};
	/* AppleARMGICv2::initBankedInterface() original body. */
	static const u32 banked_sig[] = {
		0xd503245fu,	/* bti c */
		0x52808008u,	/* mov w8, #0x400 */
		0xb800151fu,	/* str wzr, [x8], #1 */
		0xf110211fu,	/* cmp x8, #0x408 */
		0x54ffffc1u,	/* b.ne */
		0x52810008u,	/* mov w8, #0x800 */
		0x12800009u,	/* mov w9, #-1 */
		0xb8001509u,	/* str w9, [x8], #1 */
		0xf120211fu,	/* cmp x8, #0x808 */
		0x54ffffc1u,	/* b.ne */
		0xf9406c08u,	/* ldr x8, [x0, #216] */
		0x52800069u,	/* mov w9, #3 */
		0xb9000909u,	/* str w9, [x8, #8] */
		0x52801fe9u,	/* mov w9, #0xff */
		0xb9000509u,	/* str w9, [x8, #4] */
		0x52800029u,	/* mov w9, #1 */
		0xb9000109u,	/* str w9, [x8] */
		0xd65f03c0u,	/* ret */
	};
	static const u32 banked_stub[] = {
		0xd503245fu,	/* bti c */
		0xf940680au,	/* ldr x10, [x0, #208]  GICD base */
		0x1280000bu,	/* mov w11, #-1 */
		0xb904015fu,	/* str wzr, [x10, #0x400] */
		0xb904055fu,	/* str wzr, [x10, #0x404] */
		0xb908014bu,	/* str w11, [x10, #0x800] */
		0xb908054bu,	/* str w11, [x10, #0x804] */
		0xf9406c08u,	/* ldr x8, [x0, #216]  GICC base */
		0x52800069u,	/* mov w9, #3 */
		0xb9000909u,	/* str w9, [x8, #8]  GICC_BPR */
		0x52801fe9u,	/* mov w9, #0xff */
		0xb9000509u,	/* str w9, [x8, #4]  GICC_PMR */
		0x528001e9u,	/* mov w9, #0xf  En0|En1|AckCtl|FIQEn */
		0xb9000109u,	/* str w9, [x8]  GICC_CTLR */
		0xd65f03c0u,	/* ret */
		ARM64_NOP,
		ARM64_NOP,
		ARM64_NOP,
	};

	/*
	 * AppleARMGICv2::sendIPI(cpu, deferred) only implements the immediate
	 * path; the deferred argument (used by cpu_signal_deferred() to wake
	 * an idle core with SIGPdeferred) panics with "Deferred IPIs are not
	 * supported by this GIC."  GICv2 has no deferred/retract mechanism:
	 * GICD_SGIR is an immediate doorbell.  The v3 implementation ignores
	 * the flag and sends the SGI anyway, and that is also correct here:
	 * the target's cpu_signal_handler just clears SIGPdeferred, and an
	 * extra wakeup of a core that was not in WFI is harmless.  Leave the
	 * "cpu >= 8" range check and the GICD_SGIR programming untouched;
	 * only turn the early "deferred" branch into a nop.
	 */
	static const u32 sendipi_sig[] = {
		0xd503245fu,	/* bti c */
		0xd503237fu,	/* pacibsp */
		0xd100c3ffu,	/* sub sp, sp, #0x30 */
		0xa9027bfdu,	/* stp x29, x30, [sp, #32] */
		0x910083fdu,	/* add x29, sp, #0x20 */
		0x7100203fu,	/* cmp w1, #8 */
		0x54000162u,	/* b.hs range check */
		0x35000242u,	/* cbnz w2, deferred panic */
	};

	/*
	 * AppleARMGICv2::cancelDeferredIPI(cpu) is a fatal stub too.  GICv2
	 * cannot retract an SGI that has already been sent.  cpu_signal_cancel
	 * clears the pending SIGPdeferred bit before calling us, so a delivered
	 * IPI finds nothing to do; the right implementation of "cancel" is
	 * therefore a return, not a panic.  Keep the BTI landing pad.
	 */
	static const u32 cancel_sig[] = {
		0xd503245fu,	/* bti c */
		0xd503237fu,	/* pacibsp */
		0xd10083ffu,	/* sub sp, sp, #0x20 */
		0xa9017bfdu,	/* stp x29, x30, [sp, #16] */
		0x910043fdu,	/* add x29, sp, #0x10 */
		0x52800fc8u,	/* mov w8, #0x7e */
		0x97fffd03u,	/* bl panic helper */
	};
	static const u32 cancel_stub[] = {
		0xd503245fu,	/* bti c */
		0xd65f03c0u,	/* ret */
		ARM64_NOP,
		ARM64_NOP,
		ARM64_NOP,
		ARM64_NOP,
		ARM64_NOP,
	};
	u64 a, b, s, c;
	u32 i;

	a = find_pattern(img, span, shared_sig,
	    (u32)(sizeof(shared_sig) / sizeof(shared_sig[0])));
	b = find_pattern(img, span, banked_sig,
	    (u32)(sizeof(banked_sig) / sizeof(banked_sig[0])));
	if (a == (u64)-1 || b == (u64)-1)
		return 0;

	for (i = 0; i < (u32)(sizeof(shared_stub) / sizeof(shared_stub[0])); i++)
		wr32(img + a + 4 * i, shared_stub[i]);
	for (i = 0; i < (u32)(sizeof(banked_stub) / sizeof(banked_stub[0])); i++)
		wr32(img + b + 4 * i, banked_stub[i]);

	s = find_pattern(img, span, sendipi_sig,
	    (u32)(sizeof(sendipi_sig) / sizeof(sendipi_sig[0])));
	if (s == (u64)-1)
		gh_loghex("armgicv2: sendIPI deferred signature missing: ", s);
	else
		wr32(img + s + 0x1c, ARM64_NOP);	/* cbnz w2 -> nop */

	c = find_pattern(img, span, cancel_sig,
	    (u32)(sizeof(cancel_sig) / sizeof(cancel_sig[0])));
	if (c == (u64)-1) {
		gh_loghex("armgicv2: cancelDeferredIPI signature missing: ", c);
	} else {
		for (i = 0; i < (u32)(sizeof(cancel_stub) /
		    sizeof(cancel_stub[0])); i++)
			wr32(img + c + 4 * i, cancel_stub[i]);
	}

	return 1;
}
#endif /* GH_GIC_VERSION == 2 */

/*
 * CPU cache-coherency support for non-Apple cores.
 *
 * Stock XNU is built for Apple's coherent fabric: it assumes data-cache
 * lines are 128 bytes (so CleanPoC_DcacheRegion steps by 128 and skips every
 * other line on a 64-byte Cortex-A76), and that non-write-back managed PTEs
 * do not need cache maintenance because the IO fabric snoops the CPU cache.
 * On a generic ARMv8 core neither is true.  The fixes below are deliberately
 * generic: they use the runtime CTR_EL0.DminLine rather than a fixed line
 * size, and they only touch managed DRAM (via XNU's own physmap), never MMIO.
 * Functions and XNU globals are discovered from the image by symbol/pattern,
 * so the patch is not tied to one kernel build or one machine.
 */
struct gh_coher_globals {
	u64 vm_first_phys;
	u64 vm_last_phys;
	u64 ptov_table;
	u64 real_phys_size;
	u64 gphys_base;
	u64 gvirt_base;
};

/* Decode the address of a data global referenced by an ADRP+LDR pair in a
 * small function prologue.  `last_ldr` is indexed by destination register. */
static int gh_track_adrp_ldr(const u8 *img, u64 span, u64 fn, u64 delta,
    u64 limit, u64 *out_ptov, u64 *out_gphys, u64 *out_real,
    u64 *out_gvirt)
{
	u64 adrp_page[32], last_ldr[32];
	u8 adrp_ok[32], ldr_ok[32];
	u64 p;
	int found_ptov = 0, found_gphys = 0, found_real = 0, found_gvirt = 0;
	int want_real = 0;
	u32 i;

	for (i = 0; i < 32; i++) {
		adrp_page[i] = 0;
		last_ldr[i] = 0;
		adrp_ok[i] = 0;
		ldr_ok[i] = 0;
	}
	for (p = 0; p + 4 <= limit && fn + p + 4 <= span; p += 4) {
		u64 pc = delta + fn + p;
		u32 w = rd32(img + fn + p);
		u32 rd, rn, imm, rt, off;
		u64 addr;

		if ((w & 0x9f000000u) == 0x90000000u) {
			rd = w & 0x1fu;
			adrp_page[rd] = gh_adrp_target(pc, w);
			adrp_ok[rd] = 1;
			continue;
		}
		if (!found_ptov && gh_dec_add_imm_x(w, &rd, &rn, &imm) &&
		    rd == rn && adrp_ok[rd]) {
			addr = adrp_page[rd] + (u64)imm;
			if (addr >= delta && addr - delta < span &&
			    (addr & 7u) == 0) {
				*out_ptov = addr;
				found_ptov = 1;
			}
		}
		if (gh_dec_ldr_x(w, &rt, &rn, &off) && adrp_ok[rn]) {
			addr = adrp_page[rn] + (u64)off;
			last_ldr[rt] = addr;
			ldr_ok[rt] = 1;
			if (want_real && rt == 11u) {
				*out_real = addr;
				found_real = 1;
				want_real = 0;
			}
		}
		if (!found_gphys && w == 0xeb090009u && ldr_ok[9]) {
			*out_gphys = last_ldr[9];
			found_gphys = 1;
			want_real = 1;
		}
		if (found_gphys && !found_gvirt && w == 0x8b090100u &&
		    ldr_ok[8]) {
			*out_gvirt = last_ldr[8];
			found_gvirt = 1;
		}
		if (found_ptov && found_gphys && found_real && found_gvirt)
			break;
	}
	return found_ptov && found_gphys && found_real && found_gvirt;
}

static int gh_discover_phystokv(const u8 *img, u64 span, u64 delta,
    const gh_macho *m, struct gh_coher_globals *g)
{
	u64 va, off, fn_va;
	u32 w;

	if (find_symbol_offset(m, "_ml_static_ptovirt", &va) == (u64)-1)
		return 0;
	off = va - delta;
	if (off + 4 > span)
		return 0;
	w = rd32(img + off);
	if ((w & 0xfc000000u) != 0x14000000u &&
	    (w & 0xfc000000u) != 0x94000000u)
		return 0;
	fn_va = gh_bl_target(va, w);
	if (fn_va < delta || fn_va - delta + 0x400 > span)
		return 0;
	return gh_track_adrp_ldr(img, span, fn_va - delta, delta, 0x400,
	    &g->ptov_table, &g->gphys_base, &g->real_phys_size,
	    &g->gvirt_base);
}

static int gh_discover_bzero(const u8 *img, u64 span, u64 delta,
    const gh_macho *m, struct gh_coher_globals *g,
    u64 *entry_off, u64 *post_a_off, u64 *post_b_off,
    u64 *next_va, u64 *unmap_va)
{
	u64 va, off, fn_va, fn, adrp_page[32], last_ldr[32];
	u8 adrp_ok[32], ldr_ok[32];
	u32 w, i;
	u64 p, posts[4];
	u32 np = 0;
	int have_first = 0, have_last = 0;

	if (find_symbol_offset(m, "_bzero_phys", &va) == (u64)-1)
		return 0;
	off = va - delta;
	if (off + 4 > span)
		return 0;
	w = rd32(img + off);
	if ((w & 0xfc000000u) != 0x14000000u)
		return 0;
	fn_va = gh_bl_target(va, w);
	if (fn_va < delta || fn_va - delta + 0x500 > span)
		return 0;
	fn = fn_va - delta;
	if (rd32(img + fn) != ARM64_PACIBSP)
		return 0;

	for (i = 0; i < 32; i++) {
		adrp_page[i] = 0;
		last_ldr[i] = 0;
		adrp_ok[i] = 0;
		ldr_ok[i] = 0;
	}
	for (p = 0; p + 4 <= 0x100 && fn + p + 4 <= span; p += 4) {
		u64 pc = delta + fn + p;
		u32 rd, rn, imm, rt, loff;
		u64 addr;

		w = rd32(img + fn + p);
		if ((w & 0x9f000000u) == 0x90000000u) {
			rd = w & 0x1fu;
			adrp_page[rd] = gh_adrp_target(pc, w);
			adrp_ok[rd] = 1;
			continue;
		}
		if (gh_dec_ldr_x(w, &rt, &rn, &loff) && adrp_ok[rn]) {
			addr = adrp_page[rn] + (u64)loff;
			last_ldr[rt] = addr;
			ldr_ok[rt] = 1;
		}
		if (w == 0xeb08029fu && ldr_ok[8]) {
			g->vm_first_phys = last_ldr[8];
			have_first = 1;
		}
		if (w == 0xfa492282u && ldr_ok[9]) {
			g->vm_last_phys = last_ldr[9];
			have_last = 1;
		}
		(void)rd;
		(void)rn;
		(void)imm;
		if (have_first && have_last)
			break;
	}
	if (!have_first || !have_last)
		return 0;

	{
		u64 post_tgts[16];
		u32 a, b;

		for (p = 0; p + 4 <= 0x500 && fn + p + 4 <= span; p += 4) {
			i64 d;
			u64 tgt;

			w = rd32(img + fn + p);
			if ((w & 0xff00001fu) != 0x34000019u)	/* cbz w25 */
				continue;
			d = (i64)((w >> 5) & 0x7ffffu);
			if (d & (1ll << 18))
				d -= 1ll << 19;
			tgt = delta + fn + p + (u64)(d << 2);
			if (tgt >= delta + fn && tgt < delta + fn + 0x500 &&
			    np < 16u) {
				posts[np] = fn + p;
				post_tgts[np] = tgt;
				np++;
			}
		}
		/* There is another cbz w25 in the middle of the zeroing
		 * loop.  The two post-zeroing sites are the pair that share
		 * the loop-continuation target, with the second falling
		 * through (via a branch) into the first's unmap path. */
		for (a = 0; a < np; a++) {
			for (b = a + 1u; b < np; b++) {
				u32 wb;

				if (post_tgts[a] != post_tgts[b] ||
				    posts[b] + 8u > span)
					continue;
				wb = rd32(img + posts[b] + 4u);
				if ((wb & 0xfc000000u) != 0x14000000u)
					continue;
				if (gh_bl_target(delta + posts[b] + 4u,
				    wb) != delta + posts[a] + 4u)
					continue;
				*entry_off = fn;
				*post_a_off = posts[a];
				*post_b_off = posts[b];
				*next_va = post_tgts[a];
				*unmap_va = delta + posts[a] + 4u;
				return 1;
			}
		}
	}
	return 0;
}

static int gh_range_is_zero(const u8 *img, u64 span, u64 off, u32 len)
{
	u32 i;

	if (off + len > span)
		return 0;
	for (i = 0; i < len; i += 4)
		if (rd32(img + off + i) != 0)
			return 0;
	return 1;
}

/* Find zero padding at the end of an executable segment of the kernel slice
 * (or the image itself for a plain Mach-O).  The Mach-O maps the whole vmsize,
 * including this tail, executable. */
static u64 gh_find_exec_cave(const u8 *img, u64 span, u64 delta,
    const gh_macho *m, u32 need)
{
	u64 slice = m->is_fileset ? m->kslice_fileoff : 0;
	const u8 *hdr, *p, *end;
	u32 ncmds, sizeofcmds, i;
	u64 best = (u64)-1;
	u64 best_size = 0;

	if (m->file == 0 || slice + 32 > m->filesize)
		return (u64)-1;
	hdr = m->file + slice;
	if (rd32(hdr) != 0xfeedfacfu)
		return (u64)-1;
	ncmds = rd32(hdr + 16);
	sizeofcmds = rd32(hdr + 20);
	if (slice + 32 + sizeofcmds > m->filesize)
		return (u64)-1;
	p = hdr + 32;
	end = p + sizeofcmds;
	for (i = 0; i < ncmds; i++) {
		u32 cmd, cmdsz;
		u64 vmaddr, vmsize, filesize, seg_end, file_end;
		u64 starts[2];
		u32 k;

		if (p + 8 > end)
			break;
		cmd = rd32(p);
		cmdsz = rd32(p + 4);
		if (cmdsz < 8 || p + cmdsz > end)
			break;
		if (cmd != 0x19u || cmdsz < 72) {	/* LC_SEGMENT_64 */
			p += cmdsz;
			continue;
		}
		/* initprot bits: 4 = execute. */
		if ((rd32(p + 60) & 4u) == 0) {
			p += cmdsz;
			continue;
		}
		/* Only the __TEXT_EXEC segment is permanently mapped
		 * executable at its tail; __LAST and friends are jettisoned
		 * or protected once boot finishes. */
		if (gh_memcmp(p + 8, "__TEXT_EXEC", 12) != 0) {
			p += cmdsz;
			continue;
		}
		vmaddr = gh_rd64(p + 24);
		vmsize = gh_rd64(p + 32);
		filesize = gh_rd64(p + 48);
		if (vmsize <= filesize)
			goto next_seg;
		seg_end = vmaddr + vmsize;
		file_end = vmaddr + filesize;
		starts[0] = (file_end + 0xfffu) & ~0xfffull;
		starts[1] = (file_end + 3u) & ~3ull;
		for (k = 0; k < 2; k++) {
			u64 cave = starts[k], size, off;

			if (cave >= seg_end)
				continue;
			size = seg_end - cave;
			if (size < need || cave < delta)
				continue;
			off = cave - delta;
			if (gh_range_is_zero(img, span, off, need) &&
			    (best == (u64)-1 || size > best_size)) {
				best = cave;
				best_size = size;
			}
			/* A page-aligned cave shares no page with real
			 * code; it is always preferable to the sub-page
			 * tail, even though the latter may be longer. */
			if (k == 0)
				break;
		}
next_seg:
		p += cmdsz;
	}
	return best;
}

static void gh_emit_inst(u8 *img, u64 delta, u64 *pc, u32 insn)
{
	wr32(img + (*pc - delta), insn);
	*pc += 4;
}

static void gh_emit_cache_trampolines(u8 *img, u64 delta, u64 cave,
    const struct gh_coher_globals *g, u64 wimg_resume, u64 bz_unmap,
    u64 bz_next, u64 *out_int, u64 *out_nob, u64 *out_wimg, u64 *out_bz)
{
	u64 t_int = cave;
	u64 t_nob = t_int + 0x3c;
	u64 t_wimg = t_nob + 0x34;
	u64 t_bz = t_wimg + 0x24;
	u64 t_help = t_bz + 0x24;
	u64 pc, here;

	*out_int = t_int;
	*out_nob = t_nob;
	*out_wimg = t_wimg;
	*out_bz = t_bz;

	/* CleanPoC_DcacheRegion_internal: dynamic CTR_EL0.DminLine loop. */
	pc = t_int;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_x(1, pc, t_int + 0x34, 0));
	gh_emit_inst(img, delta, &pc, 0xd5033f9fu);	/* dsb sy */
	gh_emit_inst(img, delta, &pc, 0xd53b0029u);	/* mrs x9, ctr_el0 */
	gh_emit_inst(img, delta, &pc, 0xd3504d29u);	/* ubfx x9,x9,#16,#4 */
	gh_emit_inst(img, delta, &pc, 0xd280008au);	/* mov x10,#4 */
	gh_emit_inst(img, delta, &pc, 0x9ac9214au);	/* lsl x10,x10,x9 */
	gh_emit_inst(img, delta, &pc, 0xd100054bu);	/* sub x11,x10,#1 */
	gh_emit_inst(img, delta, &pc, 0x8b010002u);	/* add x2,x0,x1 */
	gh_emit_inst(img, delta, &pc, 0x8a2b0000u);	/* bic x0,x0,x11 */
	gh_emit_inst(img, delta, &pc, 0xd50b7e20u);	/* dc civac, x0 */
	gh_emit_inst(img, delta, &pc, 0x8b0a0000u);	/* add x0,x0,x10 */
	gh_emit_inst(img, delta, &pc, 0xeb02001fu);	/* cmp x0,x2 */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(3, here, t_int + 0x24));
	gh_emit_inst(img, delta, &pc, 0xd5033f9fu);	/* dsb sy */
	gh_emit_inst(img, delta, &pc, 0xd65f03c0u);	/* ret */

	/* CleanPoC_DcacheRegion_nobarrier. */
	pc = t_nob;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_x(1, pc, t_nob + 0x30, 0));
	gh_emit_inst(img, delta, &pc, 0xd53b0029u);
	gh_emit_inst(img, delta, &pc, 0xd3504d29u);
	gh_emit_inst(img, delta, &pc, 0xd280008au);
	gh_emit_inst(img, delta, &pc, 0x9ac9214au);
	gh_emit_inst(img, delta, &pc, 0xd100054bu);
	gh_emit_inst(img, delta, &pc, 0x8b010002u);
	gh_emit_inst(img, delta, &pc, 0x8a2b0000u);
	gh_emit_inst(img, delta, &pc, 0xd50b7e20u);
	gh_emit_inst(img, delta, &pc, 0x8b0a0000u);
	gh_emit_inst(img, delta, &pc, 0xeb02001fu);
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(3, here, t_nob + 0x20));
	gh_emit_inst(img, delta, &pc, 0xd65f03c0u);

	/* _wimg_to_pte hook. */
	pc = t_wimg;
	gh_emit_inst(img, delta, &pc, 0xaa0003e8u);	/* mov x8,x0 */
	gh_emit_inst(img, delta, &pc, 0x721e051fu);	/* tst w8,#0xc */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(1, here, t_wimg + 0x10));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, wimg_resume));
	gh_emit_inst(img, delta, &pc, 0x9272c429u);	/* bic x9,x1,#0x3fff */
	gh_emit_inst(img, delta, &pc, 0xd288000eu);	/* mov x14,#0x4000 */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adr(here, t_wimg + 0x20, 16));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, t_help));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, wimg_resume));

	/* _bzero_phys_internal post-zeroing hook. */
	pc = t_bz;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_w(25, pc, t_bz + 0x1c, 1));
	gh_emit_inst(img, delta, &pc, 0x721e06dfu);	/* tst w22,#0xc */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(0, here, t_bz + 0x20));
	gh_emit_inst(img, delta, &pc, 0xaa1403e9u);	/* mov x9,x20 */
	gh_emit_inst(img, delta, &pc, 0xf94017eeu);	/* ldr x14,[sp,#40] */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adr(here, t_bz + 0x20, 16));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, t_help));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, bz_unmap));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, bz_next));

	/* Shared managed-PA cleaner.  Preserves x0..x8, x17..x30 and SP. */
	pc = t_help;
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_x(14, here, t_help + 0xc0, 0));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->vm_first_phys, 10));
	gh_emit_inst(img, delta, &pc, gh_mk_ldr_x(11, 10,
	    (u32)(g->vm_first_phys & 0xfffu)));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->vm_last_phys, 10));
	gh_emit_inst(img, delta, &pc, gh_mk_ldr_x(12, 10,
	    (u32)(g->vm_last_phys & 0xfffu)));
	gh_emit_inst(img, delta, &pc, 0xeb0b013fu);	/* cmp x9,x11 */
	gh_emit_inst(img, delta, &pc, 0xfa4c2122u);	/* ccmp x9,x12,#2,cs */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(2, here, t_help + 0xc0));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->ptov_table, 11));
	gh_emit_inst(img, delta, &pc, gh_mk_add_imm(11, 11,
	    (u32)(g->ptov_table & 0xfffu)));
	gh_emit_inst(img, delta, &pc, 0x9103016cu);	/* add x12,x11,#0xc0 */
	gh_emit_inst(img, delta, &pc, 0xf940096fu);	/* ldr x15,[x11,#16] */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_x(15, here, t_help + 0x60, 0));
	gh_emit_inst(img, delta, &pc, 0xf940016du);	/* ldr x13,[x11] */
	gh_emit_inst(img, delta, &pc, 0xeb0d012au);	/* subs x10,x9,x13 */
	gh_emit_inst(img, delta, &pc, 0xfa4f2142u);	/* ccmp x10,x15,#2,cs */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(3, here, t_help + 0x54));
	gh_emit_inst(img, delta, &pc, 0x9100616bu);	/* add x11,x11,#0x18 */
	gh_emit_inst(img, delta, &pc, 0xeb0c017fu);	/* cmp x11,x12 */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(3, here, t_help + 0x2c));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, t_help + 0x60));
	gh_emit_inst(img, delta, &pc, 0xf940056du);	/* ldr x13,[x11,#8] */
	gh_emit_inst(img, delta, &pc, 0x8b0a01aau);	/* add x10,x13,x10 */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_b(here, t_help + 0x8c));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->gphys_base, 11));
	gh_emit_inst(img, delta, &pc, gh_mk_ldr_x(12, 11,
	    (u32)(g->gphys_base & 0xfffu)));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->real_phys_size, 11));
	gh_emit_inst(img, delta, &pc, gh_mk_ldr_x(15, 11,
	    (u32)(g->real_phys_size & 0xfffu)));
	gh_emit_inst(img, delta, &pc, 0xeb0c012au);	/* subs x10,x9,x12 */
	gh_emit_inst(img, delta, &pc, 0xfa4f2142u);	/* ccmp x10,x15,#2,cs */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(2, here, t_help + 0xc0));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_adrp(here, g->gvirt_base, 11));
	gh_emit_inst(img, delta, &pc, gh_mk_ldr_x(12, 11,
	    (u32)(g->gvirt_base & 0xfffu)));
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_cbz_x(12, here, t_help + 0xc0, 0));
	gh_emit_inst(img, delta, &pc, 0x8b0a018au);	/* add x10,x12,x10 */
	gh_emit_inst(img, delta, &pc, 0xd5033f9fu);	/* dsb sy */
	gh_emit_inst(img, delta, &pc, 0xd53b002bu);	/* mrs x11,ctr_el0 */
	gh_emit_inst(img, delta, &pc, 0xd3504d6bu);	/* ubfx x11,x11,#16,#4 */
	gh_emit_inst(img, delta, &pc, 0xd280008cu);	/* mov x12,#4 */
	gh_emit_inst(img, delta, &pc, 0x9acb218cu);	/* lsl x12,x12,x11 */
	gh_emit_inst(img, delta, &pc, 0xd100058du);	/* sub x13,x12,#1 */
	gh_emit_inst(img, delta, &pc, 0x8b0e014fu);	/* add x15,x10,x14 */
	gh_emit_inst(img, delta, &pc, 0x8a2d014au);	/* bic x10,x10,x13 */
	here = pc;
	gh_emit_inst(img, delta, &pc, 0xd50b7e2au);	/* dc civac,x10 */
	gh_emit_inst(img, delta, &pc, 0x8b0c014au);	/* add x10,x10,x12 */
	gh_emit_inst(img, delta, &pc, 0xeb0f015fu);	/* cmp x10,x15 */
	here = pc;
	gh_emit_inst(img, delta, &pc, gh_mk_bcond(3, here, t_help + 0xac));
	gh_emit_inst(img, delta, &pc, 0xd5033f9fu);	/* dsb sy */
	gh_emit_inst(img, delta, &pc, 0xd61f0200u);	/* br x16 */
}

static int gh_patch_cache_coherency(u8 *img, u64 span, const gh_macho *m)
{
	static const u32 clean_int_pat[] = {
		0xd5033f9fu, 0xd2800fe9u, 0x8a090002u, 0x8a290000u,
		0x8b020021u, 0xd1000421u, 0xd347fc21u, 0xd50b7e20u,
		0x91020000u, 0xf1000421u, 0x54ffffa5u, 0xd5033f9fu,
		0xd65f03c0u,
	};
	static const u32 clean_nob_pat[] = {
		0xd2800fe9u, 0x8a090002u, 0x8a290000u, 0x8b020021u,
		0xd1000421u, 0xd347fc21u, 0xd50b7e20u, 0x91020000u,
		0xf1000421u, 0x54ffffa5u, 0xd65f03c0u,
	};
	static const u32 wimg_pat[] = {
		0xaa0003e8u, 0xd2800380u, 0xf2e00c00u, 0x12001d08u,
	};
	static const u32 sca_pat[] = {
		0x71005b3fu, 0x54fff661u, 0x71005adfu, 0x54fff620u,
	};
	static const u32 bsca_pat[] = {
		0x71005affu, 0x7a560b24u, 0x1a9f07e8u,
	};
	struct gh_coher_globals g;
	u64 delta = kc_link_delta(m);
	u64 ci, cn, wi, sca, bsca, bz_entry, post_a, post_b;
	u64 next_va, unmap_va, cave, t_int, t_nob, t_wimg, t_bz;
	u64 i64v;
	u32 w0, w1;
	int applied = 0;

	if (delta == (u64)-1)
		return 0;
	gh_memset(&g, 0, sizeof(g));
	ci = find_pattern(img, span, clean_int_pat,
	    (u32)(sizeof(clean_int_pat) / sizeof(clean_int_pat[0])));
	cn = find_pattern(img, span, clean_nob_pat,
	    (u32)(sizeof(clean_nob_pat) / sizeof(clean_nob_pat[0])));
	wi = find_pattern(img, span, wimg_pat,
	    (u32)(sizeof(wimg_pat) / sizeof(wimg_pat[0])));
	sca = find_pattern(img, span, sca_pat,
	    (u32)(sizeof(sca_pat) / sizeof(sca_pat[0])));
	bsca = find_pattern(img, span, bsca_pat,
	    (u32)(sizeof(bsca_pat) / sizeof(bsca_pat[0])));
	if (ci == (u64)-1 || cn == (u64)-1 || wi == (u64)-1) {
		gh_uart_puts("cache: CleanPoC/wimg pattern missing, left alone\n");
		return 0;
	}
	if (!gh_discover_phystokv(img, span, delta, m, &g) ||
	    !gh_discover_bzero(img, span, delta, m, &g, &bz_entry,
	    &post_a, &post_b, &next_va, &unmap_va)) {
		gh_uart_puts("cache: phystokv/bzero discovery failed, left alone\n");
		return 0;
	}
	if (g.vm_first_phys == 0 || g.vm_last_phys <= g.vm_first_phys ||
	    g.ptov_table == 0 || g.real_phys_size == 0 ||
	    g.gphys_base == 0 || g.gvirt_base == 0) {
		gh_uart_puts("cache: physmap globals invalid, left alone\n");
		return 0;
	}
	if ((g.vm_first_phys & 7u) || (g.vm_last_phys & 7u) ||
	    (g.ptov_table & 7u) || (g.real_phys_size & 7u) ||
	    (g.gphys_base & 7u) || (g.gvirt_base & 7u)) {
		gh_uart_puts("cache: physmap globals unaligned, left alone\n");
		return 0;
	}

	cave = gh_find_exec_cave(img, span, delta, m, 0x17c);
	if (cave == (u64)-1) {
		gh_uart_puts("cache: no executable padding for trampolines\n");
		return 0;
	}
	gh_emit_cache_trampolines(img, delta, cave, &g,
	    delta + wi + 4, unmap_va, next_va, &t_int, &t_nob, &t_wimg,
	    &t_bz);

	wr32(img + ci, gh_mk_b(delta + ci, t_int));
	wr32(img + cn, gh_mk_b(delta + cn, t_nob));
	wr32(img + wi, gh_mk_b(delta + wi, t_wimg));
	wr32(img + post_a, gh_mk_b(delta + post_a, t_bz));
	wr32(img + post_b, gh_mk_b(delta + post_b, t_bz));
	applied += 5;

	/* Extend the PTE-cache flush triggers from VM_WIMG_RT only to every
	 * non-write-back WIMG (bit 2 = not-cacheable, bit 3 = write-through). */
	if (sca != (u64)-1) {
		w0 = rd32(img + sca);
		w1 = rd32(img + sca + 4);
		(void)w0;
		/* Preserve the branch target from the original b.ne. */
		i64v = (i64)((w1 >> 5) & 0x7ffffu);
		if (i64v & (1ll << 18))
			i64v -= 1ll << 19;
		{
			u64 tgt = delta + sca + 4 + (u64)(i64v << 2);

			wr32(img + sca, 0x721e073fu);	/* tst w25,#0xc */
			wr32(img + sca + 4,
			    gh_mk_bcond(0, delta + sca + 4, tgt));
			wr32(img + sca + 8, ARM64_NOP);
			wr32(img + sca + 12, ARM64_NOP);
			applied++;
		}
	}
	if (bsca != (u64)-1) {
		wr32(img + bsca, 0x721e06ffu);	/* tst w23,#0xc */
		wr32(img + bsca + 4, 0x1a9f07e8u);	/* cset w8,ne */
		wr32(img + bsca + 8, ARM64_NOP);
		applied++;
	}
	gh_loghex("cache: coherency patches applied: ", (u64)applied);
	gh_loghex("cache: trampolines at          : ", cave);
	return applied;
}

static int gh_patch_tlbi_region(u8 *img, u64 span, const gh_macho *m)
{
	u64 delta = kc_link_delta(m);
	u64 isar0;
	u64 i;
	int applied = 0;

	if (delta == (u64)-1)
		return 0;
	/* FEAT_TLBIRANGE only exists on newer cores. */
	__asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
	if (((isar0 >> 56) & 0xfu) != 0)
		return 0;

	for (i = 0; i + 8 <= span; i += 4) {
		u64 j;
		u32 w = rd32(img + i);

		if (w != 0xf148015fu)	/* cmp x10, #0x200000 */
			continue;
		if ((rd32(img + i + 4) & 0xff00001fu) != 0x54000009u)
			continue;	/* b.ls */
		for (j = i + 8; j + 8 <= span && j < i + 0x40; j += 4) {
			u32 br;
			i64 d;
			u64 pc, tgt;

			if (rd32(img + j) != 0xf100095fu) /* cmp x10,#2 */
				continue;
			br = rd32(img + j + 4);
			if ((br & 0xff00001fu) != 0x54000003u) /* b.cc */
				continue;
			d = (i64)((br >> 5) & 0x7ffffu);
			if (d & (1ll << 18))
				d -= 1ll << 19;
			pc = delta + j + 4;
			tgt = (u64)((i64)pc + (d << 2));
			if (tgt < delta || tgt - delta >= span)
				continue;
			/* cmp x10,#256; all <=256-page regions take the
			 * per-page loop, never FEAT_TLBIRANGE. */
			wr32(img + i, 0xf104015fu);
			wr32(img + j + 4, gh_mk_b(pc, tgt));
			applied++;
			break;
		}
	}
	if (applied)
		gh_loghex("tlb: region flush page-loop patches: ", (u64)applied);
	return applied;
}

/*
 * Do not let code-signing page validation reject text that this boot
 * rewrites.
 *
 * Rewriting is done in memory, on the resident page, because that is the only
 * place the instructions exist when they are first executed.  XNU, however,
 * hashes the resident page: `load_machfile` validates the initial pages of
 * every exec through `cs_validate_range`, and a page that comes back in later
 * goes through `cs_validate_page`.  A page whose PAC instructions we replaced
 * no longer matches its CodeDirectory, so:
 *
 *   CODE SIGNING: cs_validate_page: mobj 0 off 0x120000: actual [..] != [..]
 *   CODE SIGNING: dyld[2]: invalid initial page ... tainted:1
 *   posix_spawn(): 85: Bad executable (or shared library)
 *
 * The development-kernel exemptions for exactly this (`cs_integrity_skip`,
 * `amfi_get_out_of_my_way`, ...) are compiled out of a release kernel, so the
 * two decisions have to be answered here:
 *
 *  - the exec-time "invalid initial page" branch, whose failure path is
 *
 *	cs_process_global_enforcement() || (csflags & (CS_HARD|CS_KILL|...))
 *	mov	w8, #4			; LOAD_FAILURE
 *	csel	w15, wzr, w8, eq	; ret = failure ? 4 : 0
 *	and	w8, w9, #0xfffffffe	; result->csflags &= ~CS_VALID
 *	str	w8, [x11, #72]
 *
 *    rewritten to keep `ret = 0` and CS_VALID set;
 *
 *  - `cs_invalid_page()`, which a tainted page reaches on every fault, made
 *    to answer "not invalid" so the page is mapped and the process is not
 *    killed (or de-validated).
 *
 * This is the documented trust model for patched text: the in-memory copy is
 * trusted because we are the ones who changed it.  It is applied only when
 * this boot rewrites guest text -- on hardware that can execute the PAC
 * instructions natively nothing is patched and code signing stays enforced.
 */
static int patch_cs_accept_patched_text(u8 *img, u64 span, const gh_macho *m)
{
	static const char invalid[] =
	    "CODE SIGNING: cs_invalid_page(0x%llx): p=%d[%s]\n";
	static const char initial[] =
	    "CODE SIGNING: %s[%d]: invalid initial page at offset %lld "
	    "validated:%d tainted:%d csflags:0x%x\n";
	/*
	 *	cs_process_global_enforcement() || (csflags & 0x1300)
	 *	mov	w10, #0x1300		; CS_HARD|CS_KILL|CS_ENFORCEMENT
	 *	and	w10, w9, w10
	 *	orr	w8, w8, w10
	 *	cmp	w8, #0
	 *	mov	w8, #4			; LOAD_FAILURE
	 *	csel	w15, wzr, w8, eq
	 *	and	w8, w9, #0xfffffffe	; &= ~CS_VALID
	 *	str	w8, [x11, #72]
	 */
	static const u32 refuse[] = {
		0x5282600au,	/* mov	w10, #0x1300 */
		0x0a0a012au,	/* and	w10, w9, w10 */
		0x2a0a0108u,	/* orr	w8, w8, w10 */
		0x7100011fu,	/* cmp	w8, #0 */
		0x52800088u,	/* mov	w8, #4 */
		0x1a8803efu,	/* csel	w15, wzr, w8, eq */
	};
	u64 delta = kc_link_delta(m);
	u64 str, ref, fn, at, p;
	int applied = 0;

	if (delta == (u64)-1) {
		return 0;
	}

	/* Fault-time: a tainted page must be mapped, not rejected. */
	str = find_cstring(img, span, invalid);
	if (str == (u64)-1) {
		gh_uart_puts("cs pages: cs_invalid_page message not found\n");
	} else {
		ref = find_adrp_add(img, span, delta, delta + str);
		fn = (ref == (u64)-1) ? (u64)-1
				      : find_function_entry(img, ref);
		if (fn == (u64)-1) {
			gh_uart_puts("cs pages: cs_invalid_page not located\n");
		} else {
			write_pretend_false(img, fn);
			gh_loghex("cs pages: cs_invalid_page allows patched text: ",
			    1);
			applied++;
		}
	}

	/* Exec-time: the initial-page check must not fail the load. */
	str = find_cstring(img, span, initial);
	if (str == (u64)-1) {
		gh_uart_puts("cs pages: initial-page message not found\n");
		return applied;
	}
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1) {
		gh_uart_puts("cs pages: initial-page reference not found\n");
		return applied;
	}
	if (ref + 16 > span ||
	    (rd32(img + ref + 8) & 0xfc000000u) != 0x94000000u) {	/* bl */
		gh_uart_puts("cs pages: initial-page shape unexpected\n");
		return applied;
	}
	at = find_pattern(img + ref + 12, 0x40, refuse, 6);
	if (at == (u64)-1) {
		gh_uart_puts("cs pages: initial-page decision not found\n");
		return applied;
	}
	p = ref + 12 + at;
	wr32(img + p + 20, ARM64_MOV_W15_0);	/* ret = LOAD_SUCCESS */
	if (rd32(img + p + 24) == 0x121f7928u) {	/* and w8, w9, #~1 */
		wr32(img + p + 24, 0x2a0903e8u);	/* mov w8, w9 */
	}
	gh_loghex("cs pages: initial-page check accepts patched text: ", 1);
	return applied + 1;
}

/*
 * Route EL0 undefined-instruction faults through EL2.
 *
 * The kernel's `handle_uncategorized(state)` is called from exactly one place
 * in sleh_synchronous (`bl handle_uncategorized`).  Replacing that `bl` with
 * an HVC leaves the kernel's original behavior one branch away: if the
 * instruction is not one we emulate, gh_emulate_user_undef() re-enters the
 * handler with LR set to the return address, exactly as the `bl` would have.
 *
 * The function is found through the "Undefined kernel instruction" panic
 * string it contains; the caller is the unique `bl` that targets it.  The
 * shape is verified and anything unexpected is left alone.
 */
/*
 * ml_sign_thread_state recomputes XNU's JOP hash over PC/CPSR/LR/x16/x17 and
 * stores it in the saved state.  The hook must call it after advancing the
 * saved PC, or the next state check panics with "JOP Hash Mismatch Detected".
 *
 * It is a tiny asm function with no symbol in the collection, immediately
 * before ml_check_signed_state, which is reachable through the panic string
 * it contains.  ml_sign_thread_state's body ends with `str x1, [x0, #296]`
 * (SS64_JOPHASH); walking back from that store to the hash sequence
 * (tst x2, #0xc; b.ne; and x2, x2, #~CF) finds its entry.
 */
static u64 find_jop_sign_thread_state(const u8 *img, u64 span, u64 delta)
{
	static const char str[] =
	    "JOP Hash Mismatch Detected (PC, CPSR, or LR corruption)";
	u64 s = find_cstring(img, span, str);
	u64 ref = (u64)-1, i, at;

	if (s == (u64)-1) {
		return (u64)-1;
	}
	for (i = 0; i + 4 <= span; i += 4) {
		u32 w = rd32(img + i);
		i64 imm;

		if ((w & 0x9f000000u) != 0x10000000u)	/* ADR */
			continue;
		imm = (i64)((((u64)(w >> 5) & 0x7ffffu) << 2) |
		    ((w >> 29) & 3u));
		if (imm & (1 << 20))
			imm -= (1 << 21);
		if ((u64)((i64)(delta + i) + imm) == delta + s) {
			ref = i;
			break;
		}
	}
	if (ref == (u64)-1) {
		return (u64)-1;
	}
	for (i = ref; i >= 4; i -= 4) {
		if (rd32(img + i) == 0xf9009401u)	/* str x1,[x0,#296] */
			break;
	}
	if (i < 4) {
		return (u64)-1;
	}
	at = i;
	while (at >= 12) {
		if (rd32(img + at) == 0xf27e045fu &&	/* tst x2,#0xc */
		    rd32(img + at + 4) == 0x54000041u &&	/* b.ne +4 */
		    rd32(img + at + 8) == 0x9262f842u)	/* and x2,.. */
			return delta + at;
		at -= 4;
	}
	return (u64)-1;
}

/*
 * sleh_synchronous calls a per-CPU helper with TPIDR_EL1 as its argument.
 * Once the kernel is far enough along, that helper takes a fast path that
 * dereferences the argument unconditionally, which faults when a secondary
 * CPU takes an early exception before it has set TPIDR_EL1.  The same helper
 * has an existing slow path that checks x0 == 0 first; make the version branch
 * select it unconditionally so early secondary-CPU faults reach the undef hook.
 */
static int patch_early_tpidr_helper(u8 *img, u64 span, u64 sleh_call)
{
	u64 fn = find_function_entry(img, sleh_call);
	u64 p;

	if (fn == (u64)-1) {
		return 0;
	}
	for (p = fn; p + 12 <= span && p < fn + 0x400; p += 4) {
		u32 bl, br;
		i64 imm, bimm, rel;
		u64 helper, q, target;

		if (rd32(img + p) != 0xd538d096u ||	/* mrs x22, tpidr_el1 */
		    rd32(img + p + 4) != 0xaa1603e0u ||	/* mov x0, x22 */
		    (rd32(img + p + 8) & 0xfc000000u) != 0x94000000u) {
			continue;
		}
		bl = rd32(img + p + 8);
		imm = (i64)(bl & 0x03ffffffu);
		if (imm & (1 << 25)) {
			imm -= (1 << 26);
		}
		helper = p + 8 + (u64)(imm << 2);
		if (helper >= span) {
			return 0;
		}
		for (q = helper; q + 8 <= span && q < helper + 0x80; q += 4) {
			if (rd32(img + q) != 0x71004d1fu) {	/* cmp w8, #0x13 */
				continue;
			}
			br = rd32(img + q + 4);
			if ((br & 0xff00001fu) != 0x54000003u) {	/* b.cc */
				continue;
			}
			bimm = (i64)((br >> 5) & 0x7ffffu);
			if (bimm & (1 << 18)) {
				bimm -= (1 << 19);
			}
			target = q + 4 + (u64)(bimm << 2);
			if (target >= span ||
			    (rd32(img + target) & 0x7f00001fu) != 0x34000000u) {
				return 0;
			}
			rel = ((i64)target - (i64)(q + 4)) >> 2;
			wr32(img + q + 4, 0x14000000u |
			    ((u32)rel & 0x03ffffffu));
			gh_loghex("undef: tpidr-null path: ", q + 4);
			return 1;
		}
		return 0;
	}
	return 0;
}

static int patch_user_undef_hook(u8 *img, u64 span, const gh_macho *m)
{
	static const char fmt[] =
	    "Undefined kernel instruction: pc=%p instr=%x @%s:%d";
	u64 delta = kc_link_delta(m);
	u64 str, ref, fn, calls[8];
	u32 n, i;

	if (delta == (u64)-1) {
		return 0;
	}
	str = find_cstring(img, span, fmt);
	if (str == (u64)-1) {
		gh_uart_puts("user undef: panic message not found\n");
		return 0;
	}
	ref = find_adrp_add(img, span, delta, delta + str);
	if (ref == (u64)-1) {
		gh_uart_puts("user undef: panic message reference not found\n");
		return 0;
	}
	fn = find_function_entry(img, ref);
	if (fn == (u64)-1) {
		gh_uart_puts("user undef: handler entry not found\n");
		return 0;
	}
	n = find_bl_callers(img, span, delta, delta + fn, calls, 8);
	if (n == 0 || n > 8) {
		gh_uart_puts("user undef: unexpected caller count\n");
		return 0;
	}
	for (i = 0; i < n; i++) {
		if ((rd32(img + calls[i]) & 0xfc000000u) != 0x94000000u) {
			gh_uart_puts("user undef: caller shape unexpected\n");
			return 0;
		}
		wr32(img + calls[i], ARM64_HVC(GH_UNDEF_HVC));
	}
	gh_undef_handler_va = delta + fn;
	gh_sign_thread_state_va = find_jop_sign_thread_state(img, span, delta);
	if (gh_sign_thread_state_va == (u64)-1) {
		gh_sign_thread_state_va = 0;
		gh_uart_puts("user undef: JOP sign function not found\n");
	} else {
		gh_loghex("JOP sign state  : ", gh_sign_thread_state_va);
	}
	(void)patch_early_tpidr_helper(img, span, calls[0]);
	/*
	 * The common synchronous-exception vector calls a per-CPU helper before
	 * reading ESR_EL1/FAR_EL1/ELR_EL1 for sleh_synchronous().  On a core
	 * without LSE that helper's own atomics trap as undefined instructions;
	 * our emulation resumes directly from EL2, leaving ESR_EL1/ELR_EL1 with
	 * the nested trap's values.  The outer handler then sees the wrong
	 * exception class.  Reload the three registers from the already-spilled
	 * context instead, which is immune to nested exceptions.
	 */
	{
		u64 sleh_fn = find_function_entry(img, calls[0]);
		u64 scalls[4];
		u32 sn = 0;

		if (sleh_fn != (u64)-1) {
			gh_sleh_synchronous_va = delta + sleh_fn;
			sn = find_bl_callers(img, span, delta, delta + sleh_fn,
			    scalls, 4);
		}
		if (sn == 1 && scalls[0] >= 20 &&
		    rd32(img + scalls[0] - 20) == 0xd5385201u && /* mrs x1, esr_el1 */
		    rd32(img + scalls[0] - 16) == 0xd5386002u &&  /* mrs x2, far_el1 */
		    rd32(img + scalls[0] - 12) == 0xd538403eu) {  /* mrs x30, elr_el1 */
			wr32(img + scalls[0] - 20, 0xf9409001u); /* ldr x1,[x0,#288] */
			wr32(img + scalls[0] - 16, 0xf9408c02u);  /* ldr x2,[x0,#280] */
			wr32(img + scalls[0] - 12, 0xf940841eu);  /* ldr x30,[x0,#264] */
			gh_loghex("user undef reload: ", scalls[0] - 20);
		}
	}
	gh_loghex("user undef hook : ", (u64)n);
	return (int)n;
}

int gh_patch_kernel(u8 *img, u64 span, const gh_macho *m, u32 intx_lines)
{
	int applied = 0;

	/* Apple VM platform hypercalls (see above). */
	applied += patch_apple_hypercalls(img, span);

	/* Image4 ignition-blob sysctl (see above). */
	applied += patch_apple_image4_ignition_sysctl(img, span);

#if GH_GIC_VERSION == 2
	/* pexpert's pe_fiq is GICv3-only; make it a GICv2 init (see above). */
	applied += patch_pe_fiq_gicv2(img, span, m);

	/* AppleARMGICv2's distributor setup dereferences VA 0 (see above). */
	applied += patch_armgicv2(img, span);
#endif

	/* AMFI's core-dump policy, answered "allow" (see above). */
	applied += patch_amfi_core_dump(img, span, m);

	/* AMFI's AKSKernelServices dispatch, answered "failed" (see above). */
	applied += patch_amfi_aks_services(img, span, m);

	/* Host "SecureRoot" platform calls, not dispatched (see above). */
	applied += patch_apple_secure_root(img, span, m);

	/* No SEP -> no EAN; make XART::load() succeed without it (see above). */
	applied += patch_xart_host(img, span, m);

	/* No xart stash to delete on unlock; take the no-op path (see above). */
	applied += patch_stash_destroy_guard(img, span, m);

	/* No DART hardware: give the AES engine physical DMA addresses. */
	applied += patch_apple_s8000aes_mapper(img, span, m);
	applied += patch_aes_pa_probe(img, span, m);

	/* IOPCIDevice::extendedFindPCICapability() fast path (see above). */
	applied += patch_apple_pci_capability_search(img, span);

	/*
	 * PCIe INTx swizzle: fold the device's line onto the machine's root
	 * complex.  The count comes from the device tree (build_adt.py), so a
	 * machine that gives every slot its own line is left alone.
	 */
	if (intx_lines >= 2 && (intx_lines & (intx_lines - 1)) == 0) {
		applied += patch_apple_pcie_intx_swizzle(img, span,
		    intx_lines - 1);
	}

	/* Adapt the AVP MSI-frame type register to a standard SBSA frame. */
	applied += patch_apple_msi_frame_typer(img, span);

	/* Root-volume authentication with no host attestation (see above). */
	applied += patch_apple_root_auth(img, span, m);

	/* Generic non-Apple CPU cache coherency and TLBI fixes. */
	applied += gh_patch_cache_coherency(img, span, m);
	applied += gh_patch_tlbi_region(img, span, m);

	/* Display swap-path probes (diagnostic, see above). */
	applied += patch_swap_probes(img, span, m);

	/*
	 * If this boot rewrites PAC instructions, code signing must accept the
	 * pages it changes (see patch_cs_accept_patched_text).
	 */
	if (gh_pac_rewriting()) {
		applied += patch_cs_accept_patched_text(img, span, m);
	}

	/* EL0 undefined-instruction hook (SHA3, rare LDRA, PACGA/SP). */
	if (gh_pac_needs_undef_hook()) {
		applied += patch_user_undef_hook(img, span, m);
	}

	return applied;
}
