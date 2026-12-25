# Installation Guide

Here's the short version: run `./buildnrun`, accept the defaults, wait, and
you'll end up on the macOS desktop inside QEMU. This page fills in the
details, explains what the wizard is doing, and points out the slow parts.

!!! info "What buildnrun does for you"

    1. prepares Python decoders, cctools ld64, the Linux service kernel, musl,
       lavapipe and reims-vgpu;
    2. fetches only the needed bits of Apple's VirtualMac2,1 restore image
       (IPSW), decrypts them and extracts the system pieces;
    3. builds the macOS disk image, Gatehouse/Trestle for your selected
       machine, the injected kexts and the UEFI ESP;
    4. optionally writes an image to a file or disk;
    5. boots it in QEMU with the co-located `lantern-service`.

    Nothing is missing between "clean checkout" and "macOS desktop".

Before you start, skim [Hardware Requirements](../getting-started/hardware-requirements.md)
and make sure your host has the toolchain.

## Before you begin

Quick checklist:

- [ ] x86-64 Linux host, 8 GiB RAM minimum (16 GiB is nicer)
- [ ] 60–80 GiB free disk (100 GiB comfortable)
- [ ] Internet for the first build
- [ ] QEMU, EDK2 AAVMF, Go, Rust + musl target, clang/lld/llvm, cmake,
      libuuid/libbsd dev files, rsync, the `aarch64-linux-gnu-` cross toolchain,
      mtools, dosfstools, Python 3 + venv
- [ ] Your own IPSW — the repo ships no Apple software

!!! warning "Disk space is the usual surprise"

    The decrypted root alone is about **13.4 GiB**, the default combined disk
    is 40 GiB, and the caches add more. A full first run can easily take
    40–60 GiB before you copy anything elsewhere.

!!! tip "First build is the slow one"

    Kernel, Rust, cctools and image assembly are cached or incremental. A
    re-run after a source change only rebuilds what changed, and the IPSW fetch
    resumes where it left off.

---

## Step 0 — Clone and check the host

```bash
git clone https://github.com/HackSucks/HackintARM.git
cd HackintARM
./buildnrun check
```

If something is missing, `check` tells you what to install. On Debian/Ubuntu,
the full list is in
[Hardware Requirements](../getting-started/hardware-requirements.md#debian-ubuntu-setup).
Make sure Rust has the musl target:

```bash
rustup target add aarch64-unknown-linux-musl
```

`deps` builds cctools-port's `aarch64-apple-darwin-ld` from source into
`build/cctools`; you don't need a system cctools-port. If you already have a
linker you like, set `LD=`.

!!! note "Python modules? Handled."

    The IPSW tools need `cryptography` and `lzfse`. If your system Python lacks
    them, the wizard creates `build/bnr/venv` and installs them there.

---

## Step 1 — Start the wizard

```bash
./buildnrun
```

Not a fan of the full-screen UI? Use plain mode:

```bash
./buildnrun --plain
```

The wizard has five stages:

| Stage | What it does |
|---|---|
| `deps` | Python helpers, cctools ld64, Linux service, lavapipe, reims-vgpu |
| `prepare` | Resolve, fetch, decrypt and extract macOS |
| `build` | Assemble the APFS disk, kexts, Gatehouse and ESP |
| `flash` | Copy the image to a file or physical device |
| `run` | Boot in QEMU or hand off for bare metal |

For a first install, defaults are fine: `build` pulls in `prepare`, which
pulls in `deps`. Selecting **Run** runs everything and launches QEMU.

Handy commands:

```bash
./buildnrun list              # plugins and options
./buildnrun doc build         # plugin's own docs
./buildnrun -n run run        # dry-run the full run plan
./buildnrun history           # past step timings
```

Pre-answer options on the command line:

```bash
./buildnrun -s prepare.build=26C62 -s run.cpus=4
```

!!! tip "4 vCPUs is often faster under TCG"

    The wizard defaults to 6 vCPUs. Under software emulation, **4** is often
    snappier for Setup Assistant and the first login. Pass `-s run.cpus=4`.

---

## Step 2 — Build service and tools (`deps`)

This stage builds everything outside the macOS image:

| Step | Result |
|---|---|
| **Python IPSW modules** | `build/bnr/venv/` if needed |
| **cctools ld64** | `build/cctools/bin/aarch64-apple-darwin-ld` |
| **Linux and musl** | `build/service/linux-6.18.67/`, `build/service/musl-aarch64/` |
| **Vulkan software ICD** | `build/service/lavapipe-root/` (QEMU only) |
| **reims-vgpu** | `build/service/reims-aarch64/` |
| **Service kernel** | `build/service/kernel/qemu-virt/Image` |
| **Service initramfs** | `build/service/out/qemu-virt/initramfs.cpio.gz` |

It downloads a few hundred MiB and builds Rust, cctools and a tiny Linux
kernel. Everything is incremental and resumable.

!!! note "lavapipe is just for QEMU"

    QEMU `virt` has no real GPU, so the service renders with Mesa's lavapipe
    inside the guest. Physical boards build their own Vulkan driver from
    `machines/<target>/mesa.json` with `service/build-mesa.sh` (Pi 4/5 use
    V3DV). See [Raspberry Pi 4](raspberry-pi-4.md) and
    [Raspberry Pi 5](raspberry-pi-5.md).

---

## Step 3 — Fetch the IPSW (`prepare`)

`prepare` resolves a `VirtualMac2,1` (`vma2macosap`) restore image, reads its
`BuildManifest.plist`, and range-fetches only the needed members instead of
the whole ~25 GiB IPSW.

| Option | Default | Meaning |
|---|---|---|
| `source` | `auto` | `auto` = newest VirtualMac2,1 on ipsw.me; `url` = custom URL; `local` = existing IPSW |
| `build` | *(empty)* | Pin an exact build id (e.g. `26C62`) when `source=auto` |
| `url` | *(empty)* | IPSW URL for `source=url` |
| `ipsw` | *(empty)* | Local IPSW path for `source=local` |

Both **macOS 27.0 (26A428)** and **27.3 (26C62)** are tested. To pin the
newest known-good one:

```bash
./buildnrun -s prepare.build=26C62
```

Newer VMApple releases can be tried without editing addresses — fixups are
found by symbols and instruction shape. See
[Releases & Versions](../reference/releases.md).

Outputs land in `build/bnr/ipsw/`:

| File | What it is |
|---|---|
| `root.dmg` | Decrypted raw APFS root (~13.4 GiB) |
| `systemos.dmg` | Decrypted SystemOS cryptex |
| `appos.dmg` | Plain AppOS cryptex |
| `dyld/` | Decompressed dyld shared cache |
| `lss.dylib` | Transplanted `libLaunchServicesSupport.dylib` |
| `trustcache.done` | Static trust cache merged with cryptex and dylib entries |
| `isc.img` | Generated iSC container (macOS 27 wants it) |
| `kernel.kc` | Decompressed kernel collection |

!!! warning "Don't delete `build/bnr/ipsw` between runs"

    That directory is the expensive part. Keeping it turns rebuilds from
    "download half the internet" into "wait a few minutes".

---

## Step 4 — Build the image and ESP (`build`)

| Option | Default | Meaning |
|---|---|---|
| `machine` | `qemu-virt` | Target machine. `pi4` and `pi5` are the untested bring-up targets; `rk3588` is planned. |
| `out` | `build/bnr/combined.img` | Combined APFS disk output |
| `size` | `40 GiB` | APFS container size: `40` or `48` GiB |
| `data_src` | *(empty)* | Existing image whose Data volume (account, home, first-login state) to preserve |
| `quiet_oobe` | `yes` | Inject the TCG OOBE/load-reduction helpers |

What this stage actually does:

1. Builds `mkcombined` and writes the GPT disk: System volume, SystemOS
   overlay, AppOS cryptex graft, dyld cache, `libLaunchServicesSupport`,
   Data and Preboot volumes, and the iSC partition.
2. Rebuilds Gatehouse and Trestle for the selected machine and generates the
   ADT.
3. Rebuilds the kexts against the fetched `kernel.kc`.
4. Stages a patched copy of the kernel collection for QEMU (the pristine copy
   in `build/bnr/ipsw/` stays untouched).
5. Creates the 512 MiB FAT32 ESP at `build/esp.img` with Gatehouse, the
   kernel, ADT, `config.txt`, trust cache and kexts.

At the end you have:

- `build/bnr/combined.img` — the macOS disk
- `build/esp.img` — the boot partition

The service kernel, initramfs and generated service DTB are copied onto the
ESP at boot by `boot_lantern.sh` (boards stage them during the build).

### Keeping your account

Point `data_src` at your previous image:

```bash
./buildnrun -s build.data_src=build/bnr/combined.img
```

The old Data volume is carried over. Use a different `out` if you want a
safety copy.

---

## Step 5 — Optional: write to disk (`flash`)

Skip this for QEMU. It's for making a standalone copy or preparing media.

| Option | Default | Meaning |
|---|---|---|
| `which` | `disk` | Write `combined.img` or the ESP image |
| `image` | `build/bnr/combined.img` | Source image (follows the last build output by default) |
| `esp_image` | `build/esp.img` | ESP source image |
| `dest` | `file` | `file` = sparse copy; `blockdev` = raw write to a physical device |
| `path` | `build/bnr/combined.copy.img` | Destination (`esp.copy.img` for the ESP unless you override it) |
| `confirm` | `no` | Must be `yes` before writing |

!!! danger "Block-device writes can't be undone"

    The `blockdev` path checks the device size and runs `dd` with `fsync`, but
    it will happily overwrite whatever is there. Double-check the path.

---

## Step 6 — Boot in QEMU (`run`)

The `run` stage defaults are tuned for the reference target.

| Option | Default | Meaning |
|---|---|---|
| `target` | `qemu` | `qemu` or `bare` (Pi 4/5 install hand-off) |
| `machine` | `auto` | Follows the last Build machine, or pick `qemu-virt`/`pi4`/`pi5`/`rk3588` |
| `image` | last build output | Root disk image to attach |
| `cpus` | `6` | vCPUs, 1–8 in QEMU (the machine table ceiling is 32 physical cores) |
| `mem` | `6G` | Guest RAM: `4G`, `6G` or `8G` |
| `mode` | `1280x720` | virtio-gpu / service scanout mode |
| `display` | `sdl` | SDL window or `none` for headless |
| `qemu_extra` | *(empty)* | Extra word-split QEMU args (e.g. HDA audio for the startup chime) |
| `disk` / `esp` | *(empty)* | Bare-metal only: devices for `combined.img` and `esp.img` |
| `confirm` | `no` | Must be `yes` before writing bare-metal devices |

The QEMU launch uses `virt` with `virtualization=on`, GICv3, a 1280×720
virtio-gpu display, xHCI USB input, the root/ESP disks, a NIC and the xART
disk, with `lantern-service` running beside XNU under the overcommit scheduler
(`SVC=1`, `OCC=1`, `HOST=0`). The standalone `lantern-host` path (`HOST=1`)
is legacy and no longer needed.

Logs live in `build/run/`:

| File | What's inside |
|---|---|
| `serial-latest.log` | XNU + service serial log (your main log) |
| `qemu-latest.log` | QEMU output/errors |
| `lantern-latest.log` | Legacy host log (empty when the service runs) |

### First boot: what to expect

![Setup Assistant under HackintARM](../assets/img/oobe.png){ .hackintarm-shot }

1. Firmware and Gatehouse start quickly. You may see the HackintARM splash
   or Apple logo depending on `boot-logo`.
2. XNU boots and prints the verbose log (`boot-log=1` by default).
3. Setup Assistant appears in the SDL window. Under TCG this is **slow** —
   tens of minutes is normal. A spinner or black frame is not automatically a
   hang.
4. Finish Setup Assistant and create your own account with the username and
   password you want.
5. Log in with that account and wait for the first user session to build. Also
   slow under TCG.

![macOS login under HackintARM](../assets/img/login.png){ .hackintarm-shot }

6. Dock, menu bar, Finder and System Settings show up and take input.

![The macOS desktop under HackintARM](../assets/img/desktop.png){ .hackintarm-shot }

!!! warning "Don't kill QEMU just because the screen is black"

    Check `build/run/serial-latest.log` first. If it is still advancing, the
    guest is working. Killing it throws away that boot's progress.

### Stopping the VM

Close/quit QEMU normally, or interrupt the launcher once the guest has
finished writing. Your account lives in the disk image, and the keystore seed
lives in `build/xart.img`; the next boot should go straight to login.

---

## Did it work?

A good boot has these milestones in the serial log:

- Gatehouse/Trestle stage 2 and Lantern windows set up;
- kernel collection loaded and patched;
- `launchd` reaches **Early boot complete**;
- paravirtual GPU/display links and presents frames (`linked=1`);
- `AppleVPKeyStore` initialises and the login keybag unlocks;
- your newly created user session reaches `gui/501` and WindowServer paints
  the desktop.

Missing something? Head to [Troubleshooting](../reference/troubleshooting.md).

## Re-running and updating

- **Changed service/GPU source?** Re-run the wizard; `deps` is incremental.
- **Changed Gatehouse/Trestle/kexts/config defaults?** Re-run **Build**. If
  the disk inputs haven't changed, the expensive APFS image is reused and only
  kexts/ESP are rebuilt.
- **Just want to change a boot setting?** Edit `gatehouse/config.txt` (or the
  ESP copy) — see [config.txt Reference](../configuration/config-reference.md).
- **Keep user data:** `-s build.data_src=<old image>`.
- **Keep the keystore seed:** don't delete `build/xart.img`.

### Fully non-interactive build

```bash
./buildnrun run build -y -s prepare.build=26C62 -s build.size=40
```

More wizard help:

```bash
./buildnrun doc build
./buildnrun script run
```

Prefer doing it by hand? [Manual Installation](manual-installation.md) lists
the same commands. For after-boot notes, see
[Post-Installation](post-installation.md).
