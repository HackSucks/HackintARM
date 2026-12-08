# Two EL1 guests under Gatehouse/Trestle

The lantern-service runs **beside XNU, not on a separate machine**.  On real
hardware Trestle (EL2) hosts XNU and the mini-Linux service as two EL1 guests,
time-shared on the SoC.  For QEMU to be *hardware-adjacent* it must be the same
shape: **one QEMU VM, Gatehouse at EL2, both guests at EL1** — not two host VMs
and not a host process.  This page is the implementation plan for that (2.a).

Everything below is the last real backend piece; after it, a new machine is a
handful of files (see `baremetal.md`), not a new backend.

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

| File | Change |
|---|---|
| `gatehouse/src/el2.S` | per-guest vCPU context and the scheduler switch; secondaries enter the scheduler, not directly XNU |
| `gatehouse/src/jump.S` | first vCPU of each guest; boot both, not just XNU |
| `gatehouse/src/stage2.c` | per-guest stage-2 tables (`VTTBR_EL2` per guest), the shared XNU-RAM alias, per-guest device windows |
| `gatehouse/src/main.c` | reserve the service RAM window; load the service Image+initramfs; build its DTB |
| `gatehouse/src/lantern.c` | unchanged shape; the mailbox now connects two guests |
| `service/` | the consumer loop attaches to the mailbox + shared RAM (step 1 already created the reims device, headless display, frame target and KMS sink) |

## Verification order

1. **Slice A** — the service boots as a second EL1 guest, its KMS scanout
   appears on QEMU `-display sdl`; the scheduler runs XNU and the service
   without pinning.
2. **Slice B** — XNU and the service co-resident; XNU's PVG drives reims over
   the mailbox; the service blits XNU's frames to KMS; input (QEMU
   virtio-input → XNU) and the completion IRQ work.  That is "QEMU is done".