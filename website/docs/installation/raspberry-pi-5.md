# Raspberry Pi 5 Installation (Bring-up)

This is the Pi 5 bring-up page. **Pi 5 is not a finished install yet.** The
machine description, runtime CPU discovery/ADT rewriting, board storage/USB
backends and V3DV service build exist and pass simulator tests, but **no
physical Pi 5 boot has been completed**. Keep a serial console handy. For the
BCM2711 Pi 4 see the [Pi 4 page](raspberry-pi-4.md).

!!! warning "Untested on real hardware"

    The full desktop is only validated on QEMU `virt`. On Pi 5 the build and
    install images are produced, but firmware/EL2, storage, input, display/KMS
    and the GPU service still need their first real-board run. Don't expect a
    working install on the first try.

## What you need

- Raspberry Pi 5 (BCM2712; 2/4/8/16 GB models share `machines/pi5`, RAM is read
  from firmware at boot).
- A 64-bit Linux install on the Pi itself (e.g. Raspberry Pi OS). Board builds
  aren't supported from a separate Linux PC.
- Pi 5 UEFI firmware that can start `\EFI\BOOT\BOOTAA64.EFI` from a FAT32 ESP
  (microSD, USB or NVMe, as long as firmware can see it).
- Storage for the macOS disk and normally a **separate** device for the ESP.
  `combined.img` is a whole GPT disk; `esp.img` is a whole 512 MiB FAT32 image.
- A 3-pin debug serial connection at 115200 for the first boot.
- USB keyboard/mouse directly on the root ports or behind a USB 2 hub
  (SuperSpeed hubs are ignored).
- Your own IPSW; the repo contains no Apple binaries.

## Build the Pi 5 images

On the Pi 5 itself:

```bash
./buildnrun -s build.machine=pi5
```

Or non-interactively:

```bash
./buildnrun run build -y -s build.machine=pi5
```

Outputs:

| Output | Contents |
|---|---|
| `build/bnr/combined.img` | macOS disk: APFS System/Data/Preboot + iSC |
| `build/esp.img` | FAT32 ESP: `\EFI\BOOT\BOOTAA64.EFI`, Gatehouse, ADT, kernel, trust cache, kexts, config |
| `build/service/kernel/pi5/Image` | Pi 5 service mini-kernel (BCM2712, V3D, 1 vCPU) |
| `build/service/out/pi5/initramfs.cpio.gz` | Pi 5 service initramfs with V3DV ICD |

The board build stages the service kernel and initramfs on the ESP and turns
on `service=1` / `overcommit=1` in `\gatehouse\config.txt`. The Vulkan ICD is
built from `machines/pi5/mesa.json` by `service/build-mesa.sh` (aarch64-musl
Mesa with V3DV, **not** lavapipe). A board-specific `\gatehouse\service.dtb` is
still a bring-up item; without it Gatehouse logs the missing DTB and boots XNU
without the service. You can pass `SERVICE_DTB=/path/to/service.dtb` to
`tools/bnr/assemble.sh`.

The build-time ADT uses `machines/pi5` as a template. At boot, Gatehouse reads
firmware's device tree, discovers CPUs/clusters, rewrites `/cpus`, the GIC
geometry and `cpus=` in `/chosen/boot-args`, and logs the result on serial. A
`cpus=N` in `\gatehouse\config.txt` overrides the count (clamped 1–32).

## Write the images

Check and print the commands:

```bash
tools/bnr/pi5-install.sh --check
```

Write both images to separate devices (check the paths twice — this is
irreversible):

```bash
sudo dd if=build/bnr/combined.img of=/dev/sdX bs=4M conv=fsync status=progress
sudo dd if=build/esp.img        of=/dev/sdY bs=4M conv=fsync status=progress
```

Or let the helper do both after confirmation:

```bash
tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes
```

The wizard's **Run** stage does the same with `target=bare`; its `machine`
defaults to `auto` and follows the last Build machine, so a `machine=pi5` build
just works. It also refuses to use the same device for the macOS disk and ESP
and checks that each target block device is large enough.

The **Write to disk** stage can write either image individually.

## Boot and bring-up

1. Connect the ESP and macOS disk, attach the serial console, keyboard and
   mouse (directly to root ports or behind a USB 2 hub), then power on with
   Pi 5 UEFI firmware.
2. Pick the UEFI boot entry for the ESP (or let firmware find
   `\EFI\BOOT\BOOTAA64.EFI`). Gatehouse starts, shows the picker if GOP is
   available, and boots the macOS entry.
3. Watch serial at 115200. Expected early lines: `board: Raspberry Pi, SoC
   BCM2712, stepping ...`, CPU/cluster counts, microSD/NVMe/RP1 USB status and
   the rewritten ADT CPU count. See
   [`docs/boards-rpi.md`](https://github.com/HackSucks/HackintARM/blob/experimental/docs/boards-rpi.md)
   for the full checklist and failure codes.
4. Edit `\gatehouse\config.txt` on the ESP to change boot settings, identity,
   `cpus=`, or service settings. See
   [config.txt Reference](../configuration/config-reference.md).

## Pi 5 caveats

- **USB 2 hubs only.** SuperSpeed hubs are ignored; hub ports are polled.
- **No UAS.** Mass storage uses Bulk-Only Transport + SCSI; UAS-only drives
  won't attach, dual-mode drives must offer BOT. One command in flight.
- **Max four USB mass-storage drives** (slots 5–8), LUN 0 only.
- **Boot-protocol HID only** for keyboards/mice; no report-mode media
  keys/wheel, no isochronous audio/video.
- **USB hotplug visibility is best-effort.** Attach drives before power-on for
  predictable macOS disk enumeration; new PCI functions/capacity changes need
  guest PCI rescan. New keyboards/mice work through the existing virtio-input
  devices.
- **No Ethernet, WiFi, Bluetooth or audio in macOS yet.** The startup chime is
  a Gatehouse feature.
- **Display/GPU is still bring-up.** The service kernel enables V3D and stages
  V3DV, but the physical KMS path and board service DTB haven't been validated.

## Back to QEMU

The default machine stays `qemu-virt`:

```bash
./buildnrun -s build.machine=qemu-virt
./buildnrun run run -y -s run.target=qemu
```

See the [Installation Guide](installation-guide.md) for the QEMU walkthrough
and [Supported Devices](../getting-started/supported-devices.md) for status.
