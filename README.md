<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/branding/svg/lockup-horizontal-cream.svg">
    <img src="docs/branding/svg/lockup-horizontal-black.svg" alt="HackintARM" width="620">
  </picture>
</p>

<p align="center">
  <b>Run macOS on non-Apple Arm hardware.</b><br>
  A UEFI bootloader, a small EL2 platform, and a paravirtual GPU service for AArch64 machines.
</p>

<p align="center">
  <a href="LICENSE"><img alt="License: GPL-2.0-or-later" src="https://img.shields.io/badge/license-GPL--2.0--or--later-blue.svg"></a>
  <img alt="Platform: AArch64" src="https://img.shields.io/badge/platform-AArch64-informational.svg">
  <img alt="Status: complete" src="https://img.shields.io/badge/status-complete-brightgreen.svg">
</p>

<p align="center">
  <img src="docs/desktop.png" alt="macOS desktop running under HackintARM" width="920">
</p>

HackintARM boots Apple's signed macOS kernel collection on AArch64 hardware Apple
never supported. It is not a virtual machine and it does not use Apple's
hypervisor. Gatehouse loads the system at EL2, Trestle supplies the platform
macOS expects, and Lantern provides graphics through Vulkan.

The QEMU reference target is complete: macOS 27 boots through Setup Assistant,
login, WindowServer and a usable desktop. The same loader, platform and GPU
architecture is the basis for physical boards; board-specific backends and
hardware requirements are documented separately.

> **Status:** complete for the QEMU reference target. CI builds and tests every
> change, and publishes the resulting artifacts as a GitHub pre-release when a
> build reaches `main`.

## Status

| Area | State |
|---|---|
| UEFI boot, signed kernel collection, in-memory fixups | ✅ |
| GICv2 and GICv3, IOKit, BSD, APFS, `launchd` | ✅ |
| Setup Assistant, login, WindowServer and desktop | ✅ |
| Lantern graphics and one-display boot | ✅ on QEMU |
| USB keyboard, mouse and tablet input | ✅ |
| Virtual PCIe root complex and virtio storage | ✅ |
| Version-portable restore-image and kernel path | ✅ 27.0 and 27.3 boot |
| CI-built pre-release artifacts | ✅ published from `main` |
| Physical-board boot | 🧭 board porting path documented |
| Laptop PS/2 and I2C trackpad | — optional hardware extension |
| Audio, WiFi and Ethernet | — optional hardware extension |

The core architecture and QEMU reference target are complete. Board-specific
ports, optional device backends and driver work follow the paths in
[`docs/baremetal.md`](docs/baremetal.md) and
[`docs/backends.md`](docs/backends.md).

## Features

- **Retail macOS.** Boots the signed VMApple kernel collection; the kernel and
  kexts are patched in memory, never on disk.
- **No Apple hypervisor.** Gatehouse and Trestle run at EL2; XNU runs at EL1.
- **A virtual root complex.** macOS sees a GPEX-shaped PCIe bridge and Trestle
  virtio devices, not the board's physical PCIe topology.
- **Version-portable.** Restore-image members come from the release manifest,
  kernel fixups resolve symbols and instruction shapes, and the boot layout
  adapts to the image size, so a new VMApple release does not need a new set of
  hardcoded offsets.
- **A small device boundary.** New storage or network hardware is a backend;
  new virtio classes reuse the existing transport.
- **A real GPU.** Lantern speaks Apple's paravirtual graphics protocol and
  translates it through Vulkan.
- **One display.** Firmware, the HackintARM splash, verbose boot and the
  desktop share one scanout.
- **No host process by default.** The co-located Linux service owns the GPU and
  scanout, time-shared onto XNU's core without pinning.

## Architecture

```
UEFI
 └─ Gatehouse                 load the kernel collection, build the platform
     └─ Trestle at EL2        ADT, stage 2, traps, virtual PCIe + virtio
         └─ XNU at EL1        macOS kernel, IOKit, BSD, APFS, WindowServer
             └─ Lantern       VMApple GPU protocol → Vulkan → display
```

| Component | Role |
|---|---|
| **Gatehouse** | UEFI loader and EL2 runtime: kernel loading, fixups, ADT, NVRAM, stage 2, boot handoff. |
| **Trestle** | Portable platform layer: device models, virtual PCIe root complex, virtio transport and machine descriptions. |
| **Lantern** | Paravirtual GPU host: Apple's graphics protocol translated to Vulkan. |
| **lantern-service** | Small Linux guest that owns the GPU and scanout on bare metal. |
| **Kexts** | Gatehouse-injected macOS drivers and fixups. |
| **Machines** | Per-board hardware descriptions and service configuration. |

A board is described by `machines/<id>/machine.toml`. A new device is a Trestle
virtio class plus a hardware backend, or a macOS kext for hardware outside that
model. See [`docs/backends.md`](docs/backends.md) and
[`docs/kexts.md`](docs/kexts.md).

## Requirements

- A Linux host with QEMU, EDK2 AAVMF, Go, Rust and a Vulkan driver
- 8 GiB of RAM or more
- A decrypted macOS VMApple restore image
- `kernel/` with the extracted kernel collection and trust cache

The restore image is not included. See [`docs/ipsw.md`](docs/ipsw.md) for how to
extract it.

## Installation

The easiest path is the Build'n Run wizard:

```sh
./buildnrun
```

It downloads the restore image, builds the disk and ESP, and can boot the
result under QEMU.

Each successful `main` build also publishes its CI artifacts as a pre-release
on the [GitHub Releases page](https://github.com/HackSucks/HackintARM/releases),
with GitHub-generated release notes and a `SHA256SUMS` file.

To do the same by hand:

```sh
make -C gatehouse

./lantern/build-reims-aarch64.sh
make -C service kernel && make -C service

ROOTIMG=/path/to/combined.img ROOTFMT=raw ./boot_lantern.sh
```

The default account is **`nvme` / `nvme`**. The first boot under TCG can take a
long time; a spinner or a black frame is not a hang.

## Bare metal

The same code is intended to boot on real AArch64 boards. A board needs:

- 16 KiB page support
- EL2 virtualization
- PAC, or a CPU supported by the PAC patch path
- GICv2 or GICv3
- UEFI or another way to start the loader
- a GPU with a usable Vulkan driver

The physical PCIe topology is hidden behind Trestle's virtual root complex.
Storage and other boot-critical devices become Trestle backends; laptop PS/2 or
I2C input is a native kext port. See
[`docs/baremetal.md`](docs/baremetal.md) and
[`machines/README.md`](machines/README.md).

## Documentation

- [`docs/baremetal.md`](docs/baremetal.md) — hardware requirements and board plan
- [`docs/bringup.md`](docs/bringup.md) — how the QEMU boot works
- [`docs/lantern.md`](docs/lantern.md) — graphics and the GPU service
- [`docs/backends.md`](docs/backends.md) — adding virtio devices and hardware backends
- [`docs/kexts.md`](docs/kexts.md) — building and injecting macOS kexts
- [`docs/config.md`](docs/config.md) — boot configuration
- [`docs/ipsw.md`](docs/ipsw.md) — extracting the macOS restore image
- [`docs/branches.md`](docs/branches.md) — branches, CI, merge windows and pre-releases

## Contributing

Issues and pull requests are welcome. Before sending a change, run:

```sh
ci/build.sh
ci/test.sh
```

Do not commit Apple binaries, decrypted images or trust caches. The tree must
stay buildable for a machine the loader can actually boot.

## Credits

- [reims-vgpu](https://github.com/steelbrain/reims-vgpu) — the paravirtual GPU backend
- [Acidanthera](https://github.com/acidanthera) — kexts and the Lilu/WhateverGreen lineage
- EDK2/AAVMF, QEMU, Mesa and the Linux kernel
- [Build'n Run](third_party/buildnrun) — the restore-image wizard

## License

HackintARM is licensed under **GPL-2.0-or-later**. See [`LICENSE`](LICENSE) and
[`LICENSING.md`](LICENSING.md).

## Disclaimer

HackintARM is not affiliated with, endorsed by, or supported by Apple Inc.
macOS and Apple Silicon are trademarks of Apple. You must supply your own copy
of macOS. Use this project only on hardware you own and in accordance with
Apple's licence and all applicable laws.