# Manual Installation

`buildnrun` is the easy path — see the [Installation Guide](installation-guide.md).
This page lists the same commands by hand, for debugging, scripting, or just
seeing what the wizard actually runs. Run everything from the repo root on
Linux with the toolchain from
[Hardware Requirements](../getting-started/hardware-requirements.md).

!!! note "Same scripts, no magic"

    Every command below is what the matching `buildnrun` step invokes. The
    wizard adds ordering, logging, the Python venv and option prompts; it
    doesn't hide extra steps.

## 1. Python IPSW dependencies

The IPSW tools need `cryptography` and `lzfse`. If your system Python has them,
use it. Otherwise:

```bash
python3 -m venv build/bnr/venv
build/bnr/venv/bin/pip install cryptography lzfse
export PYTHON="$PWD/build/bnr/venv/bin/python"
"$PYTHON" -c 'import cryptography, lzfse; print("ok")'
```

## 2. Service, cctools and GPU inputs

```bash
tools/bnr/build-cctools.sh
service/fetch-deps.sh
service/fetch-lavapipe.sh
lantern/build-reims-aarch64.sh
make -C service kernel
make -C service
```

`build-cctools.sh` needs `cmake` plus `uuid-dev`/`libbsd-dev`; the service
header install needs `rsync`. This produces:

- `build/cctools/bin/aarch64-apple-darwin-ld`
- `build/service/linux-6.18.67/` and `build/service/musl-aarch64/`
- `build/service/lavapipe-root/`
- `build/service/reims-aarch64/`
- `build/service/kernel/qemu-virt/Image`
- `build/service/out/qemu-virt/initramfs.cpio.gz` and `service.img`

`make -C service` defaults to `TARGET=qemu-virt` and `LAVAPIPE=1` (bootable
shelf image). The shipping size gate uses `OUT=... LAVAPIPE=0` separately.

For a board with a real GPU, `machines/<target>/mesa.json` picks the ICD and
`service/build-mesa.sh <target>` builds/stages it:

```bash
make -C service TARGET=pi5 kernel
make -C service TARGET=pi5
# Pi 4 uses the same flow with TARGET=pi4:
# make -C service TARGET=pi4 kernel && make -C service TARGET=pi4
```

Pi 4 and Pi 5 also need `meson`, `ninja`, `bison`, `flex` and Python `mako`.
See the [Pi 4 page](raspberry-pi-4.md) and [Pi 5 page](raspberry-pi-5.md).

## 3. Fetch and decrypt the IPSW

```bash
WORK=build/bnr/ipsw
mkdir -p "$WORK"

# Newest VirtualMac2,1, or pin a build:
"$PYTHON" tools/bnr/ipsw_resolve.py --device VirtualMac2,1 --build 26C62 \
  --out "$WORK/ipsw.url"

# Manifest + member map:
"$PYTHON" tools/ipsw_extract.py --url "$(cat "$WORK/ipsw.url")" \
  --extract BuildManifest.plist --out "$WORK/BuildManifest.plist"
"$PYTHON" tools/bnr/members.py "$WORK/BuildManifest.plist" > "$WORK/members.env"

# Fetch, decrypt, extract (resumable):
export PYTHON
tools/bnr/prepare.sh "$WORK"
```

For a local IPSW, write its path to `$WORK/ipsw.path` instead of
`ipsw.url`; see `tools/bnr/prepare.sh` for the `IPSW_URL`/`IPSW_FILE` inputs.

Outputs: `root.dmg`, `systemos.dmg`, `appos.dmg`, `dyld/`, `lss.dylib`,
`trustcache.done`, `isc.img` and `kernel.kc`.

## 4. Assemble the disk, kexts and ESP

```bash
OUT=build/bnr/combined.img \
SIZE=42949672960 \
QUIET_OOBE=1 \
MACHINE=qemu-virt \
tools/bnr/assemble.sh "$WORK"
```

`assemble.sh` builds `mkcombined`, writes the GPT disk, rebuilds the kexts
against `$WORK/kernel.kc` (using `build/cctools/...` or `LD=...`), builds
Gatehouse/Trestle for `MACHINE`, generates the ADT, stages the patched kernel
and trust cache, and creates `build/esp.img`. It also records the last machine
and output path in `build/bnr/` so the wizard's **Run** step can follow them.

Keep an existing Data volume:

```bash
OUT=build/bnr/combined.img DATA_SRC=/path/to/old-combined.img \
  MACHINE=qemu-virt tools/bnr/assemble.sh "$WORK"
```

Disk only, skip ESP/kexts:

```bash
OUT=build/bnr/combined.img BUILD_ESP=0 tools/bnr/assemble.sh "$WORK"
```

Custom Mach-O linker:

```bash
LD=/path/to/aarch64-apple-darwin-ld tools/bnr/assemble.sh "$WORK"
```

## 5. Boot under QEMU

```bash
ROOTIMG=build/bnr/combined.img \
ROOTFMT=raw \
CPUS=4 \
MEM=6G \
MACHINE=qemu-virt \
./boot_lantern.sh
```

Handy overrides:

| Variable | Default | Meaning |
|---|---|---|
| `ROOTIMG` | `/mnt/windows2/combined_lss2.img` | Root disk image |
| `ROOTFMT` | `raw` | `raw` or `qcow2` |
| `CPUS` | `4` in harness (wizard passes 6) | Guest vCPUs; 1–8 in QEMU, machine table ceiling 32 physical cores |
| `MEM` | `6G` | Guest RAM |
| `MACHINE` | `qemu-virt` | Machine description |
| `CONFIG` | `gatehouse/config.txt` | Per-boot config override |
| `SVC` | `1` | Boot the co-located service |
| `OCC` | `1` | Overcommit the service on XNU's core 0 |
| `SVCBOOTARGS` | *(empty)* | Extra service kernel args (`lantern_scale=fit`, `lantern_bg=...`, `service_counters=1`, ...) |
| `HOST` | `0` | `1` uses the legacy standalone `lantern-host` diagnostic path |
| `INPUT` | `usb` | `usb`, `tablet`, `mouse`, `keyboard`, `both`, `none` |
| `DISPLAY_MODE` | `sdl` | QEMU display backend (`sdl` or `none`) |
| `MODE` | `1280x720` | virtio-gpu/service scanout mode |
| `RAMFILE` | `/tmp/lantern.shm` | Guest RAM backing file; put on disk for large RAM |
| `TB_SIZE` | `2048` | TCG translation cache in MiB |
| `FW_CODE` | auto-detected | EDK2 AAVMF firmware path |

Logs go to `build/run/serial-<tag>.log` (and `serial-latest.log`), with QEMU
and Lantern logs beside them.

## 6. Run the build gates

```bash
ci/build.sh
ci/test.sh
make -C trestle test
make -C service test-scale
```

`ci/build.sh` builds Gatehouse, Trestle and reims-vgpu, runs the host parser
and scaling tests, and checks Python/shell syntax. `ci/test.sh` runs the service
works gate and shipping size gates.

## Relationship to buildnrun

If a manual step fails, compare it with the matching `bnr/*.bnr` plugin:

```bash
./buildnrun doc deps
./buildnrun doc prepare
./buildnrun doc build
./buildnrun doc run
```

Wizard logs live in `.bnr/logs/`.
