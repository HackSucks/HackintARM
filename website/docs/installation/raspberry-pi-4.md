# Raspberry Pi 4 Installation (Bring-up)

This is the Pi 4 bring-up page. **Pi 4 is not a finished install yet.** The
machine description, Cortex-A72 compatibility paths (LSE emulation and 4K
shadow page tables), board detection, storage/USB backends and V3DV service
build exist and pass simulator tests, but **no physical Pi 4 boot has been
completed**. Keep a serial console handy.

!!! warning "Untested on real hardware"

    The full desktop is only validated on QEMU `virt`. On Pi 4 the build and
    install images are produced, but firmware/EL2, storage, input, display/KMS
    and the GPU service still need their first real-board run. Don't expect a
    working install on the first try.

## What you need

- Raspberry Pi 4B, Pi 400 or CM4 (BCM2711; 2/4/8 GB boards share
  `machines/pi4`, RAM is read from firmware at boot).
- [pftf/RPi4](https://github.com/pftf/RPi4) UEFI firmware with the **Device
  Tree selected** in its setup menu. Board detection reads it, and UEFI trains
  the PCIe link and loads the VL805 firmware.
- Leave the firmware's **3 GiB RAM limit on**: the BCM2711 PCIe bridge cannot
  DMA above 3 GiB, and the NVMe/USB backend is skipped with a log line if its
  buffers land higher.
- A 64-bit Linux install on the Pi itself (e.g. Raspberry Pi OS). Board builds
  aren't supported from a separate Linux PC.
- Storage for the macOS disk and normally a **separate** device for the ESP.
  `combined.img` is a whole GPT disk; `esp.img` is a whole 512 MiB FAT32 image.
- A 3-pin debug serial connection at 115200 for the first boot. The console is
  UART0 on GPIO14/15; make sure the firmware routes it there (`dtoverlay=disable-bt`
  if those pins carry the mini UART).
- USB keyboard/mouse. On a Pi 4B every USB 2 device sits behind the on-board
  USB 2 hub; USB 2 hubs are driven, SuperSpeed hubs are ignored.
- Your own IPSW; the repo contains no Apple binaries.

## Build the Pi 4 images

On the Pi 4 itself:

```bash
./buildnrun -s build.machine=pi4
```

Or non-interactively:

```bash
./buildnrun run build -y -s build.machine=pi4
```

Outputs:

| Output | Contents |
|---|---|
| `build/bnr/combined.img` | macOS disk: APFS System/Data/Preboot + iSC |
| `build/esp.img` | FAT32 ESP: `\EFI\BOOT\BOOTAA64.EFI`, Gatehouse, ADT, kernel, trust cache, kexts, config |
| `build/service/kernel/pi4/Image` | Pi 4 service mini-kernel (BCM2711, V3D/VC4, 1 vCPU) |
| `build/service/out/pi4/initramfs.cpio.gz` | Pi 4 service initramfs with V3DV ICD |

The board build stages the service kernel and initramfs on the ESP and turns
on `service=1` / `overcommit=1` in `\gatehouse\config.txt`. The Vulkan ICD is
built from `machines/pi4/mesa.json` by `service/build-mesa.sh` (aarch64-musl
Mesa with V3DV, **not** lavapipe). A board-specific `\gatehouse\service.dtb` is
still a bring-up item; without it Gatehouse logs the missing DTB and boots XNU
without the service. You can pass `SERVICE_DTB=/path/to/service.dtb` to
`tools/bnr/assemble.sh`.

The build-time ADT uses `machines/pi4` as a template. At boot, Gatehouse reads
firmware's device tree, discovers CPUs/clusters, rewrites `/cpus`, the GIC
geometry and `cpus=` in `/chosen/boot-args`, and logs the result on serial. A
`cpus=N` in `\gatehouse\config.txt` overrides the count (clamped 1–32).

## Write the images

Check and print the commands:

```bash
tools/bnr/pi5-install.sh --check
```

The install script is shared by Pi 4 and Pi 5. Write both images to separate
devices (check the paths twice — this is irreversible):

```bash
sudo dd if=build/bnr/combined.img of=/dev/sdX bs=4M conv=fsync status=progress
sudo dd if=build/esp.img        of=/dev/sdY bs=4M conv=fsync status=progress
```

Or let the helper do both after confirmation:

```bash
tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes
```

The wizard's **Run** stage does the same with `target=bare`; its `machine`
defaults to `auto` and follows the last Build machine, so a `machine=pi4` build
just works. It also refuses to use the same device for the macOS disk and ESP
and checks that each target block device is large enough.

## Boot and bring-up

1. Connect the ESP and macOS disk, attach the serial console, keyboard and
   mouse, then power on with the pftf/RPi4 UEFI firmware (Device Tree
   selected).
2. Pick the UEFI boot entry for the ESP (or let firmware find
   `\EFI\BOOT\BOOTAA64.EFI`). Gatehouse starts, shows the picker if GOP is
   available, and boots the macOS entry.
3. Watch serial at 115200. Expected early lines: `board: Raspberry Pi, SoC
   BCM2711, stepping ...`, CPU/cluster counts, microSD/VL805 USB status and
   the rewritten ADT CPU count. See
   [`docs/boards-rpi.md`](https://github.com/HackSucks/HackintARM/blob/experimental/docs/boards-rpi.md)
   for the full checklist and failure codes.
4. Edit `\gatehouse\config.txt` on the ESP to change boot settings, identity,
   `cpus=`, or service settings. See
   [config.txt Reference](../configuration/config-reference.md).

## Pi 4 caveats

- **Cortex-A72 is Armv8.0.** LSE atomics are emulated with LL/SC, and the
  4K-only CPU uses Gatehouse's incremental 16K→4K shadow page tables. Under
  emulation this is slower than native 16K/Armv8.1 hardware; real Pi 4 hardware
  is the intended validation.
- **MicroSD is EMMC2** (0xFE340000) with 32-bit register accesses only. The
  EMMC2 base clock (100 MHz assumed) is unverified on the bench.
- **USB is the VL805 xHCI behind PCIe.** On a Pi 4B/400 the PCIe link has the
  VL805; on a CM4 it can carry NVMe in the carrier's x1 slot. A CM4's DWC2 OTG
  USB port is not driven.
- **USB 2 hubs only.** SuperSpeed hubs are ignored. **No UAS:** mass storage
  uses Bulk-Only Transport + SCSI, one command in flight.
- **Max four USB mass-storage drives** (slots 5–8), LUN 0 only.
- **Boot-protocol HID only** for keyboards/mice; no report-mode media
  keys/wheel, no isochronous audio/video.
- **No Ethernet, WiFi, Bluetooth or audio in macOS yet.** The startup chime is
  a Gatehouse feature.
- **Display/GPU is still bring-up.** The service kernel enables V3D/VC4 and
  stages V3DV, but the physical KMS path and board service DTB haven't been
  validated.
- **VERIFY on the bench:** the EMMC2 base clock, the console UART pinmux, the
  guest-only windows and interrupts in `machines/pi4`, and that UEFI maps
  `0x6_00000000` as Device memory.

## Back to QEMU

The default machine stays `qemu-virt`:

```bash
./buildnrun -s build.machine=qemu-virt
./buildnrun run run -y -s run.target=qemu
```

See the [Installation Guide](installation-guide.md) for the QEMU walkthrough
and [Supported Devices](../getting-started/supported-devices.md) for status.
