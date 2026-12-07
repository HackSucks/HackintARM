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
#define PAGE_MASK	(~(u64)0xfff)	/* 4 KiB page base (~int would truncate) */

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

static int patch_swap_probes(u8 *img, u64 span)
{
	/* IOMobileFramebufferLegacy::swap_submit */
	static const u32 swap_submit[] = {
	    0xd503245fu, 0xd503237fu, 0xd10303ffu, 0xa9066ffcu,
	    0xa90767fau, 0xa9085ff8u, 0xa90957f6u, 0xa90a4ff4u,
	    0xa90b7bfdu, 0x9102c3fdu, 0xaa0103f6u, 0xaa0003f5u,
	};
	/* IOMobileFramebufferLegacy::swap_queue */
	static const u32 swap_queue[] = {
	    0xd503245fu, 0xd503237fu, 0xd10543ffu, 0xa90f6ffcu,
	    0xa91067fau, 0xa9115ff8u, 0xa91257f6u, 0xa9134ff4u,
	    0xa9147bfdu, 0x910503fdu, 0xaa0103f4u, 0xaa0003f3u,
	    0xb0ff49c8u,
	};
	/* AppleParavirtDisplay::swap_begin_gated */
	static const u32 swap_begin[] = {
	    0xd503245fu, 0xd503237fu, 0xa9be4ff4u, 0xa9017bfdu,
	    0x910043fdu, 0xaa0003f3u, 0xf9561400u, 0xf9400010u,
	};
	/* IOMobileFramebufferLegacy::swap_complete_gated */
	static const u32 swap_complete[] = {
	    0xd503245fu, 0xd503237fu, 0xd10303ffu, 0xa9066ffcu,
	    0xa90767fau, 0xa9085ff8u, 0xa90957f6u, 0xa90a4ff4u,
	    0xa90b7bfdu, 0x9102c3fdu, 0xaa0103f6u, 0xaa0003f3u,
	    0xb0ff49e8u,
	};
	/* IOMobileFramebufferUserClient::swap_start */
	static const u32 uc_swap_start[] = {
	    0xd503245fu, 0xd503237fu, 0xa9be4ff4u, 0xa9017bfdu,
	    0x910043fdu, 0xaa0103f4u, 0xaa0003f3u, 0xb940f008u,
	};
	/* IOMobileFramebufferUserClient::swap_submit */
	static const u32 uc_swap_submit[] = {
	    0xd503245fu, 0xd503237fu, 0xd10103ffu, 0xa90157f6u,
	    0xa9024ff4u, 0xa9037bfdu, 0x9100c3fdu, 0xaa0103f3u,
	    0xaa0003f4u, 0x711b805fu,
	};
	/* IOMobileFramebufferLegacy::note_vbl_ISR */
	static const u32 note_vbl[] = {
	    0xd503245fu, 0xd503237fu, 0xd10103ffu, 0xa90157f6u,
	    0xa9024ff4u, 0xa9037bfdu, 0x9100c3fdu, 0xaa0103f5u,
	    0xaa0003f3u, 0xf9400010u, 0xaa0003f1u, 0xf2f9b431u,
	};
	/* IOMobileFramebufferLegacy::swapping_client_did_start */
	static const u32 swapping_did_start[] = {
	    0xd503245fu, 0xd503237fu, 0xa9be4ff4u, 0xa9017bfdu,
	    0x910043fdu, 0xaa0003f3u, 0xf94ea000u, 0x94003b96u,
	    0x52838708u, 0x8b080260u, 0x94003bcfu, 0x35000720u,
	};
	/* IOMobileFramebufferLegacy::swap_start */
	static const u32 iomfb_swap_start[] = {
	    0xd503245fu, 0xd503237fu, 0xa9be4ff4u, 0xa9017bfdu,
	    0x910043fdu, 0xaa0103f3u, 0xaa0003f4u, 0xaa0203e0u,
	    0x97ffd879u, 0xb40003a0u, 0xaa0003e3u, 0xf94da680u,
	};
	/* IOMobileFramebufferUserClient::externalMethod */
	static const u32 uc_external_method[] = {
	    0xd503245fu, 0xd503237fu, 0xa9bd57f6u, 0xa9014ff4u,
	    0xa9027bfdu, 0x910083fdu, 0xaa0203f4u, 0xaa0103f5u,
	    0xaa0003f3u, 0xf9406c00u, 0xf9400010u, 0xaa0003f1u,
	    0xf2f9b431u, 0xdac11a30u, 0xd2812011u, 0x8b110210u,
	};
	/* AppleParavirtDisplay::start_hardware block_invoke (lambda 0) */
	static const u32 pvg_start_hw_block[] = {
	    0xd503245fu, 0xd503237fu, 0xd10143ffu, 0xa9034ff4u,
	    0xa9047bfdu, 0x910103fdu, 0xaa0003f4u, 0xf9401413u,
	    0xaa1303e0u, 0x97ffec3cu, 0x34000120u, 0x52838188u,
	};
	/* AppleParavirtDisplay::program_hardware_swap_gated */
	static const u32 program_hw_swap[] = {
	    0xd503245fu, 0xd503237fu, 0xd10243ffu, 0x6d0223e9u,
	    0xa9036ffcu, 0xa90467fau, 0xa9055ff8u, 0xa90657f6u,
	    0xa9074ff4u, 0xa9087bfdu, 0x910203fdu, 0xb4005581u,
	    0xaa0103f4u, 0xaa0003f3u,
	};
	/* IOMobileFramebufferLegacy::create_default_fb_surface */
	static const u32 create_default_fb[] = {
	    0xd503245fu, 0xd503237fu, 0xd10183ffu, 0xa9025ff8u,
	    0xa90357f6u, 0xa9044ff4u, 0xa9057bfdu, 0x910143fdu,
	    0xaa0003f3u, 0xb95bf014u, 0xb95bf415u, 0x9104c000u,
	    0x5280dc01u, 0x94002581u, 0x9109f268u, 0x92800009u,
	    0xf9000109u, 0x91204260u, 0x9104c261u, 0x5280dc02u,
	    0x9400259au, 0x52839808u, 0x8b080268u, 0x39400108u,
	    0x360009a8u, 0x710002bfu, 0x7a401a84u, 0x54000940u,
	    0x52800020u, 0x94002385u, 0xaa0003f7u, 0xf94da260u,
	};
	/* build_userspace_exit_reason */
	static const u32 exit_reason[] = {
	    0xd503237fu, 0xd101c3ffu, 0xa90267fau, 0xa9035ff8u,
	    0xa90457f6u, 0xa9054ff4u, 0xa9067bfdu, 0x910183fdu,
	    0xaa0503f7u, 0xaa0403f8u, 0xaa0303f5u, 0xaa0203f4u,
	    0xaa0003f6u,
	};
/* threadsignal - delivers signals to threads, calls build_signal_reason for fatal signals */
static const u32 threadsignal[] = {
    0xd503237fu, 0xa9bc5ff8u, 0xa90157f6u, 0xa9024ff4u,
    0xa9037bfdu, 0x9100c3fdu, 0xd2800008u, 0xd538d093u,
    0xb944ea69u, 0xb00037f5u, 0xb94fe2aau, 0x9101600bu,
    0xc8e87d69u, 0xaa0a0109u, 0xb5000149u, 0xb1162028u,
    0x540002a0u, 0xb940f509u, 0xb940fd08u, 0xb945ac0au,
    0x2a080148u, 0x0a020129u, 0x0a280134u, 0x1400000fu,
    0xaa0003f4u, 0x91014000u, 0xaa0103f6u, 0xaa1303e1u,
    0xaa0203f7u, 0xaa0803e2u, 0x52800003u, 0x97e96bb9u,
};
int applied = 0;

	applied += patch_probe(img, span, "swap_submit", swap_submit,
			       (u32)(sizeof(swap_submit) / 4), 0x28,
			       0xaa0103f6u, 0x4d01u);
	applied += patch_probe(img, span, "swap_queue", swap_queue,
			       (u32)(sizeof(swap_queue) / 4), 0x2c,
			       0xaa0003f3u, 0x4d02u);
	applied += patch_probe(img, span, "swap_begin_gated", swap_begin,
			       (u32)(sizeof(swap_begin) / 4), 0x14,
			       0xaa0003f3u, 0x4d03u);
	applied += patch_probe(img, span, "swap_complete_gated", swap_complete,
			       (u32)(sizeof(swap_complete) / 4), 0x2c,
			       0xaa0003f3u, 0x4d04u);
	applied += patch_probe(img, span, "program_hardware_swap_gated",
			       program_hw_swap,
			       (u32)(sizeof(program_hw_swap) / 4), 0x34,
			       0xaa0003f3u, 0x4d05u);
	applied += patch_probe(img, span, "uc_swap_start", uc_swap_start,
			       (u32)(sizeof(uc_swap_start) / 4), 0x18,
			       0xaa0003f3u, 0x4d06u);
	applied += patch_probe(img, span, "uc_swap_submit", uc_swap_submit,
			       (u32)(sizeof(uc_swap_submit) / 4), 0x20,
			       0xaa0003f4u, 0x4d07u);
	applied += patch_probe(img, span, "note_vbl_ISR", note_vbl,
			       (u32)(sizeof(note_vbl) / 4), 0x1c,
			       0xaa0103f5u, 0x4d08u);
	applied += patch_probe(img, span, "swapping_client_did_start",
			       swapping_did_start,
			       (u32)(sizeof(swapping_did_start) / 4), 0x14,
			       0xaa0003f3u, 0x4d09u);
	applied += patch_probe(img, span, "iomfb_swap_start", iomfb_swap_start,
			       (u32)(sizeof(iomfb_swap_start) / 4), 0x14,
			       0xaa0103f3u, 0x4d0au);
	applied += patch_probe(img, span, "uc_externalMethod",
			       uc_external_method,
			       (u32)(sizeof(uc_external_method) / 4), 0x18,
			       0xaa0203f4u, 0x4d0bu);
	applied += patch_probe(img, span, "pvg_start_hw_block",
			       pvg_start_hw_block,
			       (u32)(sizeof(pvg_start_hw_block) / 4), 0x18,
			       0xaa0003f4u, 0x4d0cu);
	/*
	 * Why does a process abort?  build_userspace_exit_reason() receives
	 * the reason string of every abort_with_payload(); probe 27 prints it.
	 */
	applied += patch_probe(img, span, "build_userspace_exit_reason",
			       exit_reason,
			       (u32)(sizeof(exit_reason) / 4), 0x30,
			       0xaa0003f6u, 0x4d1bu);
/*
 * threadsignal: delivers signals to threads. Probe 28 logs SIGABRT deliveries.
 */
applied += patch_probe(img, span, "threadsignal",
			       threadsignal,
			       (u32)(sizeof(threadsignal) / 4), 0x00,
			       0xd503237fu, 0x4d1cu);
	/*
	 * The three create_default_fb_surface sites all anchor on the same
	 * 32-instruction pattern, and the gate below rewrites a word *inside
	 * it (+0x60).  Arm the two sites that live past the pattern first,
	 * so it cannot make the anchor unfindable.
	 *
	 * After the gate: did the surface object and its memory region exist?
	 */
	applied += patch_probe(img, span, "create_default_fb_surface_obj",
			       create_default_fb,
			       (u32)(sizeof(create_default_fb) / 4), 0xbc,
			       0xb40006d6u, 0x4d19u);
	applied += patch_probe(img, span, "create_default_fb_region",
			       create_default_fb,
			       (u32)(sizeof(create_default_fb) / 4), 0x120,
			       0xb4000280u, 0x4d1au);
	/*
	 * The gate itself: `tbz w8, #0` on this[0x1cc0] (function + 0x60).
	 * The handler (lib.c, probe 24) logs the real gate inputs and, where
	 * they are zero, supplies them; the cmp/ccmp/b.eq that follows then
	 * sees non-zero width/height and the default framebuffer is built.
	 */
	applied += patch_probe(img, span, "create_default_fb_force",
			       create_default_fb,
			       (u32)(sizeof(create_default_fb) / 4), 0x60,
			       0x360009a8u, 0x4d18u);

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
		u64 va;
		u32 imm;
	} sites[] = {
		{ GH_EAN_VA,        GH_XART_HVC | 0u },	/* ean()        */
		{ GH_EANGETSIZE_VA, GH_XART_HVC | 1u },	/* eanGetSize() */
		{ GH_EANREAD_VA,    GH_XART_HVC | 2u },	/* eanRead()    */
		{ GH_EANWRITE_VA,   GH_XART_HVC | 3u },	/* eanWrite()   */
		{ GH_EANSWAP_VA,    GH_XART_HVC | 4u },	/* eanSwap()    */
	};
	u64 delta = kc_link_delta(m);
	int i, n = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	for (i = 0; i < (int)(sizeof(sites) / sizeof(sites[0])); i++) {
		u64 fo = sites[i].va - delta;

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
	/* 0x...614 bl _stash_is_subject_to_xart; 0x...618 tbz w0,#0,<panic> */
	static const u64 va = 0xfffffe000898e618ull;
	u64 delta = kc_link_delta(m);
	u64 fo;

	if (delta == (u64)-1) {
		return 0;
	}
	fo = va - delta;
	if (fo < 4 || fo + 0x40 > span ||
	    rd32(img + fo - 4) != 0x97ffff86u ||	/* bl */
	    rd32(img + fo) != 0x36000460u ||		/* tbz w0,#0,#0x8c */
	    rd32(img + fo + 0x3c) != 0x92800008u) {	/* mov x8, #-1 (cleanup) */
		gh_uart_puts("stash destroy: shape unexpected, left alone\n");
		return 0;
	}
	wr32(img + fo, 0x340001e0u);	/* cbz w0, <cleanup> (+0x3c) */
	gh_loghex("stash destroy: no-xart delete is a no-op: ", 1);
	return 1;
}

/*
 * Force the "no system mapper" path so IODMACommand descriptors carry physical
 * addresses.
 *
 * IOMapper::setMapperRequired(hasMapper) stores kHasMapper (2) into gSystem when
 * hasMapper is true, else kNoMapper (0); IODMACommand consults gSystem to decide
 * whether to run its DMA address through a mapper.  This machine has no IOMMU --
 * the AVP's is an AppleVirtIOIOMMU PCI function (vendor 0x1af4 device 0x001a) we
 * do not model -- so whatever mapper is in play only produces IOVAs in the
 * /arm-io ranges window (0x08xxxxxxxx), which the emulated AES engine cannot
 * resolve to DRAM.  Turn the function's leading `cbz w0, <no-mapper>` into an
 * unconditional branch so it always takes the kNoMapper path, and every DMA
 * descriptor (AES included) is then a physical address.
 *
 * Address is for 26A428 (vma2); a by-name lookup is the intended replacement.
 */
static int __attribute__((unused))
patch_apple_imapper_nomapper(u8 *img, u64 span, const gh_macho *m)
{
	u64 va = 0xfffffe000a71faa4ull;	/* IOMapper::setMapperRequired(bool) */
	u64 va2 = 0xfffffe000a71f240ull;	/* IOMapper::start: gSystem = this */
	u64 va3 = 0xfffffe000a732554ull;	/* IORangeAllocator::init: mov x1,#0 */
	u64 va4 = 0xfffffe000a72aaf0ull;	/* IOMemoryDescriptor: cbz x9,[gSystem] */
	u64 delta = kc_link_delta(m);
	u64 fo, fo2, fo3, fo4;
	int n = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	fo = va - delta;
	if (fo + 4 <= span && rd32(img + fo) == 0x340000a0u) {
		wr32(img + fo, 0x14000005u);	/* b +0x14 -> kNoMapper path */
		n++;
	}
	/*
	 * The system mapper's start() also stores itself into gSystem, which
	 * would put a real mapper back after the call above.  Drop that store
	 * so gSystem stays kNoMapper and IODMACommand keeps physical addresses.
	 */
	fo2 = va2 - delta;
	if (fo2 + 4 <= span && rd32(img + fo2) == 0xf9000033u) {
		wr32(img + fo2, ARM64_NOP);	/* str x19, [x1] (gSystem) */
		n++;
	}
	/*
	 * IORangeAllocator::init() seeds its free list with
	 * deallocate(0, endOfRange + 1), i.e. a fragment from address 0.
	 * IOPlatformExpert::start() builds the platform "Platform Memory
	 * Ranges" with withRange(0xffffffff, ...), so the DMA range is
	 * [0, 0xffffffff] -- which on this QEMU-derived layout includes the
	 * SoC/device window (0x08000000..0x40000000).  IOMallocContiguous then
	 * places the AES engine's buffers in device space, where QEMU has no
	 * RAM, so the emulated AES reads zeros.  Seed the fragment from
	 * RAM_BASE (0x40000000) instead, so the range is [1 GiB, 5 GiB) -- real
	 * DRAM -- and DMA buffers land in backed memory.
	 */
	fo3 = va3 - delta;
	if (fo3 + 4 <= span && rd32(img + fo3) == 0xd2800001u) {
		wr32(img + fo3, 0xd2a80001u);	/* mov x1,#0x40000000 */
		n++;
	}
	/*
	 * Probe: report IOMapper::gSystem at the descriptor walk and branch
	 * exactly as the original `cbz x9, <skip>` would (lib.c probe 29).
	 * This tells us whether descriptors are being mapped to DVAs and what
	 * the system mapper pointer is, without changing behaviour.
	 */
	fo4 = va4 - delta;
	if (fo4 + 4 <= span && rd32(img + fo4) == 0xb40015c9u) {
		wr32(img + fo4, 0xd4000002u | (0x4d1du << 5));
		n++;
	}
	gh_loghex("imapper: physical-DMA patches applied: ", (u64)n);
	return n ? 1 : 0;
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
 * Make AppleS8000AES's IODMACommands unmapped.
 *
 * Even with a NULL mapper, IODMACommand::initWithSpecification() substitutes
 * IOMapper::gSystem whenever the mapping options are not kUnmapped:
 *
 *     if (!mapper && (kUnmapped != MAPTYPE(mappingOptions))) {
 *             IOMapper::checkForSystemMapper();
 *             mapper = IOMapper::gSystem;
 *     }
 *
 * and the *system* mapper turns a buffer's physical segments into IOVAs in
 * the SoC window (0x08..0x0d xxxxxxxx).  This machine has no IOMMU behind
 * that window, so the emulated AES engine (Gatehouse gh_aes_*) reads zeros.
 *
 * AppleS8000AES::start() creates every one of its IODMACommands (the 4 KiB
 * dkey buffer plus the two 0x20-entry descriptor rings) with mappingOptions
 * = kMapped (0).  Rewrite those three call sites to kUnmapped (3): with
 * kUnmapped the fallback above is skipped, the mapper stays NULL, and
 * genIOVMSegments() returns the buffers' real physical addresses, which the
 * engine model can read and write.
 *
 * Addresses are 26A428/vma2; by-name lookup is the planned replacement.
 */
static int __attribute__((unused))
patch_apple_s8000aes_unmapped(u8 *img, u64 span, const gh_macho *m)
{
	/* mov w3, #0 (mappingOptions = kMapped) at the three
	 * IODMACommand::withSpecification() call sites. */
	static const u64 sites[] = {
		0xfffffe00086eda50ull,
		0xfffffe00086edbb0ull,
		0xfffffe00086edbd8ull,
	};
	u64 delta = kc_link_delta(m);
	int n = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	for (u64 i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
		u64 fo = sites[i] - delta;

		if (fo + 4 > span) {
			continue;
		}
		if (rd32(img + fo) != 0x52800003u) {	/* mov w3, #0 */
			gh_loghex("aes unmapped: site unexpected ", sites[i]);
			continue;
		}
		wr32(img + fo, 0x52800063u);		/* mov w3, #3 */
		n++;
	}
	gh_loghex("aes: IODMACommands made unmapped: ", (u64)n);
	return n ? 1 : 0;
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
	static const u64 sites[] = {
		0xfffffe0009305494ull,	/* src getPhysicalAddress return */
		0xfffffe00093054acull,	/* dst getPhysicalAddress return */
	};
	u64 delta = kc_link_delta(m);
	int n = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	for (u64 i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
		u64 fo = sites[i] - delta;

		if (fo + 4 > span) {
			continue;
		}
		if (rd32(img + fo) != 0x51000508u) {	/* sub w8,w8,#1 */
			continue;
		}
		wr32(img + fo, 0xd4000002u | (0x4d1eu << 5));
		n++;
	}
	if (n) {
		gh_loghex("aes: PA probe armed: ", (u64)n);
	}
	return n ? 1 : 0;
}

/*
 * AppleVPKeyStore::_wrap_key_generic (RFC 3394 AES key wrap) reads the wrapped
 * length from [sp,#12] and memcpy's that many bytes into the caller's buffer.
 * That length can exceed the caller's stack buffer (it is only checked against
 * a caller-supplied maximum), which corrupts the stack canary in
 * _make_new_key.  The validated wrapped size is in [sp,#8]; use that instead so
 * the copy cannot overrun.  (Observed during OOBE key creation.)
 */
static int __attribute__((unused)) patch_vpkeystore_wrap_clamp(u8 *img, u64 span, const gh_macho *m)
{
	u64 va = 0xfffffe00089f9a20ull;	/* ldr w28,[sp,#12] */
	u64 delta = kc_link_delta(m);
	u64 fo;

	if (delta == (u64)-1) {
		return 0;
	}
	fo = va - delta;
	if (fo + 4 > span || rd32(img + fo) != 0xb9400ffcu) {
		return 0;
	}
	wr32(img + fo, 0xb9400bfcu);	/* ldr w28,[sp,#8] */
	gh_uart_puts("vpk: wrap length clamped to wrapped size\n");
	return 1;
}

/*
 * Diagnostic: _make_new_key calls an external stub with the address of its
 * 0xC0-byte stack buffer (+8) right after zeroing it.  That call is the prime
 * suspect for the stack-canary overflow seen when applekeystored creates a key
 * during OOBE.  NOP it so the buffer stays zeroed and see whether the overflow
 * (and panic) goes away.
 */
static int __attribute__((unused)) patch_vpkeystore_mnk_stub(u8 *img, u64 span, const gh_macho *m)
{
	u64 va = 0xfffffe00089876b4ull;	/* bl <external stub> */
	u64 delta = kc_link_delta(m);
	u64 fo;

	if (delta == (u64)-1) {
		return 0;
	}
	fo = va - delta;
	if (fo + 4 > span || rd32(img + fo) != 0x9402b082u) {
		return 0;
	}
	wr32(img + fo, ARM64_NOP);
	gh_uart_puts("vpk: _make_new_key buffer-init stub skipped\n");
	return 1;
}

/*
 * Diagnostic: sample _make_new_key's stored stack canary before and after the
 * wrap so one boot identifies which step corrupts it.  0x8987774 is the
 * `add x1,sp,#0x10` before the _wrap_key call; 0x8987790 is `ldr x19,[sp,#8]`
 * just after it.  Both are emulated in lib.c (probes 32 and 31).
 */
static int patch_vpkeystore_canary_probe(u8 *img, u64 span, const gh_macho *m)
{
	static const u64 sites[] = {
		0xfffffe0008987774ull,	/* add x1,sp,#0x10 (before) */
		0xfffffe0008987790ull,	/* ldr x19,[sp,#8] (after) */
	};
	static const u32 want[] = { 0x910043e1u, 0xf94007f3u };
	static const u32 imm[] = { 0x4d20u, 0x4d1fu };
	u64 delta = kc_link_delta(m);
	int n = 0;

	if (delta == (u64)-1) {
		return 0;
	}
	for (u64 i = 0; i < sizeof(sites) / sizeof(sites[0]); i++) {
		u64 fo = sites[i] - delta;

		if (fo + 4 > span || rd32(img + fo) != want[i]) {
			continue;
		}
		wr32(img + fo, 0xd4000002u | (imm[i] << 5));
		n++;
	}
	if (n) {
		gh_loghex("vpk: canary probes armed: ", (u64)n);
	}
	return n ? 1 : 0;
}

int gh_patch_kernel(u8 *img, u64 span, const gh_macho *m, u32 intx_lines)
{
	int applied = 0;

	/* Apple VM platform hypercalls (see above). */
	applied += patch_apple_hypercalls(img, span);

	/* Image4 ignition-blob sysctl (see above). */
	applied += patch_apple_image4_ignition_sysctl(img, span);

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
	/* Diagnostic only (disabled): */
	/* applied += patch_vpkeystore_wrap_clamp(img, span, m); */
	/* applied += patch_vpkeystore_mnk_stub(img, span, m); */
	/* applied += patch_vpkeystore_canary_probe(img, span, m); */
	/*
	 * NOTE: forcing the AES kext's internal IODMACommands to kUnmapped was
	 * tried and is not needed -- the engine's addresses are SoC-relative
	 * DPAs, not gSystem IOVAs.  Left disabled to keep the boot stable.
	 */
	/* applied += patch_apple_s8000aes_unmapped(img, span, m); */

	/*
	 * NOTE (SEP bring-up): forcing IOMapper::gSystem to kNoMapper was tried
	 * and reverted.  It is not the source of the AES engine's addresses
	 * (a runtime probe showed gSystem == 0 there anyway), and zeroing the
	 * system mapper breaks the paravirtual GPU's resource heap (it needs
	 * the mapped DVA path).  The platform's own mapper selection is left
	 * alone; the AES engine-address translation is handled in gh_aes_*.
	 */
	/* applied += patch_apple_imapper_nomapper(img, span, m); */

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

	/* Display swap-path probes (diagnostic, see above). */
	applied += patch_swap_probes(img, span);

	return applied;
}
