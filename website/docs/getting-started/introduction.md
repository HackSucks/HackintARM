# Introduction

**HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware.**
It is not a VM app and it does not need Apple's Virtualization.framework or
hypervisor. macOS runs as a guest of a small HackintARM platform stack that
pretends to be the Apple machine macOS expects.

QEMU `virt` is the reference target, and the complete desktop works there
today. The same Gatehouse, Trestle, Lantern, kexts and machine-description
design is the base for physical AArch64 boards.

!!! warning "Project status: experimental"

    - **Working now:** macOS 27.0 (26A428) and 27.3 (26C62) on QEMU `virt` —
      Setup Assistant, login, WindowServer, Dock, Finder and System Settings.
    - **Bring-up / needs hardware testing:** Raspberry Pi 4 and Pi 5 have
      board detection, runtime CPU topology/ADT rewriting, SD/NVMe and
      RP1/VL805 USB HID/mass-storage backends, a V3DV service build and a
      bare-metal image install flow. All of that is simulator-tested, not yet
      booted on a real board. `rk3588` is still a planned machine description.
    - **Not yet supported:** audio, WiFi, Ethernet, laptop PS/2/I2C input,
      iCloud/App Store activation and other SEP-gated services.

## What HackintARM is not

- **Not a VM application** like UTM or Parallels. On QEMU, QEMU emulates the
  CPU and board, while Gatehouse and Trestle are the firmware and EL2 platform
  macOS boots on. On real hardware they run directly on the SoC.
- **Not an OpenCore clone.** The bootloader plays iBoot's role for VMApple: it
  builds the Apple device tree (ADT), supplies the trust cache and boot
  arguments, and patches the kernel collection in memory.
- **Not a disk patcher.** Apple's files stay pristine on disk. Fixups, kext
  injection and platform state happen in memory at boot.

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

### The parts

| Part | Where | Job |
|---|---|---|
| **Gatehouse** | `gatehouse/` | UEFI bootloader and EL2 loader. Builds the platform description, loads the kernel collection, patches it in memory and starts Trestle. |
| **Trestle** | `trestle/` | EL2 platform: virtual PCIe, virtio transport/devices, NVRAM, RTC, xART/AES accelerator, GIC support, stage 2 and the service scheduler. |
| **Lantern** | `lantern/` | Paravirtual GPU bridge. Implements the VMApple PVG contract with reims-vgpu and renders through Vulkan. |
| **lantern-service** | `service/` | Tiny Linux guest co-located with XNU. It owns reims-vgpu and KMS scanout, and time-shares a core with XNU. |
| **Kexts** | `kexts/` | Small injected macOS drivers: `HackintARMFixup`, `Stevedore` and `TrestleSEP`. |
| **Machines** | `machines/` | Data-driven board descriptions: GIC, CPU clusters, memory windows, PCIe layout and identity. |
| **buildnrun** | `buildnrun`, `bnr/` | The build-and-run wizard that takes a checkout to a booting macOS desktop. |

## What is different from an x86 Hackintosh?

An x86 Hackintosh boots macOS on PC hardware with OpenCore and kexts that
fake Apple's SMC and platform devices. Apple Silicon is different: no PC BIOS,
no ACPI for macOS, a device tree (ADT), and a kernel collection built for
Apple's virtual VMApple platform.

So HackintARM supplies:

- **Gatehouse**, doing iBoot's platform setup for VMApple;
- **Trestle**, providing the Apple virtual devices and PCIe layout;
- **Lantern + lantern-service**, providing the paravirtual GPU and display;
- **injected kexts** for the few macOS-side bits that cannot live in the
  platform layer.

The config file is just `\gatehouse\config.txt`. It is tiny compared with an
OpenCore setup because the hardware lives in per-machine data files instead of
a giant config tree.

## Current support at a glance

| | QEMU `virt` | Physical boards |
|---|---|---|
| Boot to kernel | <span class="status-ok">Working</span> | <span class="status-partial">Pi 4/5 bring-up, untested on hardware</span> |
| Setup Assistant and login | <span class="status-ok">Working</span> | <span class="status-planned">Not yet</span> |
| WindowServer / Metal / display | <span class="status-ok">Working</span> | <span class="status-planned">Not yet</span> |
| Keyboard and mouse | <span class="status-ok">USB HID</span> | <span class="status-partial">Pi 4/5 RP1/VL805 USB HID (USB 2 hubs), simulator-tested</span> |
| Storage | <span class="status-ok">virtio-blk</span> | <span class="status-partial">Pi 4/5 SD/NVMe/USB mass storage (BOT, no UAS), simulator-tested</span> |
| Audio / WiFi / Ethernet | <span class="status-no">Not supported</span> | <span class="status-no">Not supported</span> |
| buildnrun flow | <span class="status-ok">Supported</span> | <span class="status-partial">Pi 4/5 image build/install flow; untested on hardware</span> |

See [What Works](../reference/what-works.md) for the full matrix and
[Supported Devices](supported-devices.md) for the device list.

## Where next?

1. [Hardware Requirements](hardware-requirements.md) — what you need to build and run.
2. [Installation Guide](../installation/installation-guide.md) — build and boot with `buildnrun`.
3. [config.txt Reference](../configuration/config-reference.md) — tune the boot.
4. [Troubleshooting](../reference/troubleshooting.md) — fix common problems.

## Legal bit

HackintARM is licensed under **GPL-2.0-or-later**. It is not affiliated with,
endorsed by, or supported by Apple Inc. macOS and Apple Silicon are trademarks
of Apple. Supply your own copy of macOS and only use HackintARM on hardware
you own.
