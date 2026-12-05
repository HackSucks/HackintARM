# HackintARM

**Apple Silicon macOS on non-Apple AArch64 hardware.**

HackintARM boots the retail Apple Silicon kernel collection on machines Apple
never blessed: no QEMU `vmapple` machine model, no proprietary Apple hypervisor,
and eventually no emulator at all.

Today the macOS 27 "Golden Gate" VMApple kernel collection boots through
Gatehouse — Trestle at EL2, XNU at EL1 — with **working SMP**, to `launchd`,
`loginwindow` and a running `WindowServer`, and **macOS draws through Lantern**:
the paravirtual GPU registers, the display links, the guest presents frames and
the host encodes them 1:1 into a window. The first-boot **Setup Assistant
(OOBE) renders** — the screenshot below is its "hello" greeting, the first
screen, before language selection. It completes, the `nvme` account logs in,
and the desktop is usable. **That is the fundamental goal met: macOS on
non-Apple hardware.**

![macOS Setup Assistant running under HackintARM](docs/oobe.png)

*The macOS 27 Setup Assistant's "hello" screen — the first OOBE screen, before
language selection — drawn through Lantern (reims-vgpu on Vulkan) on QEMU
`virt`.*

![macOS login screen after the first-boot OOBE completes](docs/login.png)

*The login screen after Setup Assistant completes. The `nvme` account was
created during OOBE, survives reboots, and every boot reaches this screen. After
the password the spinner turns while the first-login session is built; under
TCG on x86-64 that takes tens of minutes, then the desktop appears.*

**The desktop works.** On 2026-12-04 the `nvme` login produced a real
`gui/501` session and a usable macOS desktop — menu bar, wallpaper, setup
panes, Dock. The keybag for the login handle reaches `First Unlock` /
`unlocked (0)` in the serial log, so the login is not blocked. What remains
missing is the SEP-backed D-key/UIK used by activation and other SEP-gated
services, not login itself. See [`docs/bringup.md`](docs/bringup.md) for the
evidence and the porting work ahead.

---

## Status

| Stage | State |
|---|---|
| UEFI application, serial console | done |
| Kernel collection load, slide, kext init | done |
| Apple Image4 / platform expert / GICv3 | done |
| IOKit matching, BSD init, MACF/AMFI | done |
| Storage transport and APFS root mount | done |
| `launchd`, mount phases, multi-user daemons | done |
| EL2 / stage 2 / Lantern MMIO and FIFO | done |
| SMP (PSCI `CPU_ON` through Gatehouse) | done |
| Guest GPU and IOSurface drivers start | done |
| Guest display created; `loginwindow` lives | done |
| `WindowServer` starts with a Metal device | done |
| Display linked; guest presents frames | done |
| Host window opens; host encodes frames 1:1 | done |
| Setup Assistant (OOBE) draws | **done — see screenshot** |
| OOBE completes; account created and persists | **done — every boot reaches login** |
| Login keybag unlock; `gui/501` session | **done — password accepted, keybag unlocked** |
| Through the OOBE to a usable desktop | **done — desktop reached** |
| A usable desktop | **done** (slow first login under TCG) |
| SEP-backed D-key / UIK (activation, iCloud) | **in progress — next wall** |
| Bare-metal AArch64 | **next — machine description + native GPU backend** |

The current image reaches "Early boot complete. Continuing system boot", exits
launchd's bootstrap mode, and runs the daemon set including `loginwindow`,
`WindowServer` and the Setup Assistant. SMP runs XNU on every configured vCPU
(2 through 6 tested), and the boot's `dlil_init` barrier completes. The kernel
does not panic. The guest's AES/XART accelerator is brought up (its `SecureRoot`
and DPA handshakes are answered), so `AppleVPKeyStore` opens, the login unlocks,
and `WindowServer` draws real frames; the Lantern host window encodes them 1:1
with the guest's presents.

The OOBE now completes: the `nvme` account is created, written to the Data
volume, and survives reboots, and every boot reaches the login screen. The AES
length fix removed the stack-canary panic during account creation. Logging in
works too: `AppleVPKeyStore` logs `Sending First Unlock notification` and
`lock state change unlocked (0)` for the login handle, launchd creates
`gui/501`, and after the first-login work settles (tens of minutes under TCG)
the desktop is usable. The SEP-backed D-key is still absent — `no D-key
present`, `both m key and d key need to be loaded` — so SEP-gated features
(activation/iCloud) remain broken, but it does not block the login. `pkd` is
healthy in the current image — the earlier `PlugInKitDaemon` crash loop is
gone, leaving only one benign dyld shared-region unnest log line. The working
record is in
[`docs/bringup.md`](docs/bringup.md).

The kernel-collection workarounds needed to get this far are in
[`gatehouse/src/patch.c`](gatehouse/src/patch.c) (in-memory fixups applied at
load) and [`tools/patch_kernel.py`](tools/patch_kernel.py) (the six Apple
implementation-defined system-register reads in the staged binary). Each one is
documented and byte-verified; the pristine image in `kernel/` is never
modified.

### Milestones

- [x] UART/serial output
- [x] Kernel collection slides and all prelinked kexts load
- [x] Past `AppleImage4` platform initialisation
- [x] Full IOKit matching phase and BSD init
- [x] Root transport starts, APFS root volume mounts
- [x] `launchd` runs, mount phases complete, userland daemons start
- [x] EL2, stage 2 and the Lantern MMIO/FIFO path
- [x] Guest GPU + IOSurface drivers start; display page created
- [x] `loginwindow` survives
- [x] `AppleParavirtGPU` registers; WindowServer gets a Metal device
- [x] Display links; the guest presents frames
- [x] Host window opens; host encodes guest frames 1:1
- [x] Setup Assistant (OOBE) draws
- [x] OOBE completes; account persists; every boot reaches login
- [x] Login keybag unlocks; `gui/501` session created
- [x] Through the OOBE to a usable desktop
- [x] A usable desktop
- [ ] SEP-backed D-key / UIK (activation, iCloud)
- [x] Pointer-authentication (PAuth) emulation module, host-tested
- [x] Trestle EL2 vectors and stage 2 on the boot path (via Gatehouse)
- [ ] Trestle extracted as the standalone, host-tested library
- [ ] Trestle running standalone instead of QEMU's machine
- [ ] Real hardware

---

## The three sub-projects

HackintARM is an umbrella project. All three parts are bridge-themed.

| Sub-project | Role | Code |
|---|---|---|
| **Gatehouse** | The freestanding UEFI bootloader. Loads the kernel collection, builds the Apple Device Tree (ADT), supplies NVRAM, the trust cache and boot arguments, and jumps to XNU. Portable: the only board-specific input is the ADT description. | [`gatehouse/`](gatehouse/) |
| **Trestle** | The platform layer at EL2. Provides the AVP devices and services macOS expects — device tree, NVRAM, RTC, panic log, PCIe, stage 2, and the trapped paravirtual GPU/IOSurface windows — on machines that do not implement Apple's paravirtual interfaces. It is **already on the boot path**: Gatehouse builds Trestle's device tree and installs and runs its EL2 vectors, stage 2 and MMIO traps today; the [`trestle/`](trestle/) library is the in-progress extraction of that code into a reusable, host-tested form. | [`gatehouse/src/`](gatehouse/src/), [`trestle/`](trestle/) |
| **Lantern** | The paravirtual GPU. Speaks VMApple's graphics protocol to the guest and translates it to a real GPU: Vulkan first, bare-metal GPU backends later. | [`docs/lantern.md`](docs/lantern.md) |

Trestle is designed to be machine-portable: device models never hard-code an
address; the machine description says where each device lives. That is what
lets the same models serve QEMU `virt` now and bare metal later.

All three are versioned the same way as Gatehouse itself: a `DDMMYY` build
number with an optional `a`/`b` stage suffix (`gatehouse/include/version.h`,
`trestle/include/trestle_version.h`, `lantern/include/lantern_version.h`). The
boot banner prints each one with its compiler and build date.

### Lantern, in one paragraph

VMApple exposes graphics as two paravirtual devices (`paravirtualizedgraphics,gpu`
and `paravirtualizedgraphics,iosurface`) backed on real Apple hardware by
`ParavirtualizedGraphics.framework`. HackintARM cannot link that framework, so
Lantern replaces the host side. It vendors
[`steelbrain/reims-vgpu`](https://github.com/steelbrain/reims-vgpu) as the PVG
protocol core — a clean-room, framework-free implementation with a C API and a
swappable `Platform` backend — with the local arm64-guest patches (16 KiB
pages, a 256 GiB task length) under
[`third_party/reims-vgpu`](third_party/reims-vgpu), and adds only the device
front-end, guest-memory mapping and display sink. See
**[`docs/lantern.md`](docs/lantern.md)** for the architecture decision and
bring-up plan.

---

## How a boot works

```
UEFI firmware
    │  BOOTAA64.EFI
    ▼
Gatehouse ── loads MH_FILESET, lays it out 1:1, applies kernel patches,
    │         builds the ADT, NVRAM, trust cache, boot arguments
    ▼
XNU (EL1) ── IOKit matching, BSD init, root media, APFS
    │
    ▼
launchd ── mount phases, daemons, loginwindow/WindowServer
    │
    ▼
Lantern ── paravirtual GPU + IOSurface devices → Vulkan → real display
```

Development runs under QEMU `virt`, with Gatehouse providing the ADT itself.
QEMU's generated device tree is not used for the guest's platform description;
the QEMU device placement and the ADT must agree, and both are derived from the
same machine description.

### Why the VMApple kernel collection

macOS 27 is Apple Silicon only, so there is no "legacy" kernel path left. The
VMApple collection is used because it makes far fewer assumptions about the
SoC than a bare-metal M-series collection: it expects a virtual platform with
paravirtual devices, which is exactly the platform Trestle is built to supply.
The collection on disk is the signed retail image and is never modified;
compatibility work happens in Gatehouse at load time, not in Apple's binaries.

---

## Build and boot

Three artefacts: the bootloader ESP (`build/esp.img`), the root disk
(`combined_build.img`; the preserved, OOBE-complete image is
`combined_oobe_done.img`) and the GPU host (`lantern/host/lantern-host`).

The root disk is built from a decrypted macOS restore image. If you do not
already have one, produce it first; the extraction pipeline is described in
[`docs/ipsw.md`](docs/ipsw.md):

```sh
python3 tools/ipsw_extract.py ...     # pull the members out of the IPSW
python3 tools/im4p_extract.py ...     # unwrap IMG4/IM4P
python3 tools/aea_decrypt.py ...      # decrypt the AEA root to raw APFS
tools/mkisc ...                       # build the iSC/xART container
```

Then:

```sh
# 1. Bootloader + ESP: a 128 MiB FAT image holding Gatehouse, the ADT, the
#    kernel collection, the trust cache and config.txt.  KERNEL and the trust
#    cache come from the decrypted IPSW (see docs/ipsw.md).
make -C gatehouse LANTERN=1
mkdir -p build/esp/EFI/BOOT build/esp/gatehouse
python3 gatehouse/dt/build_adt.py -o build/esp/gatehouse/gatehouse.adt \
    --cpus 2 --lantern --gsrp syscfg
cp gatehouse/BOOTAA64.EFI build/esp/EFI/BOOT/BOOTAA64.EFI
cp gatehouse/BOOTAA64.EFI build/esp/gatehouse/BOOTAA64.EFI
cp gatehouse/config.txt build/esp/gatehouse/config.txt
cp kernel/kernelcache.release.vma2.kc build/esp/gatehouse/kernel
cp kernel/trustcache.release.vma2 build/esp/gatehouse/trustcache
rm -f build/esp.img && truncate -s 128M build/esp.img
mkfs.vfat -F 32 build/esp.img
mcopy -s -i build/esp.img build/esp/EFI ::/EFI
mcopy -s -i build/esp.img build/esp/gatehouse ::/gatehouse

# 2. Root disk: a combined System + Data + Preboot APFS container, plus the
#    iSC partition macOS 27 expects (-isc).  -dyld installs the decrypted dyld
#    shared cache.  -size must leave room for the source plus Data/Preboot;
#    40 GiB is the bring-up size.  See tools/mkcombined/README.md.
(cd tools/mkcombined && go build -o ../../build/bin/mkcombined .)
build/bin/mkcombined -src /path/to/System-root.img -out combined_build.img \
    -size 42949672960 -isc isc-container.img -dyld /path/to/dyld

# 3. GPU host.  Build the vendored reims-vgpu dist where boot_lantern.sh
#    expects it, then build the consumer against its pkg-config file.
(cd third_party/reims-vgpu && cargo xtask dist --platform vulkan \
    --profile release --out ../../build/reims-dist-2)
export PKG_CONFIG_PATH="$PWD/build/reims-dist-2/lib/pkgconfig"
make -C lantern/host

# 4. Boot.  ROOTFMT is raw for the combined image, qcow2 for an overlay.
CPUS=2 ROOTIMG=/path/to/combined_build.img ROOTFMT=raw ./boot_lantern.sh
```

`boot_lantern.sh` boots the existing `build/esp.img`, regenerates the ADT with
the same `CPUS` it gives `-smp`, starts `lantern-host` with the session's
Wayland/X11 display so its SDL window opens, and boots QEMU `virt` with
`virtualization=on`. `qemu/run.sh` is the alternative: with `LANTERN=1` it
rebuilds and stages the ESP itself, then boots the same machine.

The boot is tunable without a rebuild through
[`\gatehouse\config.txt`](docs/config.md): extra kernel boot args, the boot log
(the OpenCore `-v` equivalent), the Apple logo/progress-bar request, and the
serial/debug flags. `boot_lantern.sh` accepts `CONFIG=/path/to/config.txt` to
install one for a single boot.

---

## Bring-up machine

The current target is QEMU `virt` on an x86-64 host, using TCG (software CPU)
so that no Apple hardware is required to develop.

The Lantern path uses [`boot_lantern.sh`](boot_lantern.sh), which stages the
ESP, backs guest RAM with a shared file, starts the `lantern-host` consumer and
boots QEMU with `-M virt,virtualization=on`. **`virtualization=on` is
mandatory**: without it Gatehouse runs at EL1, stage 2 is never installed, the
Lantern windows are not trapped, and the guest's first GPU access aborts.

```sh
CPUS=2 ROOTIMG=/path/to/combined_build.img ROOTFMT=raw ./boot_lantern.sh
```

`boot_lantern.sh` regenerates the ADT with the same `CPUS` it passes to `-smp`
(the tree's `/cpus` and the GIC redistributor region must match the vCPUs QEMU
creates), and gives `lantern-host` the session's Wayland/X11 display so
reims-vgpu's SDL window opens and the library draws the guest's frames.
Without a display in the environment no window opens and the host present count
stays 0.

The older [`qemu/run.sh`](qemu/run.sh) remains for non-Lantern boots and for
its GDB helpers.

Useful variables (see the headers of the scripts):

| Variable | Meaning |
|---|---|
| `ROOTIMG=`, `ROOTFMT=` | root disk and its format (`raw` or `qcow2`) |
| `CPUS=` | vCPU count; the ADT is regenerated to match (`-smp`) |
| `TB_SIZE=` | TCG translation cache in MiB (default 2048) |
| `CONFIG=` | `config.txt` to install on the ESP for this boot |
| `QEMU_EXTRA=` | extra QEMU args (e.g. `-device ramfb` to give the firmware a GOP) |
| `MEM=` | guest RAM (any size; highmem is on and the ADT describes the 64-bit PCIe window) |
| `RAMFILE=` | guest RAM backing file (default `/tmp/lantern.shm`; use disk for large `MEM`) |
| `TAG=` | names the run's logs under `build/run/` |
| `MON=` | QEMU monitor socket |
| `KERNEL=` | kernel collection to boot (`qemu/run.sh`) |
| `ISCIMG=`, `ISCFMT=` | auxiliary storage, iSC/xART container (`qemu/run.sh`) |
| `TRUSTCACHE=` | static trust cache (`qemu/run.sh`) |
| `RAMDISK=`, `RAMDISKTC=` | restore ramdisk and its trust cache (`qemu/run.sh`) |
| `BOOTARGS=` | extra kernel arguments (`qemu/run.sh`) |
| `INIT=`, `INITARG=` | PID 1 override for bring-up (`qemu/run.sh`) |
| `CPU=` | guest CPU model (`qemu/run.sh`) |

`qemu/run.sh` builds Gatehouse, regenerates the ADT, stages an EFI System
Partition in `build/esp`, and starts QEMU with AAVMF, GICv3 and a GDB stub on
`:1234` (opt-in with `GDB=1`). `boot_lantern.sh` uses the same `build/esp` but
adds the shared RAM object, the host consumer and the Lantern machine flags.

RAM above 3 GiB works: QEMU's `highmem` is on, `/arm-io/pcie` describes the
64-bit MMIO window the modern virtio BARs are placed in, and Gatehouse links
the PE at 0x40200000 so its own image sits below the DRAM window it reports to
XNU (XNU reuses anything inside that window, which would otherwise clobber the
EL2 stacks and stage-2 tables). The CPU count is independent: the ADT is
regenerated per `CPUS`. More vCPUs speed up parallel daemon bring-up but not
the single-threaded OOBE render, which is CPU-bound under TCG (8 vCPUs can be
*slower* there than 4).

Root images are assembled by `tools/mkcombined`; the current bring-up images are
40 GB containers with the decrypted dyld shared cache and the transplanted
`libLaunchServicesSupport.dylib`. A writable, non-full APFS container matters:
the smaller images hit APFS checkpoint `ENOSPC` under TCG.

The QEMU `virt` bring-up is complete end to end: OOBE, login keybag, user
session, desktop. The machine is now a development vehicle rather than a
destination. The remaining keystore/SEP work is platform code that carries over
unchanged; for bare metal, only the machine description and the GPU backend
should need to change.

---

## Disk tooling

The decrypted APFS volume is the input to disk assembly. The guest boots from
the resulting GPT disk, which carries the iSC partition and the APFS System,
Data and Preboot volumes; `qemu/run.sh` prefers its writable qcow2 overlay
when present. Nothing in the boot path retains AEA or an IPSW.

| Tool | Purpose |
|---|---|
| [`tools/ipsw_extract.py`](tools/ipsw_extract.py) | pull members out of an IPSW with HTTP Range requests |
| [`tools/im4p_extract.py`](tools/im4p_extract.py) | unwrap IMG4/IM4P payloads |
| [`tools/aea_decrypt.py`](tools/aea_decrypt.py) | decrypt the AEA root image to a raw APFS container |
| [`tools/mkisc`](tools/mkisc/) | build the iSC/xART auxiliary-storage container |
| [`tools/mkcombined`](tools/mkcombined/) | assemble System/Data/Preboot APFS volumes and a combined GPT disk |

`mkcombined` can build the single GPT disk macOS 27 expects (iSC partition 1,
main APFS container partition 2), inject the extracted dyld shared cache, and
populate the Data volume from the installer's `/System/Library/Templates/Data`.
The template matters: daemons such as `logd` assume its directory skeleton
exists, and their sandbox profiles do not allow creating the missing parents.

The restore image we use, its build identity and its member map are recorded in
[`docs/ipsw.md`](docs/ipsw.md). The detailed boot narrative — every wall hit on
the way to `launchd`, and the evidence for each fix — is in
[`docs/bringup.md`](docs/bringup.md).

---

## Requirements

For the eventual bare-metal target:

- AArch64 with ARMv8.2/8.3 extensions. The arm64e kernel uses pointer
  authentication; native PAuth is the simplest path. A host-tested PAuth
  emulation module exists but is not yet wired into the boot path — once it is,
  SoCs without PAuth (for example the Cortex-A76 in a Raspberry Pi 5) become
  candidates.
- Support for **16 KiB pages** (or a CPU/MMU configuration that can run a
  16 KiB-page kernel).
- UEFI firmware, for Gatehouse.

For development on the QEMU `virt` target, any x86-64 or AArch64 host with QEMU
and EDK2 AAVMF works; no Apple hardware is needed.

---

## Repository layout

```
gatehouse/          UEFI bootloader (C + a little asm)
  dt/build_adt.py   builds the ADT blob handed to XNU
  src/patch.c       kernel-collection workarounds
trestle/            platform layer at EL2 (runs via Gatehouse; standalone extraction in progress)
  src/              device models, ADT builder, machine descriptions
docs/               design and bring-up documentation
tools/              host-side helpers (IPSW, AEA, Mach-O, ADT, disk images)
qemu/               run.sh and GDB helpers for the QEMU virt target
kernel/             extracted Apple images (not in git)
```

The GPU front-end lives under `lantern/`: the reims-vgpu host consumer, the
shared-RAM QEMU adapter and the device front-end. `gatehouse/src/lantern.c` is
the EL2 side that traps the two windows and forwards them to the host.

---

## Documentation

- [`docs/lantern.md`](docs/lantern.md) — Lantern architecture, PVG device
  contract, and bring-up phases
- [`docs/config.md`](docs/config.md) — `\gatehouse\config.txt`: boot args, boot
  log, Apple logo/progress, serial and debug flags
- [`docs/bringup.md`](docs/bringup.md) — current boot status, the desktop/keybag
  evidence, and how to diagnose inside the guest
- [`docs/ipsw.md`](docs/ipsw.md) — the restore image and its contents
- [`trestle/docs/design.md`](trestle/docs/design.md) — Trestle's device-model
  architecture
- [`LICENSING.md`](LICENSING.md) — the mixed-licence policy

---

## Licence

Everything HackintARM authors is **GPL-2.0-or-later**. Acidanthera kexts are
GPL-3.0-or-later and combine with the core under GPLv3 terms. Linux
`GPL-2.0-only` code is kept isolated. The full policy is in
[`LICENSING.md`](LICENSING.md); the GPLv2 text is in [`LICENSE`](LICENSE).

Lantern vendors `reims-vgpu`, which is dual-licensed
`GPL-2.0-or-later OR LGPL-3.0-or-later`; the GPL option is compatible with this
tree.

---

## Roadmap

The under-QEMU bring-up is done through a usable desktop. What remains splits
into finishing the platform and porting it:

1. **SEP-backed keystore** — supply a persistent D-key/UIK (in-memory
   `AppleVPKeyStore` fixup or a small virtual-SEP keystore over AES/XART) so
   activation and iCloud stop failing with `Invalid UIK/UCRT`.
2. **Desktop polish** — capture the finished-desktop screenshot, quiet the
   remaining `DumpPanic` churn, and cut the tens-of-minutes first-login under
   TCG.
3. **Trestle library** — finish extracting the EL2 platform layer that already
   runs via Gatehouse into the standalone, host-tested `trestle/` device
   models, so the machine description, not the bootloader, carries the devices.
4. **PAuth on the boot path** — wire the host-tested PAuth emulation module
   into Trestle for SoCs without pointer authentication (e.g. Pi 5's A76).
5. **Bare metal** — EFI + Trestle + a native GPU backend, with only the
   `Platform` and machine description differing.

There is no reliable ETA. Everything above is incremental on a working system;
the fundamental "boot macOS to a usable desktop on non-Apple hardware" goal is
met.
