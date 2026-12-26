# FAQ

### What is HackintARM, in one sentence?

It boots a real, unmodified macOS on non-Apple AArch64 hardware using a small
UEFI bootloader (Gatehouse), an EL2 platform layer (Trestle), a paravirtual GPU
stack (Lantern + `lantern-service`) and a few injected kexts.

### Is it a virtual machine?

Not like a VM app. On the QEMU target, QEMU emulates the CPU and board while
Gatehouse/Trestle are the firmware/platform macOS boots on. On real hardware
they'd run directly on the SoC. The point is to give macOS the Apple virtual
platform it expects, not to wrap it in a hypervisor product.

### What works right now?

The full QEMU `virt` target with macOS 27.0 (26A428) and 27.3 (26C62): boot,
Setup Assistant, login, WindowServer/Metal, Dock, Finder, System Settings,
graphics, keyboard and mouse. See [What Works](what-works.md).

### What doesn't work yet?

- Physical AArch64 board boot. Pi 4 and Pi 5 have bring-up backends for SD,
  NVMe and USB HID/mass storage and need testing on hardware; RK3588 is
  planned.
- Audio, WiFi and Ethernet.
- Laptop PS/2 and I2C trackpad drivers.
- iCloud, iMessage, App Store and other SEP-gated activation services.
- Physical bring-up of a 4K-only SoC (shadow page tables work under QEMU with
  `shadow=force`; the Pi 4 bring-up code uses them, no physical 4K board boot
  yet).

### Why only QEMU for now?

The architecture is complete and validated on QEMU: PAC rewriting, GICv2/v3,
stage 2, virtual PCIe, virtio-blk, the paravirtual GPU and the co-located
service. Pi 4 and Pi 5 have board detection, microSD, NVMe (Pi 5/CM4) and
RP1/VL805 USB HID/mass storage (USB 2 hubs, BOT only, no UAS/SuperSpeed hubs)
tested against register-level simulators. They still need their first hardware
boot, a board service DTB and display bring-up. See
[Supported Devices](../getting-started/supported-devices.md) and
[Machines & Boards](machines.md).

### Does it modify macOS files or my disk?

No. Apple's files are never changed on disk. Kernel fixups, PAC rewriting,
trust-cache setup and kext injection happen in memory at boot. The staged copy
of the kernel collection on the ESP gets a small QEMU `mrs` patch; the pristine
`kernel.kc` in `build/bnr/ipsw/` stays untouched, and the macOS disk isn't
patched by the loader.

### Which macOS versions work?

**macOS 27.0 (26A428)** and **macOS 27.3 (26C62)**, from the `VirtualMac2,1`
(`vma2macosap`) restore image. Older releases aren't supported. Newer VMApple
27.x builds can be tried by leaving the build unpinned — fixups are located by
symbols and instruction shapes, not hardcoded offsets.

### Why is the first boot so slow?

TCG software CPU emulation. Booting macOS, running Setup Assistant and
building the first user session is CPU-heavy. Tens of minutes is normal. A
black screen or spinner isn't automatically a hang — check
`build/run/serial-latest.log`. Passing `-s run.cpus=4` is often faster than 6.

### Why do I see SEP/keystore errors?

Lines like `no D-key present`, `D-key is not set yet` or `unlock failed (-5)`
come from the SEP-only key path. They don't block local login or the desktop.
`TrestleSEP` and the emulated AES/XART path supply the software keystore for
local login. Activation/iCloud/App Store need a real SEP-backed identity and
aren't expected to work.

### Do I need an Apple account or an IPSW?

You need your own IPSW from Apple; the repo has no Apple software. You don't
need to sign in with Apple to reach the desktop, though Setup Assistant is the
stock macOS 27 one.

### Where does buildnrun put things?

| Path | Contents |
|---|---|
| `build/bnr/ipsw/` | Fetched/decrypted IPSW pieces and `kernel.kc` |
| `build/bnr/combined.img` | macOS disk (System/Data/Preboot + iSC) |
| `build/esp.img` | UEFI ESP with Gatehouse, kernel, ADT, config, trust cache and kexts |
| `build/service/` | Linux kernel, musl, lavapipe or target Mesa/V3DV, reims-vgpu and service initramfs |
| `build/cctools/` | cctools-port ld64 and bundled libdispatch built from source |
| `build/run/` | Serial, QEMU and Lantern logs |
| `build/bnr/venv/` | Private Python venv if `cryptography`/`lzfse` were missing |

### Is there a config.plist like OpenCore?

No. The boot config is a small text file, `\gatehouse\config.txt`, documented
in the [config.txt Reference](../configuration/config-reference.md). Machine
data lives in `machines/<id>/machine.toml`; macOS-side fixups are small
injected kexts.

### Can I change the model name and serial?

Yes — `model`, `chip` and `serial-number` in `gatehouse/config.txt`, or
`tools/gensmbios-silicon --out gatehouse/config.txt`. It's cosmetic and doesn't
create an Apple activation identity. See
[Identity & Serial](../configuration/identity.md).

### Can I use a real GPU?

The GPU stack lives in `lantern-service`, not in the XNU guest. The service
owns the display/GPU path, speaks macOS's paravirtual GPU protocol through
reims-vgpu, and renders with Vulkan. On QEMU there is no host-GPU passthrough,
so that Vulkan backend is Mesa's software lavapipe. On physical boards it uses
the target's real GPU through Vulkan: `service/build-mesa.sh` builds the single
ICD named in `machines/<target>/mesa.json` (Pi 4/5 pick V3DV). The V3DV build
exists, but physical GPU/KMS validation hasn't happened yet.

### Can I install on a Pi 4 / Pi 5 / RK3588 / phone today?

Not as a finished install. Pi 4 and Pi 5 are the first bring-up targets:
`machines/pi4` and `machines/pi5`, runtime CPU/ADT rewriting, board detection,
SD/NVMe storage, RP1/VL805 USB HID/mass storage and a V3DV service build
compile and pass simulator tests, and the build/launcher flow produces
`combined.img` and `esp.img` for Pi 4; Pi 5 builds one GPT `combined.img` with
the FAT32 ESP embedded (`tools/bnr/pi5-install.sh --disk /dev/sdX --yes`).
The Pi 5 first boot needs UEFI System Table Mode set to Device Tree
(Device Manager -> Raspberry Pi Configuration -> ACPI / Device Tree);
otherwise Gatehouse displays "System Table Mode is not DT mode!!" and writes
`\gatehouse\boot.log`. No physical Pi 4 or Pi 5 boot has completed yet, and
the board display/GPU path still needs bring-up.
USB mass storage is BOT-only (no UAS), supports USB 2 hubs, and allows at most
four mass-storage devices; SuperSpeed hubs are ignored. RK3588 and others are
planned.

### How do I keep my account when rebuilding?

Use `data_src`:

```bash
./buildnrun -s build.data_src=/path/to/old-combined.img
```

Also keep `build/xart.img` — the xART keystore seed — with your disk image.

### Is there a prebuilt image?

CI publishes build artifacts from each successful `main` build as a GitHub
pre-release (`BOOTAA64.EFI`, Trestle libs/ADTs, reims-vgpu C lib, service
kernel/initramfs/images, `SHA256SUMS`). It does **not** publish macOS images,
IPSWs, kernel collections or trust caches — those are Apple software. Build
your own from your own IPSW. See [Releases & Versions](releases.md).

### Does it work on an Apple Silicon Mac?

The target is non-Apple AArch64 machines. The supported build/run host is
x86-64 Linux with QEMU; macOS/Windows build hosts aren't supported by the
scripts.

### How can I help?

See [Contributing](contributing.md). Run the build/test gates, read the
developer docs, and never commit Apple binaries, decrypted images or trust
caches.
