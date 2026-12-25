# Supported Devices

Here's the honest device list. It's split into what boots today (QEMU `virt`),
what's written and simulator-tested but waiting for a real board (Raspberry
Pi 4 and Pi 5), and what's still just a plan.

!!! warning "QEMU is the only validated boot"

    The only end-to-end target today is **QEMU `virt`** on an x86-64 Linux
    host. Raspberry Pi 4 and Pi 5 have machine data and board backends (SD,
    NVMe on Pi 5/CM4, RP1/VL805 USB HID and USB mass storage) that pass
    simulator tests, but no physical Pi 4 or Pi 5 boot has happened yet. Treat
    the first boot as bring-up.

## Status badges

| Badge | Meaning |
|---|---|
| <span class="status-ok">Supported</span> | Implemented, exercised, part of the working reference boot |
| <span class="status-partial">Partial / dev</span> | Works in a limited configuration; not a finished feature |
| <span class="status-planned">Planned</span> | Design exists, no working boot yet |
| <span class="status-no">Not supported</span> | Not implemented, not validated, or out of scope |

## Machines and boards

| Machine / board | Role | Boot status | Notes |
|---|---|---|---|
| `qemu-virt` | QEMU `virt`, GICv3, VMApple identity | <span class="status-ok">Supported</span> | Default target. Full desktop on macOS 27.0 and 27.3. |
| `qemu-virt-gicv2` | QEMU `virt`, GICv2 + GICv2m | <span class="status-partial">Developer target</span> | Proves the GICv2 path before Pi 5; not in the wizard choices. |
| `avp` | Apple virtual platform windows | <span class="status-partial">Design reference</span> | The VMApple tree shape Trestle emulates; not bootable on its own. |
| `pi5` | Raspberry Pi 5 / BCM2712 | <span class="status-partial">Bring-up (untested)</span> | Machine data, GICv2, runtime CPU/ADT rewriting, SD/NVMe, RP1 USB HID + mass storage (USB 2 hubs, BOT only, no SuperSpeed hubs/UAS), V3DV service build and install flow. No physical boot yet. |
| `pi4` | Raspberry Pi 4B / 400 / CM4 / BCM2711 | <span class="status-partial">Bring-up (untested)</span> | Cortex-A72 Armv8.0 with LSE emulation and 4K shadow tables, GICv2, runtime CPU/ADT rewriting, EMMC2 microSD (32-bit register access), VL805 xHCI USB behind PCIe, CM4 NVMe, V3DV service build and install flow. No physical boot yet. |
| `rk3588` | Rockchip RK3588 | <span class="status-planned">Planned</span> | 4×A55 + 4×A76 machine description; no board front-end/backends yet. |
| Any physical board today | Real AArch64 hardware | <span class="status-no">Not validated</span> | First hardware bring-up hasn't happened. |

One build = one machine. Gatehouse and Trestle are compiled for the selected
machine description. See [Machines & Boards](../reference/machines.md).

## QEMU reference target devices

| Device | Implementation | Status | Notes |
|---|---|---|---|
| CPU | QEMU TCG `-cpu max,sve=off,sme=off,pauth-impdef=on` | <span class="status-ok">Supported</span> | 1–8 vCPUs in the QEMU harness; the machine table limit is 32 physical cores. PAC emulated; SVE/SME hidden. |
| Interrupt controller | GICv3 / GICv2+v2m | <span class="status-ok">Supported</span> | XNU uses `AppleARMGICv3` or `AppleARMGICv2` |
| Firmware | EDK2 AAVMF | <span class="status-ok">Supported</span> | Starts Gatehouse as a UEFI app |
| Serial console | PL011 UART | <span class="status-ok">Supported</span> | Logs go to `build/run/serial-<tag>.log` |
| RTC | PL031 | <span class="status-ok">Supported</span> | Early platform time |
| Root disk | Trestle virtual PCIe + virtio-blk | <span class="status-ok">Supported</span> | GPT image with APFS System/Data/Preboot + iSC |
| xART keystore disk | virtio-blk (`/dev/vda` in service) | <span class="status-ok">Supported</span> | Durable `build/xart.img` |
| Display scanout | virtio-gpu on virtio-mmio | <span class="status-ok">Supported</span> | Owned by `lantern-service` through KMS |
| Paravirtual GPU | Lantern PVG windows | <span class="status-ok">Supported</span> | Stock `AppleParavirtGPU` + `AppleParavirtIOSurface` drive Metal/WindowServer |
| GPU rendering | reims-vgpu → Vulkan → lavapipe | <span class="status-ok">Supported</span> | lavapipe is the QEMU-only software ICD inside the service |
| AES/SEP crypto model | Trestle AES/XART accelerator | <span class="status-ok">Supported</span> | Needed for `AppleVPKeyStore` and local login |
| Keyboard/mouse | QEMU xHCI + `usb-tablet` + `usb-kbd` | <span class="status-ok">Supported</span> | Default `INPUT=usb`, same shape a board uses |
| virtio-input | `INPUT=tablet\|mouse\|keyboard\|both` | <span class="status-partial">Experiment option</span> | Handy for bring-up; USB HID is the default |
| NIC | QEMU virtio-net PCIe | <span class="status-partial">Present, not a feature</span> | Wired into the VM; Ethernet/WiFi still to come |
| Boot logo | Firmware GOP framebuffer | <span class="status-ok">Supported</span> | `boot-logo=1` when GOP exists |
| Host display backend | QEMU SDL | <span class="status-ok">Supported</span> | `DISPLAY_MODE=sdl`; `none` for headless |

## Support matrix

### Graphics and display

| Capability | Status | Details |
|---|---|---|
| QEMU virtio-gpu scanout | <span class="status-ok">Supported</span> | Default 1280×720; presented by `lantern-service` |
| `AppleParavirtGPU` / `AppleParavirtIOSurface` | <span class="status-ok">Supported</span> | Stock kexts from the VMApple kernel collection |
| WindowServer + Metal | <span class="status-ok">Supported</span> | Desktop paints and takes input |
| reims-vgpu PVG protocol | <span class="status-ok">Supported</span> | Vendored fork with Vulkan backend |
| Physical GPU backends (V3DV, PanVK, Turnip, native) | <span class="status-partial">Pi 4/5 V3DV build, untested on hardware</span> | `service/build-mesa.sh` builds the target ICD from `machines/<target>/mesa.json` |
| Multiple displays / hotplug | <span class="status-no">Not supported</span> | One display port |
| GPU rendering | <span class="status-ok">Supported</span> | No QEMU host-GPU passthrough: `lantern-service` owns the GPU stack and serves macOS's PVG protocol through reims-vgpu (using Mesa lavapipe under QEMU). On physical boards it uses the target's real GPU through Vulkan (Pi 4/5 V3DV bring-up). |

### Storage

| Capability | Status | Details |
|---|---|---|
| Virtual root disk (virtio-blk) | <span class="status-ok">Supported</span> | Trestle virtual PCIe root complex |
| APFS System/Data/Preboot | <span class="status-ok">Supported</span> | Built by `tools/mkcombined` |
| iSC partition | <span class="status-ok">Supported</span> | Built by `tools/mkisc`; macOS 27 needs it |
| Trust cache injection | <span class="status-ok">Supported</span> | Merged static trust cache on the ESP |
| Durable xART seed | <span class="status-ok">Supported</span> | `build/xart.img` via the service |
| Physical NVMe/SATA/USB/SD | <span class="status-partial">Pi 4/5 bring-up code</span> | BCM2712 microSD, PCIe NVMe and RP1 USB; BCM2711 EMMC2 microSD, CM4 NVMe and VL805 USB mass storage (BOT only, no UAS), simulator-tested |
| External USB storage | <span class="status-partial">Pi 4/5 bring-up only</span> | Up to four mass-storage devices; USB 2 hubs supported (no SuperSpeed hubs/UAS) |

### Input

| Capability | Status | Details |
|---|---|---|
| USB HID keyboard + absolute pointer | <span class="status-ok">Supported</span> | QEMU xHCI + `usb-kbd` + `usb-tablet` |
| `AppleVirtIOInput*` front-ends | <span class="status-partial">Via virtio-input options</span> | `INPUT=tablet`, `keyboard`, `mouse`, `both` |
| Pi 4/5 USB HID | <span class="status-partial">Bring-up code</span> | Boot-protocol keyboard/mouse to virtio-input; RP1 (Pi 5) and VL805 (Pi 4) xHCI; USB 2 hubs supported, SuperSpeed hubs ignored; simulator-tested |
| Laptop PS/2 keyboard | <span class="status-no">Not supported</span> | Needs a VoodooPS2-family native kext |
| Laptop I2C/HID trackpad | <span class="status-no">Not supported</span> | Needs VoodooI2C/VoodooInput-family work |
| Touchscreen / Apple multi-touch | <span class="status-no">Not supported</span> | Not part of the stack |

### Networking, audio and wireless

| Capability | Status | Details |
|---|---|---|
| Ethernet | <span class="status-no">Not yet</span> | virtio-net is wired, not a finished feature |
| WiFi | <span class="status-no">Not yet</span> | No macOS WiFi driver/backend |
| Bluetooth | <span class="status-no">Not supported</span> | Not implemented |
| Audio | <span class="status-no">Not yet</span> | Startup chime is Gatehouse-only; no macOS audio backend |
| USB networking / iPad tethering | <span class="status-no">Not supported</span> | Not validated |

### Platform and virtualization

| Feature | Status | Details |
|---|---|---|
| EL2 virtualization | <span class="status-ok">Supported</span> | QEMU `virtualization=on`; Trestle at EL2 |
| Stage 2 page tables | <span class="status-ok">Supported</span> | RAM XN, MMIO trap windows |
| PAC / arm64e | <span class="status-ok">Supported</span> | Native on PAuth CPUs; identity rewriter on A76-class |
| LSE atomics on Armv8.0 | <span class="status-ok">Supported</span> | Runtime `ID_AA64ISAR0_EL1.Atomic` check; LL/SC emulation on Cortex-A72-class cores |
| GICv2 and GICv3 | <span class="status-ok">Supported</span> | Published from machine descriptions |
| SMP | <span class="status-ok">Supported</span> | Multi-vCPU XNU bring-up |
| 16 KiB stage-1 | <span class="status-ok">Supported</span> | Native on 16K CPUs |
| 4K-only cores (shadow tables) | <span class="status-partial">QEMU forced-shadow validated</span> | Automatic incremental 16K→4K when `TGran16 == 0`; no physical 4K board boot yet |
| macOS 27.0 (26A428) | <span class="status-ok">Supported</span> | Known-good release |
| macOS 27.3 (26C62) | <span class="status-ok">Supported</span> | Newest tested release |
| Older macOS | <span class="status-no">Not supported</span> | VMApple target starts at 27.x |

See [What Works](../reference/what-works.md) for the feature-by-feature
desktop status.

## Adding a device

- **Board/storage/virtio backend:** [Adding devices and backends](https://github.com/HackSucks/HackintARM/blob/experimental/docs/backends.md)
- **macOS-side driver or fixup:** [Writing an injected kext](https://github.com/HackSucks/HackintARM/blob/experimental/docs/kexts.md)
- **New machine description:** [Machines & Boards](../reference/machines.md)
