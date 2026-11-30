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
(OOBE) renders** — the screenshot below is its language chooser.

![macOS Setup Assistant running under HackintARM](docs/oobe.png)

*The macOS 27 Setup Assistant, drawn through Lantern (reims-vgpu on Vulkan) on
QEMU `virt`: the language chooser of the first-boot OOBE.*

The remaining frontier is getting all the way through the Setup Assistant to a
usable desktop: the key store (AKS) and a few daemons are still degraded. See
[`docs/bringup.md`](docs/bringup.md) for the evidence.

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
| Through the OOBE to a usable desktop | **in progress — key store / AKS** |
| A usable desktop | pending |
| Bare-metal AArch64 | after the QEMU `virt` target is complete |

The current image reaches "Early boot complete. Continuing system boot", exits
launchd's bootstrap mode, and runs the daemon set including `loginwindow`,
`WindowServer` and the Setup Assistant. With `-smp 2` both vCPUs run XNU, and
the boot's `dlil_init` barrier completes. The kernel does not panic. The guest's
AES/XART accelerator is brought up (its `SecureRoot` and DPA handshakes are
answered), so `AppleVPKeyStore` opens and `WindowServer` draws real frames; the
Lantern host window encodes them 1:1 with the guest's presents. The key store
is not fully clean yet — `AppleKeyStoreUserClient` opens from `contextstored`
are denied by MACF, and `pkd` crash-loops because the image's dyld shared cache
lacks `PlugInKitDaemon` — so the OOBE does not yet complete. The working record
is in [`docs/bringup.md`](docs/bringup.md).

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
- [ ] Through the OOBE to a usable desktop
- [ ] A usable desktop
- [ ] Trestle on the boot path instead of QEMU's machine
- [ ] Real hardware

---

## The three sub-projects

HackintARM is an umbrella project. All three parts are bridge-themed.

| Sub-project | Role | Code |
|---|---|---|
| **Gatehouse** | The freestanding UEFI bootloader. Loads the kernel collection, builds the Apple Device Tree (ADT), supplies NVRAM, the trust cache and boot arguments, and jumps to XNU. Portable: the only board-specific input is the ADT description. | [`gatehouse/`](gatehouse/) |
| **Trestle** | The platform layer at EL2. Provides the AVP devices and services macOS expects — device tree, NVRAM, RTC, panic log, PCIe, stage 2, and the trapped paravirtual GPU/IOSurface windows — on machines that do not implement Apple's paravirtual interfaces. | [`trestle/`](trestle/) |
| **Lantern** | The paravirtual GPU. Speaks VMApple's graphics protocol to the guest and translates it to a real GPU: Vulkan first, bare-metal GPU backends later. | [`docs/lantern.md`](docs/lantern.md) |

Trestle is designed to be machine-portable: device models never hard-code an
address; the machine description says where each device lives. That is what
lets the same models serve QEMU `virt` now and bare metal later.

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

The near-term target is under QEMU `virt`, with Gatehouse providing the ADT
itself. QEMU's generated device tree is not used for the guest's platform
description; the QEMU device placement and the ADT must agree, and both are
derived from the same machine description.

### Why the VMApple kernel collection

macOS 27 is Apple Silicon only, so there is no "legacy" kernel path left. The
VMApple collection is used because it makes far fewer assumptions about the
SoC than a bare-metal M-series collection: it expects a virtual platform with
paravirtual devices, which is exactly the platform Trestle is built to supply.
The collection on disk is the signed retail image and is never modified;
compatibility work happens in Gatehouse at load time, not in Apple's binaries.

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
CPUS=2 ROOTIMG=/path/to/combined.img ROOTFMT=raw ./boot_lantern.sh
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
| `MEM=` | guest RAM (the Lantern shared file is the same size) |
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

Root images are assembled by `tools/mkcombined`; the current bring-up images are
40 GB containers with the decrypted dyld shared cache and the transplanted
`libLaunchServicesSupport.dylib`. A writable, non-full APFS container matters:
the smaller images hit APFS checkpoint `ENOSPC` under TCG.

The QEMU `virt` machine is a development vehicle, not the destination. Once
Lantern and the remaining devices work there, only the machine description and
the GPU backend should change for bare metal.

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

- AArch64 with ARMv8.2/8.3 extensions and **pointer authentication** (PAuth).
  SoCs without PAuth are not compatible for now.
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
trestle/            platform layer / hypervisor (in progress)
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
- [`docs/bringup.md`](docs/bringup.md) — current boot status, the
  WindowServer wall, and how to diagnose it in the guest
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

1. **Lantern device probe** — publish the GPU and IOSurface nodes; bring the
   MMIO register file, interrupts and guest-memory map up under QEMU `virt`.
2. **PVG protocol** — FIFOs, resources, textures and command streams over
   Vulkan via reims-vgpu's `Platform` backend.
3. **Scanout** — done: the host window opens under SDL/Wayland and encodes every
   guest frame; the OOBE now draws.
4. **Trestle** — move the same device models onto the boot path, replacing
   QEMU's machine description.
5. **Bare metal** — EFI + Trestle + a native GPU backend, with only the
   `Platform` and machine description differing.

There is no reliable ETA. The boot-to-userland stage is done and the first-boot
OOBE now draws; completing the Setup Assistant (the key store/AKS path) and a
usable desktop, then bare metal, are large, device-specific projects.
