# Hardware Requirements

This page covers two different things:

1. what the **host machine** needs to build and run the QEMU reference target;
2. what a **physical AArch64 board** must provide for a future native port.

!!! info "Only QEMU `virt` boots today"

    The physical-board requirements below are the hardware floor for the
    documented porting path. They are not a list of boards that boot right now.
    See [Supported Devices](supported-devices.md) for current status.

## Host requirements (QEMU reference target)

### Minimum and recommended

| Item | Minimum | Recommended | Notes |
|---|---:|---:|---|
| CPU | x86-64 Linux host with at least 4 cores | 8+ cores | QEMU uses **TCG** software emulation; no KVM or Arm host is required. |
| RAM | 8 GiB | 16 GiB | Guest uses 4–8 GiB; the default is 6 GiB. Host QEMU and TCG translation cache need headroom. |
| Free disk | ~60 GiB | 100 GiB | Decrypted root is ~13.4 GiB, other IPSW images are several GiB, and the default combined disk container is 40 GiB. |
| GPU / display | Any Linux desktop or X/Wayland session | Working Vulkan/OpenGL stack | QEMU opens an SDL window; the guest's software Vulkan ICD (lavapipe) runs inside `lantern-service`. |
| Network | Required for the first build | — | Downloads Linux, musl, lavapipe packages, Rust crates and IPSW members. |
| OS | Linux | Debian/Ubuntu 24.04, or another modern Linux | macOS/Windows hosts are not supported by the build scripts. |

!!! note "Why TCG?"

    The QEMU target is `aarch64` running on an `x86-64` Linux host. QEMU
    emulates the Arm CPU and GIC with TCG, so the first boot and first login
    are slow — often tens of minutes. A black screen or spinner during this
    time is usually progress, not a hang.

### Host software and toolchain

`./buildnrun check` verifies most of these and prints the missing command with
an install hint.

| Tool | Used by | Package / notes |
|---|---|---|
| `qemu-system-aarch64` | Running the VM | `qemu-system-arm` on Debian/Ubuntu |
| EDK2 AAVMF firmware | QEMU UEFI boot | `qemu-efi-aarch64`; `/usr/share/AAVMF/AAVMF_CODE.fd` or `/usr/share/edk2/aarch64/QEMU_EFI.fd` |
| `python3` + `venv` | IPSW and build helpers | `python3`, `python3-venv`, `python3-pip`; `cryptography` and `lzfse` are installed automatically into `build/bnr/venv` if missing |
| `go` | `tools/mkcombined`, `tools/mkisc` | `go` |
| `make`, `bc`, `git`, `clang`, `lld`, `llvm-objcopy`, `llvm-ar` | Gatehouse, Trestle, service, kexts | `make`, `bc`, `git`, `clang`, `lld`, `llvm` |
| `rsync` | Installing Linux uapi headers for the service | `rsync` |
| `aarch64-linux-gnu-gcc` and binutils | Service kernel and musl sysroot | `gcc-aarch64-linux-gnu`, `libc6-dev-arm64-cross` |
| `rustc`, `cargo` with `aarch64-unknown-linux-musl` | reims-vgpu | Install with rustup, then `rustup target add aarch64-unknown-linux-musl` |
| `aarch64-apple-darwin-ld` | Injected kexts | Built automatically from cctools-port source into `build/cctools` by `deps`; override with `LD=/path/to/ld64` if you already have one |
| `cmake`, libuuid and libbsd development files | Building bundled libdispatch and cctools ld64 | `cmake`, `libbsd-dev`, `uuid-dev` (Fedora: `libbsd-devel`, `uuid-devel`; Arch: `libbsd`, `util-linux-libs`) |
| `mcopy`, `mkfs.vfat` | Building the FAT32 ESP | `mtools`, `dosfstools` |
| `curl`, `tar`, `unzip`, `cpio`, `gzip`, `xz`, `patch` | Downloads, archives and patches | Base Linux tools |
| `Vulkan` runtime | Guest lavapipe / host display | `libvulkan1`, `vulkan-tools` (optional diagnostics) |

!!! note "cctools ld64 is built for you"

    `ld64.lld` does not reliably implement `-kext` or the arm64e pointer-auth
    relocations used by the injected kexts. The `deps` stage builds
    cctools-port and its bundled libdispatch from source into `build/cctools`
    (linking the host's libuuid and libbsd) and the kext/ESP scripts use that
    linker automatically. You can still put another `aarch64-apple-darwin-ld`
    on `PATH` or set `LD=/path/to/ld64` to override it. The build fails early
    with a clear message if the linker or a cctools build dependency is
    missing.

### Debian / Ubuntu setup

Tested host family: Debian/Ubuntu 24.04.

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

Rust is best installed through rustup so the musl target can be added:

```bash
rustup target add aarch64-unknown-linux-musl
```

If `rustup` is not installed, install Rust with rustup or your distro's
packages and make sure `aarch64-unknown-linux-musl` is available to Cargo.

### Fedora / Arch notes

Package names vary by distribution. You need the same commands listed in the
table above. On Fedora, the QEMU binary is in `qemu-system-aarch64`, the
firmware in `edk2-aarch64`, and cctools' library dependencies are
`libbsd-devel` and `uuid-devel`; on Arch, look for `qemu-full` (or
`qemu-system-aarch64`), `edk2-aarch64`, `clang`, `lld`, `llvm`, `go`, `rust`,
`cmake`, `rsync`, `libbsd`, `util-linux-libs`, `mtools`, `dosfstools` and
`aarch64-linux-gnu-gcc`. Run `./buildnrun check` after installing; it tells
you exactly which command or header is still missing.

### Verify the host

```bash
./buildnrun check
```

A healthy output looks like:

```text
HackintARM: 5 plugin(s) loaded without errors

deps  (1. Build service and tools)
  ok

prepare  (2. Fetch IPSW)
  ok

build  (3. Build image)
  ok

flash  (4. Write to disk)
  ok

run  (5. Run)
  ok
```

You can also inspect the firmware path directly:

```bash
ls /usr/share/edk2/aarch64/QEMU_EFI.fd \
   /usr/share/AAVMF/AAVMF_CODE.fd \
   /usr/share/qemu-efi-aarch64/QEMU_EFI.fd 2>/dev/null
```

At least one must exist. `boot_lantern.sh` and the `run` plugin accept either
Debian/Ubuntu AAVMF path.

## Guest requirements (QEMU reference target)

| Resource | Supported | Notes |
|---|---|---|
| Guest RAM | 4G, 6G, 8G | `run` option `mem`; default **6G** |
| vCPUs | 1–8 | `run` option `cpus`; default **6**. Under TCG, 4 vCPUs is often the fastest for the first boot. |
| Root disk | Raw GPT image from `build` | Built at `build/bnr/combined.img` by default |
| ESP | 512 MiB FAT32 `build/esp.img` | Built by the `build` stage |
| Display | virtio-gpu on virtio-mmio, 1280×720 | One SDL window by default |
| Input | QEMU xHCI + `usb-tablet` + `usb-kbd` | USB HID path, matching a future physical board |
| Service guest | Linux 6.18 + musl + reims-vgpu + lavapipe | Built automatically by `buildnrun` |
| Firmware | EDK2 AAVMF | Provided by the host |

!!! tip "8 GiB guest RAM"

    The guest can be given 8G with `-s run.mem=8G`. On a host with exactly
    8 GiB of RAM this will be tight because QEMU, the TCG translation cache and
    the host desktop all need memory. Use 6G on 8 GiB hosts.

## Hardware floor for physical boards

This is the design target for taking HackintARM off QEMU and onto real AArch64
hardware. See [Machines & Boards](../reference/machines.md) and the repository's
`docs/baremetal.md` for the full porting guide.

| Requirement | Why it is required | Notes |
|---|---|---|
| AArch64 with **EL2** | XNU runs at EL1; Gatehouse/Trestle run at EL2 | Most modern AArch64 application SoCs have EL2 |
| **16 KiB stage-1 granule, or 4K shadow support** | macOS arm64 userspace and XNU are 16K-only | Direct on 16K cores (check `ID_AA64MMFR0_EL1.TGran16`, not the vendor's Linux default). 4K-only cores use Gatehouse's incremental 16K→4K shadow page tables automatically. |
| PAC support, or a CPU the PAC patch path handles | System binaries are arm64e | Native PAuth (Armv9) needs no patch; Cortex-A76-class CPUs use the identity PAC rewriter. |
| GICv2 or GICv3 | XNU's VMApple kernel binds `AppleARMGICv2` / `AppleARMGICv3` | No Apple AIC shim is needed for the VMApple kernel |
| UEFI, or another way to start Gatehouse | The loader is a PE32+ UEFI application | Locked secure-boot SoCs are out |
| Root storage controller | macOS needs its root disk before userland | A Trestle virtio-blk backend over NVMe/SATA/USB/SD is the planned shape |
| Display / GPU with Vulkan | Lantern and `lantern-service` render through Vulkan | The service needs a working DRM/KMS + Vulkan stack on the target |
| xHCI / USB HID or a native input driver | Usable desktop input | USB HID is preferred on SBCs/MiniPCs |

### Planned / test boards

| Board | CPU | 16K | PAC | GIC | Status |
|---|---|---|:---:|---|---|
| **QEMU `virt`** | Emulated `max` | yes | emulated | GICv3 | <span class="status-ok">Supported reference target</span> |
| **QEMU `virt` GICv2** | Emulated `max` | yes | emulated | GICv2 | <span class="status-partial">Developer test target</span> |
| **Raspberry Pi 5** | 4× Cortex-A76 | yes | no (PAC patch path) | GIC-400 (GICv2) | <span class="status-partial">Bring-up code + image/install flow, untested on hardware</span> |
| **Rockchip RK3588** | 4× Cortex-A76 + 4× Cortex-A55 | yes (A76) | no (PAC patch path) | GIC-600 (GICv3) | <span class="status-planned">Planned</span> |
| **Snapdragon X Elite** | Oryon | yes | yes | GICv3 | <span class="status-planned">Planned / candidate</span> |
| **Armv9 SBC/laptop** | Cortex-X2 / A7xx | yes | yes | GICv3 | <span class="status-planned">Ideal if available</span> |
| **Kirin 710A tablet** | Cortex-A73/A53 | **no** | no | — | <span class="status-planned">Planned (4K shadow)</span> (no physical board yet) |

!!! warning "No board has booted macOS yet"

    The physical-board table describes the hardware filter and bring-up
    status. The Raspberry Pi 5 has board detection, runtime CPU/ADT
    rewriting, SD/NVMe storage, RP1 USB HID/mass-storage backends and a V3DV
    service build written and simulator-tested, plus a Pi 5 image/install flow,
    but the first real-board boot has not happened. USB support currently has
    **no hub support**, at most four root-port mass-storage devices, and mass
    storage uses **Bulk-Only Transport (no UAS)**. Do not buy hardware
    expecting a ready-made HackintARM install today.

## Compatibility summary

- **Supported today:** x86-64 Linux host + QEMU `virt` + EDK2 AAVMF + macOS
  27.0/27.3 VMApple IPSW.
- **Not supported:** Arm hosts, macOS/Windows build hosts, physical boards,
  audio/WiFi/Ethernet, laptop input.
- **4K-only CPUs:** supported by Gatehouse's incremental shadow page tables
  (automatic when `ID_AA64MMFR0_EL1.TGran16 == 0`), validated under QEMU with
  `shadow=force`; no physical 4K-only board has been booted yet.
- **Next hardware:** see [Supported Devices](supported-devices.md) and
  [Machines & Boards](../reference/machines.md).
