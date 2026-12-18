// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * tools/sha3_probe.c - check gatehouse/src/pac.c's SHA3 emulation against the
 * instructions themselves.
 *
 * FEAT_SHA3 is optional, so a core without it (QEMU's cortex-a76 model, an
 * ARMv8.2 SoC that leaves the crypto extensions out) needs EOR3/BCAX/RAX1/XAR
 * emulated.  This program runs each instruction on a CPU that has it and
 * prints the result next to the scalar model pac.c evaluates; the "hw" and
 * "md" lines must be identical.  It is a bare-metal ELF: no libc, output on
 * the virt machine's PL011.
 *
 *	clang --target=aarch64-none-elf -march=armv8.6-a+sha3 \
 *	    -ffreestanding -fno-stack-protector -nostdlib -O1 -fuse-ld=lld \
 *	    -Wl,-Ttext=0x40000000 -Wl,-e,_start -o sha3_probe.elf tools/sha3_probe.c
 *	qemu-system-aarch64 -M virt -cpu max -nographic -kernel sha3_probe.elf
 *
 * The same program on -cpu cortex-a76 is expected to fault at the first SHA3
 * instruction: that is exactly what the emulator in pac.c exists to avoid.
 */

typedef unsigned long long u64;
typedef unsigned __int128 u128;

#define UART 0x09000000UL

struct vecs {
	u128 n, m, a, eor3, bcax, rax1, xar, xar0, xar63;
};

static struct vecs V;

static void putc_(char c) { *(volatile unsigned int *)UART = (unsigned int)(unsigned char)c; }

static void put128(u128 v)
{
	int i;

	for (i = 124; i >= 0; i -= 4) {
		unsigned d = (unsigned)((v >> i) & 0xf);

		putc_(d < 10 ? (char)('0' + d) : (char)('a' + d - 10));
	}
	putc_('\n');
}

static void tag(const char *s)
{
	while (*s)
		putc_(*s++);
}

static void hw(void)
{
	__asm__ volatile(
	    "adrp x0, V\n\t"
	    "add  x0, x0, :lo12:V\n\t"
	    "ldp  q16, q17, [x0]\n\t"		/* n, m */
	    "ldr  q18, [x0, #32]\n\t"		/* a */
	    "eor3 v24.16b, v16.16b, v17.16b, v18.16b\n\t"
	    "bcax v25.16b, v16.16b, v17.16b, v18.16b\n\t"
	    "rax1 v26.2d,  v16.2d,  v17.2d\n\t"
	    "xar  v27.2d,  v16.2d,  v17.2d, #13\n\t"
	    "xar  v28.2d,  v16.2d,  v17.2d, #0\n\t"
	    "xar  v29.2d,  v16.2d,  v17.2d, #63\n\t"
	    "stp  q24, q25, [x0, #48]\n\t"
	    "stp  q26, q27, [x0, #80]\n\t"
	    "stp  q28, q29, [x0, #112]\n\t"
	    ::: "x0", "v16", "v17", "v18", "v24", "v25", "v26", "v27", "memory");
}

static u64 rol64(u64 v, unsigned n) { return (v << n) | (v >> (64 - n)); }
static u64 ror64(u64 v, unsigned n) { return (v >> n) | (v << (64 - n)); }

static void model(void)
{
	u64 nlo = (u64)V.n, nhi = (u64)(V.n >> 64);
	u64 mlo = (u64)V.m, mhi = (u64)(V.m >> 64);
	u64 alo = (u64)V.a, ahi = (u64)(V.a >> 64);
	u128 e = ((u128)(nhi ^ mhi ^ ahi) << 64) | (nlo ^ mlo ^ alo);
	u128 b = ((u128)((mhi & ~ahi) ^ nhi) << 64) | ((mlo & ~alo) ^ nlo);
	u128 r = ((u128)(rol64(mhi, 1) ^ nhi) << 64) | (rol64(mlo, 1) ^ nlo);
	u128 x = ((u128)ror64(nhi ^ mhi, 13) << 64) | ror64(nlo ^ mlo, 13);

	tag("eor3 hw: "); put128(V.eor3); tag("eor3 md: "); put128(e);
	tag("bcax hw: "); put128(V.bcax); tag("bcax md: "); put128(b);
	tag("rax1 hw: "); put128(V.rax1); tag("rax1 md: "); put128(r);
	tag("xar  hw: "); put128(V.xar);  tag("xar  md: "); put128(x);
	tag("xar0 hw: "); put128(V.xar0);
	tag("xar0 md: "); put128(((u128)(nhi ^ mhi) << 64) | (nlo ^ mlo));
	tag("xar63 hw: "); put128(V.xar63);
	tag("xar63 md: "); put128(((u128)ror64(nhi ^ mhi, 63) << 64) |
	    ror64(nlo ^ mlo, 63));
}

void kmain(void)
{
	unsigned i;

	for (i = 0; i < 16; i++) {
		/* deterministic, non-symmetric patterns */
		((u64 *)&V.n)[i] = 0x0123456789abcdefull +
		    (0x1111111111111111ull * (u64)(i + 1));
	}
	hw();
	model();
	for (;;)
		__asm__ volatile("wfi");
}

__asm__(
    ".global _start\n"
    "_start:\n"
    "	ldr x0, =0x09000000\n"
    "	mov w1, #0x4b\n"
    "	str w1, [x0]\n"
    "	ldr x9, =0x40200000\n"
    "	mov sp, x9\n"
    "	mov x9, #0x300000\n"
    "	msr cpacr_el1, x9\n"
    "	isb\n"
    "	msr daifclr, #0xf\n"
    "	bl kmain\n"
    "1:	wfi\n"
    "	b 1b\n");