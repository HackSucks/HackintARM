# Raspberry Pi 5 Installation (Bring-up)

This page describes the Raspberry Pi 5 image and install flow. **Pi 5 support
is bring-up code, not a finished installation.** The machine description,
runtime CPU discovery/ADT rewriting, board storage/USB backends and the V3DV
service build are implemented and simulator-tested, but **no physical Pi 5
boot has been completed yet**. Treat the first boot as hardware bring-up and
keep a serial console attached.

!!! warning "Untested on physical hardware"

    The complete desktop is validated on QEMU `virt` only.  On a Pi 5,
    Gatehouse builds and the install images are produced, but firmware/EL2,
    storage, input, display/KMS and the GPU service still need their first
    real-board validation.  Do not expect a working install on the first try.

## What you need

- Raspberry Pi 5 with a BCM2712 SoC (2/4/8/16 GB models use the same
  `machines/pi5` description; RAM size is read from firmware at boot).
- A 64-bit Linux installation on the Pi 5 itself (for example Raspberry Pi OS)
  to run the build.  The board build is not supported from a separate Linux PC.
- A Pi 5 UEFI firmware setup that can start `\EFI\BOOT\BOOTAA64.EFI` from a
  FAT32 EFI System Partition.  The ESP may live on microSD, USB or NVMe as
  long as the firmware can see it.
- Storage for the macOS disk and, normally, a separate device for the UEFI
  ESP.  `combined.img` is a whole GPT disk image (System/Data/Preboot + iSC);
  `esp.img` is a whole 512 MiB FAT32 image.  Writing `esp.img` over
  `combined.img`'s device would replace the macOS partition table.
- A 3-pin debug serial connection at 115200 baud for the first boot.
- A USB keyboard and mouse directly on the Pi 5's root ports (no hubs).
- Your own macOS restore image (IPSW); the repository contains no Apple
  binaries, decrypted images or trust caches.

## Build the Pi 5 images

Build on the Raspberry Pi 5 itself, under a 64-bit Linux distribution such as
Raspberry Pi OS.  From the repository root:

```bash
./buildnrun -s build.machine=pi5
```

Or non-interactively:

```bash
./buildnrun run build -y -s build.machine=pi5
```

The build stage produces:

| Output | Contents |
|---|---|
| `build/bnr/combined.img` | The macOS disk: APFS System/Data/Preboot and iSC partition |
| `build/esp.img` | FAT32 UEFI ESP with `\EFI\BOOT\BOOTAA64.EFI`, Gatehouse, ADT, kernel, trust cache, kexts and config |
| `build/service/kernel/pi5/Image` | Pi 5 service mini-kernel (BCM2712, V3D, 1 vCPU) |
| `build/service/out/pi5/initramfs.cpio.gz` | Pi 5 service initramfs with the V3DV Vulkan ICD closure |

For a board build, `assemble.sh` also stages `\gatehouse\service-kernel` and
`\gatehouse\service-initramfs` on the ESP and enables `service=1` and
`overcommit=1` in the staged `\gatehouse\config.txt`.  The service's Vulkan
ICD is built from `machines/pi5/mesa.json` by `service/build-mesa.sh`
(aarch64-musl Mesa with `vulkan-driver=v3dv`, **not** the QEMU-only lavapipe
ICD).  A board-specific `\gatehouse\service.dtb` is still a bring-up item; if
it is absent Gatehouse logs the missing DTB and boots XNU without the service.
You can supply a prepared DTB with `SERVICE_DTB=/path/to/service.dtb` when
running `tools/bnr/assemble.sh`.

The build-time ADT uses `machines/pi5` as a template.  At boot Gatehouse reads
the firmware device tree, discovers the populated CPUs/clusters (BCM2712 has
four Cortex-A76 nodes with explicit MPIDR affinity), rewrites `/cpus`, the GIC
geometry and `cpus=` in `/chosen/boot-args`, and logs the result on serial.
An explicit `cpus=N` in `\gatehouse\config.txt` overrides the count (clamped to
1–16).  You do not need to set a build-time CPU count for the board.

## Write the images

Check the images and print the exact commands:

```bash
tools/bnr/pi5-install.sh --check
```

Write the macOS disk and the UEFI ESP to separate devices (check the device
names twice — these writes are irreversible):

```bash
sudo dd if=build/bnr/combined.img of=/dev/sdX bs=4M conv=fsync status=progress
sudo dd if=build/esp.img        of=/dev/sdY bs=4M conv=fsync status=progress
```

Or let the helper perform both after you confirm:

```bash
tools/bnr/pi5-install.sh --disk /dev/sdX --esp /dev/sdY --yes
```

The same flow is available from the wizard's **Run** stage with
`target=bare`, `machine=pi5`, `disk=/dev/sdX`, `esp=/dev/sdY` and
`confirm=yes`.  The **Write to disk** step can also write either image
individually.

The ESP is the FAT32 filesystem containing `\EFI\BOOT\BOOTAA64.EFI`.  If your
Pi 5 UEFI firmware sees a FAT32 partition on an NVMe/SD device, that is a
valid place for the ESP; the macOS disk itself should remain a separate GPT
device (or you can construct your own combined GPT with a separate ESP
partition and copy the ESP files into it).

## Boot and bring-up

1. Connect the ESP and macOS disk, attach the serial console, keyboard and
   mouse directly to root ports, and power on with the Pi 5 UEFI firmware.
2. Select the UEFI boot entry for the ESP (or let the firmware find
   `\EFI\BOOT\BOOTAA64.EFI`).  Gatehouse starts, shows its picker when a GOP
   framebuffer is available, and boots the macOS entry.
3. Watch the serial log at 115200.  The expected early board lines are
   `board: Raspberry Pi, SoC BCM2712, stepping ...`, the discovered CPU/cluster
   counts, the microSD/NVMe/RP1 USB status and the rewritten ADT CPU count.
   See [`docs/boards-rpi.md`](https://github.com/HackSucks/HackintARM/blob/experimental/docs/boards-rpi.md)
   for the complete bring-up checklist and failure codes.
4. Edit `\gatehouse\config.txt` on the ESP to change boot settings, identity,
   boot arguments, `cpus=`, or service settings.  See the
   [config.txt Reference](../configuration/config-reference.md).

## Pi 5 hardware caveats

These are implementation limits, not just missing test coverage:

- **USB has no hub support.** Only devices directly on the RP1 root ports are
  driven.  A hub, or a keyboard/mouse with a built-in hub, is ignored.
- **No UAS.** USB mass storage uses Bulk-Only Transport (BOT) with SCSI
  transparent commands.  UAS-only drives will not attach; dual-mode drives
  must offer their BOT alternate.  One command is in flight at a time.
- **At most four USB mass-storage devices** (slots 5–8).  LUN 0 only.
- **Boot-protocol HID only** for keyboards/mice on root ports; no report-mode
  media keys/wheel, no isochronous audio/video devices, no hubs.
- **USB hotplug visibility is best-effort.**  Attach drives before power-on
  for predictable macOS disk enumeration; new PCI functions and capacity
  changes still need guest PCI rescan support.  A new keyboard or mouse works
  through the already-present virtio-input devices.
- **No Ethernet, WiFi, Bluetooth or audio in macOS yet.**  The startup chime
  is a Gatehouse feature; there is no macOS audio backend.
- **Display/GPU is still bring-up.**  The service kernel enables the V3D DRM
  driver and stages the V3DV ICD, but the Pi 5 physical display/KMS path and
  board service DTB have not been validated on hardware.

## Reverting to the QEMU reference target

The default machine remains `qemu-virt`:

```bash
./buildnrun -s build.machine=qemu-virt
./buildnrun run -y -s run.target=qemu -s run.machine=qemu-virt
```

See the [Installation Guide](installation-guide.md) for the complete QEMU
walkthrough and [Supported Devices](../getting-started/supported-devices.md)
for the current status matrix.
