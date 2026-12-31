// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/lib.c - freestanding string/memory helpers + logging.
 */
#include "gh.h"
#include "shadow.h"
#include "ldst.h"
#include "version.h"

/* SMP handoff: gh_secondary_args is filled by gh_psci (the release) and read
 * by gh_secondary_park (el2.S), which the platform entered at Gatehouse start.
 * gh_secondary_count comes from the machine description (main.c). */
struct gh_secondary_arg gh_secondary_args[GH_MAX_CPUS];
u32 gh_secondary_count = 1;
u32 gh_cpu_mpidr[GH_MAX_CPUS];
u32 gh_cpu_mpidr_count;

/* Find the linear CPU index whose ADT /cpus/cpuN/reg equals `mpidr`
 * (AFF1:AFF0).  Returns 1 and fills *out when present. */
int gh_cpu_find_index(u32 mpidr, unsigned *out)
{
	u32 m = mpidr & 0xffffu;
	u32 n = __atomic_load_n(&gh_cpu_mpidr_count, __ATOMIC_ACQUIRE);
	u32 i;

	if (n > GH_MAX_CPUS)
		n = GH_MAX_CPUS;
	for (i = 0; i < n; i++)
		if (gh_cpu_mpidr[i] == m) {
			if (out)
				*out = i;
			return 1;
		}
	return 0;
}

unsigned gh_core_index_of_mpidr(u32 mpidr)
{
	unsigned idx;

	if (gh_cpu_find_index(mpidr, &idx))
		return idx;
	/* Before the topology is published only the boot CPU runs.  On QEMU
	 * (and the dedicated service core) MPIDR is also the linear index, so
	 * keep that fallback for an index not in the XNU topology. */
	if (!__atomic_load_n(&gh_cpu_mpidr_count, __ATOMIC_ACQUIRE))
		return 0;
	{
		u32 m = mpidr & 0xffffu;

		return m < GH_MAX_CPUS ? (unsigned)m : 0;
	}
}

u32 gh_core_mpidr_for_index(unsigned index)
{
	if (index < GH_MAX_CPUS &&
	    index < __atomic_load_n(&gh_cpu_mpidr_count, __ATOMIC_ACQUIRE))
		return gh_cpu_mpidr[index];
	return (u32)index;
}
u64 gh_pac_keys[10];
int gh_has_pauth;
u64 gh_smc_resume;		/* set by gh_el1_smc, read by gh_el2_sync */
u64 gh_boot_args_pa;		/* physical boot_args page, set by main.c */

/*
 * Build the build number from __DATE__, which C guarantees is "Mmm DD YYYY"
 * (the day is space-padded, not zero-padded, for single digits).  We want
 * DDMMYY followed by the stage suffix.
 */
const char *gh_version_string(char *buf)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	const char *d = __DATE__;
	const char *p = months;
	int mon = 1, day, year, i = 0;

	for (; p < months + 36; p += 3) {
		if (p[0] == d[0] && p[1] == d[1] && p[2] == d[2]) {
			mon = (int)((p - months) / 3) + 1;
			break;
		}
	}
	day = (d[4] == ' ' ? 0 : d[4] - '0') * 10 + (d[5] - '0');
	year = (d[7] - '0') * 1000 + (d[8] - '0') * 100 +
	    (d[9] - '0') * 10 + (d[10] - '0');

	buf[i++] = (char)('0' + day / 10);
	buf[i++] = (char)('0' + day % 10);
	buf[i++] = (char)('0' + mon / 10);
	buf[i++] = (char)('0' + mon % 10);
	buf[i++] = (char)('0' + (year / 10) % 10);
	buf[i++] = (char)('0' + year % 10);

	for (p = GH_VERSION_STAGE; *p; p++) {
		buf[i++] = *p;
	}
	buf[i] = 0;
	return buf;
}

/*
 * Clean [base, base+len) to the point of coherency.  Used while UEFI's caches
 * are still on, before the handover, for data a *different* core will read with
 * its caches off (the service guest's RAM window and its handoff globals).
 */
void gh_flush_range(u64 base, u64 len)
{
	u64 ctr, line, dline, start, end;

	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	dline = 4ull << ((ctr >> 16) & 0xf);
	start = base & ~(dline - 1);
	end = (base + len + dline - 1) & ~(dline - 1);
	for (line = start; line < end; line += dline)
		__asm__ volatile("dc civac, %0" :: "r"(line) : "memory");
	__asm__ volatile("dsb ish" ::: "memory");
}

void gh_flush_loader_image(void)
{
	u64 lo, hi;

	gh_memory_loader_range(&lo, &hi);
	if (hi > lo)
		gh_flush_range(lo, hi - lo);
}

/*
 * XNU SMP handoff cache maintenance.
 *
 * XNU prepares the per-CPU structures and bootstrap page tables for a
 * secondary while running with the boot CPU's stage-1 caches enabled, then
 * releases the secondary through PSCI CPU_ON.  The secondary enters XNU with
 * its MMU and caches off (SCTLR_EL1 = 0), so anything still dirty in the boot
 * CPU's caches is invisible to it -- and may later be overwritten by eviction
 * of the stale line.  Apple's coherent fabric hides this; a generic ARMv8 core
 * does not.  Clean all of the handoff data to the point of coherency on the
 * core that releases the secondary, immediately before the release.
 *
 * The addresses are discovered from the physical reset-vector page passed as
 * XNU's CPU_ON entry argument, not from any machine-specific constant:
 *   - the reset vector's ADRP/ADD pairs name ResetHandlerData and
 *     const_boot_args;
 *   - ResetHandlerData + CPU_DATA_ENTRIES points at CpuDataEntries, whose
 *     entries hold each cpu_data_t physical address;
 *   - the reset handler named by the reset vector references
 *     bootstrap_pagetables and the cpu_ttep global (whose value is the root
 *     page-table physical address).
 * Only ranges inside Gatehouse's managed DRAM window are touched.
 */
static int gh_pa_in_ram(u64 pa, u64 len)
{
	u64 base = gh_memory_base();
	u64 top = gh_memory_top();

	if (!base || top <= base || pa < base || pa >= top)
		return 0;
	return len <= top - pa;
}

static void gh_clean_poc_pa(u64 pa, u64 len)
{
	u64 base = gh_memory_base(), top = gh_memory_top();
	u64 ctr, dline, start, end, p;

	if (!base || top <= base || !len)
		return;
	if (pa < base) {
		if (len <= base - pa)
			return;
		len -= base - pa;
		pa = base;
	}
	if (pa >= top)
		return;
	if (len > top - pa)
		len = top - pa;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	dline = 4ull << ((ctr >> 16) & 0xf);
	start = pa & ~(dline - 1);
	end = (pa + len + dline - 1) & ~(dline - 1);
	for (p = start; p < end; p += dline)
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static u64 gh_a64_adrp_pa(u64 pc, u32 insn)
{
	u64 imm = (u64)(((insn >> 29) & 3u) |
	    (((insn >> 5) & 0x7ffffu) << 2));

	if (imm & (1ull << 20))
		imm -= (1ull << 21);
	return (pc & ~0xfffull) + (imm << 12);
}

/* Decode 64-bit ADD (immediate), with optional LSL #12. */
static int gh_a64_add_imm(u32 insn, u32 *rd, u32 *rn, u64 *delta,
    int *lsl12)
{
	u32 imm;

	if ((insn & 0xff800000u) != 0x91000000u)
		return 0;
	*rd = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	imm = (insn >> 10) & 0xfffu;
	if (lsl12)
		*lsl12 = (int)((insn >> 22) & 1u);
	*delta = (u64)imm << ((insn & (1u << 22)) ? 12 : 0);
	return 1;
}

/* Decode LDR xRt, [xRn, #imm] (unsigned immediate). */
static int gh_a64_ldr_x(u32 insn, u32 *rt, u32 *rn, u32 *off)
{
	if ((insn & 0xffc00000u) != 0xf9400000u)
		return 0;
	*rt = insn & 0x1fu;
	*rn = (insn >> 5) & 0x1fu;
	*off = ((insn >> 10) & 0xfffu) * 8u;
	return 1;
}

static u64 gh_a64_b_target(u64 pc, u32 insn)
{
	i64 d = (i64)(insn & 0x03ffffffu);

	if (d & (1ll << 25))
		d -= 1ll << 26;
	return (u64)((i64)pc + (d << 2));
}

static int gh_a64_is_msr_ttbr1(u32 insn, u32 *rt)
{
	/* msr ttbr1_el1, xRt: base encoding observed as 0xd5182020. */
	if ((insn & 0xffffffe0u) != 0xd5182020u)
		return 0;
	*rt = insn & 0x1fu;
	return 1;
}

static void gh_flush_xnu_smp_handoff(u64 entry)
{
	u64 base = gh_memory_base(), top = gh_memory_top();
	u64 rv = entry, reset_data_pa = 0, entries_pa = 0, entries_sz = 0;
	u64 const_ba_pa = 0, boot_pt_pa = 0, cpu_ttep_global = 0;
	u64 cpu_ttep_root = 0;
	u64 handlers[4];
	u32 nhandlers = 0;
	u32 i, step;
	int ok = 1;

	if (!base || top <= base || !entry || (entry & 3u) ||
	    !gh_pa_in_ram(entry, 8)) {
		gh_uart_puts("smp: handoff entry outside RAM\n");
		return;
	}
	for (i = 0; i < 4u; i++) {
		u32 w = *(volatile u32 *)rv;

		if ((w & 0xfc000000u) != 0x14000000u)
			break;
		{
			u64 t = gh_a64_b_target(rv, w);

			if (t == rv || (t & 3u) || !gh_pa_in_ram(t, 4))
				break;
			rv = t;
		}
	}

	/* Locate the reset-vector data references and handler checks. */
	{
		u64 val[32];
		u8 known[32];
		u64 p, end;

		for (i = 0; i < 32u; i++) {
			val[i] = 0;
			known[i] = 0;
		}
		end = rv + 0x400;
		if (end > top || end < rv)
			end = top;
		for (p = rv; p + 4 <= end; p += 4) {
			u32 w = *(volatile u32 *)p;
			u32 rd, rn, rt, off;
			u64 delta;

			if ((w & 0x9f000000u) == 0x90000000u) {
				rd = w & 0x1fu;
				val[rd] = gh_a64_adrp_pa(p, w);
				known[rd] = 1;
				continue;
			}
			if (gh_a64_add_imm(w, &rd, &rn, &delta, 0)) {
				/* MAX_CPUS * sizeof(cpu_data_entry_t). */
				if (rd == 3u && rn == 1u &&
				    delta >= 16u && delta <= 0x4000u &&
				    (delta & 15u) == 0u)
					entries_sz = delta;
				if (known[rn]) {
					val[rd] = val[rn] + delta;
					known[rd] = 1;
				} else {
					known[rd] = 0;
				}
				if (rd == 20u && rn == 20u &&
				    known[20] && val[20] &&
				    gh_pa_in_ram(val[20], 8))
					const_ba_pa = val[20];
				if (rd == 2u && rn == 2u && known[2] &&
				    gh_pa_in_ram(val[2], 4) &&
				    nhandlers < 4u) {
					u32 k;
					int dup = 0;

					for (k = 0; k < nhandlers; k++)
						if (handlers[k] == val[2])
							dup = 1;
					if (!dup)
						handlers[nhandlers++] = val[2];
				}
				continue;
			}
			if (gh_a64_ldr_x(w, &rt, &rn, &off)) {
				if (rt == 1u && rn == 19u &&
				    known[19] && reset_data_pa == 0 &&
				    gh_pa_in_ram(val[19], 16)) {
					reset_data_pa = val[19];
					if (off + 8u <= 16u)
						entries_pa =
						    *(volatile u64 *)(val[19] + off);
				}
				known[rt] = 0;
			}
		}
	}
	if (!reset_data_pa || !entries_pa ||
	    (entries_pa & 7u) || !gh_pa_in_ram(entries_pa, 16))
		ok = 0;

	if (!ok) {
		gh_uart_puts("smp: handoff decode incomplete\n");
		gh_loghex("  reset_data_pa : ", reset_data_pa);
		gh_loghex("  entries_pa    : ", entries_pa);
	}

	/* ResetHandlerData and the copy of boot_args XNU actually reads. */
	if (reset_data_pa)
		gh_clean_poc_pa(reset_data_pa, 0x100);
	if (const_ba_pa)
		gh_clean_poc_pa(const_ba_pa, 0x1000);
	if (gh_boot_args_pa && gh_pa_in_ram(gh_boot_args_pa, 8))
		gh_clean_poc_pa(gh_boot_args_pa, 0x1000);

	if (entries_pa) {
		if (!entries_sz)
			entries_sz = 0x200;
		if (!gh_pa_in_ram(entries_pa, entries_sz))
			entries_sz = top > entries_pa ?
			    top - entries_pa : 0;
		if (entries_sz > 0x1000)
			entries_sz = 0x1000;
		gh_clean_poc_pa(entries_pa, entries_sz);
		for (i = 0; i + 16u <= entries_sz; i += 16u) {
			u64 e = entries_pa + i;
			u64 cd;

			if ((e & 7u) || !gh_pa_in_ram(e, 8))
				break;
			cd = *(volatile u64 *)e;
			if (cd && (cd & 3u) == 0 &&
			    gh_pa_in_ram(cd, 0x100))
				gh_clean_poc_pa(cd, 0x1000);
		}
	}

	/* Decode start_cpu/common_start from each handler the reset vector
	 * validates: they give bootstrap_pagetables and the cpu_ttep global. */
	for (i = 0; i < nhandlers && (!boot_pt_pa ||
	    !cpu_ttep_global); i++) {
		u64 val[32];
		u8 known[32];
		u64 global_ldr[32];
		u64 p, end;

		for (step = 0; step < 32u; step++) {
			val[step] = 0;
			known[step] = 0;
			global_ldr[step] = 0;
		}
		end = handlers[i] + 0x600;
		if (end > top || end < handlers[i])
			end = top;
		for (p = handlers[i]; p + 4 <= end; p += 4) {
			u32 w = *(volatile u32 *)p;
			u32 rd, rn, rt, off;
			u64 delta;

			if ((w & 0x9f000000u) == 0x90000000u) {
				rd = w & 0x1fu;
				val[rd] = gh_a64_adrp_pa(p, w);
				known[rd] = 1;
				global_ldr[rd] = 0;
				continue;
			}
			if (gh_a64_add_imm(w, &rd, &rn, &delta, 0)) {
				if (known[rn]) {
					val[rd] = val[rn] + delta;
					known[rd] = 1;
				} else {
					known[rd] = 0;
				}
				global_ldr[rd] = 0;
				continue;
			}
			if (gh_a64_ldr_x(w, &rt, &rn, &off)) {
				if (rt == rn && known[rn]) {
					global_ldr[rt] = val[rn] + off;
				} else {
					global_ldr[rt] = 0;
				}
				known[rt] = 0;
				continue;
			}
			if (gh_a64_is_msr_ttbr1(w, &rt)) {
				if (global_ldr[rt] &&
				    gh_pa_in_ram(global_ldr[rt], 8)) {
					cpu_ttep_global = global_ldr[rt];
					cpu_ttep_root =
					    *(volatile u64 *)cpu_ttep_global &
					    ~0x3fffull;
				} else {
					/* add x0, xRn, #imm, lsl #12 just before */
					u32 k;

					for (k = 1; k <= 8u; k++) {
						u64 q = p - 4u * k;
						u32 qw, qrd, qrn;
						u64 qd;
						int sh;

						if (q < handlers[i])
							break;
						qw = *(volatile u32 *)q;
						if (!gh_a64_add_imm(qw, &qrd,
						    &qrn, &qd, &sh))
							continue;
						if (qrd != rt || !sh ||
						    !known[qrn] || !val[qrn] ||
						    !gh_pa_in_ram(val[qrn], 8))
							continue;
						boot_pt_pa = val[qrn];
						break;
					}
				}
			}
		}
	}

	if (boot_pt_pa)
		gh_clean_poc_pa(boot_pt_pa, 0x20000);
	if (cpu_ttep_global) {
		gh_clean_poc_pa(cpu_ttep_global, 0x100);
		if (cpu_ttep_root && gh_pa_in_ram(cpu_ttep_root, 0x4000))
			gh_clean_poc_pa(cpu_ttep_root, 0x4000);
	}
	if (!boot_pt_pa || !cpu_ttep_global || !cpu_ttep_root)
		gh_uart_puts("smp: handoff page-table decode incomplete\n");
	gh_loghex("smp: xnu handoff boot_pt  : ", boot_pt_pa);
	gh_loghex("smp: xnu handoff cpu_ttep : ", cpu_ttep_root);
}

void *gh_memset(void *d, int c, u64 n)
{
	u8 *p = (u8 *)d;
	while (n--) {
		*p++ = (u8)c;
	}
	return d;
}

void *gh_memmove(void *d, const void *s, u64 n)
{
	u8 *dd = (u8 *)d;
	const u8 *ss = (const u8 *)s;
	u64 i;

	if (dd == ss || n == 0)
		return d;
	if (dd < ss || dd >= ss + n) {
		for (i = 0; i < n; i++)
			dd[i] = ss[i];
	} else {
		for (i = n; i > 0; i--)
			dd[i - 1] = ss[i - 1];
	}
	return d;
}

void *gh_memcpy(void *d, const void *s, u64 n)
{
	u8 *dp = (u8 *)d;
	const u8 *sp = (const u8 *)s;
	while (n--) {
		*dp++ = *sp++;
	}
	return d;
}

int gh_memcmp(const void *a, const void *b, u64 n)
{
	const u8 *x = (const u8 *)a, *y = (const u8 *)b;
	while (n--) {
		if (*x != *y) {
			return (int)*x - (int)*y;
		}
		x++;
		y++;
	}
	return 0;
}

u64 gh_strlen(const char *s)
{
	u64 n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

void gh_log(const char *s)
{
	gh_uart_puts(s);
}

void gh_loghex(const char *tag, u64 v)
{
	gh_uart_puts(tag);
	gh_uart_puthex(v);
	gh_uart_putc('\n');
}

/* The exception level this code is running at (0-3).  Gatehouse runs at the
 * EL the firmware hands it: EL1 without the virtualization extensions, EL2
 * with them (QEMU `virt,virtualization=on`, and on hardware with EL2).  The
 * distinction decides whether the final handoff has to install Trestle's
 * EL2 state before eret-ing to XNU at EL1. */
u64 gh_current_el(void)
{
	u64 v;
	__asm__ volatile("mrs %0, CurrentEL" : "=r"(v));
	return (v >> 2) & 3;
}

__attribute__((used))
void gh_el2_unexpected_c(u64 esr, u64 far, u64 elr, u64 spsr, u64 cel, u64 hcr)
{
	gh_uart_puts("\nEL2 unexpected exception\n");
	gh_loghex("esr_el2         : ", esr);
	gh_loghex("far_el2         : ", far);
	gh_loghex("elr_el2         : ", elr);
	gh_loghex("spsr_el2        : ", spsr);
	gh_loghex("CurrentEL       : ", cel);
	gh_loghex("hcr_el2         : ", hcr);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

/*
 * The first service behind Trestle's EL2 trap layer: HVC/SMC from XNU.
 *
 * With EL2 present, every HVC and SMC executed at EL1 traps to Trestle.  Two
 * callers exist on this platform:
 *
 *   - PSCI (0x8400_00xx / 0xc400_00xx), which QEMU used to answer itself;
 *   - Apple's AVP platform calls (0xc100_00xx).  Gatehouse has already
 *     neutralised the "branch to self unless x0 == 0" wedge after each site,
 *     so NOT_SUPPORTED is the same answer QEMU gave and is safe here.
 *
 * The PSCI subset is the one Trestle's power manager will own once the
 * platform library is linked into the boot image; keeping it here for now
 * means the EL1 handoff can be validated without that larger change.
 *
 * Note: for HVC/SMC the architectural preferred return address is already the
 * instruction *after* the trap, so ELR_EL2 is returned unchanged.
 */
#define ESR_EC_WFI_WFE	0x01u
#define ESR_EC_HVC64	0x16u
#define ESR_EC_SMC64	0x17u
#define ESR_EC_SYSREG	0x18u	/* trapped MSR/MRS of a system register */
#define ESR_EC_IABT_LOW	0x20u	/* instruction abort from lower EL */
#define ESR_EC_DABT_LOW	0x24u
#define ESR_EC_SW_STEP_LOW 0x32u /* software step from lower EL */
#define ESR_EC_SW_STEP_SAME 0x33u

/*
 * Boot probes.  patch.c replaces one register-copy instruction in a chosen
 * function with `hvc #0x4d0N`; the HVC lands here, which logs the site and
 * emulates the instruction it displaced before resuming at the next one.  The
 * probe exists so one boot can answer "did this path run?" without a debugger
 * or a behaviour change in the guest.
 */
#define GH_PROBE_MAGIC	0x4d00u

/*
 * Guest memory from EL2.
 *
 * The guest is an EL1 kernel with its own stage-1 tables; stage 2 is an
 * identity map (stage2.c), so a guest VA that stage 1 resolves is also the
 * physical address EL2 can use directly (EL2's own MMU is off).  HCR_EL2.E2H
 * is 0, so `at s1e1r` walks the guest's EL1 regime, not ours.
 *
 * EL2 accesses are Device-nGnRnE (MMU off), so they bypass the guest's
 * caches: clean+invalidate the line first so a read sees what the guest
 * wrote, and so the guest refetches after a write.  Accesses must be naturally
 * aligned (-mstrict-align and Device memory both demand it).
 */
static int gh_guest_pa_mode_fsc(u64 va, u64 *pa, int el0, int write,
    u32 *fsc)
{
	u64 par, saved;

	/* PAR_EL1 is EL1 state the guest may be using; leave it as found. */
	__asm__ volatile("mrs %0, par_el1" : "=r"(saved));
	if (el0) {
		if (write)
			__asm__ volatile("at s1e0w, %1\n\t"
					 "isb\n\t"
					 "mrs %0, par_el1"
					 : "=r"(par) : "r"(va) : "memory");
		else
			__asm__ volatile("at s1e0r, %1\n\t"
					 "isb\n\t"
					 "mrs %0, par_el1"
					 : "=r"(par) : "r"(va) : "memory");
	} else {
		if (write)
			__asm__ volatile("at s1e1w, %1\n\t"
					 "isb\n\t"
					 "mrs %0, par_el1"
					 : "=r"(par) : "r"(va) : "memory");
		else
			__asm__ volatile("at s1e1r, %1\n\t"
					 "isb\n\t"
					 "mrs %0, par_el1"
					 : "=r"(par) : "r"(va) : "memory");
	}
	__asm__ volatile("msr par_el1, %0" :: "r"(saved));
	if (par & 1u) {
		if (fsc)
			*fsc = (u32)((par >> 1) & 0x3fu);
		return -1;		/* PAR_EL1.F: fault, FST in bits [6:1] */
	}
	*pa = (par & 0x0000fffffffff000ull) | (va & 0xfffull);
	return 0;
}

static int gh_guest_pa_mode(u64 va, u64 *pa, int el0, int write)
{
	return gh_guest_pa_mode_fsc(va, pa, el0, write, 0);
}

static int gh_guest_pa(u64 va, u64 *pa)
{
	return gh_guest_pa_mode(va, pa, 0, 0);
}

/* Public EL1 form for the PAC/LSE emulation path.  The guest is a kernel
 * EL1 context there, so the AT S1E1R walk is the right one. */
int gh_guest_pa_el1(u64 va, u64 *pa)
{
	return gh_guest_pa_mode(va, pa, 0, 0);
}

/* Write-permission-checking form for emulated read-modify-write atomics. */
int gh_guest_pa_el1w(u64 va, u64 *pa)
{
	return gh_guest_pa_mode(va, pa, 0, 1);
}

/* Same, but with EL0 permissions: reads the *current process's* user memory. */
int gh_guest_pa_el0(u64 va, u64 *pa)
{
	return gh_guest_pa_mode(va, pa, 1, 0);
}

int gh_guest_pa_el0w(u64 va, u64 *pa)
{
	return gh_guest_pa_mode(va, pa, 1, 1);
}

/* Write-permission check that also reports PAR_EL1.FST on failure. */
int gh_guest_pa_el0w_fsc(u64 va, u64 *pa, u32 *fsc)
{
	return gh_guest_pa_mode_fsc(va, pa, 1, 1, fsc);
}

static void gh_dc_civac(u64 pa)
{
	__asm__ volatile("dc civac, %0\n\tdsb sy" :: "r"(pa) : "memory");
}

static int gh_guest_rd32(u64 va, u32 *out)
{
	u64 pa;

	if ((va & 3u) || gh_guest_pa(va, &pa)) {
		return -1;
	}
	gh_dc_civac(pa);
	*out = *(volatile u32 *)pa;
	return 0;
}

static int gh_guest_wr32(u64 va, u32 v)
{
	u64 pa;

	if ((va & 3u) || gh_guest_pa(va, &pa)) {
		return -1;
	}
	gh_dc_civac(pa);
	*(volatile u32 *)pa = v;
	gh_dc_civac(pa);
	return 0;
}

static int gh_guest_rd8(u64 va, u8 *out)
{
	u64 pa;

	if (gh_guest_pa(va, &pa)) {
		return -1;
	}
	gh_dc_civac(pa);
	*out = *(volatile u8 *)pa;
	return 0;
}

static int gh_guest_wr8(u64 va, u8 v)
{
	u64 pa;

	if (gh_guest_pa(va, &pa)) {
		return -1;
	}
	gh_dc_civac(pa);
	*(volatile u8 *)pa = v;
	gh_dc_civac(pa);
	return 0;
}

/*
 * IOMobileFramebufferLegacy::create_default_fb_surface refuses to build the
 * default framebuffer unless this[0x1cc0] bit 0 is set and the display's
 * width and height (this[0x1bf0], this[0x1bf4]) are both non-zero.  Nothing
 * in IOMobileGraphicsFamily or AppleParavirtGPUIOGPUFamily ever sets that
 * byte, and the only store to width/height is AppleParavirtDisplay's
 * set_digital_out_mode, which needs a host-supplied mode list.  Without the
 * default framebuffer the forced dummy swap carries no layer, so
 * program_hardware_swap_gated is never reached.
 *
 * 1920x1080 is the helper's own built-in default (it asks for
 * framebuffer-width/height and falls back to 0x780 x 0x438) and Lantern's
 * reference mode.
 */
#define GH_FB_DEFAULT_W 1920u
#define GH_FB_DEFAULT_H 1080u
/* Filled from create_default_fb_surface()'s instructions by patch.c. */
u64 gh_fb_off_w;
u64 gh_fb_off_h;
u64 gh_fb_off_flag;

static void gh_force_default_fb(u64 *regs)
{
	u64 self = regs[19];		/* IOMobileFramebufferLegacy *this */
	u32 mem_w = 0, mem_h = 0;
	u8 mem_flag = 0;
	int have_mem;
	u32 w = (u32)regs[20];
	u32 h = (u32)regs[21];
	u8 flag = (u8)(regs[8] & 0xffu);
	int forced = 0;

	have_mem = gh_fb_off_flag && gh_fb_off_w && gh_fb_off_h &&
		   !gh_guest_rd32(self + gh_fb_off_w, &mem_w) &&
		   !gh_guest_rd32(self + gh_fb_off_h, &mem_h) &&
		   !gh_guest_rd8(self + gh_fb_off_flag, &mem_flag);

	gh_uart_puts("fbgate: this=");
	gh_uart_puthex(self);
	gh_uart_puts(" flag=");
	gh_uart_puthex(flag);
	gh_uart_puts(" w=");
	gh_uart_putdec(w);
	gh_uart_puts(" h=");
	gh_uart_putdec(h);
	if (have_mem) {
		gh_uart_puts(" mem[w,h,flag]=");
		gh_uart_putdec(mem_w);
		gh_uart_putc(',');
		gh_uart_putdec(mem_h);
		gh_uart_putc(',');
		gh_uart_puthex(mem_flag);
	} else {
		gh_uart_puts(" (guest memory unreadable)");
	}
	gh_uart_putc('\n');

	if (!(flag & 1u)) {
		regs[8] = (u64)(flag | 1u);	/* tbz w8, #0 now falls through */
		if (have_mem) {
			(void)gh_guest_wr8(self + gh_fb_off_flag,
					   (u8)(mem_flag | 1u));
		}
		forced = 1;
	}
	if (w == 0) {
		regs[20] = GH_FB_DEFAULT_W;
		if (have_mem && mem_w == 0) {
			(void)gh_guest_wr32(self + gh_fb_off_w,
					    GH_FB_DEFAULT_W);
		}
		forced = 1;
	}
	if (h == 0) {
		regs[21] = GH_FB_DEFAULT_H;
		if (have_mem && mem_h == 0) {
			(void)gh_guest_wr32(self + gh_fb_off_h,
					    GH_FB_DEFAULT_H);
		}
		forced = 1;
	}
	if (forced) {
		gh_uart_puts("fbgate: forced default framebuffer ");
		gh_uart_putdec((u32)regs[20]);
		gh_uart_putc('x');
		gh_uart_putdec((u32)regs[21]);
		gh_uart_putc('\n');
	}
}

/*
 * Why did a userland process abort?
 *
 * Every abort_with_payload()/abort_with_reason() goes through the kernel's
 * build_userspace_exit_reason(namespace, code, payload, payload_size,
 * reason_string, flags), and the reason string is a user pointer into the
 * aborting process.  During the syscall that process's TTBR0 is live, so an
 * EL0 translation reads it.  A plain abort() carries no string and never
 * reaches here.
 */
static void gh_log_exit_reason(u64 *regs)
{
	static u32 seen;
	u64 str = regs[4];
	u32 i;

	if (++seen > 32) {
		return;
	}
	gh_uart_puts("abort: namespace=");
	gh_uart_putdec((u32)regs[0]);
	gh_uart_puts(" code=");
	gh_uart_puthex(regs[1]);
	gh_uart_puts(" payload_size=");
	gh_uart_putdec((u32)regs[3]);
	gh_uart_puts(" flags=");
	gh_uart_puthex(regs[5]);
	if (str == 0) {
		gh_uart_puts(" reason=(none)\n");
		return;
	}
	gh_uart_puts(" reason=\"");
	for (i = 0; i < 1024; i++) {
		u64 pa;
		u8 c;

		if (gh_guest_pa_el0(str + i, &pa)) {
			gh_uart_puts("<unreadable>");
			break;
		}
		gh_dc_civac(pa);
		c = *(volatile u8 *)pa;
		if (c == 0) {
			break;
		}
		gh_uart_putc((c >= 0x20 && c < 0x7f) ? (char)c : '.');
	}
	gh_uart_puts("\"\n");
}

static u64 gh_probe_adrp(u64 pc, u32 insn)
{
	u64 immlo = (insn >> 29) & 3u;
	u64 immhi = (insn >> 5) & 0x7ffffu;
	i64 imm = (i64)((immhi << 2) | immlo);

	if (imm & (1ll << 20))
		imm -= 1ll << 21;
	return (pc & ~0xfffull) + ((u64)imm << 12);
}

static u64 gh_probe_bl(u64 pc, u32 insn, u64 *regs)
{
	u32 imm = insn & 0x03ffffffu;
	i64 off;

	if (imm & 0x02000000u)
		imm |= 0xfc000000u;
	off = (i64)(int)imm * 4;
	regs[30] = pc + 4;
	return pc + (u64)off;
}

static u64 gh_fault_ipa_ex(u64 esr, u64 far, u64 hpfar, u64 *par_out);

/* Set once a panic has been reported, so that nothing scrolls it away. */
static volatile u32 g_panic_halt;

static __attribute__((noreturn)) void gh_panic_park(void)
{
	for (;;)
		__asm__ volatile("wfe");
}

static int gh_guest_rd64(u64 va, u64 *out)
{
	u64 pa;

	if ((va & 7u) || gh_guest_pa_el1(va, &pa) != 0)
		return -1;
	/* The guest just wrote its stack: do not read around its cache. */
	gh_flush_range(pa, 8);
	*out = *(volatile u64 *)pa;
	return 0;
}

static void gh_report_hex(const char *tag, u64 v)
{
	gh_uart_puts(tag);
	gh_uart_puthex(v);
}

/* State of the caller's stack at the last CPU_ON, printed on panic. */
static u64 gh_rel_sp, gh_rel_x25, gh_rel_x26, gh_rel_bt[9];

/*
 * Temporary secondary-boot register trace.  The first divergence from
 * processor_boot()'s expected x25/x26 pair is kept for the panic report.
 * Every field starts at a distinctive sentinel and each probe prints an
 * immediate marker, so a zeroed report cannot be mistaken for "never ran".
 */
#define GH_TR_EXPECT_X25	0xfffffe000ac4d000ull
#define GH_TR_EXPECT_X26	0xfffffe000ac1a3c8ull
#define GH_TR_INIT_HAVE		0x54524856u	/* "TRHV" */
#define GH_TR_INIT_LAST		0x54524c53u	/* "TRLS" */
#define GH_TR_INIT_DIV		0x54524456u	/* "TRDV" */
#define GH_TR_INIT_PREV		0x54525056u	/* "TRPV" */
static volatile u32 gh_tr_have, gh_tr_last_good, gh_tr_div_id;
static volatile u32 gh_tr_div_prev;
static volatile u64 gh_tr_div_x25, gh_tr_div_x26;
static volatile u64 gh_tr_cb_fn, gh_tr_cb_param;
static volatile u64 gh_tr_seen;
static volatile u64 gh_hvc_pre25, gh_hvc_pre26, gh_hvc_post25, gh_hvc_post26;
static volatile u32 gh_hvc_cpuon_seen, gh_hvc_diff_count;

void gh_trace_reset(void)
{
	gh_tr_have = GH_TR_INIT_HAVE;
	gh_tr_last_good = GH_TR_INIT_LAST;
	gh_tr_div_id = GH_TR_INIT_DIV;
	gh_tr_div_prev = GH_TR_INIT_PREV;
	gh_tr_div_x25 = 0x5452443235000000ull;
	gh_tr_div_x26 = 0x5452443236000000ull;
	gh_tr_cb_fn = 0x5452434200000000ull;
	gh_tr_cb_param = 0x5452435000000000ull;
	gh_tr_seen = 0;
	gh_hvc_pre25 = 0x5450485000000000ull;
	gh_hvc_pre26 = 0x5450485100000000ull;
	gh_hvc_post25 = 0x5450485200000000ull;
	gh_hvc_post26 = 0x5450485300000000ull;
	gh_hvc_cpuon_seen = 0;
	gh_hvc_diff_count = 0;
}

static void gh_trace_probe(u32 id, u64 *regs)
{
	if (id < 80u || id > 97u)
		return;
	gh_tr_have = 0x5452524eu;	/* "TRRN" */
	if (!(gh_tr_seen & (1ull << (id - 80u)))) {
		gh_tr_seen |= 1ull << (id - 80u);
		gh_uart_puts("\nTRHIT ");
		gh_uart_putdec(id);
		gh_uart_puts(" x25=");
		gh_uart_puthex(regs[25]);
		gh_uart_puts(" x26=");
		gh_uart_puthex(regs[26]);
		gh_uart_puts(" x29=");
		gh_uart_puthex(regs[29]);
		gh_uart_puts(" x30=");
		gh_uart_puthex(regs[30]);
		gh_uart_putc('\n');
	}
	if (id == 89u) {
		gh_tr_cb_fn = regs[8];
		gh_tr_cb_param = regs[0];
	}
	if (regs[25] == GH_TR_EXPECT_X25 && regs[26] == GH_TR_EXPECT_X26) {
		gh_tr_last_good = id;
		return;
	}
	if (gh_tr_div_id == GH_TR_INIT_DIV) {
		gh_tr_div_id = id;
		gh_tr_div_prev = gh_tr_last_good;
		gh_tr_div_x25 = regs[25];
		gh_tr_div_x26 = regs[26];
	}
}

static void gh_record_release(u64 *regs)
{
	u64 spsr, sp, fp = regs[29], v, w;
	u32 i;

	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	if ((spsr & 0xfu) == 4u)
		__asm__ volatile("mrs %0, sp_el0" : "=r"(sp));
	else
		__asm__ volatile("mrs %0, sp_el1" : "=r"(sp));
	gh_rel_sp = sp;
	gh_rel_x25 = regs[25];
	gh_rel_x26 = regs[26];
	for (i = 0; i < 9u; i++) {
		gh_rel_bt[i] = 0;
		if (gh_guest_rd64(fp + 8u, &v) != 0 ||
		    gh_guest_rd64(fp, &w) != 0)
			continue;
		gh_rel_bt[i] = v;
		fp = w;
	}
}

/*
 * XNU's panic() on entry: x0 is the format string, its variadic arguments
 * are on the stack (Apple's arm64 ABI), x30 is the caller and x29 heads the
 * frame chain.  Everything needed to name the failure, without the panic
 * log surviving a power cycle.
 */
static void gh_panic_report(u64 *regs)
{
	u64 spsr, sp, fp, v, w, pa, arg0 = 0;
	u32 i;

	__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
	if ((spsr & 0xfu) == 4u)
		__asm__ volatile("mrs %0, sp_el0" : "=r"(sp));
	else
		__asm__ volatile("mrs %0, sp_el1" : "=r"(sp));

	gh_report_hex("\nPANIC from=", regs[30]);
	gh_report_hex("\nsp=", sp);
	gh_report_hex(" fp=", regs[29]);
	gh_report_hex("\nx0=", regs[0]);
	gh_report_hex(" spsr=", spsr);
	gh_uart_puts("\nfmt: ");
	for (i = 0; i < 160u; i++) {
		char c;

		if (gh_guest_pa_el1(regs[0] + i, &pa) != 0)
			break;
		gh_flush_range(pa, 1);
		c = *(volatile char *)pa;
		if (!c)
			break;
		gh_uart_putc(c == '\n' ? ' ' : c);
		if (i % 80u == 79u)
			gh_uart_putc('\n');
	}
	gh_uart_putc('\n');
	for (i = 0; i < 4u; i++) {
		if (gh_guest_rd64(sp + 8u * i, &v) != 0)
			break;
		if (i == 0)
			arg0 = v;
		gh_report_hex(i & 1u ? "  " : "args: ", v);
		if (i & 1u)
			gh_uart_putc('\n');
	}
	/* For a lock panic the first argument is the lock itself. */
	if (gh_guest_rd64(arg0, &v) == 0 && gh_guest_rd64(arg0 + 8u, &w) == 0) {
		gh_report_hex("*arg0: ", v);
		gh_report_hex("  ", w);
		gh_uart_putc('\n');
	}
	/* Lock panics pass the thread second; XNU keeps its ctid at 0x4e8. */
	if (gh_guest_rd64(sp + 8u, &v) == 0 &&
	    gh_guest_rd64(v + 0x4e8u, &w) == 0) {
		gh_report_hex("ctid: ", (u32)w);
		gh_uart_putc('\n');
	}
	/* Untouched between processor_start()'s release and this hook:
	 * x2 = owner value the release saw, x24-x26 = its pointers. */
	gh_report_hex("x2=", regs[2]);
	gh_report_hex(" x19=", regs[19]);
	gh_report_hex("\nx24=", regs[24]);
	gh_report_hex(" x25=", regs[25]);
	gh_report_hex("\nx26=", regs[26]);
	if (gh_guest_rd64(regs[25] + 0x3a0u, &v) == 0)
		gh_report_hex(" flag=", (u32)v);
	gh_uart_putc('\n');
	fp = regs[29];
	for (i = 0; i < 12u; i++) {
		if (gh_guest_rd64(fp + 8u, &v) != 0 ||
		    gh_guest_rd64(fp, &w) != 0)
			break;
		gh_report_hex(i % 3u ? "  " : "bt: ", v);
		if (i % 3u == 2u)
			gh_uart_putc('\n');
		if (w <= fp)
			break;
		fp = w;
	}
#if GH_MACHINE_BOARD
	/* What the interrupt controller is presenting right now. */
	gh_report_hex("\nhppir=",
	    *(volatile u32 *)(u64)(GH_GICC_BASE + 0x18u));
#endif
	gh_report_hex("\nrel sp=", gh_rel_sp);
	gh_report_hex("\nrel x25=", gh_rel_x25);
	gh_report_hex(" x26=", gh_rel_x26);
	for (i = 0; i < 3u; i++) {
		gh_report_hex(i % 3u ? "  " : "\nrel: ", gh_rel_bt[i]);
	}
	gh_uart_puts("\nTR st=");
	gh_uart_puthex(gh_tr_have);
	gh_uart_puts(" seen=");
	gh_uart_puthex(gh_tr_seen);
	gh_uart_puts(" last=");
	gh_uart_puthex(gh_tr_last_good);
	gh_uart_puts(" div=");
	gh_uart_puthex(gh_tr_div_id);
	gh_uart_puts(" prev=");
	gh_uart_puthex(gh_tr_div_prev);
	gh_uart_puts("\nTR d25=");
	gh_uart_puthex(gh_tr_div_x25);
	gh_uart_puts(" d26=");
	gh_uart_puthex(gh_tr_div_x26);
	gh_uart_puts(" cb=");
	gh_uart_puthex(gh_tr_cb_fn);
	gh_uart_puts(" p=");
	gh_uart_puthex(gh_tr_cb_param);
	gh_uart_puts("\nTR hvc=");
	gh_uart_puthex(gh_hvc_cpuon_seen);
	gh_uart_puts(" diff=");
	gh_uart_puthex(gh_hvc_diff_count);
	gh_uart_puts(" pre25=");
	gh_uart_puthex(gh_hvc_pre25);
	gh_uart_puts(" pre26=");
	gh_uart_puthex(gh_hvc_pre26);
	gh_uart_puts("\nTR post25=");
	gh_uart_puthex(gh_hvc_post25);
	gh_uart_puts(" post26=");
	gh_uart_puthex(gh_hvc_post26);
	gh_uart_puts("\n-- halted; photograph this --\n");
}

static u64 gh_probe_hit(u32 id, u64 pc, u64 *regs)
{
	static u32 hits[256];
	u32 n;

	if (id >= 256) {
		return pc + 4;
	}
	n = ++hits[id];
	if ((id == 22 || id >= 32)) {
		if (n <= 2) {
			gh_uart_puts("kprobe ");
			gh_uart_putdec(id);
			gh_uart_puts(" pc=");
			gh_uart_puthex(pc);
			if (n > 1) {
				gh_uart_puts(" n=");
				gh_uart_putdec(n);
			}
			gh_uart_putc('\n');
		}
	} else if (id >= 13 && id <= 21) {
		if (n <= 24) {
			gh_uart_puts("kprobe ");
			gh_uart_putdec(id);
			gh_uart_puts(" pc=");
			gh_uart_puthex(pc);
			gh_uart_putc('\n');
		}
	} else if (n <= 24) {
		gh_uart_puts("probe ");
		gh_uart_putdec(id);
		gh_uart_puts(" at ");
		gh_uart_puthex(pc);
		gh_uart_puts(" n=");
		gh_uart_putdec(n);
		gh_uart_puts(" x0=");
		gh_uart_puthex(regs[0]);
		gh_uart_puts(" x1=");
		gh_uart_puthex(regs[1]);
		gh_uart_puts(" x2=");
		gh_uart_puthex(regs[2]);
		gh_uart_puts(" x3=");
		gh_uart_puthex(regs[3]);
		gh_uart_putc('\n');
	}

	switch (id) {
	case 1:				/* swap_submit: mov x22, x1 */
		regs[22] = regs[1];
		break;
	case 2:				/* swap_queue: mov x19, x0 */
	case 3:				/* swap_begin_gated: mov x19, x0 */
	case 4:				/* swap_complete_gated: mov x19, x0 */
	case 5:				/* program_hardware_swap_gated: mov x19, x0 */
	case 6:				/* userclient swap_start: mov x19, x0 */
	case 9:				/* swapping_client_did_start: mov x19, x0 */
		regs[19] = regs[0];
		break;
	case 7:				/* userclient swap_submit: mov x20, x0 */
	case 12:			/* PVG start_hardware block: mov x20, x0 */
		regs[20] = regs[0];
		break;
	case 11:			/* userclient externalMethod: mov x20, x2 */
		regs[20] = regs[2];
		break;
	case 8:				/* note_vbl_ISR: mov x21, x1 */
		regs[21] = regs[1];
		break;
	case 10:			/* IOMFB swap_start: mov x19, x1 */
		regs[19] = regs[1];
		break;
	case 23:
		/* create_default_fb_surface: mov w0, #1 */
		regs[0] = 1;
		break;
	case 24:
		/*
		 * create_default_fb_surface gate: the `tbz w8, #0` on
		 * this[0x1cc0].  Emulating it as "not taken" after fixing up
		 * w8/w20/w21 lets the (unmodified) width/height check pass.
		 */
		gh_force_default_fb(regs);
		break;
	case 27:			/* build_userspace_exit_reason: mov x22, x0 */
		regs[22] = regs[0];
		gh_log_exit_reason(regs);
		break;
	case 25:
		/*
		 * create_default_fb_surface: `cbz x22, <exit>` right after the
		 * surface object is created.  The guest's own failure path is
		 * silent, so say what happened.  Emulate the branch.
		 */
		gh_uart_puts("fbgate: surface object x22=");
		gh_uart_puthex(regs[22]);
		gh_uart_puts(regs[22] ? " (created)\n" : " (NULL, bailing)\n");
		if (regs[22] == 0) {
			return pc + 0xd8u;	/* function epilogue */
		}
		break;
	case 26:
		/*
		 * create_default_fb_surface: `cbz x0, <log+exit>` after the
		 * surface's memory-region lookup.  Reaching the fall-through
		 * means the default framebuffer is stored at this[0x1b58].
		 */
		gh_uart_puts("fbgate: surface memory region x0=");
		gh_uart_puthex(regs[0]);
		gh_uart_puts(regs[0] ? " (ok, default fb will be stored)\n"
				     : " (NULL, getMemoryRegion failed)\n");
		if (regs[0] == 0) {
			return pc + 0x50u;	/* guest's own log path */
		}
		break;
	case 30:			/* AES: sub w8,w8,#1 after getPhysicalAddress */
		regs[8] = (u32)((u32)regs[8] - 1u);
		break;
	/* Temporary probes along the 0xa88b000 -> 0xa88c0c8 path. */
	case 13:			/* 0xa88b468: mov x19, x0 */
		regs[19] = regs[0];
		break;
	case 14:			/* 0xa88b580: mov x0, x22 */
		regs[0] = regs[22];
		break;
	case 15:			/* 0xa88b5a8: sub x20, x22, x14 */
		regs[20] = regs[22] - regs[14];
		break;
	case 16:			/* 0xa88b5f0: add x13, x22, x8 */
		regs[13] = regs[22] + regs[8];
		break;
	case 17:			/* 0xa88bb24: mov x8, #0 */
		regs[8] = 0;
		break;
	case 18:			/* 0xa88bc54: b 0xa88c0c8 */
		return 0xfffffe000a88c0c8ull;
	case 19:			/* 0xa88c0c8: cbz x12, 0xa88b5fc */
		if (regs[12] == 0)
			return 0xfffffe000a88b5fcull;
		break;
	case 20:			/* 0xa88b5fc: mov w0, #1 */
		regs[0] = 1;
		break;
	case 21:			/* 0xa0d8d48: mov w13, #0 */
		regs[13] = 0;
		break;
	case 22:			/* 0xa0d8d98: add w13, w13, #1 */
		regs[13] = (u32)((u32)regs[13] + 1u);
		break;
	case 32:			/* 0xa0d9228: cbz x2, 0xa0d9230 */
		if (regs[2] == 0)
			return 0xfffffe000a0d9230ull;
		break;
	case 33:			/* 0xa0d9280: ret */
		return regs[30];
	case 34:			/* 0xa88b644: mov x0, x21 */
		regs[0] = regs[21];
		break;
	case 35:			/* 0xa6d7900: mov x19, x0 */
		regs[19] = regs[0];
		break;
	case 36:			/* 0xa6d7a20: ret */
		return regs[30];
	case 37:			/* 0xa88b64c: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0xd0fe8a08u);
		break;
	case 38:			/* 0xa88b724: adrp x20 */
		regs[20] = gh_probe_adrp(pc, 0xb0fe8134u);
		break;
	case 39:			/* 0xa88b764: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0xd0002208u);
		break;
	case 40:			/* 0xa88b80c: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0xd0fe8588u);
		break;
	case 41:			/* 0xa88b85c: and x0, x8, #~0x200 */
		regs[0] = regs[8] & ~0x200ull;
		break;
	case 42:			/* 0xa88b864: mov w8, #1 */
		regs[8] = 1;
		break;
	case 43:			/* 0xa88b890: cbnz w8, 0xa88b8a4 */
		if ((u32)regs[8] != 0)
			return 0xfffffe000a88b8a4ull;
		break;
	case 44:			/* 0xa88b8c8: mov w8, #0xe */
		regs[8] = 0xe;
		break;
	case 45:			/* 0xa88b8dc: nop */
		break;
	case 46:			/* 0xa88b8e4: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0xd0fe8588u);
		break;
	case 47:			/* 0xa88b9f4: adrp x16 */
		regs[16] = gh_probe_adrp(pc, 0xb0ffc310u);
		break;
	case 48:			/* 0xa88ba2c: adrp x1 */
		regs[1] = gh_probe_adrp(pc, 0xb0fe3ea1u);
		break;
	case 49:			/* 0xa88ba4c: mov w0, #0x10 */
		regs[0] = 0x10;
		break;
	case 50:			/* 0xa88ba54: bl 0xa4bb408 */
		return gh_probe_bl(pc, 0x97f0be6du, regs);
	case 51:			/* 0xa88ba58: bl 0xa882060 */
		return gh_probe_bl(pc, 0x97ffd982u, regs);
	case 52:			/* 0xa88ba5c: bl 0x9fce89c */
		return gh_probe_bl(pc, 0x97dd0b90u, regs);
	case 53:			/* 0xa88ba60: bl 0xa0d5694 */
		return gh_probe_bl(pc, 0x97e1270du, regs);
	case 54:			/* 0xa88ba64: bl 0x9f8abbc */
		return gh_probe_bl(pc, 0x97dbfc56u, regs);
	case 55:			/* 0xa88ba6c: adrp x1 */
		regs[1] = gh_probe_adrp(pc, 0xd0fe4101u);
		break;
	case 56:			/* 0xa88bdf8: adrp x1 */
		regs[1] = gh_probe_adrp(pc, 0xd0fe42a1u);
		break;
	case 57:			/* 0xa88be18: adrp x1 */
		regs[1] = gh_probe_adrp(pc, 0xb0fe3ea1u);
		break;
	case 58:			/* 0xa88be38: adrp x1 */
		regs[1] = gh_probe_adrp(pc, 0xb0fe3ea1u);
		break;
	case 59:			/* 0xa88be60: adrp x9 */
		regs[9] = gh_probe_adrp(pc, 0xd0fe8129u);
		break;
	case 60:			/* 0xa88bea4: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0xd0fe8a08u);
		break;
	case 61:			/* 0xa88bec8: mov x19, x0 */
		regs[19] = regs[0];
		break;
	case 62:			/* 0xa88bf08: adrp x20 */
		regs[20] = gh_probe_adrp(pc, 0x90fe8734u);
		break;
	case 63:			/* 0xa88c024: adrp x16 */
		regs[16] = gh_probe_adrp(pc, 0xb0ffc110u);
		break;
	case 64:			/* 0xa88c060: adrp x8 */
		regs[8] = gh_probe_adrp(pc, 0x90fe8588u);
		break;
	case 65:			/* 0xa88c0ac: mov w8, #0x2b4 */
		regs[8] = 0x2b4;
		break;
	case 66:			/* 0xa88c38c: and x8, x8, #~0x3000000 */
		regs[8] = regs[8] & 0xfffffffffcffffffull;
		break;
	case 67:			/* 0xa88c3a8: mov w8, #3 */
		regs[8] = 3;
		break;
	case 68:			/* 0xa88c3b4: and w8, w8, #0xffff */
		regs[8] = (u32)regs[8] & 0xffffu;
		break;
	/* Temporary secondary-boot trace probes. */
	case 80:			/* enableCPUCore: mov x19, x0 */
	case 81:			/* processor_dostartup: mov x19, x0 */
		gh_trace_probe(id, regs);
		regs[19] = regs[0];
		break;
	case 82: {			/* 0x9f8bf5c: mrs x8, DAIF */
		u64 spsr;

		gh_trace_probe(id, regs);
		__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
		regs[8] = spsr & 0x3c0ull;
		break;
	}
	case 83:			/* 0x9f8bf7c: adrp x0 */
	case 85:			/* 0x9f8bfd4: adrp x0 */
		gh_trace_probe(id, regs);
		regs[0] = gh_probe_adrp(pc, 0xf0006460u);
		break;
	case 84:			/* 0x9f8bfa0: mov w1, #1 */
		gh_trace_probe(id, regs);
		regs[1] = 1;
		break;
	case 86:			/* 0x9f8bfe0: mov x0, x20 */
	case 93:			/* 0xa0d6d68: mov x0, x19 */
	case 95:			/* 0xa0d6da0: mov x0, x19 */
		gh_trace_probe(id, regs);
		regs[0] = id == 86u ? regs[20] : regs[19];
		break;
	case 87:			/* 0x9f8bfec: bl ml_cpu_end_state_transition */
		gh_trace_probe(id, regs);
		return gh_probe_bl(pc, 0x94052b57u, regs);
	case 88:			/* 0x9f8bff8: cbz x20, 0x9f8c018 */
		gh_trace_probe(id, regs);
		if (regs[20] == 0)
			return 0xfffffe0009f8c018ull;
		break;
	case 89:			/* 0x9f8c00c: blraa x8, x17 */
		gh_trace_probe(id, regs);
		regs[30] = pc + 4;
		return regs[8];
	case 90:			/* 0x9f8c014: cbnz x20, 0x9f8bffc */
		gh_trace_probe(id, regs);
		if (regs[20] != 0)
			return 0xfffffe0009f8bffcull;
		break;
	case 91:			/* 0x9f8c21c: b 0x9f8c324 */
		gh_trace_probe(id, regs);
		return 0xfffffe0009f8c324ull;
	case 92:			/* 0x9f8c324: mov w8, #1 */
		gh_trace_probe(id, regs);
		regs[8] = 1;
		break;
	case 94:			/* 0xa0d6d70: sxtw x8, w20 */
		gh_trace_probe(id, regs);
		regs[8] = (u64)(i64)(int)regs[20];
		break;
	case 96:			/* 0xa0d6dac: b.ne after cmp w0, #2 */
		gh_trace_probe(id, regs);
		if ((u32)regs[0] != 2u)
			return 0xfffffe000a0d6dc0ull;
		break;
	case 97:			/* 0xa0d5c44: mov x2, x0 after helper */
		gh_trace_probe(id, regs);
		regs[2] = regs[0];
		break;
	case 200: {	/* _panic: report the first one on screen, then hold it */
		static u32 done;

		if (done++)
			break;
		gh_panic_report(regs);
		gh_diag_freeze();
		/* XNU draws its console straight into the framebuffer, so
		 * holding Gatehouse's panel is not enough: stop here. */
		g_panic_halt = 1;
		__asm__ volatile("dsb sy" ::: "memory");
		gh_panic_park();
	}
	case 28:			/* threadsignal: thread in x0, signum in x1 */
		{
			u64 signum = regs[1];
			gh_uart_puts("threadsignal: signum=");
			gh_uart_putdec((u32)signum);
			gh_uart_puts(" thread=");
			gh_uart_puthex(regs[0]);
			gh_uart_puts("\n");
			if (signum == 6) { /* SIGABRT */
				gh_uart_puts("threadsignal: SIGABRT - thread=");
				gh_uart_puthex(regs[0]);
				gh_uart_puts(" LR=");
				gh_uart_puthex(regs[30]);
				gh_uart_puts(" SP=");
				gh_uart_puthex(regs[31]);
				gh_uart_putc('\n');
			}
		}
		break;
	}

	return pc + 4;
}

#define GH_PSCI_ID_MASK	0xbfffffffu

/*
 * Copy the boot CPU's pointer-authentication keys.  XNU programs them after
 * the handoff, so they have to be sampled when it asks for a secondary, not
 * at the handoff.  A secondary that starts with reset keys cannot
 * authenticate anything the boot CPU signed before XNU reprograms it.
 *
 * The five key pairs live in S3_0_C2_C1_0..3 (APIA, APIB), C2_C2_0..3 (APDA,
 * APDB) and C2_C3_0..1 (APGA) -- not the C2_C1_0..C2_C5_1 naive enumeration,
 * whose upper registers (C2_C4_*, C2_C5_*) are UNALLOCATED and UNDEFINED.
 */
static void gh_capture_pac_keys(void)
{
	__asm__ volatile(
		"mrs %0, s3_0_c2_c1_0\n\t"
		"mrs %1, s3_0_c2_c1_1\n\t"
		"mrs %2, s3_0_c2_c1_2\n\t"
		"mrs %3, s3_0_c2_c1_3\n\t"
		"mrs %4, s3_0_c2_c2_0\n\t"
		"mrs %5, s3_0_c2_c2_1\n\t"
		"mrs %6, s3_0_c2_c2_2\n\t"
		"mrs %7, s3_0_c2_c2_3\n\t"
		"mrs %8, s3_0_c2_c3_0\n\t"
		"mrs %9, s3_0_c2_c3_1"
		: "=r"(gh_pac_keys[0]), "=r"(gh_pac_keys[1]),
		  "=r"(gh_pac_keys[2]), "=r"(gh_pac_keys[3]),
		  "=r"(gh_pac_keys[4]), "=r"(gh_pac_keys[5]),
		  "=r"(gh_pac_keys[6]), "=r"(gh_pac_keys[7]),
		  "=r"(gh_pac_keys[8]), "=r"(gh_pac_keys[9]));
}

/*
 * PSCI, from the guest.  XNU calls it with HVC, which always traps to EL2.
 * The secondaries are brought to their EL2 park loop once, ahead of the
 * handoff (gh_psci_bringup_secondaries), so CPU_ON here only records the EL1
 * entry XNU wants and releases the parked CPU.  AFFINITY_INFO reports a
 * secondary online only once it has been released, so XNU does not mistake a
 * parked CPU for one that is already running.
 */
static i64 gh_psci(u64 *regs)
{
	u32 fn = (u32)regs[0] & GH_PSCI_ID_MASK;
	u64 arg0 = regs[1], arg1 = regs[2], arg2 = regs[3];

	switch (fn) {
	case 0x84000000u:			/* PSCI_VERSION */
		return ((i64)1 << 16) | 1;	/* 1.1 */
	case 0x8400000au:			/* PSCI_FEATURES */
		switch ((u32)arg0 & GH_PSCI_ID_MASK) {
		case 0x84000000u:		/* VERSION */
		case 0x8400000au:		/* FEATURES */
		case 0x84000004u:		/* AFFINITY_INFO */
		case 0x84000001u:		/* CPU_SUSPEND */
		case 0x84000002u:		/* CPU_OFF */
		case 0x84000003u:		/* CPU_ON */
		case 0x84000008u:		/* SYSTEM_OFF */
		case 0x84000009u:		/* SYSTEM_RESET */
			return 0;
		default:
			return -1;
		}
	case 0x84000004u:{			/* AFFINITY_INFO */
		unsigned idx;

		if (arg0 == 0)
			return 0;		/* the boot CPU is always on */
		if ((arg0 & ~0xffffull) ||
		    !gh_cpu_find_index((u32)arg0, &idx) || idx == 0 ||
		    idx >= GH_MAX_CPUS)
			return 1;		/* off, as far as we know */
		return __atomic_load_n(&gh_secondary_args[idx].go,
		    __ATOMIC_ACQUIRE) ? 0 : 1;
	}
	case 0x84000003u:{			/* CPU_ON */
		unsigned idx;

		if (arg0 == 0)
			return -4;		/* ALREADY_ON */
		if ((arg0 & ~0xffffull) ||
		    !gh_cpu_find_index((u32)arg0, &idx) || idx == 0 ||
		    idx >= GH_MAX_CPUS)
			return -2;		/* INVALID_PARAMETERS */
		if (arg1 == 0)
			return -2;
		if (__atomic_load_n(&gh_secondary_args[idx].go,
		    __ATOMIC_ACQUIRE))
			return -4;		/* already released */
		if (gh_has_pauth)
			gh_capture_pac_keys();
		gh_record_release(regs);
		gh_flush_xnu_smp_handoff(arg1);
		gh_secondary_args[idx].entry = arg1;
		gh_secondary_args[idx].context = arg2;
		/* Store-release the latch: the parked CPU must see the entry,
		 * the context and the PAC keys written above. */
		__atomic_store_n(&gh_secondary_args[idx].go, 1ull,
		    __ATOMIC_RELEASE);
		__asm__ volatile("dsb ish\n\tsev" ::: "memory");
		gh_loghex("psci: release cpu ", idx);
		return 0;
	}
	case 0x84000002u:			/* CPU_OFF */
	case 0x84000001u:			/* CPU_SUSPEND */
	case 0x84000005u:			/* MIGRATE */
	case 0x84000008u:			/* SYSTEM_OFF */
	case 0x84000009u:			/* SYSTEM_RESET */
		return 0;
	default:
		return -1;			/* NOT_SUPPORTED */
	}
}

/*
 * Bring every secondary the machine describes up to its EL2 park loop.
 *
 * Called from gh_jump_to_kernel after the stage-2 tables exist and before the
 * eret to XNU, which is the only window in which an SMC is executable: the
 * platform's PSCI conduit is SMC, and an SMC at EL2 is UNDEFINED because the
 * machine models no EL3.  EL1 is still ours there and its MMU is off, so
 * gh_el1_smc can run a bare stub at EL1 and let the platform power the CPU on.
 * The secondary starts at EL2 (the platform starts a PSCI target at the
 * machine's highest EL) with x0 = its index, into gh_secondary_park.
 */
void gh_psci_bringup_secondaries(void)
{
	u32 idx;

	for (idx = 1; idx < gh_secondary_count && idx < GH_MAX_CPUS; idx++) {
		/* PSCI CPU_ON takes the target's MPIDR; the context we get
		 * back at EL2 is the linear index used by our tables. */
		u64 mpidr = gh_core_mpidr_for_index(idx);
		u64 ret = gh_el1_smc(0xc4000003ull, mpidr,
		    (u64)gh_secondary_park, idx);

		gh_loghex("psci: cpu up   ", idx);
		gh_loghex("psci: cpu mpidr ", mpidr);
		gh_loghex("psci: cpu ret  ", ret);
	}
}

/*
 * Start the service guest's core(s).  Same mechanism as the XNU secondaries
 * above -- gh_el1_smc runs the platform's PSCI CPU_ON, which starts the core
 * at EL2 -- but the entry is gh_service_park, which erets into the Linux Image
 * instead of parking for XNU.  Called from gh_jump_to_kernel right after the
 * XNU secondaries, still before the eret to XNU, and a no-op when the service
 * is disabled (gh_svc_cores == 0).
 */
void gh_service_bringup(void)
{
	u32 i;

	for (i = 0; i < gh_svc_cores; i++) {
		u64 core = gh_svc_core + i;
		u64 ret;

		if (core >= GH_MAX_CPUS) {
			gh_loghex("psci: service core past GH_MAX_CPUS ", core);
			break;
		}
		ret = gh_el1_smc(0xc4000003ull,
		    gh_core_mpidr_for_index((unsigned)core),
		    (u64)gh_service_park, core);
		gh_loghex("psci: service up  ", core);
		gh_loghex("psci: service ret ", ret);
	}
}

/*
 * The AES/XART windows (gh.h).  AppleVirtualPlatformXART (on behalf of
 * AppleVPKeyStore) configures the engine, pushes a command into its FIFO and
 * then sleeps until the completion interrupt.  This models enough of the
 * block for that handshake:
 *
 *   - 0x100/0x200 are the command FIFO ports (push_command writes words there);
 *   - 0x18 bit 0 is the command-complete status the ISR reads and clears
 *     write-1-to-clear; a read returns it set once a command has completed;
 *   - the completion SPI is pended on the guest's next idle (WFI) trap, once a
 *     burst of FIFO words has actually been pushed and the driver has gone to
 *     sleep, so the interrupt cannot land before the command is in flight.
 *
 * The crypto results are not computed yet; the command completes with the
 * (zero) register contents, enough to get past the family's bring-up
 * handshake.  Real transforms come next if the key path needs them.
 */
#define GH_AES_REG_WORDS  0x100u	/* covers every offset seen so far */

/* Per-access AES tracing is off by default: the key store issues thousands of
 * commands and every trace line is a slow EL2 UART write.  Build with
 * -DGH_AES_TRACE=1 to bring it back. */
#ifndef GH_AES_TRACE
#define GH_AES_TRACE 0
#endif

static u32 gh_aes_regs[2][GH_AES_REG_WORDS];
static u32 gh_aes_status18;	/* command-complete bits, write-1-to-clear */
static u32 gh_aes_done30;	/* id of the last completed command (reg 0x30) */
static u32 gh_aes_cmd_seq;	/* seq from the last 0x880000NN end marker */
static int gh_aes_cmd_pending;	/* a command was pushed, awaiting idle */
static u32 gh_aes_settle;	/* idle traps since the marker (let it queue) */
static u32 gh_aes_fifo_logged;
static u32 gh_aes_cmd[64];	/* current command words, up to the end marker */
static u32 gh_aes_cmd_n;
static int gh_aes_cmd_dumped;

static int gh_aes_owns(u64 ipa)
{
	return (ipa >= GH_AES0_BASE && ipa < GH_AES0_BASE + GH_AES_WINDOW_SIZE) ||
	       (ipa >= GH_AES1_BASE && ipa < GH_AES1_BASE + GH_AES_WINDOW_SIZE);
}

static int gh_aes_win(u64 ipa)
{
	return ipa >= GH_AES1_BASE;
}

static u32 gh_aes_off(u64 ipa)
{
	return (u32)(ipa - (ipa >= GH_AES1_BASE ? GH_AES1_BASE : GH_AES0_BASE));
}

/* The command FIFO ports: push_command writes 0x100 or 0x200 depending on the
 * core count at start. */
static int gh_aes_is_fifo(u32 off)
{
	return off == 0x100u || off == 0x200u;
}

/*
 * The completion interrupt.  HCR_EL2.IMO is 0, so pending the SPI in the
 * distributor delivers it straight to the guest at EL1, exactly as
 * lantern_pend_gic() does for the GPU.  Delivery is deferred to the guest's
 * next idle/WFI trap: by then the command has been pushed and the driver's
 * in-flight count is set, so the interrupt cannot race the sleep that follows.
 */
static void gh_aes_deliver_irq(void)
{
	volatile u32 *ispendr;

	if (!gh_aes_cmd_pending)
		return;
	if (GH_AES_TRACE && gh_aes_fifo_logged < 4096) {
		gh_aes_fifo_logged++;
		gh_uart_puts("aes: try\n");
		gh_loghex("seq ", gh_aes_cmd_seq);
		gh_loghex("settle ", gh_aes_settle);
	}
	/* Let the driver finish queuing the command before the completion
	 * lands: wait one idle trap after the command's end marker. */
	if (gh_aes_settle++ < 1u)
		return;
	gh_aes_settle = 0;
	gh_aes_cmd_pending = 0;
	/* 0x18: bit 0 = command FIFO done, bit 5 = command complete (the ISR
	 * tail-calls _completeAES on bit 5).  0x30 low byte = the sequence id
	 * of the completed command, which _completeAES matches against its
	 * in-flight queue. */
	gh_aes_status18 |= 0x21u;
	gh_aes_done30 = gh_aes_cmd_seq;
	ispendr = (volatile u32 *)(gh_gicd_base() + 0x200u +
				   4u * (GH_AES_IRQ_ID / 32u));
	*ispendr = 1u << (GH_AES_IRQ_ID % 32u);
	if (GH_AES_TRACE) {
		gh_uart_puts("aes: pended completion irq\n");
		gh_loghex("aes irq ", GH_AES_IRQ_ID);
		gh_loghex("aes seq ", gh_aes_cmd_seq);
	}
}

/*
 * Complete the command whose end marker was just pushed.  The interrupt is
 * pended during the MMIO trap, so the guest takes it at the next instruction
 * boundary.  If the driver queues the command before pushing the descriptor
 * (it does: _queueLocked links the command, then starts it), the completion
 * finds a non-empty queue; otherwise _completeAES sees an empty queue.
 */
static void gh_aes_complete_now(void)
{
	volatile u32 *ispendr;

	gh_aes_status18 |= 0x21u;
	gh_aes_done30 = gh_aes_cmd_seq;
	ispendr = (volatile u32 *)(gh_gicd_base() + 0x200u +
				   4u * (GH_AES_IRQ_ID / 32u));
	*ispendr = 1u << (GH_AES_IRQ_ID % 32u);
	if (GH_AES_TRACE) {
		gh_uart_puts("aes: pended completion irq\n");
		gh_loghex("aes seq ", gh_aes_cmd_seq);
	}
}

/*
 * Diagnostic: the AES engine's transfer addresses are device addresses, not
 * directly readable physicals (reading one from EL2 faults).  Probe the
 * plausible translations safely, only touching QEMU RAM, and try the value as
 * the low 32 bits of a kernel VA.
 */
static u32 gh_aes_safe_rd(u64 phys)
{
	if (phys < GH_RAM_BASE || phys >= GH_RAM_END) {
		return 0xdead0000u;	/* outside QEMU RAM: do not touch */
	}
	return *(volatile u32 *)phys;
}

/*
 * The engine's transfer descriptor is four words, built by
 * AppleS8000AESAccelerator::_prepareTransfer (AppleS8000AES.cpp):
 *
 *   word 0 = 0x50000000 | flags | (length & 0xffffff)   <- opcode AND byte length
 *   word 1 = dst[32..41] in bits 0..9 | src[32..41] in bits 16..25
 *   word 2 = src low 32 bits
 *   word 3 = dst low 32 bits
 *
 * The physical addresses are 36-bit, so the high bits ride in word 1.  Read the
 * length from word 0 (NOT a later trailer word -- the trailer's low bits are
 * not the transfer size) and reconstruct both full physicals.
 */
static int gh_aes_find_transfer(const u32 *cmd, u32 n, u64 *spa, u64 *dpa,
				u32 *len)
{
	u32 k;

	for (k = 0; k + 4 <= n; k++) {
		u32 packed;

		if ((cmd[k] >> 24) != 0x50u) {
			continue;
		}
		packed = cmd[k + 1];
		*spa = ((u64)((packed >> 16) & 0x3ffu) << 32) | cmd[k + 2];
		*dpa = ((u64)(packed & 0x3ffu) << 32) | cmd[k + 3];
		*len = cmd[k] & 0x00ffffffu;
		return 1;
	}
	return 0;
}

/*
 * Identity transform: copy src to dst.  Doing the same on encrypt and decrypt
 * makes the key store round-trip, which is all it needs from us.  EL2 runs
 * with its MMU off (Device-nGnRnE), so clean+invalidate the cache lines around
 * each access so we observe the guest's writes and it observes ours.
 */
static void gh_aes_copy(u64 spa, u64 dpa, u32 len)
{
	u64 lo = gh_memory_base();
	u64 hi = gh_memory_top();
	u32 i;

	if (!len || spa == dpa) {
		return;			/* in-place: identity is a no-op */
	}
	if (spa < lo || spa + len > hi || dpa < lo || dpa + len > hi) {
		return;			/* not guest DRAM: leave it alone */
	}
	for (i = 0; i + 4 <= len; i += 4) {
		u32 w;

		gh_dc_civac((spa + i) & ~63ull);
		w = *(volatile u32 *)(spa + i);
		*(volatile u32 *)(dpa + i) = w;
	}
	for (; i < len; i++) {
		*(volatile u8 *)(dpa + i) = *(volatile u8 *)(spa + i);
	}
	for (i = 0; i < len; i += 64) {
		gh_dc_civac((dpa + i) & ~63ull);
	}
}

static void gh_aes_probe(const u32 *cmd, u32 n)
{
	u64 spa, dpa;
	u32 len;

	if (!gh_aes_find_transfer(cmd, n, &spa, &dpa, &len)) {
		return;
	}
	gh_uart_puts("AESP s=");
	gh_uart_puthex(spa);
	gh_uart_puts(" d=");
	gh_uart_puthex(dpa);
	gh_uart_puts(" len=");
	gh_uart_puthex(len);
	gh_uart_puts(" s0=");
	gh_uart_puthex(gh_aes_safe_rd(spa));
	gh_uart_puts(" d0=");
	gh_uart_puthex(gh_aes_safe_rd(dpa));
	gh_uart_putc('\n');
}

static u64 gh_aes_read(u64 ipa, u32 size)
{
	u32 off = gh_aes_off(ipa);
	u32 word = off >> 2;

	(void)size;
	if (off == 0x18u) {
		if (GH_AES_TRACE && gh_aes_fifo_logged < 4096) {
			gh_aes_fifo_logged++;
			gh_uart_puts("aes r18 ");
			gh_loghex("v ", gh_aes_status18);
		}
		return gh_aes_status18;
	}
	if (off == 0x30u) {		/* id of the last completed command */
		if (GH_AES_TRACE && gh_aes_fifo_logged < 4096) {
			gh_aes_fifo_logged++;
			gh_uart_puts("aes r30 ");
			gh_loghex("v ", gh_aes_done30);
		}
		return gh_aes_done30;
	}
	if (off == 0x24u)		/* bit 1 = engine/FIFO idle */
		return gh_aes_regs[gh_aes_win(ipa)][word] | 0x2u;
	if (off == 0x0cu)		/* status: report the block idle/ready */
		return 0x3f80u;
	if ((off & 3u) == 0 && word < GH_AES_REG_WORDS)
		return gh_aes_regs[gh_aes_win(ipa)][word];
	return 0;
}

static void gh_aes_write(u64 ipa, u32 size, u64 value)
{
	u32 off = gh_aes_off(ipa);
	u32 word = off >> 2;
	u32 v = (u32)value;

	(void)size;
	if (off == 0x18u) {
		if (GH_AES_TRACE) {
			gh_uart_puts("aes w18 ");
			gh_loghex("v ", v);
		}
		gh_aes_status18 &= ~v;	/* write-1-to-clear */
		return;
	}
	if ((off & 3u) == 0 && word < GH_AES_REG_WORDS)
		gh_aes_regs[gh_aes_win(ipa)][word] = v;

	if (gh_aes_is_fifo(off)) {
		if (GH_AES_TRACE && gh_aes_fifo_logged < 4096) {
			gh_aes_fifo_logged++;
			gh_uart_puts("aes fifo w ");
			gh_loghex("val ", v);
		}
		/*
		 * A command descriptor ends with 0x880000NN: NN is the command's
		 * sequence id, which the driver also stores in the command and
		 * expects back from reg 0x30 when it completes.  That marker is
		 * the only completion arming we need.
		 */
		if (gh_aes_cmd_n < 64)
			gh_aes_cmd[gh_aes_cmd_n++] = v;
		if ((v >> 24) == 0x88u) {
			if (GH_AES_TRACE && gh_aes_cmd_dumped < 10) {
				u32 k;

				gh_aes_cmd_dumped++;
				gh_uart_puts("aes CMD n=");
				gh_uart_putdec(gh_aes_cmd_n);
				for (k = 0; k < gh_aes_cmd_n; k++) {
					gh_uart_putc(' ');
					gh_uart_puthex(gh_aes_cmd[k]);
				}
				gh_uart_putc('\n');
			}
			/*
			 * Probe the transfer's device addresses: try the two
			 * plausible DRAM translations and the low-32-bits-of-a-
			 * kernel-VA interpretation, reading only QEMU RAM.
			 */
			if (GH_AES_TRACE) {
				gh_aes_probe(gh_aes_cmd, gh_aes_cmd_n);
			}
			/*
			 * Do the data movement for real: identity-copy the
			 * transfer from src to dst (see gh_aes_copy).
			 */
			{
				u64 spa, dpa;
				u32 tlen;

				if (gh_aes_find_transfer(gh_aes_cmd,
				    gh_aes_cmd_n, &spa, &dpa, &tlen)) {
					gh_aes_copy(spa, dpa, tlen);
				}
			}
			gh_aes_cmd_n = 0;
			gh_aes_cmd_seq = v & 0xffu;
			gh_aes_cmd_pending = 0;
			gh_aes_complete_now();
		}
	}
}

/* ------------------------------------------------------------------ */
/* xART host state: the guest's persisted keystore seeds (see gh.h).    */

static u8 *g_xart_pa;


#define XART_MAGIC(p)  (*(volatile u64 *)((p) + 0x00))
#define XART_DIRTY(p)  (*(volatile u64 *)((p) + 0x08))
#define XART_LEN(p, i) (*(volatile u64 *)((p) + 0x10 + 8u * (i)))
#define XART_DATA(p, i) ((p) + GH_XART_HDR + (u64)(i) * GH_XART_PART_MAX)

void
gh_xart_state_init(u64 pa)
{
	g_xart_pa = (u8 *)pa;
	/*
	 * Stamp an empty window so the co-located service can find it by its
	 * magic and seed it from durable storage; do not clobber a window the
	 * service has already filled this boot.  load()/save() use the object
	 * ean() returns only for a retain/release that is guarded by a null
	 * check, so ean() returns NULL and needs no PAC-signed vtable.
	 */
	if (XART_MAGIC(g_xart_pa) != GH_XART_MAGIC) {
		XART_DIRTY(g_xart_pa) = 0;
		XART_LEN(g_xart_pa, 0) = 0;
		XART_LEN(g_xart_pa, 1) = 0;
		XART_MAGIC(g_xart_pa) = GH_XART_MAGIC;
	}
}

/* "xrtC" = workspace partition 0, "xrtP" = persistent partition 1. */
static u32
gh_xart_part(u32 tag)
{
	return (tag == 0x78727443u) ? 0u : 1u;
}

/*
 * Service one patched EAN entry point.  The guest arguments land in regs[1..3]
 * (x1..x3) after `this` in regs[0].  Across the four entry points the tag (a
 * 32-bit "xrtC"/"xrtP"), the buffer pointer and the length are not in a fixed
 * slot, so identify them by kind: the tag is the "xrt?" constant, the buffer
 * is the one argument that translates as a guest VA, and the length is the
 * remaining one.
 */
static void
gh_xart_hvc(u32 op, u64 *regs)
{
	u8 *st = g_xart_pa;
	u32 tag, part;
	int i, ti = -1, bi = -1;
	u64 bufva = 0, buflen = 0, pa;

	if (!st) {
		regs[0] = (u64)-1;
		return;
	}
	if (op == 0) {			/* ean() -> fake object */
		regs[0] = 0;			/* ean(): NULL, retain/release are guarded */
		return;
	}
	for (i = 1; i <= 3; i++) {
		u32 lo = (u32)regs[i];

		if (lo == 0x78727443u || lo == 0x78727450u) {
			ti = i;
			break;
		}
	}
	for (i = 1; i <= 3; i++) {
		if (i == ti) {
			continue;
		}
		if (gh_guest_pa(regs[i], &pa) == 0) {
			bi = i;
			bufva = regs[i];
			break;
		}
	}
	for (i = 1; i <= 3; i++) {
		if (i != ti && i != bi) {
			buflen = regs[i];
			break;
		}
	}
	tag = ti >= 0 ? (u32)regs[ti] : 0x78727450u;
	part = gh_xart_part(tag);
	if (op == 1) {			/* eanGetSize(tag) */
		regs[0] = (XART_MAGIC(st) == GH_XART_MAGIC)
		    ? XART_LEN(st, part) : 0;
		return;
	}
	if (op == 4) {			/* eanSwap(a, b): commit.  Swap the two
					 * partitions so the freshly written one
					 * becomes the persistent "xrtP". */
		u32 a = part;
		u32 b = 1u - a;
		u64 la = XART_LEN(st, a), lb = XART_LEN(st, b);
		u8 *da = XART_DATA(st, a), *db = XART_DATA(st, b);
		u32 k;

		for (k = 0; k < GH_XART_PART_MAX; k++) {
			u8 t = da[k];

			da[k] = db[k];
			db[k] = t;
		}
		XART_LEN(st, a) = lb;
		XART_LEN(st, b) = la;
		XART_DIRTY(st) = 1;
		regs[0] = 0;
		return;
	}
	if (bi < 0 || gh_guest_pa(bufva, &pa) != 0) {
		regs[0] = (u64)-1;
		return;
	}
	if (buflen == 0 || buflen > GH_XART_PART_MAX) {
		buflen = GH_XART_PART_MAX;
	}
	if (op == 3) {			/* eanWrite(tag, buf, len) */
		gh_aes_copy(pa, (u64)XART_DATA(st, part), (u32)buflen);
		XART_LEN(st, part) = buflen;
		XART_MAGIC(st) = GH_XART_MAGIC;
		XART_DIRTY(st) = 1;
		regs[0] = 0;
	} else {			/* eanRead(tag, buf, len) */
		u64 ln = XART_LEN(st, part);

		if (XART_MAGIC(st) != GH_XART_MAGIC || ln == 0) {
			regs[0] = (u64)-1;
			return;
		}
		if (ln > buflen) {
			ln = buflen;
		}
		gh_aes_copy((u64)XART_DATA(st, part), pa, (u32)ln);
		regs[0] = 0;
	}
}

/*
 * Diagnostic for the overcommit handover: XNU halts in a `wfe` loop after
 * taking a level-2 permission fault on a kernel VA.  Trap that WFE (HCR.TWE)
 * and ask the hardware MMU what it thinks of the faulting address: dump XNU's
 * TTBR1/TCR/SCTLR and the PAR_EL1 from both a read and a write translation.
 */
static void gh_xnu_pte_diag(void)
{
	u64 ttbr1 = 0, tcr = 0, sctlr = 0, va = 0xfffffe000ac67fa0ull;
	u64 parw = 0, parr = 0;

	__asm__ volatile("mrs %0, ttbr1_el1" : "=r"(ttbr1));
	__asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
	__asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
	__asm__ volatile("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1"
	    : "=r"(parw) : "r"(va) : "memory");
	__asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1"
	    : "=r"(parr) : "r"(va) : "memory");
	gh_loghex("xnu ttbr1  : ", ttbr1);
	gh_loghex("xnu tcr    : ", tcr);
	gh_loghex("xnu sctlr  : ", sctlr);
	gh_loghex("at s1e1w   : ", parw);
	gh_loghex("at s1e1r   : ", parr);
}

/*
 * Idle-time borrowing throttle.  XNU's idle loop traps every WFI; lending the
 * core to the service on every one of those turns idle into a switch storm.
 * One lend per core per millisecond is enough for the service's asynchronous
 * work (its reims worker threads) to make progress, and cheap enough to leave
 * on during boot.
 */
#define GH_IDLE_LEND_MS 1
static int gh_idle_lend_due(unsigned core)
{
	static u64 last[GH_MAX_CPUS];
	u64 freq, now, period;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	__asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(now));
	period = (freq / 1000ull) * GH_IDLE_LEND_MS;
	if (last[core] && now - last[core] < period)
		return 0;
	last[core] = now;
	return 1;
}

/* The service has reached its /init idle loop: from then on it is a
 * cooperatively scheduled context, lent the core at a doorbell and at XNU's
 * idle WFIs. */
static int gh_svc_up;

/*
 * Service-first handover: once the service reports it is really up, give the
 * lending core back to XNU.  Called from the service WFI path (TWI on) and
 * from the service quantum timer.  Returns 1 once XNU may run again.
 */
int gh_handover_to_xnu(void)
{
	if (gh_svc_up)
		return 1;
	if (!gh_sched_service_booted())
		return 0;
	gh_svc_up = 1;
	gh_log("sched: service booted\n");
	/*
	 * Restore XNU's console and purge the service's caches/TLB so XNU
	 * starts cold.  The GIC is not quiesced: gh_vcpu_load(XNU) installs
	 * XNU's own state.
	 */
	gh_uart_init();
	gh_cache_cold_reset();
	gh_log("sched: caches+TLB purged for XNU\n");
	gh_xnu_booted = 1;
	gh_svc_ready = 1;
	gh_pv_forget_config();
	gh_switch_next[gh_core_index()] = &gh_vc_xnu[gh_core_index()];
	return 1;
}

/*
 * AppleVirtualPlatformARMPE's fixed low configuration pages (string
 * registers at 0x400000, DMA-config register at 0x4fc000).  The platform has
 * no AVP configuration device, so emulate both pages as plain storage.
 * Stage 2 leaves them out so accesses arrive here instead of reaching
 * whatever happens to sit at those low physical addresses on the host.
 */
static u8 g_avp_str_cfg[GH_AVP_CFG_SIZE];
static u8 g_avp_dma_cfg[GH_AVP_CFG_SIZE];

static u8 *gh_avp_cfg_ptr(u64 ipa)
{
	if (ipa >= GH_AVP_STR_CFG_BASE &&
	    ipa < GH_AVP_STR_CFG_BASE + GH_AVP_CFG_SIZE)
		return &g_avp_str_cfg[ipa - GH_AVP_STR_CFG_BASE];
	if (ipa >= GH_AVP_DMA_CFG_BASE &&
	    ipa < GH_AVP_DMA_CFG_BASE + GH_AVP_CFG_SIZE)
		return &g_avp_dma_cfg[ipa - GH_AVP_DMA_CFG_BASE];
	return 0;
}

/* Fetch and decode the EL1 instruction behind an abort with ISV == 0. */
static int gh_fetch_ldst(u64 elr, struct gh_ldst *d)
{
	u64 pa;

	if ((elr & 3u) || gh_guest_pa_el1(elr, &pa) != 0)
		return -1;
	if (gh_ldst_decode(*(volatile u32 *)pa, d) != 0)
		return -1;
	/* SP as a base would need the banked SP; not an MMIO idiom. */
	return (d->writeback && d->rn == 31u) ? -1 : 0;
}

/* Emulate such an access against the AVP configuration pages. */
static int gh_avp_cfg_ldst(const struct gh_ldst *d, u64 far, u64 ipa,
    u64 *regs)
{
	u64 base = d->rn == 31u ? far : regs[d->rn];
	u64 ea = d->post ? base : base + (u64)d->imm;
	u64 at = ipa + (ea - far);
	u32 n = d->pair ? 2u : 1u;
	u32 i, k;

	/* Check the whole access before changing anything. */
	if (!gh_avp_cfg_ptr(at) || !gh_avp_cfg_ptr(at + n * d->size - 1u))
		return 0;
	for (k = 0; k < n; k++) {
		u32 r = k ? d->rt2 : d->rt;
		u8 *cfg = gh_avp_cfg_ptr(at + k * d->size);
		u64 value = 0;

		if (!d->load) {
			value = r == 31u ? 0 : regs[r];
			for (i = 0; i < d->size; i++)
				cfg[i] = (u8)(value >> (8u * i));
			continue;
		}
		for (i = 0; i < d->size; i++)
			value |= (u64)cfg[i] << (8u * i);
		if (d->sign) {
			u32 sh = 64u - d->size * 8u;

			value = (u64)((i64)(value << sh) >> sh);
		}
		if (!d->sf)
			value &= 0xffffffffull;
		if (r != 31u)
			regs[r] = value;
	}
	if (d->writeback)
		regs[d->rn] = base + (u64)d->imm;
	return 1;
}

/*
 * Resolve the faulting guest IPA.  HPFAR_EL2 is only guaranteed to hold the
 * faulting IPA for translation faults (and S1PTW faults); for a plain
 * permission fault (e.g. stage-2 execute-never or read-only) the register is
 * undefined on real hardware, even though QEMU fills it in.  In that case
 * walk the guest's stage-1 tables ourselves with AT S1E1R.
 */
static u64 gh_fault_ipa_ex(u64 esr, u64 far, u64 hpfar, u64 *par_out)
{
	u64 saved, par;

	if (par_out)
		*par_out = 0;
	/* HPFAR is valid unless this is a plain permission fault */
	if ((esr & 0x3c) != 0x0c || (esr & (1u << 7)))
		return ((hpfar & 0xfffffffff0ull) << 8) | (far & 0xfff);

	__asm__ volatile("mrs %0, par_el1" : "=r"(saved));
	__asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1"
	    : "=r"(par) : "r"(far));
	__asm__ volatile("msr par_el1, %0" :: "r"(saved));
	if (par_out)
		*par_out = par;
	if (par & 1)
		return ~0ull;
	return (par & 0x0000fffffffff000ull) | (far & 0xfff);
}

/* One compact line for the HDMI diagnostic panel. */
static void gh_log_fault_diag(const char *tag, u64 esr, u64 far, u64 hpfar,
    u64 par)
{
	gh_uart_puts(tag);
	gh_uart_puts(" f=");
	gh_uart_puthex(far);
	gh_uart_puts(" e=");
	gh_uart_puthex(esr);
	gh_uart_puts(" h=");
	gh_uart_puthex(hpfar);
	gh_uart_puts(" p=");
	gh_uart_puthex(par);
	gh_uart_putc('\n');
}

__attribute__((used))
/* No console output for 20 s: report where the trapping core is running.
 * Three reports at most, so the screen stays readable. */
u64 gh_diag_uart_count(void);

__attribute__((unused)) static void gh_stall_check(u64 elr, u64 *regs)
{
	static u64 seen, since;
	static u32 reports;
	u64 now, freq, fp = regs[29], v, w;
	u32 i;

	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	if (gh_diag_uart_count() != seen || since == 0) {
		seen = gh_diag_uart_count();
		since = now;
		return;
	}
	if (now - since < 20u * freq || reports >= 3u)
		return;
	reports++;
	gh_loghex("STALL core ", gh_core_index());
	gh_loghex("STALL pc   ", elr);
	gh_loghex("STALL lr   ", regs[30]);
	for (i = 0; i < 5u; i++) {
		if (gh_guest_rd64(fp + 8u, &v) != 0 ||
		    gh_guest_rd64(fp, &w) != 0)
			break;
		gh_loghex("STALL bt   ", v);
		fp = w;
	}
	seen = gh_diag_uart_count();
	since = now;
}

#if GH_MACHINE_BOARD
/* A PL031 counting seconds off the generic timer.  The start date is fixed:
 * nothing here reads the Pi's own clock yet. */
static u32 gh_board_rtc(u32 off, int is_write, u32 in)
{
	static u32 base = 1798416000u;	/* 2026-12-28 */
	static const u8 ids[8] = { 0x31, 0x10, 0x14, 0x00,
	    0x0d, 0xf0, 0x05, 0xb1 };
	u64 now, freq;
	u32 up;

	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(now));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	up = (u32)(now / freq);
	if (off == 0x008u && is_write)		/* LR: set the time */
		base = in - up;
	if (off == 0x000u || off == 0x008u)	/* DR, LR */
		return base + up;
	if (off == 0x00cu)			/* CR: running */
		return 1;
	if (off >= 0xfe0u && !(off & 3u))
		return ids[(off - 0xfe0u) / 4u];
	return 0;
}
#endif

u64 gh_el2_trap_c(u64 esr, u64 far, u64 hpfar, u64 elr, u64 *regs)
{
	/* Another core's next trap, including any console write. */
	if (g_panic_halt)
		gh_panic_park();

	u32 ec = (u32)(esr >> 26) & 0x3fu;

#if GH_MACHINE_BOARD
	gh_diag_trap();
	gh_stall_check(elr, regs);
#endif
	if (ec == ESR_EC_HVC64) {
		u32 imm = (u32)(esr & 0xffffu);

		/* A rare LDRA form that could not be rewritten in place. */
		if (gh_pac_emulate_hvc(imm, elr, regs))
			return elr;
		/* EL0 undefined instruction dispatched through the kernel hook. */
		if (imm == GH_UNDEF_HVC)
			return gh_emulate_user_undef(elr, regs);
		if ((imm & 0xfff8u) == GH_XART_HVC) {
			gh_xart_hvc(imm & 7u, regs);
			/* HVC's preferred return address is the next insn. */
			return elr;
		}
		if ((imm & 0xff00u) == GH_PROBE_MAGIC) {
			/* Emulates the displaced instruction; normally elr. */
			return gh_probe_hit(imm & 0xffu, elr - 4, regs);
		}
		if ((imm & 0xff00u) == GH_SVC_HVC)
			return gh_svc_hvc(imm, elr, regs);
	}

	/*
	 * First fetch of a 4 KiB page.  RAM starts execute-never in stage 2;
	 * this is where a page earns execute permission.  A page is rewritten
	 * once, then runs native code -- there is no per-instruction trap.
	 */
	if (ec == ESR_EC_IABT_LOW) {
		u64 par;
		u64 ipa = gh_fault_ipa_ex(esr, far, hpfar, &par);
		u64 pi = ipa & ~0xfffull;
		u64 pv = far & ~0xfffull;
		u64 spsr;
		int user;
		int w, x;

		if (ipa == ~0ull) {
			static u64 last_far;
			static u32 diag, same;
			if (gh_sched_guest() != GH_VC_SVC) {
				if (far != last_far) {
					last_far = far;
					same = 0;
				}
				if (same < 4 && diag < 32) {
					same++;
					diag++;
					gh_log_fault_diag("IABT! ", esr, far,
					    hpfar, par);
				}
			}
			return elr;
		}
		{
			static u64 last_pi;
			static u32 same_pi;
			if (pi == last_pi) {
				if (++same_pi <= 4) {
					gh_uart_puts("iabt rep pi=");
					gh_uart_puthex(pi);
					gh_uart_puts(" far=");
					gh_uart_puthex(far);
					gh_uart_puts(" elr=");
					gh_uart_puthex(elr);
					gh_uart_putc('\n');
				}
			} else {
				last_pi = pi;
				same_pi = 0;
			}
		}
		if (gh_sched_guest() != GH_VC_SVC &&
		    (pv == 0xfffffe000a88b000ull ||
		     pv == 0xfffffe000a88c000ull ||
		     pv == 0xfffffe000a83a000ull ||
		     pv == 0xfffffe000a0d8000ull ||
		     pv == 0xfffffe000a0d9000ull ||
		     pv == 0xfffffe000a6d7000ull)) {
			static u64 last_far;
			static u32 diag;
			if (far != last_far && diag < 16) {
				last_far = far;
				diag++;
				gh_log_fault_diag("iabt  ", esr, far, hpfar,
				    par);
			}
		}
		/*
		 * Who may reach this page is decided by the exception level we
		 * came from, not by the address: XNU executes its early text at
		 * a low VA before it installs the high kernel mapping, so an
		 * address range test would rewrite the kernel itself.
		 */
		__asm__ volatile("mrs %0, spsr_el2" : "=r"(spsr));
		user = (spsr & 0xfu) == 0;	/* EL0t */

		if (gh_stage2_page_state(pi, &w, &x) != 0) {
			gh_uart_puts("\nEL2 instruction abort outside stage 2\n");
			gh_loghex("far_el2         : ", far);
			gh_loghex("hpfar_el2       : ", hpfar);
			for (;;) {
				__asm__ volatile("wfi");
			}
		}
		if (gh_sched_guest() == GH_VC_SVC) {
			/* Linux is not arm64e; only make its code executable. */
			(void)gh_stage2_page_set(pi, 1, 1);
		} else {
			(void)gh_pac_rewrite_page(pi, pv, user);
		}
		{
			int rc = gh_sched_guest() == GH_VC_SVC ? 0 :
			    gh_stage2_page_set(pi, 0, 1);

			if (rc != 0 ||
			    pv == 0xfffffe000a88b000ull ||
			    pv == 0xfffffe000a88c000ull ||
			    pv == 0xfffffe000a83a000ull ||
			    pv == 0xfffffe000a0d8000ull ||
			    pv == 0xfffffe000a0d9000ull ||
			    pv == 0xfffffe000a6d7000ull) {
				gh_uart_puts("iabt ok pi=");
				gh_uart_puthex(pi);
				gh_uart_puts(" pv=");
				gh_uart_puthex(pv);
				gh_uart_puts(" rc=");
				gh_uart_puthex((u64)(i64)rc);
				gh_uart_putc('\n');
			}
		}
		return elr;
	}

	/*
	 * With HCR_EL2.TWI set, an EL1 WFI lands here.  The host raises
	 * Lantern interrupts by setting bits in shared RAM, and those bits
	 * only become GIC SPIs when this layer runs.  Without polling here a
	 * sleeping guest would not see them until some unrelated trap or the
	 * next timer tick, which is exactly the stall the GPU/display stack
	 * shows under TCG.  ELR_EL2 points at the WFI itself, so skip it and
	 * let the guest's idle loop come straight back for the next poll.
	 */
	if (ec == ESR_EC_WFI_WFE) {
		static int logged;
		static u64 traps;

#if GH_MACHINE_BOARD
		gh_diag_wfi();
#endif
		if (!logged) {
			logged = 1;
			gh_uart_puts("wfi: trapping guest WFI\n");
		}
		/*
		 * Overcommit: the two guests share a core, so a WFI is where
		 * the scheduler decides who runs next.  Any core may lend
		 * itself; the scheduler serializes the single service context
		 * with a lock.
		 *
		 *  - The service runs first, alone, until it has booted (its
		 *    long boot must never stall XNU).  Its WFIs during boot
		 *    really sleep (TWI is clear); the quantum polls for the
		 *    handover.  Once it is up, hand the core to XNU.
		 *  - After that a service WFI gives the core straight back to
		 *    XNU, so a doorbell lend ends as soon as the service
		 *    parks.  XNU's idle WFIs lend a core to the service
		 *    occasionally (throttled) for its asynchronous work.
		 */
		if (gh_overcommit) {
			unsigned core = gh_core_index();

			if (gh_vc_cur[core] == GH_VC_SVC) {
				/*
				 * The service parked.  While it is still the
				 * boot guest, gh_handover_to_xnu refuses until
				 * it is really up; then this is just a skipped
				 * WFI and the service keeps running.  Once XNU
				 * has booted, the service is only ever a lent
				 * guest: give the core straight back so the
				 * trapped Lantern access that lent it
				 * re-executes, and an idle lend costs one round
				 * trip instead of a full quantum.
				 */
				gh_svc_note_park();
				if (gh_xnu_booted ||
				    gh_handover_to_xnu()) {
					gh_switch_next[core] =
					    &gh_vc_xnu[core];
					/*
					 * The service raised the guest's GPU
					 * and display interrupts while it
					 * held the core.  Hand them to XNU
					 * as it comes back: otherwise a lend
					 * that ends at the service's WFI
					 * leaves the mailbox bits pending
					 * until some unrelated trap.
					 */
					if (gh_xnu_booted)
						gh_lantern_deliver_irqs();
				}
				return elr + 4;
			}
			/* XNU idle: Lantern polling, plus a service slice now
			 * and then. */
			{
				static int dbg_pte;
				if (dbg_pte < 16) {
					dbg_pte++;
					gh_xnu_pte_diag();
				}
			}
			gh_lantern_deliver_irqs();
			gh_aes_deliver_irq();
			gh_pci_poll();
			/*
			 * Idle-time borrowing: XNU has nothing to run, so lend
			 * the core to the service.  This is what lets the
			 * service's asynchronous GPU work -- the isolated-task
			 * threads the guest's arm64 driver waits on -- make
			 * progress; a doorbell alone only covers the synchronous
			 * MMIO.  The service hands the core straight back at its
			 * next WFI (TWI is set for it), so an idle service costs
			 * one round trip.  Throttled per core: lending on every
			 * idle WFI would turn the boot into a switch storm.
			 */
			if (gh_idle_lend && gh_xnu_booted &&
			    gh_idle_lend_due(core))
				gh_switch_next[core] = &gh_vc_svc;
			return elr + 4;
		}
		/*
		 * Rough rate probe: one line per 16 M WFI traps.  If the guest is
		 * idle-spinning here the count climbs fast; if the traps are rare
		 * the polling is not what costs the guest its CPU.
		 */
		if ((++traps & ((1ull << 24) - 1)) == 0) {
			gh_uart_puts("wfi traps: ");
			gh_loghex("", traps);
		}
		gh_lantern_deliver_irqs();
		gh_aes_deliver_irq();
		gh_pci_poll();
		return elr + 4;
	}

	if (ec == ESR_EC_HVC64 || ec == ESR_EC_SMC64) {
		u64 fn = regs[0];
		u64 pre25 = regs[25], pre26 = regs[26];
		i64 ret;

		/* A PSCI call is also a chance to hand over pending IRQs.  The AES
	 * completion is deliberately not delivered here: it must wait for the
	 * guest's idle trap so the command is fully queued before the ISR runs. */
		gh_lantern_deliver_irqs();

		if ((fn >> 24) == 0x84u || (fn >> 24) == 0xc4u)
			ret = gh_psci(regs);
		else
			ret = -1;		/* Apple 0xc100_00xx */

		regs[0] = (u64)ret;
		if ((fn & GH_PSCI_ID_MASK) == 0x84000003u) {
			gh_hvc_cpuon_seen++;
			gh_hvc_pre25 = pre25;
			gh_hvc_pre26 = pre26;
			gh_hvc_post25 = regs[25];
			gh_hvc_post26 = regs[26];
			if (pre25 != regs[25] || pre26 != regs[26]) {
				gh_hvc_diff_count++;
				gh_uart_puts("\nTRHVC changed x25=");
				gh_uart_puthex(pre25);
				gh_uart_puts("->");
				gh_uart_puthex(regs[25]);
				gh_uart_puts(" x26=");
				gh_uart_puthex(pre26);
				gh_uart_puts("->");
				gh_uart_puthex(regs[26]);
				gh_uart_putc('\n');
			}
		} else if (pre25 != regs[25] || pre26 != regs[26]) {
			gh_hvc_diff_count++;
		}
		return elr;
	}

	/*
	 * A trapped system-register access (MSR/MRS).  QEMU's -cpu max reports
	 * FEAT_S1PIE (permission indirection) in ID_AA64MMFR3_EL1, so the
	 * service's Linux configures PIRE0_EL1/PIR_EL1 in __cpu_setup -- but
	 * with an EL2 present QEMU traps those EL1 writes here.  They only
	 * describe the guest's own page permissions, so perform the access at
	 * EL2 and resume.  The real Cortex-A76/A55 targets have neither the
	 * feature nor the trap, so this keeps the QEMU shelf faithful to them.
	 * PIRE0_EL1 = S3_0_C10_C2_2, PIR_EL1 = S3_0_C10_C2_3.
	 */
	if (ec == ESR_EC_SYSREG) {
		u32 iss = (u32)(esr & 0x1ffffffu);
		u32 op0 = (iss >> 20) & 3u;
		u64 shadow_ret;

		if (gh_shadow_sysreg(esr, elr, regs, &shadow_ret))
			return shadow_ret;
		u32 op2 = (iss >> 17) & 7u;
		u32 op1 = (iss >> 14) & 7u;
		u32 crn = (iss >> 10) & 0xfu;
		u32 rt = (iss >> 5) & 0x1fu;
		u32 crm = (iss >> 1) & 0xfu;
		int is_read = (int)(iss & 1u);	/* 0: MSR, 1: MRS */

		if (op0 == 3u && op1 == 0u && crn == 10u && crm == 2u &&
		    (op2 == 2u || op2 == 3u)) {
			u64 v = 0;

			if (is_read) {
				if (op2 == 2u)
					__asm__ volatile("mrs %0, s3_0_c10_c2_2"
					    : "=r"(v));
				else
					__asm__ volatile("mrs %0, s3_0_c10_c2_3"
					    : "=r"(v));
				if (rt != 31u)
					regs[rt] = v;
			} else {
				v = (rt == 31u) ? 0 : regs[rt];
				if (op2 == 2u)
					__asm__ volatile("msr s3_0_c10_c2_2, %0"
					    :: "r"(v));
				else
					__asm__ volatile("msr s3_0_c10_c2_3, %0"
					    :: "r"(v));
			}
			__asm__ volatile("isb");
			return elr + 4;
		}
		/*
		 * With the virtual CPU interface enabled (ICH_HCR_EL2.En),
		 * an EL1 write to an SGI generation register traps so the
		 * hypervisor can carry it.  The secondaries run XNU with the
		 * physical interface, so the simplest faithful thing is to
		 * issue the SGI physically at EL2 and resume.
		 *   ICC_SGI1R_EL1  = S3_0_C12_C11_5
		 *   ICC_ASGI1R_EL1 = S3_0_C12_C11_6
		 *   ICC_SGI0R_EL1  = S3_0_C12_C11_7
		 *
		 * These are GICv3 system registers, UNDEFINED on a GICv2, where
		 * an SGI is a GICD_SGIR write instead and never traps to EL2.
		 */
#if GH_GIC_VERSION >= 3
		if (op0 == 3u && op1 == 0u && crn == 12u && crm == 11u &&
		    !is_read && op2 >= 5u) {
			u64 v = (rt == 31u) ? 0 : regs[rt];

			if (op2 == 5u)
				__asm__ volatile("msr s3_0_c12_c11_5, %0" :: "r"(v));
			else if (op2 == 6u)
				__asm__ volatile("msr s3_0_c12_c11_6, %0" :: "r"(v));
			else
				__asm__ volatile("msr s3_0_c12_c11_7, %0" :: "r"(v));
			__asm__ volatile("isb");
			return elr + 4;
		}
#endif
	}

	if (ec == ESR_EC_DABT_LOW) {
		u32 iss = (u32)(esr & 0x1ffffffu);
		u64 par;
		u64 ipa = gh_fault_ipa_ex(esr, far, hpfar, &par);
		u32 sas = (iss >> 22) & 3u;
		u32 srt = (iss >> 16) & 0x1fu;
		u32 fsc = iss & 0x3fu;
		u64 size = 1ull << sas;
		u64 mask = (size == 8) ? ~0ull : ((1ull << (size * 8)) - 1);
		int is_write = (int)((iss >> 6) & 1u);
		u64 shadow_ret;

		if (ipa == ~0ull) {
			static u64 last_far;
			static u32 diag, same;
			if (gh_sched_guest() != GH_VC_SVC) {
				if (far != last_far) {
					last_far = far;
					same = 0;
				}
				if (same < 4 && diag < 32) {
					same++;
					diag++;
					gh_log_fault_diag("DABT! ", esr, far,
					    hpfar, par);
				}
			}
			return elr;
		}
		/*
		 * A stage-2 block split briefly makes the block entry invalid
		 * for break-before-make.  Another CPU touching that 1 GiB or
		 * 2 MiB region in the window gets a stage-2 translation fault
		 * at level 1 or 2 (DFSC 5/6) even though the IPA is RAM.
		 * Wait for the splitter (the table lock serializes it) and
		 * retry the guest instruction instead of mis-handling a
		 * transient fault as an emulated access or a fatal error.
		 */
		if ((fsc == 5u || fsc == 6u) &&
		    ipa >= gh_memory_base() && ipa < gh_memory_top()) {
			u32 tries = 0;

			while (!gh_stage2_page_mapped(ipa) &&
			    tries < 100000u) {
				tries++;
				__asm__ volatile("yield" ::: "memory");
			}
			if (gh_stage2_page_mapped(ipa))
				return elr;
		}
		/*
		 * A write to a shadow page-table page (or a lazily released
		 * read-only table page) is handled by the shadow layer before
		 * the JIT code-page path below.
		 */
		if (gh_shadow_dabt(esr, far, hpfar, elr, regs, &shadow_ret))
			return shadow_ret;

		/*
		 * A write to a page we made read-only while executable.  That is
		 * how JIT code and any other self-modifying text announces that
		 * its contents are about to change.  Make the page writable and
		 * non-executable; the next fetch re-patches the new contents.
		 *
		 * If the writing instruction lives in the page it writes, the
		 * page must stay executable for the store to run.  Use one
		 * hardware step, then re-patch at the step trap.
		 */
		if (is_write && ipa >= gh_memory_base() && ipa < gh_memory_top()) {
			u64 page = ipa & ~0xfffull;
			int w, x;

			if (gh_stage2_page_state(page, &w, &x) == 0 &&
			    !w && x) {
				static u32 wr_diag;
				int self = (elr & ~0xfffull) ==
				    (far & ~0xfffull);

				if (wr_diag < 8) {
					wr_diag++;
					gh_uart_puts("dabt wr page=");
					gh_uart_puthex(page);
					gh_uart_puts(" elr=");
					gh_uart_puthex(elr);
					gh_uart_puts(" self=");
					gh_uart_putdec((u64)self);
					gh_uart_putc('\n');
				}
				if (self) {
					(void)gh_stage2_page_set(page, 1, 1);
					gh_pac_begin_step(page, far & ~0xfffull);
				} else {
					(void)gh_stage2_page_set(page, 1, 0);
				}
				return elr;
			}
		}

		/*
		 * Only a stage-2 fault with a valid syndrome is emulated, and
		 * only for Lantern's windows.  Anything else is a bug in the
		 * map, not a device access: report it rather than returning
		 * a plausible-looking zero.
		 */
		/*
		 * The virtual PCIe root complex: ECAM config space and any
		 * BAR the guest has assigned to a Trestle virtio function.
		 * Both are left absent from stage 2 by stage2.c/pci.c, so the
		 * access arrives here and is answered by the device model.
		 */
#if GH_MACHINE_BOARD
		if ((iss & (1u << 24)) && gh_diag_owns_uart(ipa)) {
			if (is_write) {
				u64 value = (srt == 31) ? 0 : regs[srt];

				gh_diag_uart_write(ipa, (u32)size,
				    value & mask);
			} else {
				u64 value = 0;

				if (gh_diag_uart_read(ipa, (u32)size,
				    &value)) {
					value &= mask;
					if (!(iss & (1u << 15)))
						value &= 0xffffffffull;
					if (iss & (1u << 21)) {
						u32 sh = 64 -
						    (u32)(size * 8);

						value = (u64)((i64)(value << sh)
						    >> sh);
					}
					if (srt != 31)
						regs[srt] = value;
				}
			}
			return elr + 4;
		}
#endif

		/*
		 * AppleVirtualPlatform reads the string registers with
		 * `ldr w12, [x10], #4`, which reports no syndrome.
		 */
		if (!(iss & (1u << 24)) && gh_avp_cfg_ptr(ipa)) {
			struct gh_ldst d;

			if (gh_fetch_ldst(elr, &d) == 0 &&
			    gh_avp_cfg_ldst(&d, far, ipa, regs))
				return elr + 4;
		}

		if (iss & (1u << 24)) {
			u8 *cfg = gh_avp_cfg_ptr(ipa);

			if (cfg) {
				u32 i;

				if (is_write) {
					u64 value = (srt == 31) ? 0 :
					    regs[srt];

					for (i = 0; i < (u32)size; i++)
						cfg[i] = (u8)(value >> (8 * i));
				} else {
					u64 value = 0;

					for (i = 0; i < (u32)size; i++)
						value |= (u64)cfg[i] << (8 * i);
					value &= mask;
					if (!(iss & (1u << 15)))	/* SF */
						value &= 0xffffffffull;
					if (iss & (1u << 21)) {	/* SSE */
						u32 sh = 64 -
						    (u32)(size * 8);

						value = (u64)((i64)(value << sh)
						    >> sh);
					}
					if (srt != 31)
						regs[srt] = value;
				}
				return elr + 4;
			}
		}

#if GH_MACHINE_BOARD
		/* PL031 RTC, and sealed registers that read as zero and
		 * ignore writes. */
		if ((iss & (1u << 24)) &&
		    ((ipa & ~0xfffull) == GH_PL031_BASE ||
		    (ipa & ~0xfffull) == GH_SEALED_BASE)) {
			u64 value = 0;

			if ((ipa & ~0xfffull) == GH_PL031_BASE)
				value = gh_board_rtc((u32)(ipa & 0xfffu),
				    is_write,
				    (srt == 31) ? 0 : (u32)regs[srt]);
			if (!is_write && srt != 31)
				regs[srt] = value;
			return elr + 4;
		}
#endif

		if ((iss & (1u << 24)) && gh_pci_owns(ipa)) {
			u64 value = is_write ? ((srt == 31) ? 0 : regs[srt]) :
			    0;

			if (gh_pci_mmio(ipa, (u32)size, is_write, &value)) {
				if (!is_write) {
					value &= mask;
					if (!(iss & (1u << 15)))	/* SF */
						value &= 0xffffffffull;
					if (iss & (1u << 21)) {	/* SSE */
						u32 sh = 64 -
						    (u32)(size * 8);

						value = (u64)((i64)(value << sh)
						    >> sh);
					}
					if (srt != 31)
						regs[srt] = value;
				}
				return elr + 4;
			}
		}

		if ((iss & (1u << 24)) && gh_aes_owns(ipa)) {
			if (is_write) {
				u64 value = (srt == 31) ? 0 : regs[srt];

				gh_aes_write(ipa, (u32)size, value & mask);
			} else {
				u64 value = gh_aes_read(ipa, (u32)size) & mask;

				if (!(iss & (1u << 15)))	/* SF */
					value &= 0xffffffffull;
				if (srt != 31)
					regs[srt] = value;
			}
			return elr + 4;
		}

		/*
		 * Core 0's GIC redistributor is no longer trapped (see
		 * stage2.c): the cooperative scheduler has no EL2 preempt PPI to
		 * keep alive, so the guest's GIC accesses go straight through.
		 */

		if ((iss & (1u << 24)) && gh_lantern_owns(ipa)) {
			unsigned core = gh_core_index();

			gh_lantern_need_yield[core] = 0;
			if (is_write) {
				u64 value = (srt == 31) ? 0 : regs[srt];

				gh_lantern_mmio_write(ipa, (u32)size,
						      value & mask, elr);
			} else {
				u64 value = gh_lantern_mmio_read(ipa,
								 (u32)size, elr) &
					     mask;

				/*
				 * Write the destination register ONLY when the
				 * read has completed.  If it has not, the
				 * instruction is about to be re-executed
				 * (return elr, below), and its base register
				 * must still hold what the guest put there --
				 * e.g. `ldr x8,[x8,#off]` re-executed after
				 * x8 was overwritten with a shadow value takes
				 * the fault address from the shadow, not the
				 * real base.
				 */
				if (!gh_lantern_need_yield[core]) {
					if (!(iss & (1u << 15)))	/* SF */
						value &= 0xffffffffull;
					if (iss & (1u << 21)) {	/* SSE */
						u32 sh = 64 -
						    (u32)(size * 8);

						value = (u64)((i64)(value << sh)
						    >> sh);
					}
					if (srt != 31)
						regs[srt] = value;
				}
			}
			if (gh_lantern_need_yield[core]) {
				/*
				 * Doorbell: only the co-located service can
				 * answer, so lend it this core and re-execute
				 * this access (leave ELR) -- we return here once
				 * its answer is in the mailbox.  If another core
				 * is running the service, the switch is refused
				 * and this re-executes until it is free.
				 */
				gh_switch_next[core] = &gh_vc_svc;
				return elr;
			}
			gh_lantern_deliver_irqs();
			return elr + 4;
		}

		/*
		 * The service's paravirtual interrupt controller lives at the
		 * (unused) GIC distributor address.  The service's Linux has
		 * no GIC driver, so this window is its only interrupt
		 * hardware; check it before the software distributor.
		 */
		if ((iss & (1u << 24)) && gh_sched_guest() == GH_VC_SVC &&
		    gh_pv_owns(ipa)) {
			u64 value = (srt == 31) ? 0 : regs[srt];

			if (gh_pv_mmio(ipa, (u32)size, is_write, &value)) {
				if (!is_write && srt != 31)
					regs[srt] = value;
				return elr + 4;
			}
		}

		/*
		 * The service's stage-2 leaves the GIC absent, so its
		 * distributor/redistributor accesses land here and are served
		 * from the software vGIC.  XNU's stage-2 maps the GIC, so it
		 * never faults here, and only the core that holds the service
		 * lock runs the service.
		 */
		if ((iss & (1u << 24)) && gh_sched_guest() == GH_VC_SVC &&
		    gh_svgic_owns(ipa)) {
			u64 value = (srt == 31) ? 0 : regs[srt];

			if (gh_svgic_mmio(ipa, (u32)size, is_write, &value)) {
				if (!is_write && srt != 31)
					regs[srt] = value;
				return elr + 4;
			}
		}

		/*
		 * An unhandled stage-2 data abort outside the emulated windows.
		 *
		 * A faulting *load* can be the guest probing an unmapped
		 * address; model the value as zero and continue, which is
		 * what the guest would observe from an unmapped stage-1 page.
		 * A faulting *store*, or an instruction whose syndrome and
		 * encoding cannot be decoded exactly, must never be skipped:
		 * doing so would silently discard a write or leave a register
		 * (possibly x25/x26) with a stale value.  Stop with a full
		 * diagnostic instead.
		 */
		{
			static u32 read_diag;
			struct gh_ldst d;
			int have_d = (gh_fetch_ldst(elr, &d) == 0);
			int valid = (iss & (1u << 24)) != 0;
			int fatal = 0;

			if (valid) {
				if (is_write)
					fatal = 1;
				else if (read_diag < 32u) {
					read_diag++;
					gh_uart_puts("\nEL2 data abort: probe read -> 0\n");
					gh_loghex("esr_el2 : ", esr);
					gh_loghex("far_el2 : ", far);
					gh_loghex("elr_el2 : ", elr);
					gh_loghex("srt     : ", srt);
				}
				if (!fatal && srt != 31)
					regs[srt] = 0;
			} else if (!have_d || !d.load) {
				fatal = 1;
			} else {
				if (read_diag < 32u) {
					read_diag++;
					gh_uart_puts("\nEL2 data abort: probe read(no ISV) -> 0\n");
					gh_loghex("esr_el2 : ", esr);
					gh_loghex("far_el2 : ", far);
					gh_loghex("elr_el2 : ", elr);
				}
				if (d.rt != 31u)
					regs[d.rt] = 0;
				if (d.pair && d.rt2 != 31u)
					regs[d.rt2] = 0;
				if (d.writeback)
					regs[d.rn] += (u64)d.imm;
			}
			if (fatal) {
				g_panic_halt = 1;
				gh_uart_puts("\nEL2 unhandled stage-2 data abort (fatal)\n");
				gh_loghex("esr_el2 : ", esr);
				gh_loghex("far_el2 : ", far);
				gh_loghex("ipa     : ", ipa);
				gh_loghex("hpfar   : ", hpfar);
				gh_loghex("elr_el2 : ", elr);
				gh_loghex("iss     : ", iss);
				gh_loghex("x0      : ", regs[0]);
				gh_loghex("x1      : ", regs[1]);
				gh_loghex("x2      : ", regs[2]);
				gh_loghex("x3      : ", regs[3]);
				gh_loghex("x24     : ", regs[24]);
				gh_loghex("x25     : ", regs[25]);
				gh_loghex("x26     : ", regs[26]);
				gh_loghex("x29     : ", regs[29]);
				gh_loghex("x30     : ", regs[30]);
				gh_uart_puts("-- halted; photograph this --\n");
				gh_panic_park();
			}
			return elr + 4;
		}
	}

	if (ec == ESR_EC_SW_STEP_LOW || ec == ESR_EC_SW_STEP_SAME) {
		if (!gh_shadow_step_done())
			gh_pac_step_done();
		return elr;
	}

	gh_uart_puts("\nEL2 unhandled synchronous trap\n");
	gh_loghex("esr_el2         : ", esr);
	gh_loghex("elr_el2         : ", elr);
	gh_loghex("x0              : ", regs[0]);
	for (;;) {
		__asm__ volatile("wfi");
	}
}

/* The freestanding compiler may emit these for struct copies in linked-in
 * Trestle objects. */
void *memcpy(void *d, const void *s, unsigned long n)
{
	return gh_memcpy(d, s, (u64)n);
}

void *memset(void *d, int c, unsigned long n)
{
	return gh_memset(d, c, (u64)n);
}

/* clang for the aarch64-windows target may emit this for big frames. */
void __chkstk(void) { }
void _chkstk(void) { }

/*
 * Force lld to emit a .reloc section.  Our code addresses data PC-relatively
 * (ADRP/ADD), so without an absolute reference lld produces a PE with
 * DYNAMIC_BASE set and no relocation directory -- which the EDK2 PE loader
 * refuses to load at a non-preferred base.
 */
extern void gh_jump_to_kernel(u64, u64, u64, u64, u64);
__attribute__((used)) const unsigned long long gh_reloc_anchor =
    (unsigned long long)&gh_jump_to_kernel;
