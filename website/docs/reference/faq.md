# FAQ

### What is HackintARM?

HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware. It
provides a UEFI bootloader (Gatehouse), an EL2 platform layer (Trestle), a
paravirtual GPU stack (Lantern + `lantern-service`) and a few injected kexts so
that Apple's VMApple kernel collection can run on a machine Apple did not sell.

### Is it a virtual machine?

Not in the sense of a VM app. On the QEMU reference target, QEMU emulates the
Arm CPU and board; Gatehouse and Trestle are the firmware/platform that macOS
boots on, and on real hardware they would run directly on the SoC. The goal is
not to wrap macOS in a hypervisor product, but to give macOS the Apple virtual
platform machine it expects.

### What currently works?

The complete QEMU `virt` reference target works with macOS 27.0 (26A428) and
27.3 (26C62): boot, Setup Assistant, login, WindowServer/Metal, Dock, Finder,
System Settings, graphics, keyboard and mouse input. See
[What Works](what-works.md).

### What does not work yet?

- Validated booting on physical AArch64 boards: Pi 5 bring-up backends exist
  for SD, NVMe and RP1 USB HID/mass storage and need testing on hardware;
  RK3588 is still planned.
- Audio, WiFi and Ethernet.
- Laptop PS/2 and I2C trackpad drivers.
- iCloud, iMessage, App Store and other SEP-gated activation services.
- Physical bring-up of a 4K-only SoC (shadow page tables are implemented and
  validated under QEMU with `shadow=force`).

### Why QEMU only right now?

The platform architecture is complete and validated on QEMU: PAC rewriting,
GICv2/v3, stage 2, the virtual PCIe root complex, virtio-blk, the paravirtual
GPU and the co-located service. Pi 5 now has bring-up code for board detection,
microSD, NVMe and RP1 USB HID/mass storage (Bulk-Only Transport, no hubs or
UAS), tested against register-level simulators. It still needs its first
hardware boot, board service DTB/display bring-up and hardware validation.
See [Supported Devices](../getting-started/supported-devices.md) and
[Machines & Boards](machines.md).

### Does HackintARM modify macOS files or the disk?

No. Apple's files are never changed on disk. Kernel fixups, PAC rewriting,
trust-cache setup and kext injection happen in memory as macOS boots. The
kernel collection staged on the ESP gets a small QEMU binary patch; the
pristine copy under `build/bnr/ipsw/` stays untouched and the macOS disk is
never patched by the loader.

### Which macOS versions are supported?

The tested and supported baseline is **macOS 27.0 (26A428)** and **macOS 27.3
(26C62)**, using the `VirtualMac2,1` / `vma2macosap` restore image. Older
macOS releases are not supported. Newer VMApple 27.x releases can be tried by
leaving the build unpinned; the loader locates fixups by symbol and instruction
shape, not hardcoded offsets.

### Why is the first boot so slow?

The QEMU target runs on an x86-64 Linux host through software CPU emulation
(TCG). Booting macOS, running Setup Assistant and building the first user
session is CPU-intensive. Tens of minutes is normal. A black screen or spinner
is not necessarily a hang: check `build/run/serial-latest.log`.

Using 4 vCPUs (`-s run.cpus=4`) is often faster than 6 under TCG.

### Why do I see SEP/keystore error messages in the log?

Lines such as `no D-key present`, `D-key is not set yet`, or `unlock failed
(-5)` trace the SEP-only key path. They do not block local login or the
desktop. `TrestleSEP` and the emulated AES/XART path provide the software
keystore needed for local login. Activation and iCloud/App Store need a real
SEP-backed device identity and are not expected to work.

### Do I need an Apple account or an IPSW?

You need your own macOS restore image (IPSW) from Apple; the repo contains no
Apple software. You do not need to sign in with Apple to reach the desktop, but
the OOBE/setup flow is the stock macOS 27 Setup Assistant.

### Where does `buildnrun` put everything?

| Path | Contents |
|---|---|
| `build/bnr/ipsw/` | Fetched/decrypted IPSW pieces and `kernel.kc` |
| `build/bnr/combined.img` | The macOS disk (System/Data/Preboot + iSC) |
| `build/esp.img` | The UEFI ESP with Gatehouse, kernel, ADT, config, trust cache and kexts |
| `build/service/` | Linux kernel, musl, lavapipe or the target's Mesa/V3DV ICD, reims-vgpu and service initramfs |
| `build/cctools/` | cctools-port ld64 and its bundled libdispatch, built from source (using host libuuid/libbsd) |
| `build/run/` | Serial, QEMU and Lantern logs |
| `build/bnr/venv/` | Private Python venv with `cryptography` and `lzfse` if needed |

### Where is the EFI configuration? Is it OpenCore's `config.plist`?

HackintARM uses a small text file, `\gatehouse\config.txt`, described in the
[config.txt Reference](../configuration/config-reference.md). There is no
OpenCore `config.plist` and no ACPI/kext plist tree: the machine description
lives in `machines/<id>/machine.toml`, and macOS-side fixups are small
injected kexts.

### Can I change the model name and serial number?

Yes. Set `model`, `chip` and `serial-number` in `gatehouse/config.txt`, or use
`tools/gensmbios-silicon --out gatehouse/config.txt`. The identity is cosmetic
and does not create an Apple activation identity. See
[Identity & Serial](../configuration/identity.md).

### Can I use a real GPU?

On QEMU, the guest's Vulkan runs through software lavapipe inside
`lantern-service`; there is no host GPU passthrough. On physical boards,
Lantern uses the target's real GPU through Vulkan: `service/build-mesa.sh`
builds the single ICD named in `machines/<target>/mesa.json` (Pi 5 selects
V3DV/VideoCore VII). The Pi 5 V3DV service build exists, but physical GPU and
display/KMS validation on a board has not happened yet; PanVK/Turnip targets
remain planned.

### Can I install this on a Raspberry Pi 5 / RK3588 / phone / tablet today?

Not as a finished install. Raspberry Pi 5 is the first bring-up target:
`machines/pi5`, runtime CPU topology/ADT rewriting, board detection, SD/NVMe
storage, RP1 USB HID/mass storage and a V3DV service build compile and pass
simulator tests, and the build/launcher flow produces separate `combined.img`
and `esp.img` images (`tools/bnr/pi5-install.sh`). No physical Pi 5 boot has
been completed yet, and a board-specific service DTB/display path still needs
hardware bring-up. USB mass storage is Bulk-Only Transport only (no UAS), has
no hub support and supports at most four root-port devices. RK3588 and the
other boards are still planned. The Kirin 710A tablet in the design notes lacks
native 16K stage-1 support; Gatehouse's incremental shadow page tables cover
4K-only cores, but no physical 4K-only board has been booted yet.

### How do I preserve my account when rebuilding?

Use the build option `data_src`:

```bash
./buildnrun -s build.data_src=/path/to/old-combined.img
```

Also keep `build/xart.img` — the xART keystore seed — with your disk image.

### Is there a downloadable prebuilt image?

CI publishes the build artifacts of each successful `main` build as a GitHub
pre-release (`BOOTAA64.EFI`, Trestle libraries/ADTs, reims-vgpu C library,
service kernel/initramfs/images, `SHA256SUMS` with generated release notes).
It does **not** publish macOS images, IPSWs, kernel collections or trust
caches — those are Apple software and are never distributed. You build your
own image from your own IPSW. See [Releases & Versions](releases.md).

### Does it work on an Apple Silicon Mac?

The target is non-Apple AArch64 machines. Building/running on an x86-64 Linux
host with QEMU is the supported path. macOS/Windows hosts are not supported by
the build scripts.

### How can I help?

See [Contributing](contributing.md). Run the build/test gates, read the
developer docs, and never commit Apple binaries, decrypted images or trust
caches.
