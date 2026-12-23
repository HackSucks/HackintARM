# Introduction

**HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware.**
It is not a virtual machine product and it does not require Apple's
Virtualization.framework or hypervisor. The macOS kernel runs as the guest of
a small HackintARM platform stack that presents the machine macOS expects to
find.

The reference target is QEMU `virt`, where the complete desktop works today.
The same Gatehouse, Trestle, Lantern, kexts and machine-description architecture
is the base for physical AArch64 boards.

!!! warning "Project status: experimental"

    - **Working now:** macOS 27.0 (26A428) and 27.3 (26C62) on QEMU `virt`,
      through Setup Assistant, login, WindowServer, Dock, Finder and System
      Settings.
    - **Bring-up / hardware testing needed:** Raspberry Pi 5 has board
      detection, runtime CPU topology/ADT rewriting, SD/NVMe and RP1 USB
      HID/mass-storage backends, a V3DV service build and a bare-metal image
      install flow written and simulator-tested, but no physical boot has been
      completed yet. `rk3588` is still a planned machine description.
    - **Not yet supported:** audio, WiFi, Ethernet, laptop PS/2/I2C input,
      iCloud/App Store activation and other SEP-gated services.

## What HackintARM is not

- It is **not** a virtual machine application like UTM or Parallels. On the
  QEMU reference target, QEMU emulates the CPU and board; Gatehouse and Trestle
  are the firmware and EL2 platform that macOS boots on. On real hardware,
  Gatehouse runs from UEFI and Trestle runs at EL2 directly on the SoC.
- It is **not** a clone of OpenCore. The bootloader plays the role of iBoot for
  the VMApple platform: it builds an Apple device tree (ADT), supplies the
  trust cache and boot arguments, and patches the kernel collection in memory.
- It does **not** modify Apple's files on disk. The kernel collection and disk
  images stay pristine; fixups, kext injection and platform state are applied
  in memory at boot.

## How it works

```text
EDK2 / UEFI firmware
  └─ Gatehouse (UEFI application)
       ├─ builds the ADT, NVRAM, trust cache and boot_args
       ├─ injects small kexts into an in-memory auxiliary kernel collection
       └─ enters EL2 and starts Trestle
            ├─ stage 2 memory translation and MMIO traps
            ├─ virtual PCIe root complex and virtio devices
            ├─ Lantern PVG windows and interrupts
            └─ cooperative scheduler for lantern-service
                 ├─ XNU at EL1 (stock VMApple kernel collection)
                 │    └─ launchd → Setup Assistant → WindowServer → desktop
                 └─ lantern-service at EL1 (tiny Linux guest)
                      └─ reims-vgpu → Vulkan → display scanout
```

### The components

| Component | Location | Role |
|---|---|---|
| **Gatehouse** | `gatehouse/` | UEFI bootloader and EL2 loader. Builds the platform description, loads the kernel collection, patches it in memory and runs Trestle. |
| **Trestle** | `trestle/` | Platform library running at EL2: virtual PCIe root complex, virtio transport and device models, NVRAM, RTC, xART/AES accelerator, GIC support, stage 2 and the service scheduler. |
| **Lantern** | `lantern/` | Paravirtual GPU bridge. Implements the VMApple PVG contract using reims-vgpu and renders through a Vulkan backend. |
| **lantern-service** | `service/` | A tiny Linux guest co-located beside XNU. It owns reims-vgpu and the display scanout (KMS) and time-shares a core with XNU. |
| **Kexts** | `kexts/` | Freestanding macOS kernel extensions injected at boot: `HackintARMFixup`, `Stevedore` and `TrestleSEP`. |
| **Machines** | `machines/` | Data-driven board descriptions: GIC, CPU clusters, memory windows, PCIe layout and identity. |
| **buildnrun** | `buildnrun`, `bnr/` | The build-and-run wizard that takes a machine from a clean checkout to a booting macOS desktop. |

## What is different from an x86 Hackintosh?

An x86 Hackintosh boots macOS on PC hardware using OpenCore and a collection
of kexts that emulate Apple's SMC and platform devices. Apple Silicon uses a
different firmware model: no PC BIOS, no ACPI for macOS, a device tree (ADT)
and a kernel collection that expects Apple's virtual platform (VMApple).

HackintARM therefore provides:

- **Gatehouse**, playing the part of iBoot's platform setup for VMApple;
- **Trestle**, providing the Apple virtual platform devices and virtual PCIe
  layout;
- **Lantern + lantern-service**, providing the paravirtual GPU and display;
- **injected kexts** for the few macOS-side fixups that cannot live in the
  platform layer.

The configuration file, `\gatehouse\config.txt`, is the user-facing equivalent
of a bootloader configuration plist. It is much smaller because the hardware
description lives in per-machine data files instead of a generic configuration
tree.

## Current support at a glance

| | QEMU `virt` | Physical boards |
|---|---|---|
| Boot to kernel | <span class="status-ok">Working</span> | <span class="status-partial">Pi 5 bring-up code, untested on hardware</span> |
| Setup Assistant and login | <span class="status-ok">Working</span> | <span class="status-planned">Not yet</span> |
| WindowServer / Metal / display | <span class="status-ok">Working</span> | <span class="status-planned">Not yet</span> |
| Keyboard and mouse | <span class="status-ok">USB HID</span> | <span class="status-partial">Pi 5 RP1 USB HID backend (no hubs), simulator-tested</span> |
| Storage | <span class="status-ok">virtio-blk</span> | <span class="status-partial">Pi 5 SD/NVMe/USB mass storage (BOT, no UAS/hubs), simulator-tested</span> |
| Audio / WiFi / Ethernet | <span class="status-no">Not supported</span> | <span class="status-no">Not supported</span> |
| Build and run via buildnrun | <span class="status-ok">Supported</span> | <span class="status-partial">Pi 5 image build/install flow; untested on hardware</span> |

See [What Works](../reference/what-works.md) for the complete status matrix and
[Supported Devices](supported-devices.md) for the device-by-device list.

## Where to go next

1. [Hardware Requirements](hardware-requirements.md) — what the host and a
   future board need.
2. [Installation Guide](../installation/installation-guide.md) — build and boot
   with `buildnrun`.
3. [config.txt Reference](../configuration/config-reference.md) — tune the boot.
4. [Troubleshooting](../reference/troubleshooting.md) — solve common problems.

## Legal

HackintARM is licensed under **GPL-2.0-or-later**. It is not affiliated with,
endorsed by, or supported by Apple Inc. macOS and Apple Silicon are trademarks
of Apple. You must supply your own copy of macOS and should only use HackintARM
on hardware you own, in line with Apple's license and the law.
