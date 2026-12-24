# service: the co-located GPU service

The GPU stack lives in a firmware-class Linux guest, not in XNU.  This
directory is that guest: a mini Linux built from `tinyconfig` plus one target
fragment, whose `/init` is a single static musl binary.  The design and its
budgets are in [`docs/lantern-service.md`](../docs/lantern-service.md) and
[`docs/baremetal.md`](../docs/baremetal.md).

## First slice: scanout on QEMU `virt`

`machines/qemu-virt` is the one target that needs no real hardware.  Its display
path is QEMU's own virtio-gpu, so the service's KMS scanout lands on the QEMU GTK
window -- the same shape the bare-metal targets use, with a different panel.
This slice proves the service can own scanout on a target:

![the service's KMS output on QEMU's GTK display](../docs/service-qemu-virt.png)

It boots with no Lantern host and no Apple guest in the picture: a stock QEMU
machine, a stock virtio-gpu, and the service as PID 1.

## Build

```sh
service/fetch-deps.sh          # Linux 6.18 LTS + an aarch64 musl sysroot
lantern/build-reims-aarch64.sh # cross-build the reims-vgpu fork for the service
make -C service kernel         # tinyconfig + machines/<target>/kernel.fragment
make -C service                # the static /init and its initramfs
make -C service check-sizes    # the on-disk gates in machines/<target>/budget.json
make -C service boot           # run it on QEMU (GTK)
```

`TARGET=` selects a directory under `machines/` (default `qemu-virt`).  Nothing
accumulates in a shared defconfig: the kernel is exactly `tinyconfig` merged
with `machines/$TARGET/kernel.fragment`.

## Layout

| Path | What |
|---|---|
| `init.c` | the service: PID 1, raw DRM/KMS ioctls, no libdrm |
| `Makefile` | kernel, `/init`, initramfs, size gates |
| `run-qemu.sh` | the QEMU `virt` development shelf |
| `fetch-deps.sh` | the build inputs the repo does not vendor |

## Status

- [x] mini Linux boots on QEMU `virt` from the target fragment
- [x] musl `/init` owns KMS scanout through virtio-gpu
- [x] the service runs as a **second EL1 guest under Gatehouse beside XNU** in
      one QEMU VM (its own core, a shared stage-2, KMS on the QEMU display);
      see [`docs/two-guest.md`](../docs/two-guest.md).
- [x] the Lantern shared-memory mailbox, the reims-vgpu backend in `/init` and
      the overcommit scheduler: the service serves the GPU mailbox, brings the
      guest's GPU device up and presents to its KMS scanout while XNU keeps
      every core (lent at a doorbell, an idle WFI or the `Stevedore` kext's
      `GH_SVC_HVC`).
- Per-target Vulkan ICDs (Pi 5 V3DV, RK3588 PanVK) are built from
  `machines/<target>/mesa.json` by `service/build-mesa.sh`; the Pi 5 V3DV
  build/staging path exists but has not been booted on physical hardware.
  qemu-virt keeps the dev-only lavapipe closure (`LAVAPIPE=0` builds the
  shipping size-gate shape).
- [x] the service counter page: `struct service_counters` (service/counters.h),
      updated once per interval and printed as a `service-counters {...}` line
      when booted with `service_counters=1`, so the runtime gates can be read
      from the serial on the shelf and from the shared page on a target.  On
      QEMU `virt` it reports `wakeups:0` idle and RSS ~3.8 MiB.  Frame-submit
      p99 needs a real submit path (a target with a Vulkan ICD)

The kernel is about 3.9 MiB today: under the 4 MiB hard gate but over the 3 MiB
target, so `check-sizes` warns.  Trimming it is a target-by-target job.

## Display and rendering options

The service's KMS scanout is owned by `/init`.  Useful kernel command-line
options (passed through `SVCBOOTARGS=` or the service DTB):

| Option | Default | Meaning |
|---|---|---|
| `lantern_mode=WxH` | panel preferred mode | Pick this connector mode when the display offers it |
| `lantern_scale=fit\|stretch` | `fit` | Preserve aspect ratio with letterbox/pillarbox bars, or stretch to fill the scanout |
| `lantern_bg=RRGGBB` | `000000` | Colour of the letterbox/pillarbox bars |
| `service_counters=1` | off | Start the runtime-counter reporter in the background (does not block the GPU consumer) |
| `service_exact=...` | `pipeline_waits` | Override `REIMS_VGPU_EXACT` (for example `all`) when diagnosing software-rendering differences |

The service now handles a guest mode change dynamically: it retargets the
reims frame target to the guest's new size and scales it into the KMS scanout
instead of dropping frames or leaving stale borders.  The pre-present boot
framebuffer is also fitted at its own resolution, so a firmware framebuffer
that differs from the scanout mode is scaled rather than cropped.  The display
physical size reported to the guest keeps the panel's diagonal while matching
the chosen mode's aspect, so macOS derives the right desktop scale.

`make -C service test-scale` runs the host-side geometry/scaling tests.

The standalone `lantern/host` process is legacy: the supported path is the
co-located service described here.
