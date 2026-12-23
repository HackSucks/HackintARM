---
hide:
  - navigation
  - toc
---

<div class="hackintarm-hero" markdown>
<img class="hero-logo" src="assets/branding/lockup-horizontal-white.svg" alt="HackintARM">

<p class="hero-tag">Experimental · QEMU reference target complete</p>

# Run macOS on ARM computers Apple never made.

HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware.
It is not a virtual machine and it does not use Apple's hypervisor: Gatehouse,
Trestle and Lantern sit underneath macOS and present the machine it expects to
find.
</div>

<div class="badge-row" markdown>
<a href="https://github.com/HackSucks/HackintARM/actions/workflows/ci.yml"><img alt="CI" src="https://github.com/HackSucks/HackintARM/actions/workflows/ci.yml/badge.svg?branch=experimental"></a>
<a href="https://github.com/HackSucks/HackintARM/releases"><img alt="Latest pre-release" src="https://img.shields.io/github/v/release/HackSucks/HackintARM?include_prereleases&label=pre-release&color=blue"></a>
<img alt="Status: experimental" src="https://img.shields.io/badge/status-experimental-orange">
<img alt="Platform: AArch64" src="https://img.shields.io/badge/platform-AArch64-informational">
<img alt="macOS 27.0 and 27.3" src="https://img.shields.io/badge/macOS-27.0%20%7C%2027.3-blueviolet">
<img alt="License: GPL-2.0-or-later" src="https://img.shields.io/badge/license-GPL--2.0--or--later-blue">
</div>

!!! warning "Read this first"

    HackintARM is **experimental**. Today the complete desktop works on the
    QEMU `virt` reference target with macOS 27.0 and 27.3. Booting on physical
    AArch64 boards is the next bring-up step and is **not supported yet**.
    This is not a finished installer or a supported product.

![macOS desktop running under HackintARM](assets/img/desktop.png){ .hackintarm-shot }

## Where things stand

| Area | Status |
|---|---|
| QEMU `virt` reference target | <span class="status-ok">Working</span> — boots to a usable desktop |
| macOS 27.0 (26A428) and 27.3 (26C62) | <span class="status-ok">Working</span> |
| Setup Assistant, login, Dock, Finder, System Settings | <span class="status-ok">Working</span> |
| Graphics, display, keyboard and mouse | <span class="status-ok">Working</span> via Lantern + lantern-service |
| Physical AArch64 boards | <span class="status-partial">Pi 5 bring-up</span> (runtime CPU/ADT, SD/NVMe/RP1 USB, V3DV service, image/install flow; untested on hardware); RK3588 and others <span class="status-planned">planned</span> |
| Audio, WiFi and Ethernet | <span class="status-no">Not supported yet</span> |
| Laptop PS/2 and I2C trackpad drivers | <span class="status-no">Not supported yet</span> |
| CI pre-release artifacts | <span class="status-ok">Automated</span> from `main` |

## Start here

<div class="card-grid">
  <div class="card">
    <h3>New to HackintARM?</h3>
    <p>Learn what HackintARM is, how the pieces fit together, and what is
    different from an x86 Hackintosh.</p>
    <a href="getting-started/introduction/">Introduction →</a>
  </div>
  <div class="card">
    <h3>Check your hardware</h3>
    <p>Host requirements, the hardware floor for future boards, and a full
    supported-device matrix.</p>
    <a href="getting-started/hardware-requirements/">Hardware Requirements →</a>
    <br>
    <a href="getting-started/supported-devices/">Supported Devices →</a>
  </div>
  <div class="card">
    <h3>Install macOS</h3>
    <p>The complete step-by-step walkthrough using the buildnrun wizard,
    from an empty checkout to the macOS desktop.</p>
    <a href="installation/installation-guide/">Installation Guide →</a>
    <br>
    <a href="installation/raspberry-pi-5/">Raspberry Pi 5 (Bring-up) →</a>
  </div>
  <div class="card">
    <h3>Configure the boot</h3>
    <p>Every key in <code>config.txt</code>, boot arguments, identity and
    serial generation, and service tuning.</p>
    <a href="configuration/config-reference/">config.txt Reference →</a>
  </div>
  <div class="card">
    <h3>What works right now</h3>
    <p>A frank feature-by-feature status page covering the working desktop
    and the known limitations.</p>
    <a href="reference/what-works/">What Works →</a>
  </div>
  <div class="card">
    <h3>Stuck?</h3>
    <p>Where the logs live, what a slow first boot looks like, and fixes for
    the most common failures.</p>
    <a href="reference/troubleshooting/">Troubleshooting →</a>
  </div>
</div>

## How HackintARM works

HackintARM is a small platform stack underneath a stock VMApple macOS kernel
collection. It does not modify Apple's files on disk: all kernel fixups,
kext injection and platform setup happen in memory as macOS loads.

| Component | What it does |
|---|---|
| **Gatehouse** | UEFI bootloader. Loads the macOS kernel collection, builds the ADT, NVRAM, trust cache and boot arguments, injects kexts, and enters EL2. |
| **Trestle** | EL2 platform layer. Provides stage 2, the virtual PCIe root complex, virtio devices, GIC handling and the cooperative service scheduler. |
| **Lantern** | Paravirtual GPU bridge. Implements the VMApple PVG protocol on top of reims-vgpu and Vulkan. |
| **lantern-service** | Small Linux guest co-located beside XNU that owns the GPU and scanout through KMS. |
| **Kexts** | Small macOS drivers injected at boot: fixups, the service scheduler thread and software keystore seeding. |
| **Machines** | One data-driven description per board: windows, GIC, CPU topology and identity. |

Read [Architecture](reference/architecture.md) for the full boot flow and
[Supported Devices](getting-started/supported-devices.md) for the device list.

## Quick facts

| | |
|---|---|
| **Tested macOS** | macOS 27.0 (26A428) and macOS 27.3 (26C62), VMApple kernel collection |
| **Host** | Linux on x86-64 with QEMU TCG and EDK2 AAVMF firmware |
| **Guest RAM** | 4, 6 or 8 GiB; 6 GiB default |
| **Guest vCPUs** | 1–8; 6 default, 4 often faster under TCG |
| **Display** | 1280×720 virtio-gpu scanout by default |
| **Login** | Username `nvme`, password `nvme` |
| **License** | GPL-2.0-or-later |

## Project links

- [GitHub repository](https://github.com/HackSucks/HackintARM)
- [Releases and pre-release artifacts](https://github.com/HackSucks/HackintARM/releases)
- [Issue tracker](https://github.com/HackSucks/HackintARM/issues)
- [Developer documentation](https://github.com/HackSucks/HackintARM/tree/experimental/docs)

!!! note "Apple software is not included"

    HackintARM contains no Apple binaries, decrypted images or trust caches.
    You must supply your own macOS restore image (IPSW) from Apple. Use this
    only on hardware you own, in line with Apple's license and the law.
