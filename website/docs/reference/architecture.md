# Architecture

HackintARM is a small AArch64 platform stack underneath a stock macOS VMApple
kernel collection. Here's how a boot flows through it.

## Boot flow

```text
EDK2 / UEFI firmware
  │
  └─ Gatehouse (UEFI PE32+ application)
       ├─ reads \gatehouse\config.txt
       ├─ builds ADT, NVRAM, trust cache and boot_args
       ├─ loads the kernel collection from \gatehouse\kernel
       ├─ applies in-memory kernel fixups
       ├─ injects \gatehouse\*.kext into an auxiliary kernel collection
       ├─ places lantern-service (Image + initramfs + DTB) in a RAM window
       └─ installs Trestle at EL2 and erets to XNU at EL1
            │
            ├─ XNU (EL1) ── launchd ── Setup Assistant / WindowServer / desktop
            │
            └─ lantern-service (EL1, tiny Linux)
                 └─ reims-vgpu ── Vulkan (lavapipe on QEMU) ── display scanout
```

Gatehouse runs at EL2 on QEMU (`virtualization=on`) and on a board. It builds
stage-2 translation and trap vectors before handing XNU control at EL1.
Trestle stays resident at EL2 to service traps, emulate devices and schedule
the service guest.

## Components

### Gatehouse (`gatehouse/`)

The UEFI bootloader. It:

- reads optional `\gatehouse\config.txt`;
- builds the Apple device tree (ADT) from the selected machine description;
- sets up NVRAM and the static trust cache;
- loads the kernel collection and applies version-independent in-memory fixups
  (located by symbols/instruction shapes, not hardcoded addresses);
- injects freestanding kexts into an in-memory auxiliary kernel collection;
- loads `lantern-service` (kernel, initramfs, DTB) into a reserved RAM window
  when `service=1`;
- runs incremental 16K→4K shadow page tables when the CPU lacks 16K stage-1
  support (automatic; inactive on 16K-capable CPUs);
- installs Trestle at EL2 and jumps to XNU.

The kernel collection and macOS disk are never modified on disk.

### Trestle (`trestle/`)

The platform library at EL2. It provides:

- stage-2 memory translation and MMIO trap routing;
- the virtual PCIe root complex (ECAM, config space, BARs, MSI-X/INTx);
- virtio transport and device models (block, net, input, etc.);
- platform device models: NVRAM, RTC, panic log, AES/XART accelerator;
- GICv2/GICv3 support and interrupt routing;
- the cooperative scheduler that time-shares `lantern-service` with XNU.

### Lantern (`lantern/`) and lantern-service (`service/`)

Lantern implements the VMApple paravirtual GPU contract used by the stock
`AppleParavirtGPU` and `AppleParavirtIOSurface` kexts. It splits into:

- **Guest-facing side** (`gatehouse/src/lantern.c`, stage 2): two MMIO windows
  (`gfx`, `iosurface-mapper`), trap routing and interrupt injection.
- **Protocol core**: the vendored reims-vgpu fork, which owns FIFOs, tasks,
  resources, IOSurfaces and display state.
- **Transport**: the co-located Linux guest (`lantern-service`), which runs
  reims-vgpu over a shared-memory mailbox and presents frames through KMS.
  The standalone `lantern/host` launcher (`HOST=1`) is legacy/diagnostic only.

On QEMU, `lantern-service` uses Mesa lavapipe as its software Vulkan ICD. On
physical boards it uses the target's Vulkan driver (Pi 4/5: V3DV). The service
handles guest mode changes and scales/letterboxes frames into the scanout, and
can report its physical display size with the mode's aspect so macOS picks a
sensible desktop scale.

### Kexts (`kexts/`)

Small freestanding Mach-O kernel extensions injected at boot:

| Kext | Purpose |
|---|---|
| `HackintARMFixup` | General fixup kext registry; model/OOBE hooks |
| `Stevedore` | Kernel thread that requests service slices via `GH_SVC_HVC` |
| `TrestleSEP` | Seeds AppleKeyStore's cached XART decision for the software path |

The injector supports up to 8 kexts, 16 segments each and a 64 MiB appended
region. See `docs/kexts.md` for the ABI and PAC rules.

### Machines (`machines/`)

One directory per machine, holding `machine.toml` plus the service's config.
It's the single source of truth for:

- identity strings;
- SoC base, DRAM template, timebase;
- GIC version and CPU topology;
- device windows (UART, RTC, PCIe, AES/XART, Lantern windows);
- QEMU launch facts (`[boot]`) for QEMU machines.

Gatehouse and Trestle build for **one** machine at a time. See
[Machines & Boards](machines.md).

## Memory and the co-located service

With `service=1`, Gatehouse reserves a 1 GiB RAM window for `lantern-service`
below the GPU carveout and trims XNU's memory to end where that window begins.
Both guests share the same stage-2 tables: DRAM is Normal memory, everything
else is Device memory. On 4K-only CPUs, XNU's page-table pages are additionally
mapped read-only so PTE updates trap to EL2 and update the 4K shadow mirror
incrementally; the service guest and 16K-capable CPUs never use those traps.

The service runs on the first core above XNU's with `overcommit=0`; with
`overcommit=1` (the default) it's a single vCPU context time-shared on XNU's
cores. It yields at `WFI`, Lantern doorbells, idle-time borrowing and the
`Stevedore` HVC. A slice ends when the service parks, an XNU interrupt is
pending, or the `svc-quantum` timer expires.

The xART seed blob lives in a reserved window and is mirrored by the service
to the durable `build/xart.img` raw virtio-blk device, so the guest keystore
survives reboots.

## Trust model

- Apple's files are never changed on disk.
- Kernel fixups and PAC rewriting happen in memory on resident pages as code
  executes.
- Trust-cache and code-signing policy still apply to normal app launches; only
  page-integrity checks for pages rewritten by HackintARM are answered.
- No SEP-backed device key exists. Local login and the desktop work; Apple
  activation/iCloud/iMessage do not.

## Want the deep dive?

The repo's developer docs go further:

- [Boot and bring-up record](https://github.com/HackSucks/HackintARM/blob/experimental/docs/bringup.md)
- [Lantern](https://github.com/HackSucks/HackintARM/blob/experimental/docs/lantern.md)
- [lantern-service](https://github.com/HackSucks/HackintARM/blob/experimental/docs/lantern-service.md)
- [Two guests under Gatehouse/Trestle](https://github.com/HackSucks/HackintARM/blob/experimental/docs/two-guest.md)
- [Bare-metal AArch64](https://github.com/HackSucks/HackintARM/blob/experimental/docs/baremetal.md)
- [Adding devices and backends](https://github.com/HackSucks/HackintARM/blob/experimental/docs/backends.md)
- [Writing an injected kext](https://github.com/HackSucks/HackintARM/blob/experimental/docs/kexts.md)
