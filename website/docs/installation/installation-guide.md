# Installation Guide

This is the complete walkthrough for building and booting HackintARM with
`buildnrun`. It takes a clean checkout on a Linux host and ends at the macOS
desktop inside QEMU.

!!! info "What you are building"

    `buildnrun` is the project's build-and-run wizard. On the QEMU reference
    target it performs **all** of these steps:

    1. prepares Python decoders, cctools ld64, the Linux service kernel, musl,
       lavapipe and reims-vgpu;
    2. fetches the required members from Apple's VirtualMac2,1 restore image
       (IPSW), decrypts them and extracts the system pieces;
    3. assembles a bootable APFS disk image, rebuilds Gatehouse/Trestle for the
       selected machine, builds the injected kexts against the fetched kernel
       collection and creates the UEFI ESP;
    4. optionally writes the image to a file or physical disk;
    5. boots the result in QEMU with the co-located `lantern-service`.

    There are no manual steps missing between "clean checkout" and "macOS
    desktop" — the wizard is designed to be the full pipeline.

Before starting, read [Hardware Requirements](../getting-started/hardware-requirements.md)
and make sure your host has the full toolchain.

## Before you begin

Checklist:

- [ ] Linux host (x86-64), 8 GiB RAM or more (16 GiB recommended)
- [ ] At least **60–80 GiB of free disk** (100 GiB comfortable)
- [ ] A working internet connection for the first build
- [ ] QEMU `qemu-system-aarch64`, EDK2 AAVMF firmware, Go, Rust with the musl
      target, clang/lld/llvm, cmake, libuuid and libbsd development files,
      rsync, the `aarch64-linux-gnu-` cross toolchain, mtools, dosfstools and
      Python 3 with venv (`deps` builds cctools ld64 from source; no system
      cctools-port is required)
- [ ] No Apple binaries are included in the repo; the wizard fetches an IPSW
      from Apple for you

!!! warning "Disk space matters"

    The decrypted macOS root volume alone is about **13.4 GiB**. The other
    restored images, the 40 GiB combined disk container and build caches add
    substantially more. A full first run can easily occupy 40–60 GiB before
    you copy the finished image elsewhere.

!!! tip "First build is the slow one"

    Service kernel, Rust and image assembly are cached or incremental. Re-runs
    after a source change only rebuild what changed, and the IPSW fetch is
    resumable.

---

## Step 0 — Clone and check the host

Clone the repository and enter it:

```bash
git clone https://github.com/HackSucks/HackintARM.git
cd HackintARM
```

Check that all required commands are present:

```bash
./buildnrun check
```

If anything is missing, the check prints the requirement and a hint. Install
the packages listed in [Hardware Requirements](../getting-started/hardware-requirements.md#debian-ubuntu-setup)
and make sure Rust has the `aarch64-unknown-linux-musl` target:

```bash
rustup target add aarch64-unknown-linux-musl
```

The `deps` stage builds cctools-port's `aarch64-apple-darwin-ld` and its
libdispatch dependency from source into `build/cctools`, linking the host's
libuuid and libbsd. You do not need to install cctools-port separately; to use
a linker of your own, set `LD=` for the build step.

!!! note "Python modules are installed for you"

    The IPSW tools need Python's `cryptography` and `lzfse` modules. If your
    system Python does not have them, the first `buildnrun` stage creates
    `build/bnr/venv` and installs them there. You do not need to prepare a
    virtual environment manually.

---

## Step 1 — Start the wizard

The normal way to use HackintARM is the interactive wizard:

```bash
./buildnrun
```

You can also use the line-based fallback if you do not want the full-screen
TUI:

```bash
./buildnrun --plain
```

The wizard shows five plugins, in order:

| Plugin | Title | What it does |
|---|---|---|
| `deps` | **1. Build service and tools** | Python helpers, cctools ld64, Linux service, lavapipe, reims-vgpu |
| `prepare` | **2. Fetch IPSW** | Resolve, fetch, decrypt and extract macOS |
| `build` | **3. Build image** | Assemble the APFS disk, kexts, Gatehouse and ESP |
| `flash` | **4. Write to disk** | Copy the image to a file or physical device |
| `run` | **5. Run** | Boot in QEMU or hand off for bare metal |

For a first install you can simply accept the defaults: `build` depends on
`prepare`, which depends on `deps`. Selecting **Build** runs the first three
stages; selecting **Run** runs all of them and launches QEMU.

Useful wizard commands:

```bash
./buildnrun list              # show plugins and their options
./buildnrun doc build         # read a plugin's built-in documentation
./buildnrun -n                # dry-run: show the plan without running it
./buildnrun history           # show previous step timings
```

You can pre-answer an option on the command line:

```bash
./buildnrun -s prepare.build=26C62 -s run.cpus=4
```

!!! tip "Prefer 4 vCPUs under TCG"

    The wizard defaults to 6 vCPUs. Under software emulation (TCG), **4** is
    often faster for Setup Assistant and the first login. You can change it in
    the **Run** options or pass `-s run.cpus=4`. The maximum is 8.

---

## Step 2 — Build service and tools (`deps`)

The first stage prepares everything that lives *outside* the macOS image:

```text
1. Build service and tools
  ✓ Python IPSW modules
  ✓ cctools ld64 (aarch64 Mach-O linker)
  ✓ Linux and musl build inputs
  ✓ Vulkan software ICD
  ✓ reims-vgpu (aarch64-musl)
  ✓ Service kernel
  ✓ Service initramfs
```

### What each step does

| Step | What happens | Outputs |
|---|---|---|
| **Python IPSW modules** | Checks `cryptography` and `lzfse`; creates `build/bnr/venv` and installs them if needed | `build/bnr/venv/` |
| **cctools ld64** | Builds cctools-port's `aarch64-apple-darwin-ld` (and its bundled libdispatch) from source using host libuuid/libbsd; incremental and cached by source revision | `build/cctools/bin/aarch64-apple-darwin-ld` |
| **Linux and musl build inputs** | Downloads Linux 6.18.67 and musl 1.2.5 and builds an aarch64 musl sysroot (the Linux header install uses `rsync`) | `build/service/linux-6.18.67/`, `build/service/musl-aarch64/` |
| **Vulkan software ICD** | Downloads Alpine's aarch64 `mesa-vulkan-swrast` and `vulkan-loader` closure | `build/service/lavapipe-root/` |
| **reims-vgpu** | Cross-builds Lantern's vendored reims-vgpu fork for aarch64 musl | `build/service/reims-aarch64/lib/libreims_vgpu_c.a`, `build/service/reims-aarch64/include/reims_vgpu.h` |
| **Service kernel** | Builds the tiny Linux `Image` from `tinyconfig` + `machines/qemu-virt/kernel.fragment` | `build/service/kernel/qemu-virt/Image` |
| **Service initramfs** | Compiles the service `/init`, packs lavapipe + musl loader and creates the initramfs | `build/service/out/qemu-virt/initramfs.cpio.gz`, `service.img` |

This stage downloads roughly a few hundred MiB and builds a Rust library, the
cctools linker and a small Linux kernel. It is incremental and resumable:
re-running it after a source change or interruption skips completed work.

!!! note "lavapipe is QEMU-only"

    QEMU `virt` has no real GPU. The service uses Mesa's lavapipe (software
    Vulkan) inside the guest to render frames. Board targets build their single
    real driver from `machines/<target>/mesa.json` with `service/build-mesa.sh`
    (Pi 5 selects V3DV); see the [Pi 5 installation page](raspberry-pi-5.md).

---

## Step 3 — Fetch the IPSW (`prepare`)

The second stage resolves a `VirtualMac2,1` (`vma2macosap`) restore image and
fetches only the members the image needs.

### Options

| Option | Default | Meaning |
|---|---|---|
| `source` | `auto` | `auto` = newest VirtualMac2,1 firmware from ipsw.me; `url` = custom IPSW URL; `local` = existing IPSW file on disk |
| `build` | *(empty)* | Exact build id to target when `source=auto`, e.g. `26C62`. Leave empty for newest. |
| `url` | *(empty)* | IPSW URL when `source=url` |
| `ipsw` | *(empty)* | Path to an existing IPSW file when `source=local` |

### Recommended: pin a known-good build

Both **macOS 27.0 (26A428)** and **macOS 27.3 (26C62)** are tested. If you want
to reproduce the exact current reference image, pin macOS 27.3:

```bash
./buildnrun -s prepare.build=26C62
```

Pinning is optional. The loader locates kernel fixups by symbol and instruction
shape, and the kernel patch by encoding, so a new VMApple release can be tried
without editing addresses. See [Releases & Versions](../reference/releases.md).

### What it fetches and produces

The prepare step downloads `BuildManifest.plist`, selects the `vma2macosap`
identity and range-fetches only the needed members (it does not download the
whole ~25 GiB IPSW archive). It then decrypts the AEA root and SystemOS images
and extracts the system pieces.

Everything lands in `build/bnr/ipsw/`:

| Output | Purpose |
|---|---|
| `root.dmg` | Decrypted raw APFS root volume (~13.4 GiB) |
| `systemos.dmg` | Decrypted `Cryptex1,SystemOS` image |
| `appos.dmg` | Plain `Cryptex1,AppOS` image |
| `dyld/` | Decompressed dyld shared cache extracted from SystemOS |
| `lss.dylib` | `libLaunchServicesSupport.dylib` transplanted from SystemOS |
| `trustcache.done` | Static trust cache merged with cryptex and `lss.dylib` entries |
| `isc.img` | Generated iSC container (required by macOS 27) |
| `kernel.kc` | Decompressed kernel collection (used by Gatehouse and kext builds) |

The kernel collection, trust cache and AEA images are resumable: if the
download or decryption is interrupted, re-running the wizard continues from
completed work.

!!! warning "Do not delete `build/bnr/ipsw` between runs"

    The IPSW pieces are the expensive part of the build. Keeping them lets you
    rebuild the disk or test changes in minutes instead of re-downloading
    gigabytes.

!!! question "What if the newest firmware has changed?"

    Choose `source=local` and point at a previously downloaded IPSW, or pin a
    build with `prepare.build=26C62`. You can list available releases with:

    ```bash
    python3 tools/bnr/ipsw_resolve.py --device VirtualMac2,1 --list
    ```

---

## Step 4 — Build the image and ESP (`build`)

The third stage assembles the macOS disk and the UEFI boot partition.

### Options

| Option | Default | Meaning |
|---|---|---|
| `machine` | `qemu-virt` | Machine description to build for. `qemu-virt` is the bootable target; `pi5` has bring-up backends, runtime CPU/ADT rewriting and a V3DV service build with a separate [Pi 5 image/install flow](raspberry-pi-5.md) (still untested on hardware); `rk3588` is planned. |
| `out` | `build/bnr/combined.img` | Where to write the combined APFS disk image |
| `size` | `40 GiB` | APFS container size: `40` or `48` GiB |
| `data_src` | *(empty)* | Existing HackintARM image whose Data volume (account, home, first-login state) should be carried over |
| `quiet_oobe` | `yes` | Inject the TCG OOBE/load-reduction helpers into the Data volume (recommended under emulation) |

### What the build stage does

1. **Builds `mkcombined`** and writes `combined.img`, a GPT disk containing:
   - the System volume rebuilt from the decrypted OS root;
   - the SystemOS cryptex overlay and AppOS graft at
     `Preboot:Cryptexes/App` (where the macOS 27 Dock and Safari agents expect
     it);
   - the decompressed dyld shared cache and transplanted
     `libLaunchServicesSupport.dylib`;
   - correctly marked APFS firmlinks on both ends;
   - a Data volume (installer template, or the preserved `data_src` Data
     volume) and a Preboot volume;
   - the iSC container partition.
2. **Rebuilds Gatehouse and Trestle** for the selected machine (`MACHINE=...`)
   and generates `gatehouse.adt` for that machine.
3. **Builds the injected kexts** against the fetched `kernel.kc`:
   - `HackintARMFixup.kext`
   - `Stevedore.kext`
   - `TrestleSEP.kext`

   These sample kernel symbols from the exact collection you are booting, so
   they are not tied to an old macOS build.
4. **Applies the QEMU binary patch** to a staged copy of the kernel collection
   (the copy on the ESP is patched; `build/bnr/ipsw/kernel.kc` stays pristine).
5. **Creates the 512 MiB FAT32 ESP** at `build/esp.img` containing:
   - `\EFI\BOOT\BOOTAA64.EFI` (Gatehouse, UEFI boot entry);
   - `\gatehouse\BOOTAA64.EFI`
   - `\gatehouse\kernel` (staged/patched kernel collection);
   - `\gatehouse\gatehouse.adt` (device tree for the selected machine);
   - `\gatehouse\config.txt` (boot configuration);
   - `\gatehouse\trustcache` (merged static trust cache);
   - every rebuilt `*.kext`.

The service kernel, initramfs and generated service device tree are copied onto
the ESP at boot time by `boot_lantern.sh`.

!!! note "The same build produces both images"

    At the end of this stage you have two files:

    - `build/bnr/combined.img` — the macOS disk (the "hard drive")
    - `build/esp.img` — the boot partition with Gatehouse, kernel and kexts

### Preserving an existing installation

To rebuild the disk while keeping your account, home directory and first-login
state, point `data_src` at the previous image:

```bash
./buildnrun -s build.data_src=build/bnr/combined.img
```

The previous image is read as the Data-volume source; the new image is written
to the output path (use a different `out` if you want a safety copy).

---

## Step 5 — Optional: write to disk (`flash`)

If you want a standalone copy of `combined.img`, or you are preparing media for
a future board port:

| Option | Default | Meaning |
|---|---|---|
| `image` | `build/bnr/combined.img` | Source image |
| `dest` | `file` | `file` = sparse copy; `blockdev` = write to a physical block device |
| `path` | `build/bnr/combined.copy.img` | Destination path (block devices must be under `/dev/`) |
| `confirm` | `no` | Must be enabled (`yes`) before anything is written |

!!! danger "Physical block-device writes are irreversible"

    The `blockdev` path runs `dd` with `fsync`. Check the device path twice.
    This step is not needed to boot in QEMU; you can skip it for the reference
    install.

---

## Step 6 — Boot in QEMU (`run`)

Select **Run** in the wizard, or launch the `run` plugin directly. The default
options produce the full working reference target.

### Options

| Option | Default | Meaning |
|---|---|---|
| `target` | `qemu` | `qemu` = boot under QEMU/Lantern; `bare` = Pi 5 image check/install hand-off |
| `machine` | `qemu-virt` | Machine used for the boot (QEMU VMApple target, or `pi5` for the bare-metal install flow) |
| `image` | `build/bnr/combined.img` | Root disk image to attach |
| `cpus` | `6` | vCPUs, 1–8 |
| `mem` | `6G` | Guest RAM: `4G`, `6G` or `8G` |
| `mode` | `1280x720` | virtio-gpu/service display mode (`WxH`) |
| `display` | `sdl` | `sdl` window or `none` for a headless boot |
| `qemu_extra` | *(empty)* | Extra word-split QEMU arguments (e.g. HDA audio for the startup chime) |
| `disk` / `esp` | *(empty)* | For `target=bare`, optional block devices for `combined.img` and `esp.img` |
| `confirm` | `no` | Must be `yes` before the bare-metal step writes a block device |

### What the run step launches

`boot_lantern.sh` starts QEMU with the configuration for the selected machine
(of which these are the highlights):

- QEMU `virt` with `virtualization=on` and GICv3;
- QEMU `-cpu max,sve=off,sme=off,pauth-impdef=on`;
- a 1280×720 `virtio-gpu` display on the virtio-mmio bus;
- QEMU xHCI with `usb-tablet` and `usb-kbd` for USB HID input;
- the ESP disk, the root disk, a virtio-net NIC and the xART seed disk;
- the co-located `lantern-service` guest under the overcommit scheduler
  (`SVC=1`, `OCC=1`, `HOST=0`).

It also rebuilds the machine's ADT from your `config.txt` identity settings and
places the service kernel, initramfs and device tree on the ESP for this boot.

Logs are written to `build/run/`:

| File | Contents |
|---|---|
| `serial-latest.log` | XNU + service serial log (the main diagnostic log) |
| `qemu-latest.log` | QEMU stderr/stdout |
| `lantern-latest.log` | Lantern host log (empty when the service owns the mailbox) |

Each run gets a timestamped tag, and the `*-latest.log` symlinks point at the
most recent ones.

### First boot: what to expect

![Setup Assistant under HackintARM](../assets/img/oobe.png){ .hackintarm-shot }

1. **Firmware and Gatehouse** start quickly. You may see the HackintARM boot
   screen/logo depending on `boot-logo`.
2. **XNU boots** and prints the verbose kernel log (because `boot-log=1` by
   default).
3. **Setup Assistant** runs inside the SDL window. The first boot under TCG on
   an x86-64 host is slow — **allow tens of minutes**. A spinner or a black
   frame is normal; the serial log keeps moving as boot progresses.
4. **Create or use the account.** The documented reference credentials are
   username `nvme` and password `nvme`. In a fresh OOBE, complete the Setup
   Assistant panes; the account is committed to the Data volume and survives
   reboots.
5. **Login** at the login screen:

   ![macOS login under HackintARM](../assets/img/login.png){ .hackintarm-shot }

   The first login builds the per-user session, registers fonts, starts
   `homed` and per-user agents. It can take **tens of minutes** under TCG; the
   spinner is still progress.
6. **Desktop.** Dock, menu bar, Finder and System Settings appear and accept
   keyboard/mouse input.

![The macOS desktop under HackintARM](../assets/img/desktop.png){ .hackintarm-shot }

!!! warning "Do not kill QEMU because the screen is black"

    Check `build/run/serial-latest.log` before assuming the boot is stuck. The
    known slow phases (first OOBE, first login under TCG) look idle on screen
    for a long time while the guest is still working. Wait for the serial log
    to stop advancing before investigating.

### Stopping the VM

Use QEMU's normal window close / quit path, or interrupt the launcher once the
guest has finished writing. The persistent state lives in the disk image and in
`build/xart.img`; the next boot should go straight to the login screen with the
account tile.

---

## Verifying the result

A successful boot reaches the desktop and the serial log contains the
milestones documented in the project's boot record:

- Gatehouse/Trestle stage 2 and window setup;
- the kernel collection loaded and patched;
- `launchd` reaches **Early boot complete**;
- the paravirtual GPU and display link (`linked=1`, frames presented);
- `AppleVPKeyStore` initializes and the login keybag unlocks;
- the account's home directory resolves (19 firmlinks);
- the `nvme` session reaches `gui/501` and WindowServer paints the desktop.

If any of these are missing, see [Troubleshooting](../reference/troubleshooting.md).

---

## Re-running and updating

- **Rebuild the service/GPU stack** after source changes: re-run the wizard; the
  `deps` steps are incremental.
- **Rebuild the disk or ESP** after changing Gatehouse/Trestle/kext code or
  `config.txt` defaults: re-run **Build**. If the APFS disk inputs have not
  changed, the expensive disk image is reused and only the kexts/ESP are
  rebuilt; both outputs are replaced atomically.
- **Change boot settings without rebuilding:** edit
  `gatehouse/config.txt` (or `\gatehouse\config.txt` on the ESP) as described in
  the [config.txt Reference](../configuration/config-reference.md). For
  identity settings, the harness rebuilds the ADT from `gatehouse/config.txt`
  or a `CONFIG=` override at boot.
- **Keep user data while rebuilding:** pass
  `-s build.data_src=<old image>`.
- **Preserve the keystore seed:** do not delete `build/xart.img`.

### Fully non-interactive build

For scripting, the same pipeline can be run without the TUI:

```bash
./buildnrun run build -y -s prepare.build=26C62 -s build.size=40
```

See the `buildnrun` built-in `doc` and `script` commands for more:

```bash
./buildnrun doc build
./buildnrun script run
```

For the commands performed by `buildnrun`, see
[Manual Installation](manual-installation.md). For after-boot notes, see
[Post-Installation](post-installation.md).
