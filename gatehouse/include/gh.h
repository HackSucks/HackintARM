// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/include/gh.h - Gatehouse bootloader internal API.
 *
 * Gatehouse is the HackintARM ARM64 bootloader. It runs as a UEFI
 * application on QEMU `virt`, but contains no platform-specific crutches:
 * everything it does to XNU it would also do on a real SoC.
 */
#ifndef GATEHOUSE_GH_H
#define GATEHOUSE_GH_H

#include "efi.h"

/* The selected machine's constants -- console, GIC, DRAM, timer and the
 * paravirtual windows -- generated from machines/<id>/machine.toml by
 * machines/gen_gh.py.  Gatehouse is built for one machine at a time; see
 * machines/README.md. */
#include "gh_machine.h"

typedef unsigned char       u8;
typedef unsigned short      u16;
typedef unsigned int        u32;
typedef unsigned long long  u64;
typedef signed long long    i64;

/* uart.c */
void gh_uart_init(void);
void gh_uart_putc(char c);
void gh_uart_puts(const char *s);
void gh_uart_puthex(u64 v);
void gh_uart_putdec(u64 v);

/* In-memory capture of the UART log, persisted to \gatehouse\boot.log. */
const char *gh_log_capture_data(void);
u64 gh_log_capture_size(void);
void gh_log_capture_reset(void);

/* Bring-up stage marker: append to the log, draw on the top of the GOP
 * framebuffer and flush \gatehouse\boot.log through `root`. */
void gh_boot_marker(const char *s);
void gh_boot_stage(EFI_FILE_PROTOCOL *root, const char *s);

/* diag.c - EL2 HDMI diagnostic overlay and guest UART capture. */
void gh_diag_set_video(u64 base, u64 row_bytes, u64 width, u64 height);
void gh_diag_redraw(void);
void gh_diag_uart_char(int src, char c);
void gh_diag_trap(void);
void gh_diag_irq(void);
void gh_diag_wfi(void);
int  gh_diag_owns_uart(u64 ipa);
int  gh_diag_uart_read(u64 ipa, u32 size, u64 *val);
void gh_diag_uart_write(u64 ipa, u32 size, u64 val);

/* lib.c */
void *gh_memset(void *d, int c, u64 n);
void *gh_memcpy(void *d, const void *s, u64 n);
void *gh_memmove(void *d, const void *s, u64 n);
int   gh_memcmp(const void *a, const void *b, u64 n);
u64   gh_strlen(const char *s);
void  gh_log(const char *s);
void  gh_loghex(const char *tag, u64 v);
u64   gh_current_el(void);

/* EL2 shell (src/el2.S): reports an unexpected trap to EL2. */
void gh_el2_unexpected_c(u64 esr, u64 far, u64 elr, u64 spsr, u64 cel, u64 hcr);

/* Lower-EL synchronous trap: returns the address to resume the guest at.
 * regs[0..30] are the guest's x0..x30 (regs[0] becomes its x0 on return).
 * far is FAR_EL2, hpfar is HPFAR_EL2 (the faulting IPA's page for stage-2
 * aborts). */
u64 gh_el2_trap_c(u64 esr, u64 far, u64 hpfar, u64 elr, u64 *regs);

/* memory.c: the machine's usable RAM, discovered from the firmware memory
 * map.  gh_memory_discover() must succeed before anything asks for a base or
 * size; gatehouse never assumes an address or a capacity. */
int gh_memory_discover(EFI_BOOT_SERVICES *bs);
/* The loader's own image, which discovery must not report as guest RAM. */
void gh_memory_set_loader(u64 base, u64 size);
u64 gh_memory_base(void);
u64 gh_memory_top(void);
u64 gh_memory_size(void);
/* All merged usable runs (loader image excluded), for the EL2 identity map. */
u32 gh_memory_run_count(void);
int gh_memory_run_get(u32 i, u64 *lo, u64 *hi);
void gh_memory_loader_range(u64 *lo, u64 *hi);
/* Clean this loader image to the point of coherency before EL2 drops its
 * firmware MMU/caches, so globals written under UEFI are visible to the
 * cache-off handoff code. */
void gh_flush_loader_image(void);

/* lse.c: permanent EL2 stage-1 identity map (Normal RAM, Device elsewhere),
 * and the ARMv8.1 LSE atomic emulation used on cores without FEAT_LSE. */
void gh_el2_mmu_init(void);
void gh_el2_mmu_enable(void);
void gh_lse_init(void);

/* stage2.c: the identity map, with Lantern's windows left out. */
void gh_stage2_init(void);
/* Lazy executable-page control (stage2.c).  `ipa` is the guest physical
 * address; gh_stage2_page_set() splits blocks down to 4 KiB as needed. */
int  gh_stage2_page_state(u64 ipa, int *writable, int *executable);
int  gh_stage2_page_mapped(u64 ipa);
int  gh_stage2_page_set(u64 ipa, int writable, int executable);
/* XNU's map specifically, for the shadow page-table layer. */
int  gh_stage2_xnu_page_state(u64 ipa, int *writable, int *executable);
int  gh_stage2_xnu_page_set(u64 ipa, int writable, int executable);
/* Batch form: edit descriptors without a TLBI, then flush all changed IPAs
 * once with the stage-2 + combined stage-1 invalidation sequence. */
int  gh_stage2_xnu_page_set_noflush(u64 ipa, int writable, int executable);
void gh_stage2_xnu_flush_ipa_list(const u64 *ipas, u32 n);
/* Leave [base, base+size) absent from stage 2 so the byte accesses trap to
 * EL2.  Used for the root complex's ECAM and for BARs as the guest assigns
 * them. */
void gh_stage2_unmap_range(u64 base, u64 size);

/*
 * pci.c - the virtual PCIe root complex.  Trestle owns the register model
 * (trestle/src/pci.c); this side is the EL2 trap bridge and the hooks that
 * deliver MSI/INTx through the machine's GIC, plus the small built-in
 * bring-up block device.
 */
void gh_pci_init(void);
int  gh_pci_owns(u64 ipa);
int  gh_pci_mmio(u64 ipa, u32 size, int is_write, u64 *value);
int  gh_pci_ecam_hit(u64 lo, u64 hi);
void gh_pci_poll(void);

/* pac.c - first-fetch PAC patch-out and the rare HVC emulation path. */
int  gh_pac_rewrite_page(u64 pa, u64 va, int is_user);
int  gh_pac_rewriting(void);
int  gh_pac_needs_undef_hook(void);
int  gh_pac_emulate_hvc(u32 imm, u64 elr, u64 *regs);
u64  gh_emulate_user_undef(u64 elr, u64 *regs);
void gh_pac_begin_step(u64 pa, u64 va);
void gh_pac_step_done(void);
int  gh_guest_pa_el1(u64 va, u64 *pa);
void gh_diag_freeze(void);
int  gh_guest_pa_el0(u64 va, u64 *pa);
int  gh_guest_pa_el1w(u64 va, u64 *pa);
int  gh_guest_pa_el0w(u64 va, u64 *pa);
int  gh_guest_pa_el0w_fsc(u64 va, u64 *pa, u32 *fsc);

/*
 * HVC installed over the kernel's `bl handle_uncategorized` call site.  An
 * EL0 undefined-instruction fault reaches EL2 here so that instructions the
 * CPU lacks (SHA3, rare LDRA, PACGA with SP) can be emulated against the
 * thread's saved state.  gh_undef_handler_va is the original function, used
 * as the fallback when the fault is a genuine SIGILL.
 */
#define GH_UNDEF_HVC        0x6a00u
extern u64 gh_undef_handler_va;
extern u64 gh_sign_thread_state_va;
extern u64 gh_sleh_synchronous_va;
/* IOMobileFramebufferLegacy default-fb field offsets, found per kernel. */
extern u64 gh_fb_off_w;
extern u64 gh_fb_off_h;
extern u64 gh_fb_off_flag;

/* Lantern's device windows.  Stage 2 leaves
 * [GFX_BASE, IOSFC_BASE + WINDOW_SIZE) unmapped, so every access to either
 * 64 KiB window traps to Trestle.
 *
 * These are the bring-up machine's addresses, and they must equal
 * LANTERN_GFX_PHYS/LANTERN_IOSFC_PHYS in gatehouse/dt/build_adt.py.  The
 * authentic VMApple machine uses physical 0x30200000/0x30210000; on QEMU virt
 * those fall inside the PCIe MMIO32 window, so the windows live in the unused
 * peripheral window instead.  The addresses belong in the machine
 * description, not in the front-end. */
/* GH_LANTERN_GFX_BASE, GH_LANTERN_IOSFC_BASE and GH_LANTERN_WINDOW_SIZE come
 * from gh_machine.h (the machine's gfx and iosurface-mapper windows). */

/*
 * The virtual AES/XART crypto engine (compatible "aes,s8000"), which
 * AppleVirtualPlatformXART drives on behalf of AppleVPKeyStore.  powerd's
 * key-store open (AppleKeyStore::handleOpen -> xart_locker_call ->
 * AppleVirtualPlatformXART) waits forever when nothing answers these
 * registers, and that stalls loginwindow's session creation.  Trestle emulates
 * the two windows, so stage 2 leaves them out like Lantern's.  They sit in the
 * same unused peripheral window as Lantern, 0x12000 apart as on the AVP.
 *
 * GH_AES_IRQ_ID is the raw GIC id from the node's "interrupts" first cell
 * (the ADT is <0x32 0x1>), the same convention Lantern's nodes use.  The
 * command-completion interrupt is pended at GICD 0x200 + 4*(id/32) once a
 * command has been pushed into the FIFO.
 */
/* GH_AES0_BASE, GH_AES1_BASE and GH_AES_WINDOW_SIZE come from gh_machine.h
 * (the machine's aes0 and aes1 windows). */
/*
 * AppleVirtualPlatformARMPE reads fixed low physical configuration pages:
 * readStringRegisters() maps 0x400000 (HostInfo::start reads its string
 * registers at offset 0x6cc) and readDMAConfigRegister() maps 0x4fc000 and
 * writes the DMA-config register at offset 0x3ff8.  Real VMApple hardware
 * has AVP configuration registers there; on our machines those addresses are
 * either unassigned (QEMU with secure firmware) or ordinary low RAM (boards).
 * Leave both pages out of stage 2 and emulate them as zeroed register banks
 * so the platform driver works and never reaches firmware/RAM there.
 */
#define GH_AVP_STR_CFG_BASE	0x0000000000400000ull
#define GH_AVP_DMA_CFG_BASE	0x00000000004fc000ull
#define GH_AVP_CFG_SIZE		0x0000000000004000ull
/*
 * XNU's software-pended interrupts.  These must NOT overlap the service's
 * own INTIDs: the service's DTB derives from QEMU's machine tree, whose
 * virtio-mmio slots occupy raw GIC ids 0x30..0x51 (SPI 16 upwards).  The
 * reference AVP tree uses 0x30/0x31/0x32, which are exactly the first three
 * service devices; because both guests share one physical distributor,
 * whatever the service owns gatehouse cannot also pend for XNU.  XNU's
 * virtual devices therefore use the top of QEMU's 256-INTID space, clear of
 * the virtio-mmio slots, the PCIe INTx lines (35..38) and the GICv2m MSI
 * window.
 */
/* GH_AES_IRQ_ID, GH_LANTERN_IRQ_GFX and GH_LANTERN_IRQ_IOSFC come from
 * gh_machine.h (the windows' raw GIC ids). */
/*
 * The GPU's VRAM carveout: the top of DRAM.  Apple's iBoot fills /vram with a
 * range like this, and IOSurfaceRoot::start registers the "PurpleGfxMem"
 * memory region from it; IOMobileFramebufferLegacy::create_default_fb_surface
 * waits forever without that region.  Gatehouse publishes the same range in
 * /vram and excludes it from the memory XNU manages, while the Lantern host
 * still maps the whole RAM file (the mailbox's ram_size covers it), so the
 * GPU can back surfaces there.  Size is one 1920x1080 BGRA surface (8 MiB)
 * with slack; the range must stay 16 KiB aligned.
 */
#define GH_VRAM_SIZE            0x04000000ull   /* 64 MiB */

/* The two page sizes this loader distinguishes.  UEFI allocates and counts
 * memory in 4 KiB pages; XNU and the device tree use its 16 KiB translation
 * granule. */
#define GH_EFI_PAGE             0x1000ull
#define GH_PAGE                 0x4000ull

/* The GIC distributor, for pending a guest interrupt from EL2.  QEMU virt's
 * GICD; the authentic VMApple machine places it at 0x10000000.  Machine
 * description, like the windows above. */
/* GH_GICD_BASE comes from gh_machine.h (the machine's GIC distributor). */
/* GICv3 redistributor region; CPU 0's RD is the first 0x20000-byte frame and
 * each core's follows at GH_GICR_SIZE intervals.  Every core's frame holds
 * per-core state (SGI/PPI enables, pending, active) that has to move with the
 * guest resident on that core. */
/* GH_GICR0_BASE comes from gh_machine.h. */
/* One core's redistributor frame.  Core 0's is trapped to Trestle so a guest's
 * GIC init cannot disable the EL2 preempt PPI. */
/* GH_GICR_SIZE comes from gh_machine.h. */
/*
 * The per-CPU SGI/PPI registers.  On a GICv3 they are SGI_base inside the
 * core's redistributor; on a GICv2 they are the banked words in the
 * distributor itself, so the base is GICD and the redistributor's 64 KiB
 * SGI_base offset is absent.  Device code uses these instead of naming either.
 */
#if GH_GIC_VERSION >= 3
#define GH_PPI_BASE()  gh_gicr_self()
#define GH_PPI_OFF(x)  ((u64)(x) + 0x10000ull)
#else
#define GH_PPI_BASE()  ((u64)GH_GICD_BASE)
#define GH_PPI_OFF(x)  ((u64)(x))
#endif
/* The EL2 physical timer's PPI (QEMU virt), the overcommit preempt source. */
#define GH_CNTHP_PPI            26u

/*
 * The service's paravirtual interrupt controller (src/pvirq.c).  The service
 * does not program the physical GIC; gatehouse owns it for XNU and forwards
 * the service's own interrupts through this small MMIO window, at the (now
 * unused) GIC distributor address, with HCR_EL2.VI as the doorbell.  The
 * layout matches service/irqchip/irq-lantern.c.
 */
/* GH_PV_BASE is the machine's GIC distributor (gh_machine.h). */
#define GH_PV_SIZE              0x00001000ull
#define GH_PV_WORDS             32u	/* 1024 INTIDs */
#define GH_PV_ACK               0x100u
#define GH_PV_MASK              0x104u
#define GH_PV_UNMASK            0x108u

/*
 * SMP.
 *
 * XNU starts secondary CPUs through PSCI, which it calls with HVC, so CPU_ON
 * traps to Trestle.  But Trestle cannot simply re-issue the call: the platform
 * it runs on was booted with the virtualization extensions, so the platform's
 * own PSCI conduit is SMC and an SMC executed at EL2 is UNDEFINED (the
 * platform PSCI is only reachable from EL1).  Worse, the platform's CPU_ON
 * starts a secondary at EL2, at the entry it is given: XNU's entry is EL1
 * code, and starting it at EL2 would run the kernel's EL1 world in the wrong
 * exception level.
 *
 * So Trestle brings the secondaries up itself, once, while it still owns EL1
 * and the EL1 MMU is off: gh_psci_bringup_secondaries() runs an SMC at EL1
 * (gh_el1_smc) for each of them, with gh_secondary_park as the entry.  Each
 * secondary starts at EL2, builds its own EL2 world (HCR, vectors, the shared
 * stage 2, PAC keys) and parks.  Later, when XNU calls CPU_ON, Trestle just
 * records the EL1 entry XNU wants and releases the parked CPU, which erets
 * into it.  The platform is asked to power a CPU on exactly once.
 *
 * gh_secondary_args carries the handoff to a parked CPU; `go` is the release
 * latch, written last with a store-release barrier.  gh_pac_keys is the boot
 * CPU's key set, sampled when XNU asks for a secondary so the secondary can
 * authenticate what the boot CPU signed before XNU reprograms it.
 */
/*
 * Per-CPU table capacity.  This is a Gatehouse/Trestle software limit, not an
 * architectural one: modern SoCs can have 18-24+ cores (Snapdragon X2 Elite,
 * GB10, ...), and the tables below have to cover them.  MPIDR affinity values
 * are mapped to the linear 0..GH_MAX_CPUS-1 indices XNU and the ADT use.
 */
#define GH_MAX_CPUS             32
extern u32 gh_cpu_mpidr[GH_MAX_CPUS];   /* linear index -> MPIDR AFF1:AFF0 */
extern u32 gh_cpu_mpidr_count;          /* valid entries in gh_cpu_mpidr */
int  gh_cpu_find_index(u32 mpidr, unsigned *out);
unsigned gh_core_index_of_mpidr(u32 mpidr);
u32  gh_core_mpidr_for_index(unsigned index);
struct gh_secondary_arg {
	u64 entry;
	u64 context;
	u64 go;
};
extern struct gh_secondary_arg gh_secondary_args[GH_MAX_CPUS];
extern u32 gh_secondary_count;		/* CPUs the machine description names */
extern u64 gh_pac_keys[10];
extern int gh_has_pauth;
void gh_trace_reset(void);
extern u64 gh_s2_vttbr;
extern u64 gh_s2_vttbr_svc;
extern u64 gh_s2_vtcr;
extern u64 gh_smc_resume;		/* EL1-SMC trampoline return address */
extern u64 gh_boot_args_pa;		/* physical boot_args page */
void gh_secondary_park(void);
u64  gh_el1_smc(u64 fn, u64 a0, u64 a1, u64 a2);
void gh_psci_bringup_secondaries(void);

/*
 * The service guest (the co-located GPU service, docs/two-guest.md).
 *
 * The second EL1 guest is the mini Linux service.  It has its own RAM window
 * near the top of DRAM, its own device tree (a real FDT, built by
 * gatehouse/dt/build_service_dtb.py) and its own physical core, started by
 * Gatehouse through the platform's PSCI the same way XNU's secondaries are.
 * It shares XNU's stage-2 tables: both guests see the same identity map, all
 * DRAM Normal and the rest Device, so the service's virtio-gpu BARs and the
 * shared XNU RAM are already reachable.  The device split needs no PCI
 * multiplexer -- XNU has no virtio-gpu driver and never touches the device.
 *
 * gh_service_bringup() runs on the boot CPU at the handover, after the
 * stage-2 tables exist and before the eret to XNU; it starts gh_svc_cores
 * service cores at gh_service_park (el2.S), which installs the EL2 world and
 * erets into the Linux Image with x0 = the device tree.
 */
#define GH_SVC_SIZE             0x40000000ull   /* 1 GiB service RAM window */
#define GH_SVC_DTB_OFF          0x00800000ull   /* 8 MiB into the window */
#define GH_SVC_INITRD_OFF       0x01000000ull   /* 16 MiB into the window */

extern u32 gh_svc_core;         /* physical core in the non-overcommit path */
extern u32 gh_svc_cores;        /* service vCPUs (0 under overcommit) */
/*
 * The lent-service CNTHP budget, in milliseconds.  0 means the service is
 * never time-sliced once XNU is up: it is only switched out at its own WFI
 * (cooperative).  Before XNU is up the arm always runs, because it drives the
 * handover poll.
 */
extern int gh_svc_quantum_ms;
extern u64 gh_svc_entry;        /* Linux Image entry, physical */
extern u64 gh_svc_dtb;          /* service device tree, physical */
extern u64 gh_svc_win_base;     /* service RAM window, for the handover flush */
extern u64 gh_svc_win_size;
/*
 * Optional low (<4 GiB) DMA window for the service, outside XNU's memory
 * window.  Board firmware mailbox property buffers use a 32-bit bus address,
 * and the service window can sit above 4 GiB on a large-RAM board.
 */
extern u64 gh_svc_dma_base;
extern u64 gh_svc_dma_size;
void gh_service_park(void);
void gh_service_bringup(void);

/*
 * The vCPU scheduler (docs/two-guest.md).  With `overcommit` the service is
 * not a separate physical core: Gatehouse time-shares it with XNU on any
 * core, switching at the traps both guests already take to EL2 (WFI and the
 * Lantern doorbell).  A switch saves the whole EL1 context of the running
 * guest and restores the other's, so each guest keeps its own MMU, vectors,
 * stack, FP/SIMD, PAC keys and physical timer while sharing the core.
 *
 * XNU keeps one context per physical core (gh_vc_xnu[]); the service is a
 * uniprocessor guest, so it has a single context (gh_vc_svc) that only one
 * core may run at a time (the scheduler's service lock).  gh_vc_cur[] and
 * gh_switch_next[] are per-core.  The trap path checks the current core's
 * gh_switch_next[] after every trap and, when it is set, switches instead of
 * returning to the same guest.
 */
#ifndef GH_VCPU_CTX_DEFINED
#define GH_VCPU_CTX_DEFINED
struct gh_vcpu_ctx {
	u64 x[31];
	u64 sp_el0, sp_el1;
	u64 elr, spsr;		/* the guest's resume PC and PSTATE */
	u64 sctlr, ttbr0, ttbr1, tcr, mair, amair, contextidr, vbar;
	u64 cpacr, mdscr, tpidr_el0, tpidr_el1, tpidrro_el0;
	u64 fpcr, fpsr;
	u64 cntp_ctl, cntp_cval;
	u64 cntv_ctl, cntv_cval;	/* the virtual timer the service uses */
	u64 cntkctl_el1;		/* per-core EL1 counter access control */
	u64 elr_el1, spsr_el1;
	/*
	 * The syndrome/address a guest's EL1 exception handler is about to
	 * read.  Hardware writes them on entry to EL1, but a lend may end
	 * before the handler reads them (the service preempts at arbitrary
	 * instructions, including the first of its sync vector), and the
	 * other guest's exceptions overwrite the one register bank.  Without
	 * these the resuming guest decodes its syscall with the other guest's
	 * DABT syndrome and delivers a bogus SIGSEGV at the other guest's
	 * fault address.
	 */
	u64 esr_el1, far_el1, afsr0_el1, afsr1_el1;
	/*
	 * FEAT_S1PIE / FEAT_TCR2.  With permission indirection on (TCR2_EL1),
	 * a PTE's AP field indexes PIR_EL1/PIRE0_EL1 rather than naming the
	 * permission, so these MUST move with the guest -- otherwise the other
	 * guest's indirection table is in force and a writable page looks
	 * read-only.  Zero when the machine lacks the feature.
	 */
	u64 pir_el1, pire0_el1, tcr2_el1, sctlr2_el1;
	/*
	 * Per-guest GICv3 virtual CPU interface: ICH_VMCR (the guest's virtual
	 * PMR/control) and the 16 ICH_LR list registers.  Both guests run under
	 * the same timer with physical IRQs at EL2, so each needs its own set or
	 * one guest would see the other's pending virtual interrupts.
	 */
	u64 ich_vmcr;
	u64 ich_lr[16];		/* live if a guest traps from an EL1 handler */
	u64 vttbr;		/* same tables, but a per-guest VMID */
	u64 pac[10];		/* APIA/APIB, APDA/APDB, APGA */
	/*
	 * Per-core GIC state.  Both guests share one physical GIC, so on a
	 * switch each must see its own CPU interface (ICC_*) and its own
	 * redistributor (GICR: SGIs/PPIs).  Without this a guest resumes with
	 * the other's interrupt enables, priority mask and pending bits -- an
	 * interrupt it never asked for fires straight into its vectors.
	 */
	u64 icc_sre, icc_pmr, icc_bpr1, icc_igrpen0, icc_igrpen1, icc_ctlr;
	u64 icc_ap0r[4], icc_ap1r[4];
	u64 gicr_ctlr, gicr_igroupr0;
	u64 gicr_isen0, gicr_ispend0, gicr_isact0;
	u64 gicr_ipri[8];
	u64 gicr_icfgr[2];
	/*
	 * The distributor (system-wide SPIs).  It is shared, and the service's
	 * Linux resets it at boot -- which otherwise disables XNU's device
	 * interrupts (xHCI/USB, ...).  Carrying it with the resident guest
	 * keeps each guest's SPIs enabled.  256 SPIs covers QEMU's GICv3 on
	 * this shelf; unimplemented words read as zero and ignore writes.
	 */
	u32 gicd_ctlr;
	u32 gicd_igroupr[8];
	u32 gicd_isen[8];
	u32 gicd_ispend[8];
	u32 gicd_isact[8];
	u32 gicd_ipri[64];
	u32 gicd_icfgr[16];
	/* stp/ldp q require 16-byte alignment, and at EL2 with the MMU off
	 * (Device memory) an unaligned access is an alignment fault. */
	u64 v[64] __attribute__((aligned(16)));	/* q0..q31 */
} __attribute__((aligned(16)));
#endif
#define GH_VC_XNU 0
#define GH_VC_SVC 1
extern struct gh_vcpu_ctx gh_vc_svc;
extern struct gh_vcpu_ctx gh_vc_xnu[GH_MAX_CPUS];
extern int gh_vc_cur[GH_MAX_CPUS];
extern struct gh_vcpu_ctx *gh_switch_next[GH_MAX_CPUS];
extern int gh_overcommit;
extern int gh_xnu_booted;
extern int gh_svc_ready;

void gh_sched_init(u64 xnu_entry, u64 xnu_bootargs, u64 xnu_stack);
void gh_sched_start(void) __attribute__((noreturn));
void gh_sched_start_frame(u64 *frame);
void gh_vcpu_switch(u64 *frame);
void gh_vcpu_load(struct gh_vcpu_ctx *c, u64 *frame);
/* Per-core scheduler entry points (see src/sched.c). */
int  gh_sched_guest(void);		/* guest running on this core */
int  gh_sched_service_owner(void);	/* core running the service, or -1 */
u64  gh_gicr_self(void);		/* this core's redistributor frame */
/* The Stevedore HVC: lend this core to the service at a known kernel point.
 * Returns the PC to resume XNU at. */
u64  gh_svc_hvc(u32 imm, u64 elr, u64 *regs);
/* The service parked at its WFI during an HVC lend (the slice is idle). */
void gh_svc_note_park(void);
u64  gh_el2_irq_c(u64 *frame);
u64  gh_el2_fiq_c(u64 *frame);
/* svgic.c - software GIC distributor for the service. */
void gh_svgic_init(const void *dtb, u64 size);
int  gh_svgic_owns(u64 ipa);
int  gh_svgic_mmio(u64 ipa, u32 size, int wr, u64 *val);
void gh_svgic_lend(void);
void gh_svgic_yield(void);
void gh_svgic_yield_ready(void);
int  gh_svgic_owns_intid(u32 intid);
void gh_svgic_configure(u32 intid);
void gh_svgic_route_self(u32 intid);

/* The service's paravirtual interrupt controller (src/pvirq.c). */
void gh_pv_init(void);
int  gh_pv_owns(u64 ipa);
int  gh_pv_mmio(u64 ipa, u32 size, int wr, u64 *val);
int  gh_pv_is_service(u32 intid);
void gh_pv_phys_enable(u32 intid, int on);
void gh_pv_post(u32 intid);
void gh_pv_silence(u32 intid);
void gh_pv_lend_enter(void);
void gh_svc_gic_open(void);
/* GICv2 CPU-interface control value for the current security view: a
 * Non-secure view (Security Extensions active) only exposes EnableGrp1 at
 * bit 0; without them EnableGrp0|EnableGrp1|AckCtl is used. */
u32  gh_gicv2_gicc_ctlr(void);
void gh_pv_lend_leave(void);
void gh_pv_forget_config(void);
void gh_sched_inject_pending(void);
int  gh_handover_to_xnu(void);
extern int gh_idle_lend;
/* Has the service finished booting?  True once it has run long enough that a
 * WFI means "idle" rather than "mid-boot".  (Slice B replaces this with the
 * mailbox handshake.) */
int gh_sched_service_booted(void);

/* fdt.c - overwrite a top-level node's property in a flattened device tree. */
int gh_fdt_setprop(u8 *dt, const char *node_name, const char *prop,
    const void *val, u32 len);
/* Same, but node_path may be a slash-separated path ("chosen/framebuffer@0"). */
int gh_fdt_setprop_path(u8 *dt, const char *node_path, const char *prop,
    const void *val, u32 len);

/* el2.S - full D/I-cache clean+invalidate and TLB purge (overcommit handover). */
void gh_cache_cold_reset(void);

/* lib.c - clean a range to the point of coherency.  The service core starts
 * with its caches off and reads gh_svc_* straight from DRAM, so the boot CPU
 * must not leave them dirty. */
void gh_flush_range(u64 base, u64 len);

/* lantern.c */
/* The device windows, interrupt ids and GIC distributor address.  Gatehouse
 * takes them from the ADT when it describes Lantern and falls back to the
 * bring-up machine otherwise, so stage 2 and interrupt delivery follow the
 * machine description instead of a second set of constants. */
void gh_lantern_set_window(u32 which, u64 phys, u64 size);
u64  gh_lantern_window_base(u32 which);
u64  gh_lantern_window_size(u32 which);
void gh_lantern_set_irq(u32 which, u32 id);
u32  gh_lantern_irq(u32 which);
void gh_lantern_set_gicd(u64 phys);
u64  gh_gicd_base(void);
int  gh_lantern_owns(u64 ipa);
int  gh_lantern_configure_adt(const u8 *dt, u64 size);
#define GH_LANTERN_GFX          0u
#define GH_LANTERN_IOSFC        1u

/* pc is the guest's ELR_EL2 for the trapped access, kept for the trace so a
 * register access can be traced back to the kernel function that made it. */
u64  gh_lantern_mmio_read(u64 ipa, u32 size, u64 pc);
void gh_lantern_mmio_write(u64 ipa, u32 size, u64 value, u64 pc);
int gh_lantern_mailbox_init(u64 phys);
int gh_lantern_host_ready(void);
/* Set by a Lantern MMIO access that needs the co-located service to run
 * before it can complete; the trap handler then lends this core to the
 * service and re-executes the access (the doorbell).  Per core: each core
 * retries its own access, and the service lock decides which core runs the
 * service. */
extern int gh_lantern_need_yield[GH_MAX_CPUS];
/* The CPU's masked MPIDR_EL1 (AFF1:AFF0), the same value the ADT publishes as
 * /cpus/cpuN/reg. */
static inline u32 gh_core_mpidr_self(void)
{
	u64 mpidr;

	__asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
	return (u32)(mpidr & 0xffffu);
}
/* Linear CPU index for this core.  Uses the topology table, so clustered
 * MPIDRs such as 0x100 (cluster 1, core 0) map to their own slot instead of
 * colliding with cluster 0 core 0. */
static inline unsigned gh_core_index(void)
{
	return gh_core_index_of_mpidr(gh_core_mpidr_self());
}
void gh_lantern_deliver_irqs(void);

/*
 * xART host state.  The SEP/EAN is absent, so AppleVirtualPlatformXART cannot
 * reach a real EAN.  Gatehouse services its EAN entry points (ean/eanGetSize/
 * eanRead/eanWrite) by hypercall and copies to/from this reserved window; the
 * co-located lantern-service (lantern-host on QEMU) mirrors the window to
 * durable storage.  Layout, shared with the lantern-host scanner:
 *   0x00 magic, 0x08 dirty, 0x10 len[0], 0x18 len[1], 0x20 data[0], data[1].
 */
#define GH_XART_MAGIC       0x3130545354524158ull  /* "XARTST01" */
#define GH_XART_HDR         0x20u
#define GH_XART_PART_MAX    0x23000u
#define GH_XART_STATE_SIZE  0x48000ull
#define GH_XART_HVC         0x4f00u
/*
 * The service's scheduling entry point (HVC immediate).  The Stevedore kext's
 * kernel thread calls it to lend its core to the lantern-service; Gatehouse
 * switches at this known point and returns when the service parks, its slice
 * ends, or an XNU interrupt is pending.  x0 in: reserved.  x0 out: 0 nothing
 * ran, 1 ran (work may remain), bit 1 also set when the service parked.
 */
#define GH_SVC_HVC          0x5e00u
void gh_xart_state_init(u64 pa);

/* macho.c */
#define GH_MAX_SEGS 32
typedef struct {
	u64 vmaddr;
	u64 vmsize;
	u64 fileoff;
	u64 filesize;
	u32 maxprot;
	u32 initprot;
	char segname[17];
	char first_sect[17];
	int is_zerofill;   /* first section is __bss-like (filesize == 0) */
} gh_segment;

typedef struct {
	u64 entry;         /* entry point virtual address */
	u64 link_base;     /* vmaddr of the segment containing the mach header */
	u64 text_size;     /* total span covered by segments */
	u32 nsegs;
	u32 cputype;
	u32 cpusubtype;
	u32 filetype;
	u32 flags;
	/*
	 * MH_FILESET (a kernel collection) is loaded differently from an
	 * ordinary kernel: the file is a flat 1:1 image of the VA window, its
	 * chained fixups are applied by XNU itself (arm_slide_rebase_and_sign_
	 * image -> kernel_collection_slide), and the entry point lives in the
	 * *collection's* LC_UNIXTHREAD, not in the kernel slice's.
	 */
	u32 is_fileset;
	u32 nfileset;            /* LC_FILESET_ENTRY count (0 if not a fileset) */
	u64 kslice_vmaddr;       /* com.apple.kernel slice vmaddr (0 if absent)  */
	u64 kslice_fileoff;      /* com.apple.kernel slice file offset in image  */
	gh_segment segs[GH_MAX_SEGS];
	const u8 *file;
	u64 filesize;
} gh_macho;

int gh_macho_parse(gh_macho *m, const u8 *base, u64 size);
/* Exact symbol lookup in the collection's per-slice LC_SYMTAB tables.
 * Returns 0 when found, -1 when absent, -2 when the name is ambiguous. */
int gh_macho_lookup_symbol(const gh_macho *m, const char *name, u64 *out);
/* Copy a parsed Mach-O into memory at `phys_dest` (identity/V=P image). */
int gh_macho_load_flat(const gh_macho *m, u64 phys_dest, u64 *out_top);

/*
 * kext.c - Gatehouse-time kext injection (OpenCore's model).  A kext built
 * against the kernel's KPIs is appended to the in-memory kernel collection:
 * its load commands are slid, its chained rebases are re-encoded into the
 * collection's fixup format, a __MOSCOW101 segment covers it and a
 * __PRELINK_INFO entry makes XNU load it as a kernel external component.
 *
 * gh_kext_total() returns the extra bytes the image needs (0 on any parse
 * failure).  gh_kext_inject() edits a buffer that already holds the original
 * collection at offset 0 with room for that many more bytes, updates the
 * image geometry in `m`, and returns 0 on success.
 */
struct gh_kext_input {
	const u8 *data;
	u64 size;
};
u64 gh_kext_total(const struct gh_kext_input *kexts, u32 n);
int gh_kext_inject(gh_macho *m, u8 *img, const struct gh_kext_input *kexts,
    u32 n);

/*
 * The auxiliary kernel collection.  The Boot KC's header page is full, so
 * injected kexts go into a second, in-memory collection the booter publishes
 * in /chosen/memory-map ("AuxKC" / "AuxKC-mach_header").  gh_auxkc_size()
 * reports the bytes one needs for these kexts; gh_auxkc_build() fills a
 * buffer of that size with the collection, mapped at va_base.  bootkc_uuid is
 * the Boot KC's LC_UUID, which the collection must name to be accepted.
 */
u64 gh_auxkc_size(const struct gh_kext_input *kexts, u32 n);
int gh_auxkc_build(u8 *buf, u64 buf_size, const struct gh_kext_input *kexts,
    u32 n, u32 cputype, u32 cpusubtype, u64 va_base,
    const u8 bootkc_uuid[16]);
int gh_kc_uuid(const gh_macho *m, u8 out[16]);

/*
 * fixups.c - load completion.  Resolves the LC_DYLD_CHAINED_FIXUPS the image
 * declares, i.e. the relocation step iBoot/dyld would perform, so the kernel
 * sees real pointers.  Returns the number of slots rewritten (0 if the image
 * carries no chains, as a kernel collection would not).
 */
int gh_apply_fixups(const gh_macho *m, u8 *img);

/*
 * patch.c - load-time fixups, applied to the flattened image in memory.
 * `m` is the parsed image: the patches decode pc-relative operands to find
 * the code they edit, which needs the segment table to turn a file offset
 * into the address the instruction will run at.
 */
int gh_patch_kernel(u8 *img, u64 span, const gh_macho *m, u32 intx_lines);

/*
 * Point XNU's PID 1 at another program (Linux's init=, for bring-up).  The
 * path must be absolute and no longer than the shipped one; a machine with a
 * complete root volume runs it as-is, one without gets a shell.
 */
int gh_patch_init_program(u8 *img, u64 span, const gh_macho *m,
    const char *path);

/*
 * Choose PID 1's single argument.  XNU ships "-s"; a rescue shell wants a
 * path there instead, so that the shell opens the console itself.  The string
 * is written to `arg_off`, an image-relative offset in the loaded window
 * (outside the image, inside `win`), because the image has no suitable
 * NUL-terminated one of its own.  Only meaningful when the command line sets
 * RB_SINGLE ("-s").
 */
int gh_patch_init_argument(u8 *img, u64 span, u64 win, const gh_macho *m,
    const char *arg, u64 arg_off);

/* bootargs.c */
/*
 * The firmware framebuffer Gatehouse publishes to XNU in boot_args.Video.
 * `base` is 0 when there is no usable Graphics Output Protocol mode, in which
 * case the kernel keeps its no-boot-graphics behaviour.
 */
struct gh_video {
	u64 base;       /* physical framebuffer address */
	u64 row_bytes;  /* bytes per scan line */
	u64 width;      /* pixels */
	u64 height;     /* pixels */
	u64 depth;      /* bits per pixel */
	u32 pixel_format; /* EFI_GRAPHICS_PIXEL_FORMAT */
};

/* gh_logo.c - the HackintARM mark, white on black, centred on a 32-bit GOP. */
void gh_logo_draw(const struct gh_video *v);

/* picker.c - graphical boot picker, EFI chainloader and boot-args editor. */
#include "picker.h"

/* audio.c - startup sound playback (WAV/MP3, HDA and I2S/TDM). */
struct gh_config;
int gh_audio_play_startup(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    const struct gh_config *cfg, u64 max_seconds);

int gh_bootargs_build(void *dst, u64 virt_base, u64 phys_base, u64 mem_size,
    u64 mem_size_actual, u64 top_of_kernel_data, u64 dt_phys, u32 dt_len,
    const char *cmdline, const struct gh_video *video);

/*
 * adt.c - edit the device tree in memory.  iBoot fills /chosen/memory-map in
 * as it loads each boot object, so a loader has to be able to append
 * properties to a node; `size` is the tree's length in and out and `cap`
 * bounds the buffer it lives in.
 */
int gh_adt_add_property(u8 *dt, u64 cap, const char *path, const char *name,
    const void *value, u32 len, u64 *size);

/* Replace an existing property's value in place, or add it when absent.  The
 * length must match the existing property: an in-place edit does not move the
 * tree, so nothing that already points into it goes stale. */
int gh_adt_set_property(u8 *dt, u64 cap, const char *path, const char *name,
    const void *value, u32 len, u64 *size);

/* Read a property's value and length.  The pointer is into `dt`. */
int gh_adt_get_property(const u8 *dt, u64 size, const char *path,
    const char *name, const u8 **value, u32 *len);

/* How many children the node at `path` has, or -1 on a path/tree error.  Used
 * to derive `cpus=N` from the tree's own /cpus count. */
int gh_adt_count_children(const u8 *dt, u64 size, const char *path);

/* jump.S */
void gh_jump_to_kernel(u64 entry, u64 bootargs_pa, u64 stack_top,
    u64 clean_base, u64 clean_len) __attribute__((noreturn));

#endif /* GATEHOUSE_GH_H */
