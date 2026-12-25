# HackintARM

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/branding/svg/lockup-horizontal-white.svg">
    <img alt="HackintARM" src="docs/branding/svg/lockup-horizontal-black.svg" width="440">
  </picture>
</p>

**Run macOS on ARM computers Apple never made.**

HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware. It
isn't a virtual machine and it doesn't use Apple's hypervisor: a small
bootloader and platform layer sit underneath macOS and present the machine it
expects to find.

<p align="center">
  <a href="https://github.com/HackSucks/HackintARM/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/HackSucks/HackintARM/actions/workflows/ci.yml/badge.svg?branch=experimental"></a>
  <a href="https://hacksucks.github.io/HackintARM/"><img alt="Wiki" src="https://img.shields.io/badge/wiki-GitHub%20Pages-blue"></a>
  <a href="https://github.com/HackSucks/HackintARM/releases"><img alt="Latest pre-release" src="https://img.shields.io/github/v/release/HackSucks/HackintARM?include_prereleases&label=pre-release&color=blue"></a>
  <img alt="Status: experimental" src="https://img.shields.io/badge/status-experimental-orange">
  <img alt="Platform: AArch64" src="https://img.shields.io/badge/platform-AArch64-informational">
  <img alt="macOS 27.0 and 27.3" src="https://img.shields.io/badge/macOS-27.0%20%7C%2027.3-blueviolet">
  <a href="LICENSE"><img alt="License: GPL-2.0-or-later" src="https://img.shields.io/github/license/HackSucks/HackintARM?color=blue"></a>
</p>

![macOS desktop running under HackintARM](docs/desktop.png)

## Where things stand

HackintARM is **experimental**. Today it runs macOS 27 under QEMU, and the
whole desktop works: Setup Assistant, login, the Dock, Finder, System
Settings, graphics, and keyboard and mouse input. Both 27.0 and 27.3 boot.

New: Raspberry Pi 4 and Pi 5 bring-up code (SD, NVMe, USB, V3DV). Passes
simulator tests, not yet run on a board. [Testers welcome](https://github.com/HackSucks/HackintARM/issues/1).

The next step is the same boot on a physical board. That's mostly board
support and device drivers now, not new architecture.

Still to come:

- Booting on real hardware (Raspberry Pi 4 and Pi 5 are the first bring-up targets)
- Laptop keyboard and trackpad drivers
- Audio in macOS (the bootloader can play a `startup.wav`/`startup.mp3`), WiFi and Ethernet

It's not a finished installer or a supported product, so expect rough edges.
Apple's files are never changed on disk; all patches happen in memory as
macOS loads.

## What's inside

| Part | What it does |
|---|---|
| **Gatehouse** | The UEFI bootloader: graphical boot picker, EFI chainloader, startup sound, macOS kernel handoff. |
| **Trestle** | The platform layer. Supplies the devices and PCIe layout macOS expects. |
| **Lantern** | The graphics bridge. Turns macOS's graphics protocol into Vulkan on your real GPU. |
| **lantern-service** | A small Linux guest that owns the GPU, display scanout and rendering. |
| **Kexts** | Little macOS drivers that Gatehouse adds at boot. |
| **Machines** | One description file per supported board. |

## Getting started

You'll need a Linux PC with QEMU and EDK2 AAVMF firmware, Go, Rust (with the
`aarch64-unknown-linux-musl` target), clang/lld, cmake, libuuid and libbsd
development files (`uuid-dev` and `libbsd-dev` on Debian/Ubuntu), rsync, the
`aarch64-linux-gnu-` cross toolchain, mtools and dosfstools, Python 3 with venv,
and a Vulkan driver, plus 8 GiB of RAM or more. The wizard builds cctools-port's
`aarch64-apple-darwin-ld` (needed for the injected kexts) and its libdispatch
dependency from source into `build/cctools`; you do not need to install
cctools-port separately. This repo contains no Apple software.

Then run the wizard:

```sh
./buildnrun
```

It fetches the service and GPU build inputs, builds the Linux service, the
reims-vgpu library and the injected kexts, downloads the restore image, and
assembles the disk and ESP. Choose **Run** and it boots the result in QEMU.
When macOS comes up, complete Setup Assistant and choose your own username and
password like on any Mac, then sign in with those credentials.
The standalone `lantern/host` launcher is legacy; the co-located service is
what the wizard and default harness use.

The first boot can take a long time, so a spinner or a black screen usually
means it's still working rather than stuck.

## Running on real hardware

The goal is for the same code to boot on actual ARM boards. A board needs:

- 16 KiB stage-1 page support, or a 4K-only CPU (Gatehouse's incremental
  shadow page tables are automatic)
- EL2 virtualization
- PAC support (or a CPU the PAC patch path handles)
- GICv2 or GICv3
- UEFI, or another way to start the loader
- A GPU with a working Vulkan driver

macOS never sees the board's real PCIe layout. Trestle hides it behind a
virtual one, and storage and other boot-critical hardware plug in as
backends. Details are in [`docs/baremetal.md`](docs/baremetal.md) and
[`machines/README.md`](machines/README.md).

## Learn more

- [The HackintARM Wiki](https://hacksucks.github.io/HackintARM/): installation guide, `config.txt`, supported devices and troubleshooting
- [`docs/bringup.md`](docs/bringup.md): how the QEMU boot works
- [`docs/config.md`](docs/config.md): boot options (CPUs, RAM, resolution)
- [`docs/ipsw.md`](docs/ipsw.md): getting the macOS restore image
- [`docs/lantern.md`](docs/lantern.md): graphics and the GPU service
- [`docs/backends.md`](docs/backends.md): adding devices and hardware backends
- [`docs/kexts.md`](docs/kexts.md): building and injecting macOS kexts
- [`docs/baremetal.md`](docs/baremetal.md): hardware requirements and board plan
- [`docs/branches.md`](docs/branches.md): branches, CI and merge windows

## Contributing

Issues and pull requests are welcome! Before sending a change, please run
`ci/build.sh` and `ci/test.sh`. And please don't commit Apple binaries,
decrypted images or trust caches.

## Credits

Thanks to [reims-vgpu](https://github.com/steelbrain/reims-vgpu) for the
paravirtual GPU backend, [Acidanthera](https://github.com/acidanthera) for the
kexts and the Lilu/WhateverGreen lineage, [Build'n Run](third_party/buildnrun)
for the restore-image wizard, [minimp3](third_party/minimp3) for startup-sound
MP3 decoding, and the EDK2/AAVMF, QEMU, Mesa and Linux projects.

## License and disclaimer

HackintARM is licensed under **GPL-2.0-or-later**. See [`LICENSE`](LICENSE) and
[`LICENSING.md`](LICENSING.md).

It is not affiliated with, endorsed by, or supported by Apple Inc. macOS and
Apple Silicon are trademarks of Apple. You must supply your own copy of macOS,
and should only use this on hardware you own, in line with Apple's license and
the law.
