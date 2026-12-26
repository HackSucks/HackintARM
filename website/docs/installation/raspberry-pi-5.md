# Raspberry Pi 5 Installation (Bring-up)

This is the Pi 5 bring-up page. **Pi 5 is not a finished install yet.** The
machine description, runtime CPU discovery/ADT rewriting, board storage/USB
backends, Pi 5 service kernel/DTB and V3DV build exist and pass host checks, but
**no physical Pi 5 boot has been completed**. Keep a Raspberry Pi OS microSD as
a recovery boot option and treat the first boot as bring-up. For the BCM2711
Pi 4 see the [Pi 4 page](raspberry-pi-4.md).

!!! warning "Untested on real hardware"

    The full desktop is only validated on QEMU `virt`. On Pi 5 the build and
    single-USB install image are produced, but firmware/EL2, storage, input,
    display/KMS and the GPU service still need their first real-board run.
    Don't expect a working install on the first try.

## What you need

- Raspberry Pi 5 16 GB (BCM2712 D0; C0/C1 and other RAM sizes share
  `machines/pi5`; RAM is read from firmware at boot).
- One **64 GB USB drive** (59 GiB or larger). A Pi 5 build puts everything on
  this one device:
  - partition 1: FAT32 ESP with the pinned eotics Pi 5 UEFI firmware
    (`RPI_EFI.fd`, `config.txt`, C1 and D0 board DTBs), `\EFI\BOOT\BOOTAA64.EFI`,
    Gatehouse, the generated `\gatehouse\service.dtb`, the macOS kernel, kexts
    and the co-located service kernel/initramfs;
  - partition 2: `Apple_APFS_ISC`;
  - partition 3: `Apple_APFS` with the macOS System/Data/Preboot volumes.
- HDMI display and USB keyboard/mouse for the first boot. A 3-pin serial
  console at 115200 is optional; Gatehouse also writes a persistent log to
  `\gatehouse\boot.log` on partition 1, so no UART is required.
- A 64-bit Linux host (or the Pi itself) to run `./buildnrun`. No microSD is
  required on the Pi 5; keep one with Raspberry Pi OS as recovery if you have
  it.
- Your own macOS 27.3 (`26C62`) iPad/iPhone IPSW; the repo contains no Apple
  binaries. Do not commit Apple binaries, decrypted images or trust caches.

## UEFI prerequisite: Device Tree mode (mandatory)

The build stages `eotics-com/rpi5-uefi` release `rpi5-20260730.1` as the
primary firmware (`tools/bnr/fetch-rpi5-uefi.sh` pins and verifies its
checksum). That release defaults to ACPI system tables. Gatehouse requires the
firmware's Device Tree table; with ACPI selected, Gatehouse cannot see the
board and would otherwise hang without its storage backends.

On the **first boot**, before booting macOS:

1. Press <kbd>Esc</kbd> on the EDK2 logo to enter UEFI setup.
2. Go to **Device Manager → Raspberry Pi Configuration → ACPI / Device Tree →
   System Table Mode**.
3. Select **Device Tree** and save/exit (reset). The firmware writes the
   setting back into `RPI_EFI.fd` on the USB stick, so keep the stick inserted
   and let the reset finish (the firmware waits a few seconds).

If Device Tree mode is not enabled, Gatehouse displays this exact error on
HDMI (and on the serial console if attached):

> **System Table Mode is not DT mode!! Please reboot, go into UEFI settings and
> select DT mode.**

Gatehouse also appends/writes its boot log to `\gatehouse\boot.log` on the FAT
partition. Reboot, enter UEFI setup, select Device Tree mode again and boot.
Rebuilding or re-flashing the USB image writes a fresh `RPI_EFI.fd`, which
resets UEFI settings; select Device Tree again after flashing.

`NumberOneGit` Pi 5 D0 UEFI is a fallback if you need a different firmware.
Keep the same FAT root layout (`RPI_EFI.fd`, `config.txt`, `bcm2712*-rpi-5-b.dtb`)
and either use its `config.txt`/device-tree address or the eotics layout
(`device_tree_address=0x3e0000`, `device_tree_end=0x400000`). You can replace
`RPI_EFI.fd` on the FAT partition manually; then set Device Tree mode in that
firmware's setup too.

## Build the Pi 5 single-USB image

Using the existing macOS 27.3 (`26C62`) extracted inputs, build on the host or
Pi:

```bash
./buildnrun -s build.machine=pi5
```

Or non-interactively:

```bash
./buildnrun run build -y -s build.machine=pi5
```

To reuse already-extracted 27.3 inputs from another directory (for example
`/mnt/windows2/hackintarm-27.3`), point the build's IPSW work directory at it:

```bash
mkdir -p build/bnr
ln -sfn /mnt/windows2/hackintarm-27.3 build/bnr/ipsw
```

Outputs:

| Output | Contents |
|---|---|
| `build/bnr/combined.img` | **Single GPT USB image**: FAT32 ESP first, then `Apple_APFS_ISC`, then `Apple_APFS` |
| `build/esp.img` | Raw 512 MiB FAT32 ESP partition image (also the ESP embedded in `combined.img`, useful for inspection) |
| `build/service/kernel/pi5/Image` | Pi 5 service mini-kernel (BCM2712 PM/reset, V3D, simpledrm, 1 vCPU) |
| `build/service/out/pi5/initramfs.cpio.gz` | Pi 5 service initramfs with V3DV ICD |

The board build stages the service kernel and initramfs on the ESP and turns
on `service=1` / `overcommit=1` in `\gatehouse\config.txt`. It also generates
`\gatehouse\service.dtb` from the D0 board tree: the service sees one CPU,
BCM2712 PM/firmware/V3D, a `simple-framebuffer` under `/chosen` patched by
Gatehouse to the UEFI GOP framebuffer, and Gatehouse's Lantern paravirtual
interrupt controller at the Pi 5 GIC distributor address. The Vulkan ICD is
built from `machines/pi5/mesa.json` by `service/build-mesa.sh` (aarch64-musl
Mesa with V3DV, **not** lavapipe). You can override the generated DTB with
`SERVICE_DTB=/path/to/service.dtb` when calling `tools/bnr/assemble.sh`.

The build-time ADT uses `machines/pi5` as a template. At boot, Gatehouse reads
firmware's device tree, discovers CPUs/clusters, rewrites `/cpus`, the GIC
geometry and `cpus=` in `/chosen/boot-args`, and logs the result. A `cpus=N`
in `\gatehouse\config.txt` overrides the count (clamped 1–32).

## Write the single USB image

Check and print the commands:

```bash
tools/bnr/pi5-install.sh --check
```

Write the single image to the USB device (check the path twice — this erases
the whole drive):

```bash
sudo dd if=build/bnr/combined.img of=/dev/sdX bs=4M conv=fsync status=progress
```

Or let the helper verify and write it after confirmation:

```bash
tools/bnr/pi5-install.sh --disk /dev/sdX --yes
```

Do **not** pass `--esp` for the Pi 5 single image: the ESP is already partition
1 of `combined.img`. The wizard's **Run** stage does the same with
`target=bare`, `machine=pi5` and `disk=/dev/sdX` (leave `esp` empty). The **3.
Build** and **4. Write to disk** stages also accept the single image as
`build/bnr/combined.img`. The installer refuses to write without `--yes`,
checks the block device is large enough, and can inspect the FAT partition with
mtools before writing.

## Boot and bring-up

1. Connect the single USB stick, HDMI display, keyboard and mouse (directly to
   root ports or behind a USB 2 hub). A serial console at 115200 is optional.
2. Power on the Pi 5. The EEPROM bootloader reads the first FAT32 partition:
   `config.txt` loads `RPI_EFI.fd` (eotics UEFI), and the firmware selects the
   D0 DTB (`bcm2712d0-rpi-5-b.dtb`) because both C1 and D0 DTBs are present.
3. Complete the one-time UEFI setup described above: **System Table Mode →
   Device Tree**. Save/reset.
4. Let UEFI start `\EFI\BOOT\BOOTAA64.EFI` (Gatehouse). If it does not start
   automatically, pick the USB/EFI boot entry or use the UEFI Shell.
5. Gatehouse starts, discovers the D0 stepping and CPU topology, shows the
   picker on the firmware GOP framebuffer, and boots the macOS entry. The
   service runs beside XNU, first drawing via `simpledrm` on the firmware
   framebuffer and then handing scanout to V3DV.
6. If anything stops early, reboot into the build with a serial console or
   read `\gatehouse\boot.log` from partition 1 (for example with mtools:
   `mcopy -i build/bnr/combined.img@@1048576 ::/gatehouse/boot.log -`).
   Edit `\gatehouse\config.txt` on the ESP to change boot settings, identity,
   `cpus=`, or service settings; see
   [config.txt Reference](../configuration/config-reference.md).

Expected serial/Gatehouse lines include `board: Raspberry Pi, SoC BCM2712,
stepping D0`, CPU/cluster counts, microSD/NVMe/RP1 USB status, the rewritten
ADT CPU count, and `service: ...` / `lantern: paravirtual irqchip` lines from
the service. See
[`docs/boards-rpi.md`](https://github.com/HackSucks/HackintARM/blob/experimental/docs/boards-rpi.md)
for the full checklist and failure codes.

## Pi 5 caveats

- **Device Tree mode is mandatory.** With ACPI selected, Gatehouse shows
  `System Table Mode is not DT mode!! Please reboot, go into UEFI settings and
  select DT mode.` and halts; it does not silently hang.
- **Settings live in `RPI_EFI.fd`.** The UEFI firmware saves variables back to
  the FAT file, not to EEPROM. Keep the USB writable, let reset finish, and
  remember that rebuilding/re-flashing resets the setting to ACPI until you
  select Device Tree again.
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
- **Display/GPU is still bring-up.** `simpledrm` provides the first KMS
  display from Gatehouse's patched `/chosen/framebuffer@0`; V3D/V3DV probing
  relies on the BCM2712 PM/power/reset fix. Neither has been validated on
  physical hardware yet.
- **Recovery.** Keep a Raspberry Pi OS microSD handy. Writing the USB image
  replaces its previous contents; `tools/bnr/pi5-install.sh --check` verifies
  the ESP contents and GPT layout before you write.

## Back to QEMU

The default machine stays `qemu-virt`:

```bash
./buildnrun -s build.machine=qemu-virt
./buildnrun run run -y -s run.target=qemu
```

See the [Installation Guide](installation-guide.md) for the QEMU walkthrough
and [Supported Devices](../getting-started/supported-devices.md) for status.
