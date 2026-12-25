---
hide:
  - navigation
  - toc
---

<div class="hackintarm-hero" markdown>
<img class="hero-logo" src="assets/branding/lockup-horizontal-white.svg" alt="HackintARM">

<p class="hero-tag">Experimental · QEMU target works · Pi 4/5 next</p>

# Run macOS on ARM machines Apple never made.

HackintARM boots a real, unmodified macOS on non-Apple AArch64 hardware.
No VM app, no Apple hypervisor: Gatehouse, Trestle and Lantern sit underneath
macOS and give it the virtual Apple machine it expects.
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

    HackintARM is **experimental**. The full desktop works on the QEMU `virt`
    reference target with macOS 27.0 and 27.3. Physical boards are the next
    step: Raspberry Pi 4 and Pi 5 bring-up code exists and is simulator-tested,
    but neither has **booted on real hardware yet**. This is not a finished
    installer or a supported product.

![macOS desktop running under HackintARM](assets/img/desktop.png){ .hackintarm-shot }

## What works right now?

| Area | Status |
|---|---|
| QEMU `virt` reference target | <span class="status-ok">Working</span> — boots to a usable desktop |
| macOS 27.0 (26A428) and 27.3 (26C62) | <span class="status-ok">Working</span> |
| Setup Assistant, login, Dock, Finder, System Settings | <span class="status-ok">Working</span> |
| Graphics, display, keyboard and mouse | <span class="status-ok">Working</span> — via Lantern + lantern-service |
| Physical AArch64 boards | <span class="status-partial">Pi 4/5 bring-up</span> (untested on hardware); RK3588 <span class="status-planned">planned</span> |
| Audio, WiFi and Ethernet | <span class="status-no">Not supported yet</span> |
| Laptop PS/2 and I2C trackpad drivers | <span class="status-no">Not supported yet</span> |
| CI pre-release artifacts | <span class="status-ok">Automated</span> from `main` |

## Pick a path

<div class="card-grid">
  <div class="card">
    <h3>New here?</h3>
    <p>Get the short version of what HackintARM is and how the pieces fit
    together.</p>
    <a href="getting-started/introduction/">Start with the intro →</a>
  </div>
  <div class="card">
    <h3>Check your machine</h3>
    <p>Host requirements for the QEMU target, plus the hardware floor for
    future physical boards.</p>
    <a href="getting-started/hardware-requirements/">Hardware Requirements →</a>
    <br>
    <a href="getting-started/supported-devices/">Supported Devices →</a>
  </div>
  <div class="card">
    <h3>Build and boot it</h3>
    <p>The friendly walkthrough: from an empty checkout to the macOS desktop
    with <code>buildnrun</code>.</p>
    <a href="installation/installation-guide/">Installation Guide →</a>
    <br>
    <a href="installation/raspberry-pi-4/">Raspberry Pi 4 (Bring-up) →</a>
    <br>
    <a href="installation/raspberry-pi-5/">Raspberry Pi 5 (Bring-up) →</a>
  </div>
  <div class="card">
    <h3>Tweak the boot</h3>
    <p>Every <code>config.txt</code> key, boot arguments, identity/serial and
    service tuning.</p>
    <a href="configuration/config-reference/">config.txt Reference →</a>
  </div>
  <div class="card">
    <h3>What actually works?</h3>
    <p>No marketing: a feature-by-feature status page with the known gaps
    spelled out.</p>
    <a href="reference/what-works/">What Works →</a>
  </div>
  <div class="card">
    <h3>Stuck on something?</h3>
    <p>Where the logs live, what a slow first boot looks like, and fixes for
    the usual suspects.</p>
    <a href="reference/troubleshooting/">Troubleshooting →</a>
  </div>
</div>

## How it fits together

HackintARM is a small platform stack under a stock VMApple macOS kernel
collection. Apple's files are never changed on disk: kernel fixups, kext
injection and platform setup all happen in memory while macOS loads.

| Part | What it does |
|---|---|
| **Gatehouse** | UEFI bootloader. Loads the kernel collection, builds the ADT, NVRAM, trust cache and boot arguments, injects kexts and enters EL2. |
| **Trestle** | EL2 platform layer. Stage 2, virtual PCIe, virtio devices, GIC handling and the service scheduler. |
| **Lantern** | Paravirtual GPU bridge. Implements the VMApple PVG protocol on top of reims-vgpu and Vulkan. |
| **lantern-service** | Tiny Linux guest next to XNU that owns the GPU and KMS scanout. |
| **Kexts** | Small injected macOS drivers: fixups, the service scheduler thread and software keystore seeding. |
| **Machines** | One data file per board: windows, GIC, CPU topology and identity. |

Want the full picture? Read [Architecture](reference/architecture.md) or
browse the [device list](getting-started/supported-devices.md).

## Quick facts

| | |
|---|---|
| **Tested macOS** | macOS 27.0 (26A428) and macOS 27.3 (26C62), VMApple kernel collection |
| **Host** | Linux on x86-64 with QEMU TCG and EDK2 AAVMF firmware |
| **Guest RAM** | 4, 6 or 8 GiB; 6 GiB default |
| **Guest vCPUs** | 1–8 in QEMU; 6 default, 4 often faster under TCG. SoC ceiling is 32 physical cores. |
| **Display** | 1280×720 virtio-gpu scanout by default |
| **Login** | You choose your username and password in macOS Setup Assistant |
| **License** | GPL-2.0-or-later |

## Links

- [GitHub repository](https://github.com/HackSucks/HackintARM)
- [Releases and pre-release artifacts](https://github.com/HackSucks/HackintARM/releases)
- [Issue tracker](https://github.com/HackSucks/HackintARM/issues)
- [Developer docs](https://github.com/HackSucks/HackintARM/tree/experimental/docs)

!!! note "Apple software is not included"

    HackintARM contains no Apple binaries, decrypted images or trust caches.
    Bring your own macOS restore image (IPSW) from Apple, and only use this on
    hardware you own.
