# Two EL1 guests under Gatehouse/Trestle

The lantern-service runs **beside XNU, not on a separate machine**. On real
hardware Trestle (EL2) hosts XNU and the mini-Linux service as two EL1 guests
time-shared on the SoC. For QEMU to be *hardware-adjacent* it is the same
shape: **one QEMU VM, Gatehouse at EL2, both guests at EL1** — not two host VMs
and not a host process.

## Status: implemented and verified

`boot_lantern.sh` boots this shape by default (`SVC=1`, `OCC=1`, `HOST=0`):

* the co-located service owns the Lantern mailbox and drives the PVG itself;
  no `lantern-host` process runs;
* it time-shares XNU's core under the overcommit scheduler, with **no pinned
  or dedicated core and no extra vCPU**;
* the service's KMS scanout carries the guest's presents, and USB HID input
  reaches the guest;
* switching happens only at chosen points — no asynchronous CNTHP preemption
  of XNU.

The service's own kernel, initramfs and device tree are built from `service/`
and `machines/`; its architecture and runtime budgets are in
[`lantern-service.md`](lantern-service.md).

## How the two guests are placed

With `service=1`, Gatehouse's `load_service()`:

* loads the service's Linux `Image`, initramfs and device tree into a 1 GiB
  RAM window placed as high as free memory allows below the GPU carveout, and
  trims XNU's `/chosen/dram-size` and `boot_args.memSize` to end where that
  window begins;
* shares the existing stage-2 tables with the service: the identity map, all
  DRAM Normal and everything else Device. The service's RAM window is inside
  DRAM, so it needs no separate stage-2;
* publishes the service's RAM base/size and the Lantern mailbox address in
  the service's `/chosen` (`lantern,ram-base`, `lantern,ram-size`,
  `lantern,mailbox`) so `/init` maps them through `/dev/mem`;
* boots the service **first**, alone on the boot core, so its long Linux and
  userspace bring-up never stalls XNU. Once the service reaches its `/init`
  idle loop, Gatehouse purges caches, restores the console, and hands the core
  to XNU.

With `overcommit=1` the service is not a physical core at all: its device tree
names `cpu@0`, QEMU needs no extra vCPU, and the scheduler multiplexes its
single vCPU onto XNU's cores. `overcommit=0` is the earlier dedicated-core
bring-up path (the service gets an extra PSCI-started core); it stays
available for diagnosis but is not the default.

## Cooperative scheduler

`gatehouse/src/sched.c` holds one context per XNU core (`gh_vc_xnu[]`) and one
context for the uniprocessor service (`gh_vc_svc`). A switch saves and restores
the whole EL1 state — GPRs, SP_EL0/SP_EL1, PC/PSTATE, MMU controls
(`SCTLR/TTBR0/TTBR1/TCR/MAIR/AMAIR/CONTEXTIDR/VBAR`), CPACR/MDSCR, thread
pointers, FP/SIMD, PAC keys, the physical timer, FEAT_S1PIE/FEAT_TCR2 state
and stage-2 `VTTBR` — and gives each guest its own VMID so TLB entries never
alias. Only one core may run the service context at a time (a per-scheduler
service lock); other cores keep running XNU.

The service yields the core at its `WFI`; Gatehouse traps that WFI
(`HCR_EL2.TWI`) and switches back to XNU. The service gets the core at three
chosen points:

1. **Lantern doorbell.** A trapped Lantern MMIO access (or a pending PVG
   interrupt) lends the core to the service; it consumes the mailbox request
   and raises completion through the paravirtual interrupt controller. An
   inactive service that parks at its WFI hands the core straight back.
2. **Idle-time borrowing.** When XNU reaches its own idle WFI, a core lends
   itself to the service at most once per millisecond, giving the service's
   asynchronous reims worker threads time to make progress.
3. **Stevedore HVC.** `kexts/Stevedore` runs a kernel thread calling
   `GH_SVC_HVC` (`0x5e00`). At that known point Gatehouse lends the calling
   thread's core to the service for a bounded slice. The thread resumes just
   after the HVC and learns whether a slice ran and whether the service
   parked, so it sleeps rather than spinning.

A service slice ends when the service parks, a pending XNU interrupt arrives,
or the service-only CNTHP timer expires (`svc-quantum`, default 2 ms,
`gatehouse/config.txt`). The timer is armed only while the service runs. Every
switch therefore happens at an HVC, a WFI, a doorbell/doorbell return or the
service's own timer — never mid-instruction in XNU, so a lock holder is not
frozen while other cores spin. An idle service costs nothing.

## Interrupts and devices

The two guests share one physical GIC but keep separate state:

* **XNU** keeps the physical CPU interface (`ICC_*`) and its device SPIs.
* **The service** has no Linux GIC driver. Gatehouse's paravirtual interrupt
  controller (`gatehouse/src/pvirq.c`) owns its CPU-interface and software
  distributor windows; physical interrupts for the service are acknowledged at
  EL2 and injected through `HCR_EL2.VI`.

The device split is disjoint, with no PCI multiplexer:

* **XNU** sees virtio-blk (root), virtio-net, USB HID input and the Lantern PVG
  windows.
* **Service:** QEMU's `virtio-gpu` on the `virtio-mmio` bus, plus a raw
  `virtio-blk` device carrying the durable xART seed. Its device tree is
  narrowed so it has **no PCIe host bridge**, keeping it off XNU's PCI bus.
  QEMU's virtio-mmio defaults to the legacy transport, which this kernel
  rejects, so the harness passes `-global virtio-mmio.force-legacy=false`.

Per-core GIC state (redistributor SGIs/PPIs, priority and enable state) and
the service's virtual interface (`ICH_VMCR`/list registers) move with the
guest context. The dedicated service path additionally carries the software
distributor state.

## Memory, mailbox and xART persistence

The service gets its own 1 GiB RAM window (`GH_SVC_SIZE`) at the top of DRAM
below the GPU carveout; XNU's `boot_args.memSize` and `/chosen` memory stop
before it. Gatehouse's Lantern mailbox page lives in XNU's reserved boot-data
window and is published to the service by physical address so `/init` maps it
through `/dev/mem`.

The service maps guest RAM from physical 0 (`physical_address=0`) and reims
operates on that mapping of its managed window. The guest's xART keystore
seed is a reserved window inside guest RAM stamped by Gatehouse; the service
mirrors it to a durable raw disk (`/dev/vda`, the harness's `xart.img`) so a
reboot does not lose the seed. It is not stored on tmpfs.

## Build and boot

```sh
./lantern/build-reims-aarch64.sh          # reims-vgpu fork for the service
make -C service kernel && make -C service
make -C gatehouse                         # Lantern is built in by default
```

Then boot the staged ESP with the defaults (four vCPUs total):

```sh
ROOTIMG=/path/to/combined.img ROOTFMT=raw ./boot_lantern.sh
```

Useful overrides: `SVC=0` for the XNU-only boot and `OCC=0` for the dedicated
core bring-up path. `HOST=1` still starts the old standalone `lantern-host`
process for diagnostics, but that path is legacy and not built by `buildnrun`;
the co-located service is the supported path. `CONFIG=` installs a per-boot
`config.txt`; see [`config.md`](config.md) for `service`, `overcommit` and
`svc-quantum`.

## Files

| File | Role |
|---|---|
| `gatehouse/src/main.c` | `load_service()`: RAM window, Image/initramfs/DTB load, in-place DTB patch, XNU memory trim, mailbox/xART placement |
| `gatehouse/src/el2.S` | `gh_service_park` EL2 world, `HCRX_EL2` setup, trap entry/exit |
| `gatehouse/src/sched.c` | vCPU contexts, cooperative overcommit scheduler, HVC lend, service slice timer |
| `gatehouse/src/svgic.c`, `gatehouse/src/pvirq.c` | software distributor and paravirtual interrupt controller for the service |
| `gatehouse/src/jump.S`, `gatehouse/src/stage2.c` | handover entry and shared stage-2 tables |
| `gatehouse/dt/build_service_dtb.py` | narrows QEMU's machine tree to the service's view |
| `kexts/Stevedore/` | XNU kernel thread that requests service slices via `GH_SVC_HVC` |
| `service/`, `machines/` | service Linux kernel config, `/init` and initramfs |
| `boot_lantern.sh`, `bnr/run.bnr` | harness defaults (`SVC=1 OCC=1 HOST=0 INPUT=usb`) and QEMU launch; `HOST=1` is legacy |
| `service/scale.c`, `service/init.c` | KMS sink, mode changes, scaling and letterboxing |
