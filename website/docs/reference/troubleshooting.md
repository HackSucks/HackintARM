# Troubleshooting

Start with the logs. HackintARM's failures are usually explained in one of
four places:

| Where | What it contains |
|---|---|
| `./buildnrun check` | Missing host commands and install hints |
| `build/run/serial-latest.log` | Gatehouse, XNU and `lantern-service` boot output |
| `build/run/qemu-latest.log` | QEMU command line and QEMU errors |
| `.bnr/logs/` | Full `buildnrun` step logs (newest last; also `./buildnrun history`) |

```bash
tail -f build/run/serial-latest.log
ls -lt .bnr/logs | head
```

!!! tip "Always inspect the serial log before touching config"

    A "black screen" or spinner is not enough information. The serial log
    shows whether Gatehouse handed off, whether the kernel reached `launchd`,
    whether the service started and whether frames are being presented.

---

## Install and build errors

### `./buildnrun check` reports a missing tool

Install the package named in the hint or use the list in
[Hardware Requirements](../getting-started/hardware-requirements.md). Re-run
`./buildnrun check` until every plugin says `ok`.

### `assemble: '...' not found; the injected kexts need cctools-port's ld64`

`buildnrun` builds cctools' `aarch64-apple-darwin-ld` from source in the
`deps` stage (`tools/bnr/build-cctools.sh`). `ld64.lld` is not a reliable
replacement.

- Re-run `./buildnrun run deps -y` to build it into `build/cctools`, or
- put `aarch64-apple-darwin-ld` on `PATH`, or
- set `LD=/path/to/aarch64-apple-darwin-ld` before running `buildnrun` or
  `tools/bnr/assemble.sh`.

The check happens before the large disk image write, so you can fix it and
re-run without losing the image step.

### `build-cctools: missing libuuid/libbsd development files`

cctools' linker links the host's libuuid and libbsd (in addition to the
libdispatch it builds from source). Install the development packages:

```bash
# Debian/Ubuntu
sudo apt-get install uuid-dev libbsd-dev cmake
# Fedora
sudo dnf install uuid-devel libbsd-devel cmake
# Arch
sudo pacman -S util-linux-libs libbsd cmake
```

Then re-run `tools/bnr/build-cctools.sh` or the wizard's `deps` stage.

### The Python venv or `pip install` fails

The first stage needs `cryptography` and `lzfse` for IPSW decryption.

```bash
python3 -m venv build/bnr/venv
build/bnr/venv/bin/pip install cryptography lzfse
build/bnr/venv/bin/python -c 'import cryptography, lzfse; print("ok")'
```

If `python3 -m venv` fails, install your distro's `python3-venv` package. If
pip fails, check network/proxy access and retry the wizard; a manually
populated `build/bnr/venv` is picked up automatically.

### `prepare: ... kernel.kc missing`

The kernel collection could not be decompressed. This usually means the Python
environment running `prepare.sh` lacks `lzfse`. Run through `buildnrun` so it
uses `build/bnr/venv`, or point `PYTHON=` at a Python that can import `lzfse`.

### Disk full or decryption interrupted

A clean build needs roughly 60–80 GiB free (100 GiB comfortable). The decrypted
root image alone is ~13.4 GiB. If a download/decrypt was interrupted:

1. Free space (safe candidates: old test images, old root images in another
   work directory, build caches).
2. Delete only partial files (`*.part` and AEA checkpoint files `*.part.state`).
3. Re-run the wizard. Completed IPSW members are kept, stored members resume
   from their `.part` file, and AEA decryption resumes from its last completed
   cluster checkpoint (a `.state` sidecar beside the partial output).

!!! danger "Do not delete your only working images"

    Keep `build/bnr/combined.img`, `build/xart.img` and any backup of an
    installation you care about. Do not run broad `rm -rf` commands on build
    output without checking what is there.

### `prepare` cannot resolve the IPSW / newest build changed

The default `source=auto` selects the newest VirtualMac2,1 firmware on
ipsw.me. To use a known-good build:

```bash
./buildnrun -s prepare.build=26C62
```

Or use a local IPSW:

```bash
./buildnrun -s prepare.source=local -s prepare.ipsw=/path/to/Restore.ipsw
```

List available releases:

```bash
python3 tools/bnr/ipsw_resolve.py --device VirtualMac2,1 --list
```

### `lavapipe staging incomplete`

The Alpine package download failed or was interrupted. Re-run
`service/fetch-lavapipe.sh` (it removes and restages `build/service/lavapipe-root`).
Check network access to `dl-cdn.alpinelinux.org`.

### Rust / reims-vgpu build fails

Make sure you are using rustup Rust with the musl target installed:

```bash
rustup target add aarch64-unknown-linux-musl
rustc --version
cargo --version
```

Re-run `lantern/build-reims-aarch64.sh` or the wizard's `deps` stage.

### Service kernel build fails

Check that the `aarch64-linux-gnu-` cross compiler and `rsync` are installed
(the Linux `headers_install` step uses `rsync`) and that
`service/fetch-deps.sh` completed:

```bash
ls build/service/linux-6.18.67 build/service/musl-aarch64/lib/libc.a
make -C service kernel
make -C service
```

### `assemble: no kernel collection found`

The IPSW prepare stage did not produce `build/bnr/ipsw/kernel.kc`. Fix the
prepare step first (see above) before running the build stage. The build now
fails instead of silently producing an ESP-less image.

### `boot: no /path/...` or `build/esp.img missing`

The **Build** stage has not completed for the current tree, or `build/esp.img`
was deleted. Re-run the wizard (`./buildnrun run build -y`) and confirm the
final line says `assemble: done (... build/esp.img)`.

---

## QEMU and boot problems

### `EDK2 AAVMF firmware not found`

Install the Arm firmware package (Debian/Ubuntu: `qemu-efi-aarch64`) or point
the harness at an existing firmware:

```bash
# One of these should exist:
ls /usr/share/edk2/aarch64/QEMU_EFI.fd \
   /usr/share/AAVMF/AAVMF_CODE.fd \
   /usr/share/qemu-efi-aarch64/QEMU_EFI.fd

# Or override explicitly:
FW_CODE=/path/to/QEMU_EFI.fd ./boot_lantern.sh
```

### `qemu-system-aarch64: command not found`

Install QEMU (on Debian/Ubuntu, `qemu-system-arm` provides
`qemu-system-aarch64`). Check with `command -v qemu-system-aarch64`.

### `service: not built; booting XNU only`

The run stage could not find the service kernel or initramfs under
`build/service/`, so `boot_lantern.sh` fell back to an XNU-only boot (no GPU
desktop). Run the **1. Build service and tools** stage first:

```bash
./buildnrun run deps -y
```

Then verify these exist:

```bash
ls build/service/linux-6.18.67/arch/arm64/boot/Image
ls build/service/out/qemu-virt/initramfs.cpio.gz
```

Do not use `SVC=0` unless you deliberately want an XNU-only diagnostic boot.

### The QEMU window does not open / SDL display errors

`boot_lantern.sh` uses QEMU's SDL display by default and fills in common
Wayland/X11 variables, but it must run inside a graphical session. If you are
on a headless host:

- run inside an X/Wayland session or VNC/remote desktop;
- or set `DISPLAY_MODE=none` to run headless (the display path still scans out
  and can be inspected with QMP screendump; no visible window);
- check `build/run/qemu-latest.log` for SDL/display errors.

### Black screen or endless spinner

The first boot and first login under TCG take tens of minutes. Before assuming
a hang:

```bash
tail -f build/run/serial-latest.log
```

If the log is still advancing (`launchd`, `AppleKeyStore`, WindowServer,
service logs), the boot is progressing. Wait. Do not repeatedly kill QEMU and
start over; each restart throws away the progress of that boot.

If the serial log is completely frozen, check `build/run/qemu-latest.log` and
look for the last milestone in the serial log below.

### Serial log stops at Gatehouse or early XNU

Look for the last printed line and check:

- **Kernel/ESP mismatch:** rebuild the image/ESP after changing the kernel
  collection or kexts.
- **`kernel.kc` / `kernel` missing:** verify `build/esp.img` contains
  `\gatehouse\kernel`.
- **CPU count mismatch:** do not edit `cpus=` independently of QEMU `-smp`.
  Use `run.cpus` / `CPUS=` only.
- **Stale kexts:** rebuild kexts against the current `kernel.kc` by re-running
  **Build** (it rebuilds all `kexts/*/build.sh` automatically).
- **Config change:** revert recent `config.txt` edits one at a time and try
  again.

Include the full serial log when asking for help.

### No boot logo or progress bar

This is expected without a GOP framebuffer. The serial log contains:

```text
boot-logo: no GOP framebuffer; keeping -noprogress
```

With a normal QEMU SDL display, virtio-gpu provides a GOP. With headless
`-display none`, add `QEMU_EXTRA="-device ramfb"` if you want a framebuffer.

### No desktop / WindowServer not starting

Confirm the co-located service is actually running:

- the boot was started with the default `SVC=1` and `HOST=0`;
- `build/service/out/qemu-virt/initramfs.cpio.gz` exists and includes lavapipe;
- `build/service/lavapipe-root` was staged;
- the serial log shows the service guest starting and Gatehouse's
  `service=...` / `overcommit=...` lines;
- the Lantern/PVG windows are present in the ADT.

Rebuild the service with `./buildnrun run deps -y` and the ESP with
`./buildnrun run build -y`.

### Login or OOBE problems

- **First login takes forever:** normal under TCG; wait for `gui/501` in the
  serial log.
- **Login keybag / SEP messages:** lines like `no D-key present` or
  `user ... unlock failed (-5)` track the SEP-only path and are expected. They
  do not block local login.
- **Activation / iCloud / App Store fails:** expected; there is no SEP-backed
  device key. See [What Works](what-works.md).
- **OOBE repeats on every login:** make sure `quiet_oobe=yes` (the default)
  was used when building the image.
- **Account lost after rebuild:** rebuild with
  `-s build.data_src=/path/to/old-combined.img` to preserve the Data volume.

### `Invalid UIK/UCRT` or SEP-gated service failures

`mobileactivationd` and other SEP-gated services fail without a hardware SEP
and Apple-issued device attestation. This is a current limitation, not a build
error. Local login and the desktop are unaffected. See
[What Works](what-works.md#not-working-limitations).

### Audio, WiFi, Ethernet, laptop trackpad

Not implemented yet. See [Supported Devices](../getting-started/supported-devices.md).
Do not spend time debugging these as if they were misconfigured; the features
are listed under "still to come".

---

## Getting more information

1. Run `./buildnrun check` and fix any host failures.
2. Try the smallest affected stage:

   ```bash
   ./buildnrun run deps -y
   ./buildnrun run prepare -y
   ./buildnrun run build -y
   ```

3. Capture the log and the serial log:

   ```bash
   cp build/run/serial-latest.log /tmp/hackintarm-serial.log
   ```

4. Check whether the failure is already a known limitation on
   [What Works](what-works.md) or in the [FAQ](faq.md).

When reporting an issue, include:

- host OS and package/tool versions;
- the exact `buildnrun` command and stage that failed;
- relevant `.bnr/logs/` output;
- `build/run/serial-latest.log` and `build/run/qemu-latest.log`;
- whether you used a custom `config.txt` or `data_src`.

!!! warning "Never attach Apple binaries"

    Do not upload IPSW files, decrypted images, kernel collections, trust
    caches or other Apple binaries to issues, pull requests or the wiki. Logs
    are fine.
