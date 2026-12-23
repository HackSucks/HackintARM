# What Works

HackintARM's QEMU reference target reaches a usable macOS 27 desktop. This page
separates what is proven from what is incomplete or unsupported.

!!! info "Scope of this page"

    "Works" means verified on the **QEMU `virt` reference target** with the
    documented macOS 27.0 / 27.3 IPSWs and the default `buildnrun` flow. It
    does not imply that the same hardware works on a physical board.

## Boot and installation

| Feature | Status | Notes |
|---|---|---|
| Boot from a fresh `buildnrun` checkout | <span class="status-ok">Working</span> | `deps` → `prepare` → `build` → `run` |
| macOS 27.0 (build 26A428) | <span class="status-ok">Working</span> | Known-good reference release |
| macOS 27.3 (build 26C62) | <span class="status-ok">Working</span> | Newest tested release |
| VMApple kernel collection boot | <span class="status-ok">Working</span> | Stock kernel collection; in-memory fixups only |
| In-memory kernel fixups | <span class="status-ok">Working</span> | Located by symbol/instruction shape, not hardcoded addresses |
| Injected kexts | <span class="status-ok">Working</span> | `HackintARMFixup`, `Stevedore`, `TrestleSEP` rebuilt per kernel collection |
| Boot to `launchd` / Early boot complete | <span class="status-ok">Working</span> | Serial log prints the kernel milestones |
| APFS System/Data/Preboot volumes | <span class="status-ok">Working</span> | Built from the decrypted IPSW by `mkcombined` |
| iSC partition and xART model | <span class="status-ok">Working</span> | Required by macOS 27; emulated in Trestle/service |
| Trust cache merging | <span class="status-ok">Working</span> | Cryptex binaries + `libLaunchServicesSupport` included |
| Setup Assistant (OOBE) | <span class="status-ok">Working</span> | Completes through account creation |
| Account persistence across boots | <span class="status-ok">Working</span> | Goes straight to login on later boots |
| First boot / first login | <span class="status-ok">Working, slow</span> | Tens of minutes under TCG is normal |

## Desktop and graphics

| Feature | Status | Notes |
|---|---|---|
| Login screen and user session | <span class="status-ok">Working</span> | Login keybag unlocks; session builds under `nvme` |
| WindowServer + Metal device | <span class="status-ok">Working</span> | Renders through the paravirtual GPU |
| Dock, menu bar, Finder | <span class="status-ok">Working</span> | Desktop confirmed; home-folder firmlinks resolve |
| System Settings | <span class="status-ok">Working</span> | Part of the desktop session |
| Setup Assistant graphics | <span class="status-ok">Working</span> | 1:1 frames to the host display |
| QEMU SDL display (1280×720) | <span class="status-ok">Working</span> | One virtio-gpu scanout window |
| Paravirtual GPU protocol (PVG) | <span class="status-ok">Working</span> | reims-vgpu core, Vulkan backend |
| Boot logo / progress bar | <span class="status-ok">Working when GOP exists</span> | `boot-logo=1`; virtio-gpu provides GOP; shown only for macOS boots |
| Graphical boot picker | <span class="status-ok">Working</span> | OpenCanopy/macOS-style UI, auto macOS version detection, Settings, Restart/Shut Down |
| EFI chainloading | <span class="status-ok">Working</span> | Discovers `\EFI\**\*.efi` on UEFI volumes; `LoadImage`/`StartImage`; returns to picker |
| On-the-fly boot-arg editor | <span class="status-ok">Working</span> | Hold E while pressing a macOS entry |
| Startup sound (WAV/MP3) | <span class="status-partial">HDA validated under QEMU; I2S/TDM via `[audio]`</span> | `boot-chime=1`; `\startup.wav` or `\startup.mp3`; backends HDA, DesignWare I2S/TDM |
| Multiple displays / hotplug | <span class="status-no">Not supported</span> | Single display port |
| Host GPU passthrough | <span class="status-no">Not supported</span> | Guest uses lavapipe under QEMU |

## Input and platform

| Feature | Status | Notes |
|---|---|---|
| USB HID keyboard and mouse | <span class="status-ok">Working</span> | QEMU xHCI + `usb-kbd` + `usb-tablet` |
| Serial console | <span class="status-ok">Working</span> | PL011 UART; `build/run/serial-latest.log` |
| SMP / multiple vCPUs | <span class="status-ok">Working</span> | Up to 8 vCPUs; 4–6 recommended |
| GICv3 (QEMU `virt`) | <span class="status-ok">Working</span> | Default machine |
| GICv2 path | <span class="status-partial">Developer target</span> | `qemu-virt-gicv2` machine description |
| PAC compatibility | <span class="status-ok">Working</span> | Identity PAC rewriter for non-PAuth CPUs |
| Co-located `lantern-service` | <span class="status-ok">Working</span> | Time-shares core 0 with XNU; no host process |
| Durable xART seed | <span class="status-ok">Working</span> | `build/xart.img` via service |
| Configurable identity | <span class="status-ok">Working</span> | `model`, `chip`, `serial-number` in config.txt |
| 4K-only CPU shadow page tables | <span class="status-partial">Validated under QEMU `shadow=force`</span> | Automatic incremental 16K→4K translation on `TGran16 == 0`; no physical 4K-only board boot yet |

## Not working / limitations

| Feature | Status | Details |
|---|---|---|
| Physical-board boot | <span class="status-partial">Pi 5 bring-up needs hardware testing</span> | Pi 5 board detection, runtime CPU/ADT rewriting, SD/NVMe and RP1 USB HID/USB mass-storage backends, V3DV service build and image/install flow exist and pass simulator tests; no physical boot yet. RK3588 still planned. |
| iCloud / iMessage / App Store activation | <span class="status-no">Not working</span> | SEP-backed D-key/UIK and Apple activation chain absent; `mobileactivationd` fails with `Invalid UIK/UCRT` |
| Apple account / activation services | <span class="status-no">Limited</span> | SEP-gated services fail; local login/desktop is unaffected |
| Audio in macOS | <span class="status-no">Not supported yet</span> | The bootloader can play a startup sound; there is no macOS audio driver/backend |
| WiFi | <span class="status-no">Not supported yet</span> | No WiFi backend |
| Ethernet | <span class="status-no">Not supported yet</span> | Virtio-net is wired into QEMU but not a finished macOS feature |
| Bluetooth | <span class="status-no">Not supported</span> | No implementation |
| Laptop PS/2 keyboard | <span class="status-no">Not supported yet</span> | Needs native PS/2 kext work |
| Laptop I2C trackpad | <span class="status-no">Not supported yet</span> | Needs native I2C/HID work |
| Accelerated 3D performance | <span class="status-partial">Software only under QEMU</span> | Guest lavapipe is slow; TCG is slow |
| Real Mac-style sleep/wake | <span class="status-no">Not validated</span> | Not part of the tested path |
| Physical NVMe/SATA/USB storage backends | <span class="status-partial">Pi 5 bring-up code</span> | Pi 5 SD/NVMe/USB mass-storage backends behind Trestle virtio-blk; USB is BOT-only, root-port only, max four devices, no hubs/UAS; not booted on hardware |

## Known caveats

- **First boot is not representative of normal speed.** TCG emulation makes
  OOBE and the first user login take tens of minutes. A black frame or spinner
  can be progress; check the serial log.
- **Verbose logs are on by default.** `boot-log=1` prints the kernel log to the
  serial port. Quiet it with `boot-log=0` and `debug=0`.
- **Do not deliver Apple binaries.** The repository and documentation never
  include decrypted Apple images or trust caches. Supply your own IPSW.
- **The desktop is local-only.** The QEMU target is a real local macOS user
  session, not a cloud/VM service, and it is not a supported Apple product.
- **Changes must be in memory.** The staged kernel collection on the ESP has the
  QEMU `mrs` patch applied; the pristine `kernel.kc` under `build/bnr/ipsw/`
  stays untouched.

## How success is checked in CI

The project's compile gate (`ci/build.sh`) builds Gatehouse, Trestle, the
service and reims-vgpu. The works gate (`ci/test.sh`) runs unit tests and the
service size checks. On `main` (and on the `testing` run that promotes to
`main`), CI stages all build artifacts and publishes a pre-release with
SHA256SUMS and generated notes. The optional self-hosted boot gate runs the
display check when a runner with the Apple root image is available.
