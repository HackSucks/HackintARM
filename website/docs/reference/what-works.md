# What Works

Short version: the QEMU `virt` reference target reaches a usable macOS 27
desktop. This page separates what's proven from what's still missing or
unsupported.

!!! info "What "works" means here"

    Verified on **QEMU `virt`** with the documented macOS 27.0/27.3 IPSWs and
    the default `buildnrun` flow. It doesn't promise the same thing on a
    physical board.

## Boot and install

| Feature | Status | Notes |
|---|---|---|
| Fresh `buildnrun` checkout → desktop | <span class="status-ok">Working</span> | `deps` → `prepare` → `build` → `run` |
| macOS 27.0 (26A428) | <span class="status-ok">Working</span> | Known-good reference release |
| macOS 27.3 (26C62) | <span class="status-ok">Working</span> | Newest tested release |
| VMApple kernel collection boot | <span class="status-ok">Working</span> | Stock collection; in-memory fixups only |
| In-memory kernel fixups | <span class="status-ok">Working</span> | Symbol/instruction-shape locators, no hardcoded addresses |
| Injected kexts | <span class="status-ok">Working</span> | `HackintARMFixup`, `Stevedore`, `TrestleSEP` rebuilt per collection |
| Boot to `launchd` / Early boot complete | <span class="status-ok">Working</span> | Serial log prints the milestones |
| APFS System/Data/Preboot | <span class="status-ok">Working</span> | Built from the decrypted IPSW by `mkcombined` |
| iSC partition and xART model | <span class="status-ok">Working</span> | Required by macOS 27; emulated in Trestle/service |
| Trust cache merging | <span class="status-ok">Working</span> | Cryptex binaries + `libLaunchServicesSupport` included |
| Setup Assistant (OOBE) | <span class="status-ok">Working</span> | Completes through account creation |
| Account persistence | <span class="status-ok">Working</span> | Later boots go straight to login |
| First boot / first login | <span class="status-ok">Working, slow</span> | Tens of minutes under TCG is normal |

## Desktop and graphics

| Feature | Status | Notes |
|---|---|---|
| Login screen and user session | <span class="status-ok">Working</span> | Keybag unlocks; session builds under the account you create in Setup Assistant |
| WindowServer + Metal device | <span class="status-ok">Working</span> | Renders through the paravirtual GPU |
| Dock, menu bar, Finder | <span class="status-ok">Working</span> | Desktop confirmed; home firmlinks resolve |
| System Settings | <span class="status-ok">Working</span> | Part of the desktop session |
| Setup Assistant graphics | <span class="status-ok">Working</span> | 1:1 frames to the display |
| QEMU SDL display (1280×720) | <span class="status-ok">Working</span> | One virtio-gpu scanout window |
| Paravirtual GPU protocol (PVG) | <span class="status-ok">Working</span> | reims-vgpu core + Vulkan backend |
| Boot logo / progress bar | <span class="status-ok">Working when GOP exists</span> | `boot-logo=1`; shown only for macOS boots |
| Graphical boot picker | <span class="status-ok">Working</span> | macOS-style UI, version detection, Settings, Restart/Shut Down |
| EFI chainloading | <span class="status-ok">Working</span> | Finds `\EFI\**\*.efi`; `LoadImage`/`StartImage`; returns to picker |
| On-the-fly boot-arg editor | <span class="status-ok">Working</span> | Hold E while pressing a macOS entry |
| Startup sound (WAV/MP3) | <span class="status-partial">HDA validated under QEMU; I2S/TDM via `[audio]`</span> | `boot-chime=1`; `\startup.wav` or `\startup.mp3` |
| Multiple displays / hotplug | <span class="status-no">Not supported</span> | Single display port |
| GPU rendering | <span class="status-ok">Working</span> | `lantern-service` owns the GPU and serves macOS's PVG protocol through reims-vgpu; QEMU renders with lavapipe (no host-GPU passthrough), while physical boards use the target's real Vulkan GPU (Pi 5 V3DV bring-up). |

## Input and platform

| Feature | Status | Notes |
|---|---|---|
| USB HID keyboard and mouse | <span class="status-ok">Working</span> | QEMU xHCI + `usb-kbd` + `usb-tablet` |
| Serial console | <span class="status-ok">Working</span> | PL011; `build/run/serial-latest.log` |
| SMP / multiple vCPUs | <span class="status-ok">Working</span> | 1–8 vCPUs in the QEMU harness; current Gatehouse/Trestle implementation caps at 16 cores (`GH_MAX_CPUS`), a software limit rather than a hardware ceiling. 4–6 recommended under TCG. |
| GICv3 (QEMU `virt`) | <span class="status-ok">Working</span> | Default machine |
| GICv2 path | <span class="status-partial">Developer target</span> | `qemu-virt-gicv2` |
| PAC compatibility | <span class="status-ok">Working</span> | Identity PAC rewriter for non-PAuth CPUs |
| Co-located `lantern-service` | <span class="status-ok">Working</span> | Time-shares core 0 with XNU; no host process |
| Durable xART seed | <span class="status-ok">Working</span> | `build/xart.img` via service |
| Configurable identity | <span class="status-ok">Working</span> | `model`, `chip`, `serial-number` in config.txt |
| 4K-only CPU shadow page tables | <span class="status-partial">QEMU `shadow=force` validated</span> | Automatic incremental 16K→4K on `TGran16 == 0`; no physical 4K board yet |

## Not working / limitations

| Feature | Status | Details |
|---|---|---|
| Physical-board boot | <span class="status-partial">Pi 5 bring-up needs hardware testing</span> | Pi 5 board detection, runtime CPU/ADT rewriting, SD/NVMe and RP1 USB backends, V3DV service build and install flow exist and pass simulator tests. No physical boot yet. RK3588 planned. |
| iCloud / iMessage / App Store | <span class="status-no">Not working</span> | No SEP-backed D-key/UIK or activation chain; `mobileactivationd` fails with `Invalid UIK/UCRT` |
| Apple account / activation | <span class="status-no">Limited</span> | SEP-gated services fail; local login/desktop unaffected |
| Audio in macOS | <span class="status-no">Not yet</span> | Bootloader chime works; no macOS audio backend |
| WiFi | <span class="status-no">Not yet</span> | No WiFi backend |
| Ethernet | <span class="status-no">Not yet</span> | virtio-net is wired but not a finished feature |
| Bluetooth | <span class="status-no">Not supported</span> | No implementation |
| Laptop PS/2 keyboard | <span class="status-no">Not yet</span> | Needs native PS/2 kext work |
| Laptop I2C trackpad | <span class="status-no">Not yet</span> | Needs native I2C/HID work |
| Accelerated 3D performance | <span class="status-partial">Software only under QEMU</span> | Guest lavapipe is slow; TCG is slow |
| Real Mac-style sleep/wake | <span class="status-no">Not validated</span> | Not part of the tested path |
| Physical storage backends | <span class="status-partial">Pi 5 bring-up code</span> | Pi 5 SD/NVMe/USB mass storage behind Trestle virtio-blk; BOT-only, root-port only, max four devices, no hubs/UAS; not booted on hardware |

## Good to know

- **First boot isn't normal speed.** TCG makes OOBE and first login take tens
  of minutes. A black frame or spinner can be progress; check the serial log.
- **Verbose logs are on by default.** `boot-log=1` prints the kernel log to
  serial. Quiet it with `boot-log=0` and `debug=0`.
- **No Apple binaries here.** The repo and docs never ship decrypted images or
  trust caches. Bring your own IPSW.
- **The desktop is local-only.** It's a real local macOS user session, not a
  cloud/VM service, and not a supported Apple product.
- **Changes stay in memory.** The ESP's staged kernel gets the QEMU `mrs`
  patch; the pristine `kernel.kc` in `build/bnr/ipsw/` stays untouched.

## How CI checks it

`ci/build.sh` builds Gatehouse, Trestle, the service and reims-vgpu, and runs
the host/Python/scaler tests. `ci/test.sh` runs the service works gate and
size checks. On `main` (and the `testing` run that promotes it), CI publishes a
pre-release with artifacts and `SHA256SUMS`. An optional self-hosted boot gate
runs the display check when a runner with the Apple root image is available.
