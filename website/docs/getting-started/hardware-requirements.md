# Hardware Requirements

There are two different checklists here:

1. what your **host machine** needs to build and run the QEMU target;
2. what a **physical AArch64 board** needs before a native port is realistic.

!!! info "Only QEMU `virt` boots today"

    The board section is the hardware floor for the porting path, not a list of
    boards that work right now. See [Supported Devices](supported-devices.md).

## Host (QEMU reference target)

| Item | Minimum | Nice to have | Notes |
|---|---:|---:|---|
| CPU | x86-64 Linux, 4 cores | 8+ cores | QEMU uses **TCG** software emulation. No KVM or Arm host needed. |
| RAM | 8 GiB | 16 GiB | Guest uses 4–8 GiB (6 GiB default); QEMU and TCG cache need headroom. |
| Free disk | ~60 GiB | 100 GiB | Decrypted root is ~13.4 GiB, other images add a few GiB, default combined disk is 40 GiB. |
| Display | Any Linux desktop / X11 / Wayland | Working Vulkan/OpenGL | QEMU opens an SDL window; lavapipe runs inside `lantern-service`. |
| Network | Needed for first build | — | Downloads Linux, musl, lavapipe, Rust crates and IPSW members. |
| OS | Linux | Debian/Ubuntu 24.04 or similar | macOS/Windows build hosts aren't supported by the scripts. |

!!! note "Why is it slow?"

    The QEMU target is `aarch64` on an `x86-64` Linux host. QEMU emulates the
    Arm CPU and GIC with TCG, so first boot and first login can take tens of
    minutes. A spinner or black screen is often progress, not a hang.

### Host tools

`./buildnrun check` verifies most of these and tells you what's missing.

| Tool | Used for | Package / note |
|---|---|---|
| `qemu-system-aarch64` | Running the VM | `qemu-system-arm` on Debian/Ubuntu |
| EDK2 AAVMF firmware | QEMU UEFI boot | `qemu-efi-aarch64`; `/usr/share/AAVMF/AAVMF_CODE.fd` or `/usr/share/edk2/aarch64/QEMU_EFI.fd` |
| `python3` + `venv` | IPSW/build helpers | `python3`, `python3-venv`, `python3-pip`; `cryptography`/`lzfse` installed into `build/bnr/venv` if needed |
| `go` | `tools/mkcombined`, `tools/mkisc` | `go` |
| `make`, `bc`, `git`, `clang`, `lld`, `llvm-objcopy`, `llvm-ar` | Gatehouse, Trestle, service, kexts | `make`, `bc`, `git`, `clang`, `lld`, `llvm` |
| `rsync` | Linux uapi header install | `rsync` |
| `aarch64-linux-gnu-gcc` + binutils | Service kernel, musl sysroot | `gcc-aarch64-linux-gnu`, `libc6-dev-arm64-cross` |
| `rustc`, `cargo` + `aarch64-unknown-linux-musl` | reims-vgpu | `rustup target add aarch64-unknown-linux-musl` |
| `aarch64-apple-darwin-ld` | Injected kexts | Built from cctools-port source by `deps`; override with `LD=` if you have one |
| `cmake`, libuuid/libbsd dev files | libdispatch + cctools ld64 | `cmake`, `libbsd-dev`, `uuid-dev` (Fedora: `libbsd-devel`, `uuid-devel`; Arch: `libbsd`, `util-linux-libs`) |
| `mcopy`, `mkfs.vfat` | FAT32 ESP | `mtools`, `dosfstools` |
| `curl`, `tar`, `unzip`, `cpio`, `gzip`, `xz`, `patch` | Downloads/archives/patches | Base Linux tools |
| Vulkan runtime | Guest lavapipe / host display | `libvulkan1`, `vulkan-tools` (optional) |

!!! note "cctools ld64 is built for you"

    `ld64.lld` isn't a reliable stand-in for `-kext` and arm64e PAC relocations,
    so `deps` builds cctools-port and its bundled libdispatch from source into
    `build/cctools`, linking host libuuid/libbsd. You can still override with
    `LD=/path/to/ld64`.

### Debian / Ubuntu setup

```bash
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  qemu-system-arm qemu-efi-aarch64 \
  clang lld llvm make cmake libbsd-dev uuid-dev patch bc git rsync \
  python3 python3-venv python3-pip \
  gcc-aarch64-linux-gnu libc6-dev-arm64-cross \
  go rustc cargo \
  mtools dosfstools cpio gzip xz-utils \
  curl unzip tar \
  libvulkan1 vulkan-tools
```

Rust is easiest through rustup:

```bash
rustup target add aarch64-unknown-linux-musl
```

### Fedora / Arch notes

Package names vary, but you need the same commands. On Fedora, QEMU is
`qemu-system-aarch64`, firmware is `edk2-aarch64`, and cctools deps are
`libbsd-devel` + `uuid-devel`. On Arch, look for `qemu-full` (or
`qemu-system-aarch64`), `edk2-aarch64`, `clang`, `lld`, `llvm`, `go`, `rust`,
`cmake`, `rsync`, `libbsd`, `util-linux-libs`, `mtools`, `dosfstools` and
`aarch64-linux-gnu-gcc`. Run `./buildnrun check` afterwards.

### Check the host

```bash
./buildnrun check
```

Healthy output looks like:

```text
HackintARM: 5 plugin(s) loaded without errors

deps  (1. Build service and tools)
  ok
...
```

Also check the firmware path exists:

```bash
ls /usr/share/edk2/aarch64/QEMU_EFI.fd \
   /usr/share/AAVMF/AAVMF_CODE.fd \
   /usr/share/qemu-efi-aarch64/QEMU_EFI.fd 2>/dev/null
```

At least one must exist. `boot_lantern.sh` and the `run` plugin accept either
AAVMF path.

## Guest resources (QEMU)

| Resource | Supported | Notes |
|---|---|---|
| RAM | 4G, 6G, 8G | `run.mem`; default **6G** |
| vCPUs | 1–8 in QEMU | `run.cpus`; default **6**. The SoC/machine table ceiling is 32 physical cores (`GH_MAX_CPUS`), enough for 18–24 core consumer SoCs. Under TCG, 4 is often fastest for first boot. |
| Root disk | Raw GPT image from **Build** | `build/bnr/combined.img` |
| ESP | 512 MiB FAT32 | `build/esp.img` |
| Display | virtio-gpu on virtio-mmio, 1280×720 | One SDL window by default |
| Input | QEMU xHCI + `usb-tablet` + `usb-kbd` | USB HID, same shape a future board uses |
| Service guest | Linux 6.18 + musl + reims-vgpu + lavapipe | Built by `buildnrun` |
| Firmware | EDK2 AAVMF | From the host |

!!! tip "8G guest RAM"

    `-s run.mem=8G` works, but on an 8 GiB host it's tight because QEMU, the
    TCG cache and your desktop all need memory. Stick with 6G on 8 GiB hosts.

## Hardware floor for physical boards

This is what a native port needs. See [Machines & Boards](../reference/machines.md)
and the repo's `docs/baremetal.md` for the full porting guide.

| Requirement | Why | Notes |
|---|---|---|
| AArch64 with **EL2** | XNU runs at EL1; Gatehouse/Trestle at EL2 | Most modern app SoCs have EL2 |
| **16 KiB stage-1, or 4K shadow support** | macOS arm64 is 16K-only | Direct on 16K cores (`ID_AA64MMFR0_EL1.TGran16`); 4K cores use Gatehouse's incremental shadow tables automatically |
| PAC support or a CPU the PAC patch handles | System binaries are arm64e | Native PAuth needs no patch; A76-class uses the identity PAC rewriter |
| LSE atomics or the LSE compatibility path | XNU/arm64e use Armv8.1 atomics | Native on A76-class; Gatehouse emulates them with LL/SC on Armv8.0 cores such as Cortex-A72 |
| GICv2 or GICv3 | XNU binds `AppleARMGICv2`/`v3` | No Apple AIC shim needed for the VMApple kernel |
| UEFI or another way to start Gatehouse | Loader is a PE32+ UEFI app | Locked secure-boot SoCs are out |
| Root storage controller | macOS needs its root disk before userland | Trestle virtio-blk backend over NVMe/SATA/USB/SD is the shape |
| Display/GPU with Vulkan | Lantern + service render through Vulkan | Needs working DRM/KMS + Vulkan on the target |
| xHCI/USB HID or native input | Usable desktop input | USB HID is preferred on SBCs/mini PCs |

### Boards and status

| Board | CPU | 16K | PAC | GIC | Status |
|---|---|---|:---:|---|---|---|
| **QEMU `virt`** | Emulated `max` | yes | emulated | GICv3 | <span class="status-ok">Supported reference</span> |
| **QEMU `virt` GICv2** | Emulated `max` | yes | emulated | GICv2 | <span class="status-partial">Developer test target</span> |
| **Raspberry Pi 5** | 4× Cortex-A76 | yes | no (PAC patch) | GIC-400 (GICv2) | <span class="status-partial">Bring-up + install flow, untested on hardware</span> |
| **Raspberry Pi 4** | 4× Cortex-A72 | **no** (4K shadow) | no (PAC patch) | GIC-400 (GICv2) | <span class="status-partial">Bring-up + install flow, untested on hardware</span> |
| **Rockchip RK3588** | 4× A76 + 4× A55 | yes (A76) | no (PAC patch) | GIC-600 (GICv3) | <span class="status-planned">Planned</span> |
| **Snapdragon X Elite** | Oryon | yes | yes | GICv3 | <span class="status-planned">Candidate</span> |
| **Armv9 SBC/laptop** | Cortex-X2 / A7xx | yes | yes | GICv3 | <span class="status-planned">Ideal if available</span> |
| **Kirin 710A tablet** | Cortex-A73/A53 | **no** | no | — | <span class="status-planned">4K shadow path</span> |

!!! warning "No physical board has booted macOS yet"

    Pi 4 and Pi 5 have board detection, runtime CPU/ADT rewriting, SD/NVMe/USB
    storage backends, USB HID/mass-storage and a V3DV service build written and
    simulator-tested, plus an image/install flow. They still need their first
    real boot. USB 2 hubs are supported, but SuperSpeed hubs are not; there are
    at most four mass-storage devices, and mass storage uses **Bulk-Only
    Transport (no UAS)**. Don't buy hardware expecting a plug-and-play install
    today.

## TL;DR compatibility

- **Works today:** x86-64 Linux host + QEMU `virt` + EDK2 AAVMF + macOS
  27.0/27.3 VMApple IPSW.
- **Not supported:** Arm hosts, macOS/Windows build hosts, physical boards,
  audio/WiFi/Ethernet, laptop input.
- **4K-only CPUs:** covered by incremental shadow page tables, validated under
  QEMU with `shadow=force`; the Raspberry Pi 4 bring-up code uses them, but no
  physical 4K-only board boot has happened yet.
