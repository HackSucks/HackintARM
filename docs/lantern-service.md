# lantern-service: the mini Linux GPU guest

This is a separate subproject from the XNU bring-up. Linux is not ours; the
part we design is **this use of it**: a firmware-class service that owns the
GPU and scanout for Lantern while XNU keeps the whole SoC.

The SoC-side reasons (16K granule or 4K shadow, PAC, GIC, ADT) are in
[`baremetal.md`](baremetal.md). This page records the service's own decisions.

## Shape

- **Linux 6.18 LTS, musl, Mesa, reims-vgpu.** A second EL1 guest under Trestle,
  not a host OS and not an LDCL in XNU.
- **One vCPU, time-shared, never pinned.** The Linux vCPU is an extra vCPU
  multiplexed onto a physical core, the same overcommit model KVM and Xen use.
  XNU gets the core whenever the Linux vCPU is not runnable. It sleeps in
  `WFI`; XNU's doorbell write (shared page → Trestle `eventfd`) makes it
  runnable, and Trestle runs it at high priority only while runnable. On a
  4-core target XNU keeps all four cores; idle cost must be indistinguishable
  from an unused core. No core is pinned on any target, including
  heterogeneous SoCs.
- **One binary as `/init`.** No init system or shell. It is dynamic, not
  static: a Vulkan ICD (the loader and the target's driver) is `dlopen`ed at
  run time, which a static musl binary cannot do. The musl loader and the ICD
  live in the initramfs; the "no dynamic loader" rule gave way to the Vulkan
  requirement.
- **One DRM driver and one display path.** Only the target's GPU driver, with
  framebuffer emulation off.
- **One Vulkan ICD.** Only the target driver (PanVK, Turnip, or V3DV); no
  llvmpipe, lavapipe, zink, or other drivers.
- **Transport is the existing Lantern shared-memory mailbox and IRQ/doorbell.**
  Scanout goes to the physical panel through KMS, replacing the Wayland/SDL
  window used on QEMU.
- **Not an init system, not a desktop, not a general-purpose Linux.** No
  networking, block layer, sound, USB, or PCI unless a target's display path
  needs one of them.

## Trestle contract (new EL2 work)

The service is an extra vCPU time-multiplexed onto a physical core, so XNU owns
the core whenever the Linux vCPU is not runnable. That needs work below the
guest, not just a kernel config:

1. **Blocking WFI.** `HCR_EL2.TWI` must be set and the exit must **schedule the
   vCPU out**, not return to the guest's idle loop. KVM measures ~6 µs wake
   latency with the trap versus ~2 µs without; timer delays add ~2 µs. A few
   microseconds is fine for a doorbell-driven GPU service. (KVM clears the trap
   when only one task is runnable; we can adopt that later if idle wakeups
   matter.)
2. **A tiny vCPU scheduler.** It maps N vCPUs onto P cores, switches to the
   Linux vCPU at a doorbell trap, and runs it only while it is runnable. Here
   it is Gatehouse's overcommit mode: the service is one guest (only one core
   runs it at a time), and a core is lent to it at a Lantern doorbell, an idle
   WFI, or a `GH_SVC_HVC` from the `Stevedore` kext (below), and taken back
   the moment the service parks, its slice timer expires, or an XNU interrupt
   arrives.
3. **Stolen-time discipline.** XNU cannot see stolen time; a core just freezes
   briefly. If the Linux vCPU preempts XNU while it holds a spinlock, the other
   cores spin waiting. Cap each Linux slice tightly, prefer an idle core, and
   measure the worst case against XNU's spinlock and preemption watchdogs.
4. **No pinning, on any target.** Heterogeneous SoCs use the same model. The
   scheduler may prefer a big core for latency, but it never reserves one.

A busy XNU never idles, so the WFI and doorbell lends are not enough on their
own: the service drives its own share instead. `kexts/Stevedore` is a kernel
thread that loops on `GH_SVC_HVC`; Gatehouse lends that thread's core to the
service for a bounded CNTHP slice and returns when the service parks, the slice
ends, or an XNU interrupt is pending. Every save and restore happens at the HVC,
a point XNU chose, so no live PIR/TCR2 state or held lock is frozen
mid-instruction and a lock holder is never suspended while the other cores spin;
an idle service costs nothing. The HVC's `x0` tells the thread whether a slice
ran and whether the service parked, so it sleeps instead of spinning.

The service itself has a development shelf that needs no real hardware:
`service/` boots a mini Linux on QEMU `virt` (target `machines/qemu-virt`) whose
musl `/init` owns KMS scanout through virtio-gpu, with no Lantern host
and no Apple guest. See `service/README.md`.


## Display path and software rendering

The service's `/init` owns the KMS scanout and the reims-vgpu display sink.
The display is offered the connector's chosen mode (`lantern_mode=WxH` wins
when present, otherwise the panel's preferred mode).  A guest that picks a
different mode is still supported: the `mode_change` callback retargets the
reims frame target to the guest's new size, and `service/scale.c` fits or
stretches it into the KMS scanout.

- `lantern_scale=fit` (default) preserves aspect ratio and centres the image
  with letterbox/pillarbox bars.
- `lantern_scale=stretch` fills the whole scanout.
- `lantern_bg=RRGGBB` sets the bar colour (default black).

The same scaler handles the pre-present firmware framebuffer, which can be a
different resolution from the scanout.  Frames are copied under a KMS lock
shared with the boot-mirror thread, so the mirror cannot overwrite the first
real guest frame.  The physical display size reported to the guest preserves
the panel's diagonal but matches the chosen mode's aspect, which keeps macOS's
pixel density and desktop scaling correct.

For software rendering (lavapipe on the QEMU shelf), the service asks reims
for exact pipeline waits (`REIMS_VGPU_EXACT=pipeline_waits`) so a frame is not
presented with draws missing while a shader pipeline is still compiling.
`service_exact=...` on the service command line overrides that setting (for
example `all` for exact host-page texture shadows and batch ordering) when
diagnosing driver differences.  `service_counters=1` runs the counter reporter
in a background thread, so counters can be collected during a live GPU boot
rather than replacing the consumer.

The standalone `lantern/host` transport (`HOST=1`) is legacy; the supported
path is this co-located service.

## Two memory pools

| Pool | Budget | Contains |
|---|---|---|
| Service RSS | ≤32 MiB (hard 48) | kernel, musl, Mesa, reims, shader compiler |
| GPU carve-out | per target, typically 256–512 MiB | buffers, framebuffers, shader caches |

The RSS gate is about the CPU-side service, not the GPU memory the target
actually needs.

## Build

`tinyconfig` plus one target fragment, never a growing defconfig:

```sh
make tinyconfig
scripts/kconfig/merge_config.sh -m .config machines/$TARGET/kernel.fragment
make olddefconfig
```

`machines/$TARGET/` holds:

- `kernel.fragment` — one DRM driver, one display path, no modules, no
  networking/block/sound/USB/PCI;
- `mesa.json` — the single Vulkan driver and the disabled list;
- `budget.json` — the gates below.

## Gates

Measured over 60 s at 1280×720, idle and under a 60 fps synthetic submit stream.
p99 is from at least 10,000 submits. No periodic timer is allowed in the fast
path.

| Metric | Target | Hard gate |
|---|---:|---:|
| Idle wakeups | ≤ 1/s | > 3/s |
| Idle host CPU | ≤ 0.1% of one core | > 0.3% |
| Doorbell→vCPU running p99 | ≤ 20 µs | > 50 µs |
| Max Linux slice | ≤ 100 µs | > 250 µs |
| Service RSS | ≤ 32 MiB | > 48 MiB |
| Frame-submit p99 | ≤ 4 ms | > 8 ms |
| Frame-submit p99.9 | ≤ 8 ms | > 16.7 ms |
| Doorbell wakeups/frame | ≤ 2 | > 4 |
| Kernel image | ≤ 3 MiB | > 4 MiB |
| Root filesystem | ≤ 8 MiB | > 12 MiB |
| Vulkan ICD | ≤ 2 MiB | > 3 MiB |
| Total on disk | ≤ 12 MiB | > 16 MiB |

`ci/check-sizes.py` enforces the on-disk gates today; the runtime gates are
checked by the boot harness using the service's counter page.

## Board-specific extensions

- **big.LITTLE (2×6 or 2×4):** the doorbell model already lets Trestle place
  the vCPU on a big core; measure p99 under migration before adding a
  capacity-aware policy.
- **PAuth:** exercised on targets that use native pointer authentication; it
  does not change the service's shape.