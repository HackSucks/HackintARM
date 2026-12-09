# Two EL1 guests under Gatehouse/Trestle

The lantern-service runs **beside XNU, not on a separate machine**.  On real
hardware Trestle (EL2) hosts XNU and the mini-Linux service as two EL1 guests,
time-shared on the SoC.  For QEMU to be *hardware-adjacent* it must be the same
shape: **one QEMU VM, Gatehouse at EL2, both guests at EL1** — not two host VMs
and not a host process.  This page is the implementation plan for that (2.a).

Everything below is the last real backend piece; after it, a new machine is a
handful of files (see `baremetal.md`), not a new backend.

## Status: Slice A implemented and verified

With the service enabled (`service=1`; `boot_lantern.sh`'s `SVC=1` installs the
service files and turns it on), Gatehouse:

  * loads the service's Linux `Image`, initramfs and device tree into a 1 GiB
    window at the top of DRAM below the GPU carveout, and trims XNU's
    `dram-size`/`boot_args.memSize` to end where that window begins
    (`main.c: load_service`);
  * starts the service's core through the platform's PSCI into
    `gh_service_park` (`el2.S`), which installs the EL2 world and erets into
    Linux with x0 = the device tree;
  * **shares the existing stage-2 tables** with the service -- same identity
    map, all DRAM Normal, everything else Device, the Lantern/AES windows
    absent -- so nothing about XNU's map changes.  (The service's RAM window is
    inside DRAM, so it is already Normal.)

The service then owns KMS scanout on QEMU's virtio-gpu; `/init` paints its test
pattern and it appears on the QEMU display (`docs/service-two-guest.png`), while
XNU boots on its own cores and drives the Lantern PVG.  That is one QEMU VM,
Gatehouse at EL2, two EL1 guests -- the hardware shape.

Shelf-only pieces, none of which a real machine needs:

  * **The display is virtio-mmio, not PCI.**  QEMU's virtio-gpu is attached on
    the virtio-mmio bus (the 32 `virtio_mmio@a000000..` nodes QEMU's own device
    tree describes), and the service's device tree is narrowed so it has *no*
    PCIe host bridge.  That keeps the service off XNU's PCI bus entirely: the
    bus's devices live in the 64-bit MMIO window at 512 GiB (outside the 39-bit
    stage-2 the guests share), and a host that enumerated it would reassign the
    BARs of XNU's virtio devices.  QEMU's virtio-mmio also defaults to the
    *legacy* transport, which a kernel without `CONFIG_VIRTIO_MMIO_LEGACY`
    silently rejects, so the harness forces the modern transport
    (`-global virtio-mmio.force-legacy=false`).
  * **FEAT_S1PIE and FEAT_TCR2.**  QEMU's `-cpu max` advertises ARMv9 features
    (permission indirection, `TCR2_EL1`, ...) that the real Cortex-A76/A55
    targets lack, and that a hypervisor must opt into.  `gh_service_park` sets
    the `HCRX_EL2` enable bits (guarded by `ID_AA64MMFR1_EL1.HCX`), and
    `gh_el2_trap_c` performs the `PIRE0_EL1`/`PIR_EL1` accesses QEMU still
    traps, so the guest configures its own page permissions exactly as it would
    on the shelf CPU.
  * **A dedicated service core (default), and the overcommit scheduler (WIP).**
    By default the service runs on a core of its own (`gh_svc_core =
    gh_secondary_count`), started through PSCI like XNU's secondaries.

## Overcommit scheduler (WIP, `overcommit=1`)

The default above is the "pinning" the design rejects; the fix is a real vCPU
scheduler.  Gatehouse now has one (`gatehouse/src/sched.c`), enabled by
`overcommit=1` (harness `OCC=1`, which also drops the extra vCPU and builds the
service tree for `cpu@0`):

  * **A full EL1 context switch** -- GPRs, SP_EL0/SP_EL1, PC/PSTATE, the MMU
    controls, CPACR/MDSCR, thread pointers, FP/SIMD (q0..q31), the physical
    timer, PAC keys and VTTBR -- so XNU and the service each keep their own
    world while sharing core 0.  Switching happens at trap return, never
    mid-EL2-handler.
  * **Boot the service first**, alone, so its long boot cannot stall XNU; then
    hand core 0 to XNU (which then keeps it).
  * **Round-trips** from XNU's idle WFIs to the service and back.

Status.  The context switch now carries the full per-guest state, including
the pieces that were silently missing:

  * **FEAT_S1PIE / FEAT_TCR2** (`PIRE0_EL1`, `PIR_EL1`, `TCR2_EL1`,
    `SCTLR2_EL1`).  With permission indirection on, a PTE's AP field *indexes*
    `PIR_EL1` rather than naming the permission.  Leaving the service's
    indirection table in force made a writable XNU kernel-stack page look
    read-only, so XNU took a permission fault saving an exception frame (the
    "sync exception on a read-only stack page" halt).  Preserving these
    registers removed that halt.
  * **The shared GIC** per guest: CPU interface (ICC_*), this core's
    redistributor (GICR) and the distributor (GICD), plus the timer.

The scheduler is a bounded quantum: while the service runs, physical IRQs are
routed to EL2 (`HCR_EL2.IMO=1`) and the EL2 physical timer (CNTHP, PPI 26 on
QEMU) ends the slice.  The service's own interrupts are moved into the GICv3
**virtual CPU interface** (`ICH_HCR_EL2.En=1` + `ICH_LR<n>` list registers,
with `HW=1` so the guest's EOI deactivates the physical interrupt) -- needed
because `HCR_EL2.VI` alone re-fires a level-triggered interrupt that a masked
guest cannot take.  XNU's SGIs (IPIs to core 0) hand the core straight back to
XNU with the SGI left pending, which its SMP rendezvous needs.

Remaining blocker: XNU does not finish its boot with core 0 time-shared.  It
stalls at `dlil_init: Waiting for all the create dlil kernel threads to get
scheduled at least once` -- a system rendezvous that, in a plain boot,
completes on the next line.  With core 0 shared it never does, so the service
gets only a sliver and never boots.  The default dedicated-core path is
unaffected; `overcommit=1` stays opt-in until this is resolved.

## Device split (no PCI multiplexer)

The two guests see the same PCI bus but drive disjoint device sets:

- **XNU**: virtio-blk (root), virtio-net, virtio-input, and the Apple PVG via
  Lantern (MMIO/FIFO emulated by Gatehouse).
- **Service**: **virtio-gpu** — its Linux DRM driver owns it, KMS scans out to
  QEMU's `-display sdl` (SDL, not GTK: GTK has input problems on the dev host).

XNU has **no virtio-gpu driver**, so it enumerates the device and leaves it
alone; the service's driver is the only user.  No hiding is needed.  Gatehouse
only has to route **virtio-gpu's SPI to the service's guest** (XNU never
enables it), and every other IRQ to XNU.

## Memory

- XNU keeps its guest RAM window (`main.c`: `img`..`top_off`, boot_args
  physBase/virtBase) — unchanged.
- The service gets its **own** RAM window for its kernel, initramfs and
  userspace.
- A **shared alias** maps XNU's RAM into the service's stage-2 (identity, same
  PAs).  The service's reims `memory_map` points at it, so reims reads the
  PVG buffers; and the **Lantern mailbox** page (placed by Gatehouse in XNU's
  reserved boot window today) rides in the same alias.
- The service's device tree describes: its own RAM, virtio-gpu, and the shared
  XNU-RAM region (a `reserved-memory`/shared node the service maps).

## Scheduler (the core, and the reason it is EL2 work)

Today each physical CPU runs one XNU vCPU with no multiplexing: secondaries
park at `gh_secondary_park` (`el2.S`), install the shared stage-2
(`gh_s2_vttbr`) and `eret` once into XNU.  The new model:

- Each physical CPU holds a **current guest context** and can switch between
  the two guests at EL2 (save/restore the guest's `ELR_EL2`/`SPSR_EL2`, stage-2
  `VTTBR_EL2`, and the callee-saved GPRs it needs).
- The **service vCPU is runnable only on a doorbell** (a mailbox write).  It
  sleeps in **`WFI`** (`HCR_EL2.TWI` traps, as now); on that trap the scheduler
  runs XNU.  A doorbell makes the service runnable and it preempts XNU at the
  next scheduler boundary.
- **No core is pinned.**  The service is an extra vCPU overcommitted onto a
  physical core; XNU owns the core whenever the service is not runnable.  Cap
  each service slice (`docs/lantern-service.md`) so an XNU spinlock holder is
  not starved; measure against XNU's preemption/spinlock watchdogs.

## Doorbell + IRQ (reuse the existing plumbing)

Gatehouse already polls the mailbox `irq_pending` on the guest's WFI trap
(`gh_el2_trap_c`, `gh_lantern_deliver_irqs`).  That model carries over with the
service on the other side of the same shared page:

- XNU's PVG driver writes a request to the mailbox and, for a frame submit,
  makes the service vCPU runnable.
- The service's consumer loop (`rvg_device_mmio_read/write` → reims → frame
  target → the KMS sink already in `service/init.c`) answers and raises the
  completion IRQ by setting `mailbox->irq_pending`; Gatehouse delivers it to
  XNU exactly as today (`lantern.c`).

## Service boot

Gatehouse loads the service as a Linux **`Image` + initramfs** with its own DTB
(the Linux boot protocol), a second loader path distinct from XNU's Apple ADT.
The DTB names the service's RAM, its `virtio-gpu`, the console, and the shared
XNU-RAM region.  The service is dynamic (`/init` needs `dlopen`, see
`lantern-service.md`); the musl loader and the target's Vulkan ICD are packed
into its initramfs.

## Files

| File | Change (as built) |
|---|---|
| `gatehouse/src/main.c` | `load_service()`: window, Image/initramfs/DTB load, in-place DTB patch, XNU memory trim, `gh_svc_*` globals; `service=` config key |
| `gatehouse/src/el2.S` | `gh_service_park`: the service core's EL2 world + `HCRX_EL2` + eret into Linux |
| `gatehouse/src/lib.c` | `gh_service_bringup()` (PSCI), `gh_flush_range()`, the S1PIE system-register trap |
| `gatehouse/src/jump.S` | flush the service window; start the service core at the handover |
| `gatehouse/src/fdt.c` | overwrite a property of a named top-level node in the service's FDT |
| `gatehouse/dt/build_service_dtb.py` | narrow QEMU's machine tree to the service's view |
| `boot_lantern.sh` | `SVC=1`: install the service files, generate the DTB, add the vCPU + virtio-mmio GPU, `service=1` |
| `tools/bnr/assemble.sh` | 512 MiB ESP (room for the service kernel+initramfs) |
| `service/` | still the same `/init`; the mailbox consumer attaches in Slice B |

Still to come: per-guest stage-2 tables, the shared-XNU-RAM alias, the
overcommit scheduler, and the mailbox consumer (Slice B).  `stage2.c` and
`lantern.c` are unchanged so far -- the service shares XNU's map.

## Verification order

1. **Slice A** — the service boots as a second EL1 guest, its KMS scanout
   appears on QEMU `-display sdl`; the scheduler runs XNU and the service
   without pinning.
2. **Slice B** — XNU and the service co-resident; XNU's PVG drives reims over
   the mailbox; the service blits XNU's frames to KMS; input (QEMU
   virtio-input → XNU) and the completion IRQ work.  That is "QEMU is done".