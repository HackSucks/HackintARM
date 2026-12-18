<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/branding/svg/lockup-horizontal-cream.svg">
    <img src="docs/branding/svg/lockup-horizontal-black.svg" alt="HackintARM" width="620">
  </picture>
</p>

<p align="center">
  <b>Retail macOS on non-Apple Arm.</b><br>
  A UEFI bootloader, an EL2 platform, and a paravirtual GPU that boot Apple's
  signed macOS kernel collection on hardware Apple never blessed.
</p>

<p align="center">
  <a href="LICENSE"><img alt="License: GPL-2.0-or-later" src="https://img.shields.io/badge/license-GPL--2.0--or--later-blue.svg"></a>
  <img alt="Platform: AArch64" src="https://img.shields.io/badge/platform-AArch64-informational.svg">
  <img alt="macOS 27 (26A428)" src="https://img.shields.io/badge/macOS-27%20(26A428)-black.svg">
  <img alt="Status: QEMU-validated" src="https://img.shields.io/badge/status-QEMU--validated-brightgreen.svg">
</p>

<p align="center">
  <img src="docs/desktop.png" alt="macOS 27 desktop running under HackintARM" width="920">
</p>

<p align="center"><i>macOS 27 “Golden Gate” on a non-Apple x86-64 host: Finder, the real Dock,
the wallpaper and About This Mac, drawn through Lantern (reims-vgpu on Vulkan). No Apple machine
model, no Apple hypervisor.</i></p>

**HackintARM** boots the retail, signed macOS 27 VMApple kernel collection — the one Apple ships
for its own virtual machines — on AArch64 hardware Apple never blessed. There is no Apple
hypervisor and no QEMU `vmapple` machine in the path. **Gatehouse** runs at EL2, **Trestle** supplies
the platform macOS expects, **XNU** runs at EL1 as the only guest that matters, and **Lantern**
answers Apple's paravirtual GPU protocol by translating it to Vulkan.

The last core architectural piece is now in place: Trestle owns a **virtual PCIe root complex**.
macOS enumerates a DesignWare/GPEX-shaped bridge and talks to Trestle virtio functions — not to
whatever host bridge the board happens to have. Storage, input and networking can therefore have
the same shape on QEMU today and on a real board tomorrow. Adding a device is a virtio class and a
backend, not another hypervisor or trap layer.

This is a research project, not a supported product. The core boot path is working and QEMU-
validated. The remaining work is board bring-up, physical device backends and macOS kexts — the
long tail every port has, not another rewrite of the platform.

## Contents

- [Status](#status)
- [What is left](#what-is-left)
- [Features](#features)
- [Architecture](#architecture)
- [Requirements](#requirements)
- [Quick start](#quick-start)
- [Running on QEMU](#running-on-qemu)
- [Verifying a boot](#verifying-a-boot)
- [Bare metal](#bare-metal)
- [Repository layout](#repository-layout)
- [Documentation](#documentation)
- [Contributing](#contributing)
- [License](#license)
- [Disclaimer](#disclaimer)

## Status

macOS 27 (build `26A428`, VMApple) has been taken from a cold QEMU boot to a working desktop:
retail kernel collection, IOKit, BSD, APFS, `launchd`, the first-boot Setup Assistant, the login
keybag, `gui/501`, WindowServer and the display link.

| Area | State |
|---|---|
| UEFI loader, kernel-collection load, slide, trust cache | ✅ |
| Apple Image4, platform expert, GICv2/v3, IOKit, BSD init | ✅ |
| PAC patching (static text, kexts, dyld cache, JIT), code-signing acceptance | ✅ |
| SHA3 / speculation-barrier / EL0 undefined-instruction handling | ✅ |
| Trestle platform: ADT, NVRAM, RTC, PMGR, panic log, sealed registers | ✅ |
| EL2 stage 2, MMIO traps, PSCI, SMP | ✅ |
| Virtual PCIe root complex: ECAM, BARs, MSI-X, INTx, config forwarding | ✅ |
| Modern virtio-pci transport and virtqueue engine | ✅ |
| virtio-blk class and `trestle_block_ops` backend contract | ✅ |
| macOS drives the virtual virtio-blk endpoint (queue + request completion) | ✅ |
| Root disk on a real board through a physical storage backend | ⏳ backend to write |
| Lantern GPU, one-display path, USB HID input | ✅ on QEMU; board GPU service ⏳ |
| First-boot OOBE, account creation, login keybag, `gui/501` | ✅ |
| Desktop through Lantern | ✅ |
| D-key / UIK (activation, iCloud, App Store, iMessage) | 🟡 XART seeds persist; the D-key itself needs the AVP identity/PKA host device |
| Bare-metal AArch64 board boot | ⏳ Pi 5 / RK3588 bring-up |
| Laptop PS/2 keyboard and I2C trackpad | ⏳ Voodoo-family kext port |
| Optional audio, WiFi, Ethernet | ⏳ kext or service-backed device |

**Known good:** macOS 27.0 `26A428`. Gatehouse's in-memory compatibility patches are matched to
that kernel collection; other builds may boot, but are not tested. Under TCG the first login and
the post-login OOBE take tens of minutes — a spinner or a black frame is not a hang. Do not
interrupt the first session while APFS and the per-user caches are being built.

## What is left

The architecture is complete. “Complete” here means there is no missing hypervisor feature,
no missing platform contract and no missing PCI/virtio transport between the kernel and a device.
What remains is the part that makes a project run on a particular machine:

| Work | What it means | Where to start |
|---|---|---|
| Board bring-up | A `machines/<id>/machine.toml` with the board's RAM, GIC, UART, timer, PCIe windows and identity; a board boot/flash path. | [`machines/README.md`](machines/README.md), [`docs/baremetal.md`](docs/baremetal.md) |
| Boot storage | A physical NVMe/SATA/USB/SD backend behind `trestle_block_ops`, registered as a virtual virtio-blk function. | [`docs/backends.md`](docs/backends.md) |
| Board platform devices | xHCI/USB HID, PS/2 or I2C input, sensors, fans, GPIO — either native kexts or service-backed. | [`docs/kexts.md`](docs/kexts.md) |
| GPU service | Per-SoC DRM driver, Mesa ICD, KMS scanout and the service device tree. | [`docs/lantern-service.md`](docs/lantern-service.md) |
| Optional I/O | Audio, WiFi and Ethernet are deliberately *not* boot-critical. A native kext or a service backend is the right shape. | [`docs/kexts.md`](docs/kexts.md), [`docs/backends.md`](docs/backends.md) |
| 4K-only cores | Shadow page tables for A53/A73-class SoCs. Deferred until there is working hardware. | [`docs/baremetal.md`](docs/baremetal.md) |

A new machine is data, not a new branch of the hypervisor. A new device is a class plus a
backend, not a new trap handler. That boundary is the point of Trestle.

## Features

- **Retail, signed kernel collection.** Gatehouse applies its fixups in memory while loading; the
  images under `kernel/` are only ever read. Nothing on the guest disk is patched.
- **No Apple hypervisor, no `vmapple` machine.** Trestle supplies the platform: ADT, NVRAM, trust
  cache, stage 2, trap handling, PSCI and the virtual PCIe root complex. XNU runs at EL1 and owns
  the cores.
- **A virtual root complex, not the host's.** macOS sees a GPEX-shaped bridge and Trestle virtio
  endpoints. The physical board can have any PCIe topology; it is hidden behind the bridge.
- **A small device boundary.** virtio-pci transport, BAR assignment, MSI-X and INTx are generic.
  A new device is a `trestle_virtio_ops` implementation; a new storage controller is a
  `trestle_block_ops` implementation.
- **A real GPU.** Lantern speaks the VMApple paravirtual graphics protocol and executes it through
  reims-vgpu on Vulkan (hardware GPU or Mesa llvmpipe).
- **One display.** UEFI, the HackintARM splash, verbose boot and the service/reims frames share
  one scanout.
- **One input shape.** USB HID (`qemu-xhci` + `usb-tablet` + `usb-kbd`) on QEMU and on SBCs;
  virtio-input is a possible device class, not a substitute for laptop PS/2 or I2C hardware.
- **A co-located GPU service.** A tiny Linux guest owns the GPU and scanout so XNU keeps the SoC,
  time-shared onto a core with no pinning and no host process by default.
- **A configurable machine.** `model=`, `chip=`, `serial-number=`, boot logo, serial log level,
  debug flags and boot arguments live in `\gatehouse\config.txt` on the ESP.

## Architecture

```
real board / QEMU
  │
  ├─ Gatehouse (UEFI, EL2 runtime)
  │    kernel-collection load, in-memory fixups, ADT, stage 2,
  │    MMIO traps, PSCI, EL2 bridge to the virtual root complex
  │
  ├─ Trestle (EL2 platform layer)
  │    ADT builder, NVRAM/RTC/PMGR/panic/AES models,
  │    virtual PCIe root complex, virtio-pci transport,
  │    virtio classes, block/device backends
  │
  ├─ XNU (EL1)  macOS 27 VMApple kernel collection
  │    IOKit, BSD, APFS, launchd, WindowServer
  │
  └─ Lantern / reims-vgpu
       VMApple PVG protocol → Vulkan → the service's KMS scanout,
       or the standalone host's window for bring-up
```

| Sub-project | Role | Code |
|---|---|---|
| **Gatehouse** | Freestanding UEFI bootloader and EL2 runtime: loads the kernel collection, builds the ADT, supplies NVRAM and the trust cache, installs stage 2 and the device traps, and routes ECAM/BAR accesses to Trestle. | [`gatehouse/`](gatehouse/) |
| **Trestle** | The portable platform layer: device models, ADT construction, NVRAM/RTC/panic/AES, virtual PCIe root complex, virtio transport and machine descriptions. | [`trestle/`](trestle/) |
| **Lantern** | The paravirtual GPU host: speaks VMApple's graphics protocol and translates it through Vulkan. Vendors `reims-vgpu`. | [`lantern/`](lantern/), [`docs/lantern.md`](docs/lantern.md) |
| **lantern-service** | The bare-metal GPU service: a tiny Linux guest that owns the GPU and scanout so XNU keeps the SoC. | [`service/`](service/), [`docs/lantern-service.md`](docs/lantern-service.md), [`docs/two-guest.md`](docs/two-guest.md) |
| **Kexts** | Gatehouse-time kext injection and the macOS-side drivers/fixups that need to live in XNU. | [`kexts/`](kexts/), [`docs/kexts.md`](docs/kexts.md) |
| **Machines** | One directory per board: the hardware map, service kernel fragment, Mesa ICD and size budgets. | [`machines/`](machines/), [`machines/README.md`](machines/README.md) |
| **mkcombined / quiet-oobe** | Image assembly, firmlink/flag repair, and the TCG-only setup/workload toggles. | [`tools/mkcombined/`](tools/mkcombined/), [`tools/quiet-oobe/`](tools/quiet-oobe/) |

## Requirements

- A Linux host with QEMU (TCG is fine; `-M virt,virtualization=on` is mandatory), EDK2 AAVMF,
  Go, Rust and a working Vulkan driver with a Wayland or X11 session.
- 8 GiB of host RAM or more for the default 6 GiB guest.
- A decrypted macOS 27 VMApple root image. The extraction pipeline is in
  [`docs/ipsw.md`](docs/ipsw.md).
- `kernel/`, which is not in git: the extracted `kernelcache.release.vma2.kc` and
  `trustcache.release.vma2` from that image.

## Quick start

### The wizard (recommended)

The repository vendors [Build'n Run](third_party/buildnrun) and ships four plugins under `bnr/`.
`./buildnrun` is the whole flow:

1. **Fetch IPSW** — resolve a VirtualMac2,1 IPSW from ipsw.me (or paste a URL, or point at a local
   IPSW), read `BuildManifest.plist`, range-fetch only the members needed, decrypt the AEA root and
   SystemOS, extract the dyld shared cache and `libLaunchServicesSupport`, and build the iSC
   container.
2. **Build image** — write the combined System + Data + Preboot APFS disk and the Gatehouse ESP.
3. **Write to disk** — copy to a file or a physical block device.
4. **Run** — `boot_lantern.sh` under QEMU/Lantern, or print `Restart and Good luck!` for bare metal.

State, logs and extracted members live under `build/bnr/` (gitignored). `26A428` is the known-good
build. The rest of this section is the same pipeline manually.

### The short path

```sh
make -C gatehouse                 # also builds Trestle's COFF library
./lantern/build-reims-aarch64.sh
make -C service kernel && make -C service
ROOTIMG=/path/to/combined_build.img ROOTFMT=raw ./boot_lantern.sh
```

The account is **`nvme` / `nvme`**. `boot_lantern.sh` defaults to `SVC=1 OCC=1 HOST=0 INPUT=usb`:
the co-located service is time-shared onto XNU's core 0 with no pinning and no extra vCPU, and it
consumes the Lantern mailbox itself with no host process.

## Running on QEMU

### 1. Gatehouse and the ESP

```sh
make -C gatehouse

mkdir -p build/esp/EFI/BOOT build/esp/gatehouse
python3 gatehouse/dt/build_adt.py -o build/esp/gatehouse/gatehouse.adt \
    --cpus 6 --gsrp syscfg
cp gatehouse/BOOTAA64.EFI build/esp/EFI/BOOT/BOOTAA64.EFI
cp gatehouse/BOOTAA64.EFI build/esp/gatehouse/BOOTAA64.EFI
cp gatehouse/config.txt build/esp/gatehouse/config.txt
cp kernel/kernelcache.release.vma2.kc build/esp/gatehouse/kernel
cp kernel/trustcache.release.vma2 build/esp/gatehouse/trustcache

rm -f build/esp.img
truncate -s 128M build/esp.img
mkfs.vfat -F 32 build/esp.img
mcopy -s -i build/esp.img build/esp/EFI ::/EFI
mcopy -s -i build/esp.img build/esp/gatehouse ::/gatehouse
```

Lantern's ADT nodes, EL2 traps, GPU transport and the virtual root complex are built in by
default. For a diagnostic build without Lantern's host transport, pass `LANTERN=0` to
`make -C gatehouse` and `--no-lantern` (or `LANTERN=0`) to `build_adt.py`. Trestle's virtual PCIe
root complex is always linked; `TRESTLE_TREE=1` only selects Trestle's ADT builder.

`boot_lantern.sh` regenerates the ADT for its `CPUS`, but does **not** rebuild Gatehouse or refresh
the ESP. After a Gatehouse change:

```sh
make -C gatehouse
mcopy -o -i build/esp.img gatehouse/BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
```

### 2. Root disk

`mkcombined` assembles one GPT disk with the iSC partition and a combined System + Data + Preboot
APFS container. `mkimage.sh` is the supported driver:

```sh
(cd tools/mkcombined && go build -o mkcombined .)

SRC=/path/to/System-root.img \
DATA_SRC=/path/to/combined_oobe_done.img \
OUT=/path/to/combined_build.img \
SIZE=42949672960 \
QUIET_OOBE=1 \
./mkimage.sh
```

- `SRC` is the System source image; `DATA_SRC` carries an existing Data volume (account, home,
  first-login state) into the new container. Omit it to start from the installer template.
- `SIZE=40 GiB` is the bring-up size and avoids APFS checkpoint `ENOSPC` under TCG.
- `QUIET_OOBE=1` installs the TCG-only workload toggles (hang detector, Spotlight indexing, and the
  completed Setup Assistant state).
- `SYSTEMOS`, `APPOS`, `PREBOOT_OS`/`PREBOOT_APP` graft the cryptexes; `DYLD` and `LSS` supply the
  shared cache and `libLaunchServicesSupport`. The wizard fills all of them for a fresh IPSW build.
- `DRY=1` walks and overlays without writing, to check the recipe.

**Never point `OUT` at `combined_oobe_done.img`.** That image is the preserved OOBE-complete
desktop reference and is only ever read.

### 3. Lantern service and host

The default boot runs the co-located service, so build its side first:

```sh
./lantern/build-reims-aarch64.sh
make -C service kernel && make -C service
```

`build-reims-aarch64.sh` cross-builds the reims-vgpu fork for the service (and patches the fetched
`metal2vulkan`). The standalone host is only needed for the `HOST=1` bring-up path:

```sh
(cd third_party/reims-vgpu && cargo xtask dist --platform vulkan \
    --profile release --out ../../build/reims-dist-2)
export PKG_CONFIG_PATH="$PWD/build/reims-dist-2/lib/pkgconfig"
make -C lantern/host
```

### 4. Boot

```sh
ROOTIMG=/path/to/combined_build.img ROOTFMT=raw ./boot_lantern.sh
```

`boot_lantern.sh` regenerates the ADT to match `CPUS`, backs guest RAM with a shared file, and
boots QEMU with `-M virt,virtualization=on`. Without `virtualization=on` Gatehouse runs at EL1,
stage 2 is absent and the first GPU access aborts.

Useful variables:

| Variable | Default | Meaning |
|---|---|---|
| `SVC=` | `1` | boot the co-located service; `0` is the XNU-only boot |
| `OCC=` | `1` | time-share the service on XNU's core (overcommit); `0` uses a dedicated bring-up core |
| `HOST=` | `0` | `1` starts the standalone `lantern-host` instead of the service consumer |
| `ROOTIMG=`, `ROOTFMT=` | `combined_lss2.img`, `raw` | root image and format (`raw` or `qcow2`) |
| `CPUS=` | `4` | vCPU count; the ADT and `-smp` are regenerated to match |
| `MEM=`, `TB_SIZE=` | `6G`, `2048` | guest RAM and TCG translation cache (MiB) |
| `INPUT=` | `usb` | `usb`, `tablet`, `mouse`, `keyboard`, `both` or `none` |
| `CONFIG=` | — | `config.txt` to install on the ESP for this boot |
| `QEMU_EXTRA=` | — | extra QEMU arguments, e.g. `-device ramfb` to give Gatehouse a GOP for the boot logo |
| `TAG=` | timestamp | names the run's logs under `build/run/` |
| `MACHINE=` | `qemu-virt` | machine description under `machines/`; use `qemu-virt-gicv2` for the GICv2 boot |

`config.txt` also carries the machine identity: `model=` names the computer, `chip=` names the
processor (empty reports the CPU the machine actually runs on), and `serial-number=` sets the
platform serial. `tools/gensmbios-silicon` generates a serial and writes those keys;
`boot_lantern.sh` rebuilds the device tree from it every boot. See
[`docs/config.md`](docs/config.md) for every key.

### Working with a preserved image

To experiment without touching the OOBE-complete image, boot it through a qcow2 overlay:

```sh
qemu-img create -f qcow2 -F raw \
    -b /path/to/combined_oobe_done.img /path/to/oobe_overlay.qcow2

ROOTIMG=/path/to/oobe_overlay.qcow2 ROOTFMT=qcow2 ./boot_lantern.sh
```

All writes go to the overlay; the base image stays byte-identical.

## Verifying a boot

- **Serial log:** `build/run/serial-$TAG.log`. Gatehouse, XNU, launchd and the service all print
  there. The first GPU access, APFS mount, keybag unlock and session creation are visible.
- **Root complex:** the log prints `pci ecam`, `pci mmio`, `pci msi frame`, `pci passthrough` and
  `pci virtio-blk`; a later boot shows `[ PCI configuration end, bridges 1, devices N ]` and the
  virtual endpoint completing requests.
- **Host screen:** with the Lantern host, `grim` captures the window and QEMU `screendump` is
  blank. With the co-located service, the service's KMS output is QEMU's scanout (the boot-logo
  `ramfb` is a separate display), so the guest desktop appears there.
- **Input automation:** QMP `sendkey` and `input-send-event` drive the guest directly.
- **Offline image inspection:** `apfs-fuse` reads the System/Data volumes read-only;
  `tools/mkcombined/cmd/inspectflags` prints the BSD flags on both sides of every firmlink;
  `inspectvol` prints volume-group membership and feature flags.
- **Guest logs:** the Data volume's `private/var/db/diagnostics` holds the unified log; a tracev3
  reader recovers the userland side.
- **Size gates:** `ci/check-sizes.py` enforces the `lantern-service` on-disk budgets from
  `machines/<target>/budget.json`.

## Bare metal

The hardware floor and porting decisions are in [`docs/baremetal.md`](docs/baremetal.md). The short
version:

- **16 KiB stage-1 granule** is a hard filter; XNU arm64 is 16K-only.
- **PAC** is native on Armv9, or patched to identity at load on A76-class boards.
- **GICv2/v3**: the VMApple XNU binds the SoC's GIC directly (`AppleARMGICv2/v3`); the machine file
  selects the controller and both device trees carry it. Apple Silicon macOS's AIC is a separate
  path.
- **UEFI**, a physical storage controller, xHCI/USB HID, and an open GPU driver.

Trestle's virtual root complex means the board's physical PCIe topology is **not** the guest's.
macOS enumerates Trestle's bridge and Trestle virtio endpoints. A physical NVMe/SATA/USB/SD
controller becomes a `trestle_block_ops` backend; xHCI and USB HID can stay native; a laptop's PS/2
or I2C trackpad needs a Voodoo-family kext. Audio, WiFi and Ethernet can be native kexts or
service-backed devices because they are not required to boot.

The GPU does not move into XNU. A separate tiny Linux guest owns the GPU and scanout, so XNU keeps
the whole SoC — one vCPU, never pinned, time-shared onto a physical core; a static musl `/init`,
one DRM driver and one Vulkan ICD; per-target `tinyconfig` fragments and numeric CI gates for idle
wakeups, RSS, frame-submit p99, doorbell latency and image size. RK3588 (PanVK) and Raspberry Pi 5
(V3DV) are the first two target directories.

## Repository layout

```
gatehouse/        UEFI bootloader + EL2 runtime; dt/build_adt.py; src/patch.c; src/pci.c
trestle/          portable platform layer, virtual PCIe root complex, virtio, devices
lantern/          paravirtual GPU host (reims-vgpu consumer)
service/          the co-located Linux GPU service (kernel, /init, initramfs)
machines/         per-board source of truth: machine.toml plus the service's
                  Linux fragment, Mesa ICD and size budget
kexts/            Gatehouse-time kext injection and the macOS-side kexts
tools/mkcombined/ image assembly; firmlink-flag repair; inspectflags/inspectvol
tools/quiet-oobe/ TCG-only hang/Spotlight toggles
ci/               gates (build/test/boot) and size-gate checks
qemu/             run.sh and GDB helpers
docs/             bring-up, Lantern, two-guest, bare metal, IPSW, kexts and backends
docs/branches.md  the branch ladder, gates and merge windows
docs/branding/    logo, lockups, icons, boot art and their usage rules
kernel/           extracted Apple images (not in git)
```

## Documentation

- [`docs/bringup.md`](docs/bringup.md) — boot narrative, evidence and guest diagnostics
- [`docs/lantern.md`](docs/lantern.md) — Lantern/PVG architecture
- [`docs/two-guest.md`](docs/two-guest.md) — XNU + service under Gatehouse, overcommit and the
  mailbox contract
- [`docs/lantern-service.md`](docs/lantern-service.md) — mini Linux GPU guest, scheduling contract
  and budgets
- [`docs/baremetal.md`](docs/baremetal.md) — hardware floor, PAC, GIC, virtual root complex and
  the bare-metal plan
- [`docs/backends.md`](docs/backends.md) — adding a virtio device class or a physical backend
- [`docs/kexts.md`](docs/kexts.md) — writing, building and injecting a HackintARM kext
- [`docs/config.md`](docs/config.md) — `\gatehouse\config.txt`
- [`docs/ipsw.md`](docs/ipsw.md) — restore image extraction
- [`docs/branches.md`](docs/branches.md) — branch ladder, CI gates and merge windows
- [`trestle/docs/design.md`](trestle/docs/design.md) — Trestle device models
- [`LICENSING.md`](LICENSING.md) — mixed-licence policy

## Contributing

Issues and pull requests are welcome. Two rules keep the tree usable:

- **Do not commit Apple binaries.** `kernel/`, decrypted images and extracted trust caches stay out
  of git.
- **Keep the layers honest.** Gatehouse/Trestle code must run unchanged on real hardware: no
  QEMU-only registers, no host-only assumptions. If a change is a shelf-only shortcut, say so in
  the patch and in the docs.

Where a change belongs:

- **Platform description:** a new `machines/<id>/machine.toml`, not code. See
  [`machines/README.md`](machines/README.md).
- **A physical device behind virtio:** a `trestle_block_ops` or `trestle_virtio_ops` backend. See
  [`docs/backends.md`](docs/backends.md).
- **A macOS-side driver or fixup:** an injected kext. See [`docs/kexts.md`](docs/kexts.md).
- **The GPU:** Lantern and the co-located service, not XNU. See [`docs/lantern.md`](docs/lantern.md).

Build checks before sending a change: `ci/build.sh` (and no new warnings) and, once it passes,
`ci/test.sh`; add a QEMU boot with a `TAG=` so the serial log exists. For image-side changes,
`DRY=1 ./mkimage.sh` first. Pull requests land on `experimental` during a merge window; CI promotes
a green `experimental` to `testing` and a green `testing` to `main`. See
[`docs/branches.md`](docs/branches.md) for the ladder and the gates.

## License

Everything HackintARM authors is **GPL-2.0-or-later**. Acidanthera kexts are GPL-3.0-or-later and
combine with the core under GPLv3 terms; Linux `GPL-2.0-only` code is kept isolated. The full
policy is in [`LICENSING.md`](LICENSING.md); the GPLv2 text is in [`LICENSE`](LICENSE).

Lantern vendors `reims-vgpu`, dual-licensed `GPL-2.0-or-later OR LGPL-3.0-or-later`; the GPL option
is compatible with this tree.

## Disclaimer

HackintARM is not affiliated with, endorsed by, or supported by Apple Inc. “macOS”, “Apple
Silicon” and related marks belong to Apple. The project ships no Apple code or images: you supply
your own copy of macOS, and Apple's software licence permits running macOS only on Apple-branded
hardware. This project exists for research and education — use it on hardware you own, and respect
the licences of everything it links against.

## Credits

- [reims-vgpu](https://github.com/steelbrain/reims-vgpu) — the paravirtual GPU model behind Lantern.
- [Acidanthera](https://github.com/acidanthera) — the kexts and the Lilu/WhateverGreen lineage.
- EDK2/AAVMF, QEMU, Mesa (llvmpipe/lavapipe) and the Linux kernel.
- [Build'n Run](third_party/buildnrun) — the IPSW-to-image wizard.
- The HackintARM mark and brand pack were drawn for this project; see
  [`docs/branding/LOGO.md`](docs/branding/LOGO.md).