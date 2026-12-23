# Supported Devices

This page is the device compatibility list for HackintARM. It is split into
**what boots today** (QEMU `virt`), **bring-up code waiting for hardware
testing** (Raspberry Pi 5) and **what is planned for physical boards**.

!!! warning "QEMU is the only validated boot"

    The only end-to-end bootable target today is the **QEMU `virt` reference
    machine** on an x86-64 Linux host. The Raspberry Pi 5 machine description
    and board backends (SD, NVMe, RP1 USB HID and USB mass storage) are
    implemented and simulator-tested, but no physical Pi 5 boot has been
    completed yet. The first hardware boot is bring-up work.

## Status legend

| Badge | Meaning |
|---|---|
| <span class="status-ok">Supported</span> | Implemented, exercised, and part of the working reference boot |
| <span class="status-partial">Partial / dev</span> | Implemented or testable in a limited configuration; not a finished user feature |
| <span class="status-planned">Planned</span> | Design exists, machine description or porting path is documented, no working boot yet |
| <span class="status-no">Not supported</span> | Not implemented, not validated, or explicitly out of scope |

## Boot targets and machines

| Machine / board | Role | Boot status | Notes |
|---|---|---|---|
| `qemu-virt` | QEMU `virt` with GICv3, VMApple identity | <span class="status-ok">Supported</span> | Default target. Full desktop with macOS 27.0 and 27.3. |
| `qemu-virt-gicv2` | QEMU `virt` with GICv2 + GICv2m | <span class="status-partial">Developer test target</span> | Proves the GICv2 path before Pi 5; not selectable in the buildnrun choices. |
| `avp` | Reference Apple virtual platform windows | <span class="status-partial">Design reference</span> | The VMApple device-tree shape Trestle emulates; not a bootable target on its own. |
| `pi5` | Raspberry Pi 5 / BCM2712 | <span class="status-partial">Bring-up (untested on hardware)</span> | Machine description, GICv2, runtime CPU topology/ADT rewriting, SD/NVMe, RP1 USB HID and USB mass-storage (BOT, no hubs/UAS) backends, V3DV service build and Pi 5 image/install flow implemented and simulator-tested. No physical boot yet. |
| `rk3588` | Rockchip RK3588 | <span class="status-planned">Planned</span> | Heterogeneous 4×A55 + 4×A76 machine description; board front-end and backends not yet. |
| Any physical board today | Real AArch64 hardware | <span class="status-no">Not validated</span> | First physical-board bring-up has not happened. |

Machine selection is per build: one Gatehouse/Trestle binary is compiled for
one machine description. See [Machines & Boards](../reference/machines.md).

## QEMU reference target devices

These are the devices that make up the working QEMU boot.

| Device | Implementation | Status | Notes |
|---|---|---|---|
| CPU | QEMU TCG `-cpu max,sve=off,sme=off,pauth-impdef=on` | <span class="status-ok">Supported</span> | 1–8 vCPUs; PAC emulated; SVE/SME hidden to match the target class |
| Interrupt controller | GICv3 (`qemu-virt`) / GICv2 + v2m (`qemu-virt-gicv2`) | <span class="status-ok">Supported</span> | XNU uses `AppleARMGICv3` or `AppleARMGICv2` as appropriate |
| Firmware | EDK2 AAVMF (`QEMU_EFI.fd` / `AAVMF_CODE.fd`) | <span class="status-ok">Supported</span> | Starts Gatehouse as a UEFI application |
| Serial console | PL011 UART (`uart0`) | <span class="status-ok">Supported</span> | Kernel/service logs go to `build/run/serial-<tag>.log` |
| RTC | PL031 | <span class="status-ok">Supported</span> | Early platform time source |
| Root disk | Trestle virtual PCIe + virtio-blk | <span class="status-ok">Supported</span> | Raw GPT image with APFS System/Data/Preboot + iSC partition |
| xART keystore disk | virtio-blk (`/dev/vda` in the service) | <span class="status-ok">Supported</span> | Durable `build/xart.img`; keeps the keystore seed across reboots |
| Display scanout | QEMU virtio-gpu on virtio-mmio, 1280×720 | <span class="status-ok">Supported</span> | Owned by `lantern-service` through KMS, shown in one SDL window |
| Paravirtual GPU | Lantern PVG windows (`gfx`, `iosurface-mapper`) | <span class="status-ok">Supported</span> | Guest's `AppleParavirtGPU` + `AppleParavirtIOSurface` drive WindowServer/Metal |
| GPU rendering | reims-vgpu → Vulkan → Mesa lavapipe | <span class="status-ok">Supported</span> | lavapipe is the QEMU-only software Vulkan ICD inside the service |
| AES / SEP crypto model | Trestle AES/XART accelerator | <span class="status-ok">Supported</span> | Required for `AppleVPKeyStore` initialization and login |
| Keyboard and mouse | QEMU xHCI + `usb-tablet` + `usb-kbd` | <span class="status-ok">Supported</span> | Default `INPUT=usb` path; matches a future board's USB HID shape |
| virtio-input | `INPUT=tablet\|mouse\|keyboard\|both` | <span class="status-partial">Bring-up option</span> | Available to the harness for experiments; USB HID is the default |
| NIC | QEMU virtio-net PCIe | <span class="status-partial">Device present, not a supported feature</span> | Wired into the VM; Ethernet/WiFi are listed as still to come |
| TLS / boot logo | Firmware GOP framebuffer (virtio-gpu / optional ramfb) | <span class="status-ok">Supported</span> | `boot-logo=1` shows the Apple logo and progress bar when GOP is present |
| Host display backend | QEMU SDL | <span class="status-ok">Supported</span> | `DISPLAY_MODE=sdl` by default; `none` for headless checks |

## Component and device support matrix

### Graphics and display

| Device / capability | Status | Details |
|---|---|---|
| QEMU virtio-gpu scanout (1280×720) | <span class="status-ok">Supported</span> | Default display; presented by `lantern-service` |
| Apple `AppleParavirtGPU` / `AppleParavirtIOSurface` | <span class="status-ok">Supported</span> | Stock kexts in the VMApple kernel collection |
| WindowServer + Metal device | <span class="status-ok">Supported</span> | Verified on QEMU; desktop paints and accepts input |
| reims-vgpu PVG protocol | <span class="status-ok">Supported</span> | Vendored fork, Vulkan backend |
| Physical GPU backends (V3DV, PanVK, Turnip, native) | <span class="status-partial">Pi 5 V3DV build exists (untested on hardware)</span> | `service/build-mesa.sh` builds the target's single ICD from `machines/<target>/mesa.json`; Pi 5 selects V3DV, while PanVK/Turnip and physical display/KMS validation remain planned |
| Multiple displays / hotplug | <span class="status-no">Not supported</span> | One display port in the QEMU target |
| Accelerated host GPU passthrough | <span class="status-no">Not supported</span> | QEMU target renders through guest lavapipe, not host GPU passthrough |

### Storage

| Device / capability | Status | Details |
|---|---|---|
| Virtual root disk via virtio-blk | <span class="status-ok">Supported</span> | Trestle virtual PCIe root complex |
| APFS root + Data + Preboot volumes | <span class="status-ok">Supported</span> | Built by `tools/mkcombined` from the decrypted IPSW |
| iSC partition | <span class="status-ok">Supported</span> | Built by `tools/mkisc`; required by macOS 27 |
| Trust cache injection | <span class="status-ok">Supported</span> | Merged static trust cache on the ESP |
| Durable xART seed | <span class="status-ok">Supported</span> | `build/xart.img` via the service guest |
| Physical NVMe / SATA / USB / SD backends | <span class="status-partial">Pi 5 bring-up code</span> | BCM2712 microSD and PCIe NVMe plus RP1 USB mass storage (Bulk-Only Transport only, no UAS/hubs), simulator-tested; no hardware boot yet. Runtime CPU discovery rewrites the ADT from firmware. Other boards still planned. |
| External USB storage | <span class="status-partial">Pi 5 bring-up code only</span> | Up to four USB drives on RP1 root ports; no hubs, no UAS; not validated on hardware. |

### Input

| Device / capability | Status | Details |
|---|---|---|
| USB HID keyboard and absolute pointer | <span class="status-ok">Supported</span> | QEMU xHCI + `usb-kbd` + `usb-tablet` |
| Guest `AppleVirtIOInput*` front-ends | <span class="status-partial">Available via virtio-input options</span> | `INPUT=tablet`, `keyboard`, `mouse`, `both` |
| Pi 5 RP1 USB HID | <span class="status-partial">Bring-up code</span> | Boot-protocol USB keyboard/mouse routed to virtio-input; root ports only (no hubs); simulator-tested, not yet booted on hardware |
| Laptop PS/2 keyboard | <span class="status-no">Not supported</span> | Needs a VoodooPS2-family native kext; no virtio-PS/2 exists |
| Laptop I2C / HID trackpad | <span class="status-no">Not supported</span> | Needs VoodooI2C/VoodooInput-family work |
| Touchscreen / Apple multi-touch | <span class="status-no">Not supported</span> | Not part of the current input stack |

### Networking, audio and wireless

| Device / capability | Status | Details |
|---|---|---|
| Ethernet | <span class="status-no">Not supported yet</span> | Listed as still to come; virtio-net is wired but not a finished feature |
| WiFi | <span class="status-no">Not supported yet</span> | No macOS WiFi driver/backend |
| Bluetooth | <span class="status-no">Not supported</span> | Not implemented |
| Audio | <span class="status-no">Not supported yet</span> | No audio backend/kext yet |
| USB networking / iPad tethering | <span class="status-no">Not supported</span> | Not validated |

### Platform and virtualization

| Feature | Status | Details |
|---|---|---|
| EL2 virtualization extensions | <span class="status-ok">Supported</span> | QEMU `virtualization=on`; Gatehouse runs Trestle at EL2 |
| Stage 2 page tables | <span class="status-ok">Supported</span> | RAM execute-never, MMIO trap windows |
| PAC / arm64e compatibility | <span class="status-ok">Supported</span> | Native on PAuth CPUs; identity rewriter on A76-class CPUs |
| GICv2 and GICv3 | <span class="status-ok">Supported</span> | Both published from machine descriptions |
| SMP | <span class="status-ok">Supported</span> | Multi-vCPU XNU bring-up |
| 16 KiB stage-1 granule | <span class="status-ok">Supported</span> | Native on 16K-capable CPUs (detected via `ID_AA64MMFR0_EL1.TGran16`) |
| 4K-only cores (shadow page tables) | <span class="status-partial">Supported (QEMU forced-shadow validated)</span> | Automatic incremental 16K→4K shadow translation when `TGran16 == 0`; no physical 4K-only board booted yet |
| macOS 27.0 (26A428) | <span class="status-ok">Supported</span> | Known-good release |
| macOS 27.3 (26C62) | <span class="status-ok">Supported</span> | Newest tested release |
| Older macOS releases | <span class="status-no">Not supported</span> | VMApple target starts at macOS 27.x |

## macOS feature support

See [What Works](../reference/what-works.md) for the detailed feature matrix,
including the working desktop components and SEP-related limitations.

## Adding a device

If you are porting a board or writing a driver:

- **Physical storage / PCIe / virtio backend:** see
  [Adding devices and backends](https://github.com/HackSucks/HackintARM/blob/experimental/docs/backends.md).
- **macOS-side driver or fixup:** see
  [Writing an injected kext](https://github.com/HackSucks/HackintARM/blob/experimental/docs/kexts.md).
- **New machine description:** see
  [Machines & Boards](../reference/machines.md).
