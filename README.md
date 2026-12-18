# HackintARM

**Run macOS on ARM computers Apple never made.**

HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware. It
isn't a virtual machine and it doesn't use Apple's hypervisor: a small
bootloader and platform layer sit underneath macOS and present the machine it
expects to find.

![macOS desktop running under HackintARM](docs/desktop.png)

## Where things stand

HackintARM is **experimental**. Today it runs macOS 27 under QEMU, and the
whole desktop works: Setup Assistant, login, the Dock, Finder, System
Settings, graphics, and keyboard and mouse input. Both 27.0 and 27.3 boot.

Next up is the same boot on a physical board. That's mostly board support and
device drivers now, not new architecture.

Still to come:

- Booting on real hardware (the first bring-up target)
- Laptop keyboard and trackpad drivers
- Audio, WiFi and Ethernet

It's not a finished installer or a supported product, so expect rough edges.
Apple's files are never changed on disk; all patches happen in memory as
macOS loads.

## What's inside

| Part | What it does |
|---|---|
| **Gatehouse** | The UEFI bootloader. Loads macOS's kernel and hands off to it. |
| **Trestle** | The platform layer. Supplies the devices and PCIe layout macOS expects. |
| **Lantern** | The graphics bridge. Turns macOS's graphics protocol into Vulkan on your real GPU. |
| **lantern-service** | A small Linux helper that owns the GPU and screen on real boards. |
| **Kexts** | Little macOS drivers that Gatehouse adds at boot. |
| **Machines** | One description file per supported board. |

## Getting started

You'll need a Linux PC with QEMU, EDK2 AAVMF firmware, Go, Rust and a Vulkan
driver, plus 8 GiB of RAM or more. You also supply your own macOS restore
image (IPSW) from Apple; this repo contains no Apple software.

Then run the wizard:

```sh
./buildnrun
```

It downloads the restore image, builds the disk and boot partition, and can
boot the result in QEMU for you. When macOS comes up, sign in with username
`nvme` and password `nvme`.

The first boot can take a long time, so a spinner or a black screen usually
means it's still working rather than stuck.

## Running on real hardware

The goal is for the same code to boot on actual ARM boards. A board needs:

- 16 KiB page support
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
for the restore-image wizard, and the EDK2/AAVMF, QEMU, Mesa and Linux
projects.

## License and disclaimer

HackintARM is licensed under **GPL-2.0-or-later**. See [`LICENSE`](LICENSE) and
[`LICENSING.md`](LICENSING.md).

It is not affiliated with, endorsed by, or supported by Apple Inc. macOS and
Apple Silicon are trademarks of Apple. You must supply your own copy of macOS,
and should only use this on hardware you own, in line with Apple's license and
the law.
