# Troubleshooting

Start with the logs. Most HackintARM problems explain themselves in one of
these:

| Where | What's in it |
|---|---|
| `./buildnrun check` | Missing host commands and install hints |
| `build/run/serial-latest.log` | Gatehouse, XNU and `lantern-service` output |
| `build/run/qemu-latest.log` | QEMU command line and errors |
| `.bnr/logs/` | Full `buildnrun` step logs (`./buildnrun history` for timings) |

```bash
tail -f build/run/serial-latest.log
ls -lt .bnr/logs | head
```

!!! tip "Read the serial log before touching config"

    "Black screen" or "spinner" tells you nothing useful. The serial log shows
    whether Gatehouse handed off, whether XNU reached `launchd`, whether the
    service started and whether frames are being presented.

---

## Build and install problems

### `./buildnrun check` says a tool is missing

Install the package in the hint or check the list in
[Hardware Requirements](../getting-started/hardware-requirements.md). Re-run
until all plugins say `ok`.

### `assemble: '...' not found; the injected kexts need cctools-port's ld64`

`buildnrun` builds `aarch64-apple-darwin-ld` from source in `deps`
(`tools/bnr/build-cctools.sh`). `ld64.lld` isn't a reliable replacement.

- Re-run `./buildnrun run deps -y` to build it into `build/cctools`, or
- put `aarch64-apple-darwin-ld` on `PATH`, or
- set `LD=/path/to/aarch64-apple-darwin-ld` before running the wizard or
  `tools/bnr/assemble.sh`.

This check happens before the big disk write, so fixing and re-running is
cheap.

### `build-cctools: missing libuuid/libbsd development files`

```bash
# Debian/Ubuntu
sudo apt-get install uuid-dev libbsd-dev cmake
# Fedora
sudo dnf install uuid-devel libbsd-devel cmake
# Arch
sudo pacman -S util-linux-libs libbsd cmake
```

Then re-run `tools/bnr/build-cctools.sh` or the `deps` stage.

### The Python venv / pip install fails

`deps` needs `cryptography` and `lzfse` for IPSW decryption.

```bash
python3 -m venv build/bnr/venv
build/bnr/venv/bin/pip install cryptography lzfse
build/bnr/venv/bin/python -c 'import cryptography, lzfse; print("ok")'
```

If `python3 -m venv` fails, install `python3-venv`. If pip fails, check
network/proxy and retry; a manually populated `build/bnr/venv` is picked up
automatically.

### `prepare: ... kernel.kc missing`

Kernel decompression failed, usually because `prepare.sh`'s Python lacks
`lzfse`. Run through `buildnrun` so it uses `build/bnr/venv`, or point
`PYTHON=` at a Python that can import `lzfse`.

### Disk full or decryption interrupted

A clean build wants roughly 60–80 GiB free (100 GiB comfortable); the
decrypted root alone is ~13.4 GiB. If a download/decrypt was interrupted:

1. Free some space (old test images, old roots in other work dirs, caches).
2. Delete only partial files (`*.part` and AEA checkpoint `*.part.state`).
3. Re-run the wizard. Completed IPSW members are kept; stored members resume
   from `.part`; AEA decryption resumes from its last cluster checkpoint.

!!! danger "Don't delete your only working images"

    Keep `build/bnr/combined.img`, `build/xart.img` and any backup you care
    about. Don't run broad `rm -rf` on build output without checking.

### `prepare` can't resolve the IPSW / newest build changed

Default `source=auto` picks the newest VirtualMac2,1 on ipsw.me. Pin a known
good one:

```bash
./buildnrun -s prepare.build=26C62
```

Or use a local IPSW:

```bash
./buildnrun -s prepare.source=local -s prepare.ipsw=/path/to/Restore.ipsw
```

List releases:

```bash
python3 tools/bnr/ipsw_resolve.py --device VirtualMac2,1 --list
```

### `lavapipe staging incomplete`

Alpine package download failed or was interrupted. Re-run
`service/fetch-lavapipe.sh` (it restages `build/service/lavapipe-root`) and
check access to `dl-cdn.alpinelinux.org`.

### Rust / reims-vgpu build fails

Check rustup Rust and the musl target:

```bash
rustup target add aarch64-unknown-linux-musl
rustc --version
cargo --version
```

Then re-run `lantern/build-reims-aarch64.sh` or `deps`.

### Service kernel build fails

Check the `aarch64-linux-gnu-` cross compiler and `rsync` (Linux
`headers_install` uses it), and that `service/fetch-deps.sh` completed:

```bash
ls build/service/linux-6.18.67 build/service/musl-aarch64/lib/libc.a
make -C service kernel
make -C service
```

### `assemble: no kernel collection found`

The prepare stage didn't produce `build/bnr/ipsw/kernel.kc`. Fix prepare first;
the build now fails instead of quietly making a broken ESP.

### Pi 5 shows `System Table Mode is not DT mode!!`

Enter UEFI setup (<kbd>Esc</kbd> on the EDK2 logo), open **Device Manager →
Raspberry Pi Configuration → ACPI / Device Tree → System Table Mode**, select
**Device Tree**, then save/reset. The firmware writes the setting back to
`RPI_EFI.fd` on the USB; rebuilding/re-flashing resets it. Gatehouse also
writes its diagnostic log to `\gatehouse\boot.log` on the FAT partition, so a
serial console is not required.

### `build/esp.img missing`

The **Build** stage hasn't completed for this tree, or the ESP was deleted.
Re-run `./buildnrun run build -y` and look for the final
`assemble: done (... build/esp.img)` line.

---

## QEMU and boot problems

### `EDK2 AAVMF firmware not found`

Install `qemu-efi-aarch64` (Debian/Ubuntu) or point at an existing firmware:

```bash
ls /usr/share/edk2/aarch64/QEMU_EFI.fd \
   /usr/share/AAVMF/AAVMF_CODE.fd \
   /usr/share/qemu-efi-aarch64/QEMU_EFI.fd

FW_CODE=/path/to/QEMU_EFI.fd ./boot_lantern.sh
```

### `qemu-system-aarch64: command not found`

Install QEMU (`qemu-system-arm` on Debian/Ubuntu provides it). Check with
`command -v qemu-system-aarch64`.

### `service: not built; booting XNU only`

The run stage couldn't find the service kernel or initramfs under
`build/service/`, so `boot_lantern.sh` fell back to an XNU-only boot (no GPU
desktop). Run `./buildnrun run deps -y`, then check:

```bash
ls build/service/kernel/qemu-virt/Image
ls build/service/out/qemu-virt/initramfs.cpio.gz
```

Don't use `SVC=0` unless you really want an XNU-only diagnostic boot.

### QEMU window doesn't open / SDL errors

`boot_lantern.sh` defaults to SDL and fills in common Wayland/X11 variables,
but it needs a graphical session. Headless? Either run in an X/Wayland session
or VNC, or set `DISPLAY_MODE=none` (scanout still works and can be grabbed with
QMP screendump; no visible window). Check `build/run/qemu-latest.log` for SDL
errors.

### Black screen or endless spinner

First boot and first login under TCG take tens of minutes. Before assuming a
hang:

```bash
tail -f build/run/serial-latest.log
```

If it's still advancing (`launchd`, `AppleKeyStore`, WindowServer, service
logs), it's working — wait. Don't restart over and over; each restart throws
away that boot's progress.

If the serial log is completely frozen, check `build/run/qemu-latest.log` and
find the last milestone below.

### Serial log stops at Gatehouse or early XNU

Look at the last line, then check:

- **Kernel/ESP mismatch:** rebuild the image/ESP after changing the kernel
  collection or kexts.
- **Missing `kernel.kc` / kernel:** verify `build/esp.img` has
  `\gatehouse\kernel`.
- **CPU count mismatch:** don't edit `cpus=` independently of QEMU `-smp`.
  Use `run.cpus` / `CPUS=`.
- **Stale kexts:** re-run **Build**; it rebuilds all `kexts/*/build.sh`.
- **Recent config edit:** revert `config.txt` changes one at a time.

Include the full serial log when asking for help.

### No boot logo or progress bar

Expected without a GOP framebuffer; the log says:

```text
boot-logo: no GOP framebuffer; keeping -noprogress
```

Normal QEMU SDL has a virtio-gpu GOP. With `-display none`, add
`QEMU_EXTRA="-device ramfb"` if you want a framebuffer.

### No desktop / WindowServer not starting

Confirm the co-located service is actually running:

- boot used defaults `SVC=1` and `HOST=0` (the old `lantern-host` path is
  legacy and no longer needed);
- `build/service/out/qemu-virt/initramfs.cpio.gz` exists and includes lavapipe;
- `build/service/lavapipe-root` is staged;
- serial log shows the service guest starting and Gatehouse's
  `service=...` / `overcommit=...` lines;
- Lantern/PVG windows are in the ADT.

Rebuild service with `./buildnrun run deps -y` and ESP with
`./buildnrun run build -y`.

### Picture is cropped, stretched or has bars

The service offers the scanout mode and scales other guest modes into it. By
default it preserves aspect ratio with letterbox/pillarbox bars
(`lantern_scale=fit`). To fill the whole scanout instead:

```bash
SVCBOOTARGS="lantern_scale=stretch" ./boot_lantern.sh
```

Bar colour: `lantern_bg=RRGGBB` (default black). If the desktop UI looks
scaled wrong (too big/small), that's usually the reported physical display
size: the service preserves the panel's diagonal but matches the chosen mode's
aspect. Check the service log for `offered mode WxH` and the KMS mode.

### Login or OOBE problems

- **First login takes forever:** normal under TCG; wait for `gui/501` in serial.
- **Login keybag / SEP messages:** `no D-key present` or `unlock failed (-5)`
  are the SEP-only path and expected; they don't block local login.
- **Activation / iCloud / App Store fails:** expected; no SEP-backed device
  key. See [What Works](what-works.md).
- **OOBE repeats every login:** make sure `quiet_oobe=yes` (default) was used.
- **Account lost after rebuild:** rebuild with
  `-s build.data_src=/path/to/old-combined.img`.

### `Invalid UIK/UCRT` or SEP-gated failures

`mobileactivationd` and friends fail without a hardware SEP and Apple device
attestation. That's a limitation, not a build error. Local login and desktop
are unaffected. See [What Works](what-works.md#not-working-limitations).

### Audio, WiFi, Ethernet, laptop trackpad

Not implemented yet. See [Supported Devices](../getting-started/supported-devices.md).
Don't debug them like a misconfiguration; they're listed under "still to come".

---

## Getting more info

1. Run `./buildnrun check` and fix host failures.
2. Try the smallest affected stage:

   ```bash
   ./buildnrun run deps -y
   ./buildnrun run prepare -y
   ./buildnrun run build -y
   ```

3. Grab the logs:

   ```bash
   cp build/run/serial-latest.log /tmp/hackintarm-serial.log
   ```

4. Check [What Works](what-works.md) and the [FAQ](faq.md) first.

When reporting an issue, include:

- host OS and package/tool versions;
- exact `buildnrun` command/stage that failed;
- relevant `.bnr/logs/` output;
- `build/run/serial-latest.log` and `build/run/qemu-latest.log`;
- whether you used a custom `config.txt` or `data_src`.

!!! warning "Never attach Apple binaries"

    Don't upload IPSW files, decrypted images, kernel collections, trust
    caches or other Apple binaries to issues, PRs or the wiki. Logs are fine.
