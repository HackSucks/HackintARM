# HackintARM

**Apple Silicon macOS on non-Apple AArch64 hardware.**

HackintARM boots the retail macOS 27 "Golden Gate" (26A428, VMApple) kernel
collection on machines Apple never blessed. It does not use QEMU's `vmapple`
machine model or Apple's hypervisor: Gatehouse/Trestle run at EL2, XNU runs at
EL1, and Lantern translates the VMApple paravirtual GPU to Vulkan on a real GPU.
The same design is the path to bare metal.

![macOS 27 desktop with About This Mac](docs/desktop.png)

*macOS 27 "Golden Gate" on a non-Apple x86-64 host: Finder, the real app icons,
the restored wallpaper and About This Mac, all drawn through Lantern
(reims-vgpu on Vulkan) on QEMU `virt` with no Apple machine model and no
Apple hypervisor. `HackintARMFixup` renamed the machine to **HackintARM**, and
Gatehouse now places the kernel window at the bottom of RAM so `hw.memsize`
reports 5.80 GB of the 6 GiB (it previously reported the upper half, 2.92 GB,
which also starved `WallpaperAgent` into a black desktop). The machine name,
processor and serial are set from `config.txt` (`model=`, `chip=`,
`serial-number=`); with `chip=` empty, About reports the CPU the machine
actually runs on. Early bring-up images grafted the AppOS cryptex onto the
System root, so Safari landed at `/System/Applications/Safari.app` while the
shipped Dock and the Safari LaunchAgents address `/System/Cryptexes/App/...`
(the cryptex's real mount); that path was empty, so the Dock drew `?` for
Safari even though the app could still launch by bundle id. `mkimage.sh` now
grafts AppOS at `Preboot:Cryptexes/App`, where that symlink resolves.*

![macOS Setup Assistant running under HackintARM](docs/oobe.png)

*The first-boot Setup Assistant, also through Lantern.*

![macOS login screen after the first-boot OOBE](docs/login.png)

*The login screen after OOBE. The `nvme` account lives on the Data volume and
survives reboots.*

## Where it stands

The core bring-up is done: a retail, signed Apple kernel collection boots,
initialises IOKit and BSD, mounts APFS, starts `launchd`, runs the daemon set,
completes the first-boot OOBE, unlocks the login keybag, creates `gui/501`, and
reaches a desktop through Lantern. SMP, stage 2, the paravirtual GPU, input and
the display path all work.

The remaining work is platform services rather than boot. The keystore state
persists now — the XART seeds survive a reboot — so the only D-key gap left is
that nothing creates the D-key yet: that needs the Apple Virtual Platform
identity/PKA host device. Also left: the cryptex app icons and the bare-metal
port. The home-folder/firmlink and post-login OOBE issues are fixed in the
image builder.

| Area | State |
|---|---|
| UEFI loader, serial console, kernel collection load/slide | done |
| Apple Image4, platform expert, GICv3, IOKit, BSD init | done |
| Storage transport, APFS System/Data/Preboot mount | done |
| EL2, stage 2, Lantern MMIO/FIFO, SMP via PSCI | done |
| Guest GPU + IOSurface drivers, WindowServer, display link | done |
| First-boot OOBE, account creation, login keybag, `gui/501` | done |
| Desktop reached through Lantern | done |
| Machine identity (`product-name`) and full `hw.memsize` | done in Gatehouse + `HackintARMFixup` |
| Data-side firmlinks (Finder home/Dock) | fixed in `mkcombined` |
| Post-login OOBE reports FINISHED and stops rerunning | fixed in `mkimage.sh`/quiet-oobe |
| D-key/UIK (activation, iCloud, App Store, iMessage) | XART seed store persists across reboot; the D-key itself is not created yet (needs the AVP identity/PKA host device) |
| Apple Silicon identity: model/chip/serial from `config.txt`, `tools/gensmbios-silicon` | done |
| Bare-metal AArch64 | next |

The boot path does not modify Apple's signed binaries on disk. Gatehouse applies
its compatibility fixups in memory while loading the kernel collection; the
pristine images under `kernel/` are only read.

## Architecture

```
host (x86-64 Linux, QEMU virt + TCG)
  │
  ├─ Gatehouse / Trestle (EL2)
  │    kernel-collection load, ADT, NVRAM, stage 2,
  │    MMIO traps, paravirtual devices, PSCI
  │
  ├─ XNU (EL1)  macOS 27 VMApple kernel collection
  │    IOKit, BSD, APFS, launchd, WindowServer
  │
  └─ Lantern / reims-vgpu (host)
       VMApple PVG protocol → Vulkan → host window
```

On bare metal the same EL2 layer supplies the platform descriptions and traps
that QEMU supplies today. The only board-specific input is the machine
description and the GPU backend.

### Sub-projects

| Sub-project | Role | Code |
|---|---|---|
| **Gatehouse** | Freestanding UEFI bootloader and EL2 runtime: loads the kernel collection, builds the ADT, supplies NVRAM and the trust cache, installs stage 2 and the device traps. | [`gatehouse/`](gatehouse/) |
| **Trestle** | The portable platform layer: device models, ADT construction, NVRAM/RTC/panic/PCIe, machine descriptions. Gatehouse runs the EL2 side today; [`trestle/`](trestle/) is the standalone extraction. | [`trestle/`](trestle/) |
| **Lantern** | The paravirtual GPU host: speaks VMApple's graphics protocol and translates it through Vulkan. Vendors `reims-vgpu`. | [`lantern/`](lantern/), [`docs/lantern.md`](docs/lantern.md) |
| **lantern-service** | The bare-metal GPU service: a tiny Linux guest that owns the GPU and scanout so XNU keeps the SoC. Design, targets and budgets are separate from the XNU bring-up. | [`docs/lantern-service.md`](docs/lantern-service.md), [`targets/`](targets/), [`ci/`](ci/) |
| **TrestleSEP / kexts** | Gatehouse-time kext injection and the virtual-SEP/keystore work. | [`kexts/`](kexts/) |
| **mkcombined / quiet-oobe** | Image assembly, firmlink/flag repair, and the TCG-only setup/workload toggles. | [`tools/mkcombined/`](tools/mkcombined/), [`tools/quiet-oobe/`](tools/quiet-oobe/) |

## Running on QEMU virt

### The wizard (recommended)

The repository vendors [Build'n Run](third_party/buildnrun) and ships four
plugins under `bnr/`. `./buildnrun` is the whole flow:

1. **Fetch IPSW** — resolve a VirtualMac2,1 IPSW from ipsw.me (or paste a URL,
   or point at a local IPSW), read `BuildManifest.plist`, range-fetch only the
   members needed, decrypt the AEA root and SystemOS, extract the dyld shared
   cache and `libLaunchServicesSupport`, and build the iSC container.
2. **Build image** — write the combined System + Data + Preboot APFS disk and
   the Gatehouse ESP. The QEMU target produces a bootable ESP; `pi5`/`rk3588`
   currently produce the same root image for the bare-metal path.
3. **Write to disk** — copy to a file or a physical block device (confirmed).
4. **Run** — `boot_lantern.sh` under QEMU/Lantern, or print
   `Restart and Good luck!` for bare metal.

State, logs and the extracted members live under `build/bnr/` (gitignored).
`26A428` (macOS 27.0) is the known-good build; the in-memory Gatehouse patches
are matched to it. The rest of this section is the same pipeline manually.

### Prerequisites

- A Linux host with QEMU (TCG is fine), EDK2 AAVMF, Go, Rust, and a working
  Vulkan driver with a Wayland or X11 session.
- A decrypted macOS 27 root image. The extraction pipeline is in
  [`docs/ipsw.md`](docs/ipsw.md): `tools/ipsw_extract.py`,
  `tools/im4p_extract.py`, `tools/aea_decrypt.py`, then `tools/mkisc`.

`kernel/` is not in git; it must contain the extracted
`kernelcache.release.vma2.kc` and `trustcache.release.vma2`.

### 1. Gatehouse and the ESP

```sh
make -C gatehouse LANTERN=1

mkdir -p build/esp/EFI/BOOT build/esp/gatehouse
python3 gatehouse/dt/build_adt.py -o build/esp/gatehouse/gatehouse.adt \
    --cpus 6 --lantern --gsrp syscfg
cp gatehouse/BOOTAA64.EFI build/esp/EFI/BOOT/BOOTAA64.EFI
cp gatehouse/BOOTAA64.EFI build/esp/gatehouse/BOOTAA64.EFI
cp gatehouse/config.txt build/esp/gatehouse/config.txt
cp kernel/kernelcache.release.vma2.kc build/esp/gatehouse/kernel
cp kernel/trustcache.release.vma2 build/esp/gatehouse/trustcache

rm -f build/esp.img
truncate -s 128M build/esp.img
mkfs.vfat -F 32 build/esp.img
mcopy -s -i build/esp.img build/esp/EFI ::/EFI
mcopy -s -i build/esp.img build/esp/gatehouse ::/gatehouse
```

`boot_lantern.sh` regenerates the ADT for its `CPUS`, but it does **not**
rebuild Gatehouse or refresh the ESP. After changing Gatehouse, rebuild and
copy the EFI:

```sh
make -C gatehouse LANTERN=1
mcopy -o -i build/esp.img gatehouse/BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
```

### 2. Root disk

`mkcombined` assembles one GPT disk with the iSC partition and a combined
System + Data + Preboot APFS container. `mkimage.sh` is the supported driver:

```sh
(cd tools/mkcombined && go build -o mkcombined .)

SRC=/path/to/System-root.img \
DATA_SRC=/path/to/combined_oobe_done.img \
OUT=/path/to/combined_build.img \
SIZE=42949672960 \
QUIET_OOBE=1 \
./mkimage.sh
```

- `SRC` is the System source image (default `combined_lss2.img`).
- `DATA_SRC` carries an existing Data volume into the new container, so an
  account, home and first-login state survive a rebuild. Omit it to start from
  the installer template.
- `SIZE` is the APFS container size; 40 GiB is the bring-up size and avoids APFS
  checkpoint `ENOSPC` under TCG.
- `QUIET_OOBE=1` installs the TCG-only workload toggles (hang detector,
  Spotlight indexing, and the completed Setup Assistant state).
- `SYSTEMOS` is a decrypted cryptex image union-overlaid on the System volume;
  `APPOS` is the AppOS cryptex, grafted at `Preboot:Cryptexes/App` so it lands
  at `/System/Cryptexes/App` (not overlaid on the System volume — see above).
  `DYLD` is the decompressed `System/Library/dyld` directory and `LSS` the
  transplanted `libLaunchServicesSupport.dylib`. The wizard's prepare step fills
  all four for a fresh IPSW build.
- `PREBOOT_OS` / `PREBOOT_APP` (with `_HASH` and `_TC`) graft the cryptexes
  under `Preboot/…/cryptex1/current`. Omit them and libignition skips the graft,
  which is the bring-up path.
- `DRY=1` walks and overlays without writing, to check the recipe.

**Never point `OUT` at `combined_oobe_done.img`.** That image is the preserved
OOBE-complete desktop reference and is only ever read.

### 3. Lantern host

```sh
(cd third_party/reims-vgpu && cargo xtask dist --platform vulkan \
    --profile release --out ../../build/reims-dist-2)
export PKG_CONFIG_PATH="$PWD/build/reims-dist-2/lib/pkgconfig"
make -C lantern/host
```

### 4. Boot

```sh
ROOTIMG=/path/to/combined_build.img \
ROOTFMT=raw \
CPUS=6 MEM=6G TB_SIZE=2048 INPUT=usb LNT_MODE=1280x720 \
./boot_lantern.sh
```

The account is `nvme` / `nvme`. Under TCG the first login and the post-login
OOBE take tens of minutes; a spinner or black frame is not a hang. Do not
interrupt the first session while APFS and the per-user caches are being built.

`boot_lantern.sh` regenerates the ADT to match `CPUS`, backs guest RAM with a
shared file, starts `lantern-host` on the session's display, and boots QEMU
with `-M virt,virtualization=on`. `virtualization=on` is mandatory: without it
Gatehouse runs at EL1, stage 2 is absent, and the first GPU access aborts.

Useful variables:

| Variable | Meaning |
|---|---|
| `ROOTIMG=`, `ROOTFMT=` | root image and format (`raw` or `qcow2`) |
| `CPUS=` | vCPU count; the ADT and `-smp` are regenerated to match |
| `MEM=` | guest RAM |
| `TB_SIZE=` | TCG translation cache, MiB |
| `INPUT=` | `usb`, `tablet`, `mouse`, `both`, or `none` |
| `LNT_MODE=` | Lantern guest resolution |
| `CONFIG=` | `config.txt` to install on the ESP for this boot |
| `QEMU_EXTRA=` | extra QEMU arguments, e.g. `-device ramfb` for a GOP |
| `TAG=` | names the run's logs under `build/run/` |
| `QMP=` | QEMU monitor socket; use `QEMU_EXTRA` for a second socket |

`config.txt` (installed with `CONFIG=`, or the in-tree `gatehouse/config.txt`)
also carries the machine identity: `model=` names the computer, `chip=` names
the processor (empty reports the CPU the machine runs on), and `serial-number=`
sets the platform serial. `tools/gensmbios-silicon` generates a serial and
writes those keys; `boot_lantern.sh` rebuilds the device tree from it each boot.

`qemu/run.sh` remains for non-Lantern boots and GDB.

### Working with a preserved image

To experiment without touching the OOBE-complete image, boot it through a qcow2
overlay:

```sh
qemu-img create -f qcow2 -F raw \
    -b /path/to/combined_oobe_done.img /path/to/oobe_overlay.qcow2

ROOTIMG=/path/to/oobe_overlay.qcow2 ROOTFMT=qcow2 ./boot_lantern.sh
```

All writes go to the overlay. The base image stays byte-identical.

## Verifying a boot

- **Serial log:** `build/run/serial-$TAG.log`. Gatehouse, XNU and launchd all
  print there. The first GPU access, APFS mount, keybag unlock and session
  creation are all visible.
- **Host screen:** `grim` works for the Lantern window. QEMU `screendump` is
  blank for this display. Use the compositor to find the window geometry, e.g.
  `hyprctl clients`.
- **Input automation:** QMP `sendkey` and `input-send-event` drive the guest
  directly. Clicking the middle of the wallpaper unfocuses the login field; type
  into the already-focused field and verify the dots before Enter.
- **Offline image inspection:** `apfs-fuse` reads the System/Data volumes
  read-only; `tools/mkcombined/cmd/inspectflags` prints the BSD flags for both
  sides of every firmlink; `tools/mkcombined/cmd/inspectvol` prints volume group
  membership and feature flags.
- **Guest logs:** the Data volume's `private/var/db/diagnostics` holds the
  unified log. A tracev3 reader recovers the userland side. The signals for the
  home/Dock bug are `APFSContainerVolumeGroupGetFirmlinks: Unable to resolve
  filename`, `GetFirmlinks from APFS failed`, Finder's `.file/id=…` `fnfErr`
  and `homeDirectoryForCurrentUser` warning. All four must be absent.
- **Size gates:** `ci/check-sizes.py` enforces the `lantern-service` on-disk
  budgets from `targets/<target>/budget.json`.

A correct firmlink setup shows `SF_FIRMLINK (0x00800000)` on **both** the System
and Data sides, and every target in `/usr/share/firmlinks` must exist on Data.
A rebuilt image prints:

```
firmlink: set SF_FIRMLINK on 19 Data target(s) (1 created, 0 non-directory)
```

The created target is `/AppleInternal`. The kernel tolerates an absent target
(`Found 18 firmlinks`), but `APFSContainerVolumeGroupGetFirmlinks`, the user
client Finder and DesktopServices call, fails the whole query on the first
unresolvable name. That produced the invalid `.file/id` URL, the home-folder
alert and the broken known-folder nodes.

## Bare metal

The hardware floor and porting decisions are in
[`docs/baremetal.md`](docs/baremetal.md):

- **16 KiB stage-1 granule** is a hard filter; XNU arm64 is 16K-only.
- **PAC** is native on Armv9, or patched to identity at load on A76-class
  boards.
- **AIC over GIC**: XNU expects Apple's interrupt controller, so EL2 supplies
  the shim.
- **UEFI**, NVMe, xHCI, a NIC and an open GPU driver.

The GPU does not move into XNU. A separate tiny Linux guest owns the GPU and
scanout, so XNU keeps the whole SoC. Its design is in
[`docs/lantern-service.md`](docs/lantern-service.md):

- one vCPU, **never pinned**, time-shared onto a physical core; XNU gets the
  core whenever the Linux vCPU is not runnable;
- blocking WFI in Trestle (the current handler polls and returns `ELR+4`, so it
  traps but does not deschedule), a tiny vCPU scheduler, and a tight Linux
  timeslice;
- static musl, one binary as `/init`, no init system;
- one DRM driver, one display path, and exactly one Vulkan ICD;
- per-target `tinyconfig` fragments and numeric CI gates for idle wakeups, RSS,
  frame-submit p99, doorbell wake latency and image size.

RK3588 (PanVK) and Raspberry Pi 5 (V3DV) are the first two target directories.

## Repository layout

```
gatehouse/        UEFI bootloader + EL2 runtime; dt/build_adt.py; src/patch.c
trestle/          portable platform layer and machine descriptions
lantern/          paravirtual GPU host (reims-vgpu consumer)
kexts/            Gatehouse-time kext injection and TrestleSEP
tools/mkcombined/ image assembly; firmlink-flag repair; inspectflags/inspectvol
tools/quiet-oobe/ TCG-only hang/Spotlight toggles
targets/          lantern-service per-target Kconfig, Mesa and budget files
ci/               size-gate checks
qemu/             run.sh and GDB helpers
kernel/           extracted Apple images (not in git)
docs/             bring-up, Lantern, bare metal, IPSW and configuration docs
```

## Documentation

- [`docs/bringup.md`](docs/bringup.md) — boot narrative, evidence, and guest
  diagnostics
- [`docs/lantern.md`](docs/lantern.md) — Lantern/PVG architecture
- [`docs/lantern-service.md`](docs/lantern-service.md) — mini Linux GPU guest,
  Trestle scheduling contract and budgets
- [`docs/baremetal.md`](docs/baremetal.md) — hardware floor, PAC, AIC, bare-metal
  plan
- [`docs/config.md`](docs/config.md) — `\gatehouse\config.txt`
- [`docs/ipsw.md`](docs/ipsw.md) — restore image extraction
- [`trestle/docs/design.md`](trestle/docs/design.md) — Trestle device models
- [`LICENSING.md`](LICENSING.md) — mixed-licence policy

## Licence

Everything HackintARM authors is **GPL-2.0-or-later**. Acidanthera kexts are
GPL-3.0-or-later and combine with the core under GPLv3 terms. Linux
`GPL-2.0-only` code is kept isolated. The full policy is in
[`LICENSING.md`](LICENSING.md); the GPLv2 text is in [`LICENSE`](LICENSE).

Lantern vendors `reims-vgpu`, dual-licensed
`GPL-2.0-or-later OR LGPL-3.0-or-later`; the GPL option is compatible with this
tree.

## Finishing the port

1. **D-key creation** — the keystore state persists now (the XART seeds survive
   a reboot), but nothing creates the D-key yet. It needs the Apple Virtual
   Platform identity/PKA host device (a virtio identity backend) so
   `mobileactivationd` and the D-key/UIK path run; that is also the gateway to
   activation, iCloud, the App Store and iMessage.
2. **Bare metal** — Trestle standalone, AIC-over-GIC, the PAuth path on A76,
   the lantern-service GPU guest, and big.LITTLE scheduling experiments.