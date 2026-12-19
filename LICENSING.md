# Licensing

HackintARM is a mixed-licence tree. This file is the authoritative map of which
licence applies to which part, and how the combination is distributed. It is
written to be read alongside [`LICENSE`](LICENSE), which contains the GNU GPL
version 2 text.

## The rule

**Everything HackintARM authors is `GPL-2.0-or-later`** — the GNU General Public
License, version 2, *or any later version* — unless a file says otherwise with a
specific SPDX header. This is expressed per file:

```c
SPDX-License-Identifier: GPL-2.0-or-later
```

The "or later" is deliberate. It keeps our own code compatible with optional
GPLv3 components and with the dual-licensed reims-vgpu fork (see below).

The exception is the code built into the **service's Linux kernel**: that
kernel is GPL-2.0-only, so the small IRQ-chip source and Linux patch placed in
it are marked `GPL-2.0-only`. The service kernel is a separate guest image, not
linked into Gatehouse/Trestle; see *The Linux service stays isolated*.

## Per-component breakdown

| Component | Path | Licence | Notes |
|---|---|---|---|
| Gatehouse (UEFI bootloader), including the shadow page-table layer | `gatehouse/` | `GPL-2.0-or-later` | our code |
| Trestle (EL2 platform hypervisor) | `trestle/` | `GPL-2.0-or-later` | our code |
| Lantern host/protocol integration and shared headers | `lantern/` | `GPL-2.0-or-later` | our code; links the reims-vgpu fork |
| Injected macOS kexts | `kexts/` | `GPL-2.0-or-later` | our own kexts, not Acidanthera plugins |
| service `/init`, counters, SDL stubs, build glue | `service/` except `service/irqchip/` and `service/patches/` | `GPL-2.0-or-later` | our code |
| Lantern IRQ chip built into the Linux service kernel | `service/irqchip/irq-lantern.c` | `GPL-2.0-only` | isolated guest kernel, see below |
| Linux kernel patch applied to the fetched tree | `service/patches/0001-arm64-mmu-map-lantern-dram-normal-in-devmem.patch` | `GPL-2.0-only` | follows the Linux tree it patches |
| Metal2Vulkan deadline patch | `service/patches/0002-metal2vulkan-air-attempt-deadline.patch` | metal2vulkan's licence | patch to an upstream dependency, not vendored |
| Reims-vgpu page-size patch | `patches/reims-vgpu-arm64-guest-page-size.patch` | `GPL-2.0-or-later OR LGPL-3.0-or-later` | follows the reims-vgpu fork |
| Host tools, CI, machine files, QEMU launchers, docs, wiki | `tools/`, `ci/`, `machines/`, `qemu/`, `bnr/`, `docs/`, `website/` | `GPL-2.0-or-later` | our code |
| **Build'n Run** | `third_party/buildnrun/` | `GPL-2.0-or-later` | maintained by the HackintARM authors and relicensed here; it is not a vendored upstream snapshot |
| **reims-vgpu fork** | `third_party/reims-vgpu/` | `GPL-2.0-or-later OR LGPL-3.0-or-later` | upstream dual licence; our fork keeps it. See its `LICENSE` and `LICENSES/` |
| **go-apfs-v2** | `third_party/go-apfs-v2/` | `MIT` | with Apache-2.0, BSD-3-Clause and zlib parts documented in its `NOTICE`; keep those notices |
| **minimp3** | `third_party/minimp3/` | `CC0-1.0` | public-domain MP3 decoder plus local freestanding port shim |
| Boot-picker bitmap font | `gatehouse/src/gh_picker_font.h` | `OFL-1.1` (Adwaita Sans) | generated 8x16 ASCII glyphs; see file header |
| Linux, musl, QEMU, SDL3, metal2vulkan, crates.io dependencies | fetched into `build/` or resolved by Cargo | their own licences | build inputs/dependencies; not re-licensed by this project |

## Why "or later"

Our own code is `GPL-2.0-or-later`. The GPL is copyleft, and copyleft works
combine only when their terms are compatible:

* `GPL-2.0-or-later` **+** `GPL-2.0-or-later` → compatible.
* `GPL-2.0-or-later` **+** `GPL-3.0-or-later` → compatible. The "or later" on
  the GPLv2 side lets the combined work be distributed under GPLv3.
* `GPL-2.0-only` **+** `GPL-3.0-or-later` → **incompatible**. There is no
  version both sides can agree on, so this combination is forbidden.

In particular, `third_party/reims-vgpu` is dual-licensed
`GPL-2.0-or-later OR LGPL-3.0-or-later`. For the combined HackintARM build we
select its `GPL-2.0-or-later` option, which matches our own code. A build that
adds a GPL-3.0-only optional component (for example a third-party kext) must
exercise the "or later" in our code and ship the combined work under GPLv3.
The base licence for our code is therefore never `GPL-2.0-only`.

## The Linux service stays isolated

The co-located GPU service is a mini Linux guest. Its kernel is built from a
fetched Linux tree plus a machine fragment, our `service/irqchip/irq-lantern.c`
and `service/patches/0001-...`; that combined kernel is **GPL-2.0-only**.

That kernel is not linked into Gatehouse, Trestle, Lantern or the injected
kexts. It is a separate EL1 guest with its own address space and image. Its
userspace `/init` is a separate process, built from our `GPL-2.0-or-later`
sources and linked with musl and the reims-vgpu fork. The two sides communicate
through a documented, stable boundary: Linux syscalls/uapi, DRM/KMS ioctls and
the Lantern shared-memory mailbox/IRQ protocol. No GPL-2.0-only kernel code is
statically linked into the GPLv2-or-later platform core.

The fetched Linux and musl trees themselves are build inputs under `build/` and
are not committed or distributed by HackintARM; they keep their own licences.

## Third-party files

Files copied from another project keep that project's licence and copyright
notice; do not rewrite them with the `GPL-2.0-or-later` header.

* **reims-vgpu** keeps its upstream `LICENSE`, `LICENSES/` and per-crate licence
  metadata. Our modifications are under the same dual licence; the fork's
  `GPL-2.0-or-later` option is the one used by the combined build.
* **go-apfs-v2** keeps its MIT `LICENSE` and `NOTICE`, plus the component
  licence files under `pkg/` and `internal/`. The NOTICE records the
  Apache-2.0, BSD-3-Clause and zlib portions; those notices must travel with
  any redistribution.
* **Build'n Run** is the authors' own project. It previously had no explicit
  licence; it is now licensed `GPL-2.0-or-later` and carries SPDX headers plus a
  local `LICENSE` file.
* **minimp3** keeps its CC0 1.0 dedication (`third_party/minimp3/LICENSE`);
  `minimp3_port.h` is a local CC0 freestanding shim. The boot-picker font
  table is generated from Adwaita Sans (SIL Open Font License 1.1).
* **metal2vulkan**, **QEMU**, **SDL3** and fetched crates are not re-licensed
  here. They are resolved/fetched at build time and keep their upstream
  licences. Patches under `service/patches/` apply to those inputs and follow
  the patched component's terms.

When a file is adapted (not copied verbatim), state the origin and the licence
that applies to the adaptation.

## The Apple binaries are not distributed

`kernel/` holds Apple firmware and kernel images extracted from an Apple IPSW
(`kernelcache.*`, `DeviceTree.*`, `*.im4p`). They are Apple's copyrighted
material and are **excluded** from version control (see `.gitignore`). Nothing
under `kernel/` is licensed to you by this project; obtain them yourself from a
legitimate IPSW.