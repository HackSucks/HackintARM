# Manual Installation

`buildnrun` is the supported and recommended path; see the
[Installation Guide](installation-guide.md). This page documents the equivalent
commands for debugging, scripting or understanding exactly what the wizard
runs. It assumes you are in the repository root on a Linux host with the
toolchain from [Hardware Requirements](../getting-started/hardware-requirements.md)
installed.

!!! note "The commands are the same scripts"

    Each manual command below is the script the corresponding `buildnrun`
    stage invokes. The wizard adds dependency ordering, logging, a Python venv
    and option prompts; it does not do hidden extra steps.

## 1. Python IPSW dependencies

The IPSW tools need `cryptography` and `lzfse`. If your system Python already
has them you can use it directly; otherwise create a private venv:

```bash
python3 -m venv build/bnr/venv
build/bnr/venv/bin/pip install cryptography lzfse
export PYTHON="$PWD/build/bnr/venv/bin/python"
```

Check:

```bash
"$PYTHON" -c 'import cryptography, lzfse; print("ok")'
```

## 2. Service, cctools and GPU build inputs

```bash
tools/bnr/build-cctools.sh
service/fetch-deps.sh
service/fetch-lavapipe.sh
lantern/build-reims-aarch64.sh
make -C service kernel
make -C service
```

`tools/bnr/build-cctools.sh` needs `cmake` and the system `libuuid`/`libbsd`
development files (`uuid-dev`, `libbsd-dev` on Debian/Ubuntu); the service
header install needs `rsync`. This produces:

- `build/cctools/bin/aarch64-apple-darwin-ld` (built from source)
- `build/service/linux-6.18.67/` and `build/service/musl-aarch64/`
- `build/service/lavapipe-root/`
- `build/service/reims-aarch64/`
- `build/service/kernel/qemu-virt/Image`
- `build/service/out/qemu-virt/initramfs.cpio.gz` and `service.img`

`make -C service` defaults to `TARGET=qemu-virt` and `LAVAPIPE=1` (the bootable
shelf image). The shipping size gate uses `OUT=... LAVAPIPE=0` separately.

For a board with a real GPU, `machines/<target>/mesa.json` selects the ICD and
`service/build-mesa.sh <target>` builds/stages it (aarch64-musl Mesa) instead
of lavapipe:

```bash
make -C service TARGET=pi5 kernel
make -C service TARGET=pi5              # builds V3DV via service/build-mesa.sh
```

The Pi 5 build also needs `meson`, `ninja`, `bison`, `flex` and Python `mako`.
The board ESP/install flow is documented on the
[Pi 5 installation page](raspberry-pi-5.md).

## 3. Fetch and decrypt the IPSW

The prepare stage reads a `VirtualMac2,1` build manifest, range-fetches the
members it needs and decrypts the AEA root and SystemOS images.

```bash
WORK=build/bnr/ipsw
mkdir -p "$WORK"

# Pick the newest VirtualMac2,1 firmware, or pin a build:
"$PYTHON" tools/bnr/ipsw_resolve.py --device VirtualMac2,1 --build 26C62 \
  --out "$WORK/ipsw.url"

# Read the manifest and member map:
"$PYTHON" tools/ipsw_extract.py --url "$(cat "$WORK/ipsw.url")" \
  --extract BuildManifest.plist --out "$WORK/BuildManifest.plist"
"$PYTHON" tools/bnr/members.py "$WORK/BuildManifest.plist" > "$WORK/members.env"

# Fetch, decrypt and extract the members (resumable):
export PYTHON
tools/bnr/prepare.sh "$WORK"
```

Use `source=local` equivalents by writing the local path to
`$WORK/ipsw.path` instead of `ipsw.url`; see `tools/bnr/prepare.sh` for the
`IPSW_URL` / `IPSW_FILE` environment inputs.

The output directory contains `root.dmg`, `systemos.dmg`, `appos.dmg`, `dyld/`,
`lss.dylib`, `trustcache.done`, `isc.img` and `kernel.kc`.

## 4. Assemble the disk, kexts and ESP

```bash
OUT=build/bnr/combined.img \
SIZE=42949672960 \
QUIET_OOBE=1 \
MACHINE=qemu-virt \
tools/bnr/assemble.sh "$WORK"
```

`assemble.sh` will:

- build `tools/mkcombined/mkcombined` and run `mkimage.sh` to write the GPT
  disk with the System/Data/Preboot APFS container and iSC partition;
- rebuild every `kexts/*/build.sh` against `$WORK/kernel.kc` (uses
  `build/cctools/bin/aarch64-apple-darwin-ld` automatically, or `LD=...`);
- build Gatehouse and Trestle for `MACHINE`, generate the ADT, stage the
  patched kernel copy and trust cache, and create `build/esp.img`.

To preserve an existing Data volume:

```bash
OUT=build/bnr/combined.img \
DATA_SRC=/path/to/old-combined.img \
MACHINE=qemu-virt \
tools/bnr/assemble.sh "$WORK"
```

To build only the disk and skip the ESP/kexts:

```bash
OUT=build/bnr/combined.img BUILD_ESP=0 tools/bnr/assemble.sh "$WORK"
```

To use a non-default Mach-O linker:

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

Useful harness overrides:

| Variable | Default | Meaning |
|---|---|---|
| `ROOTIMG` | `/mnt/windows2/combined_lss2.img` | Root disk image |
| `ROOTFMT` | `raw` | `raw` or `qcow2` |
| `CPUS` | `4` in the harness (wizard passes 6) | Guest vCPUs, up to 8 |
| `MEM` | `6G` | Guest RAM |
| `MACHINE` | `qemu-virt` | Machine description |
| `CONFIG` | `gatehouse/config.txt` | Per-boot config.txt override |
| `SVC` | `1` | Boot the co-located service |
| `OCC` | `1` | Overcommit the service on XNU's core 0 |
| `HOST` | `0` | Set `1` to use the standalone `lantern-host` instead of the service |
| `INPUT` | `usb` | `usb`, `tablet`, `mouse`, `keyboard`, `both`, `none` |
| `DISPLAY_MODE` | `sdl` | QEMU display backend (`sdl` or `none`) |
| `MODE` | `1280x720` | virtio-gpu/service scanout mode (`WxH`) |
| `RAMFILE` | `/tmp/lantern.shm` | Backing file for guest RAM; point at disk for large RAM |
| `TB_SIZE` | `2048` | TCG translation cache in MiB |
| `FW_CODE` | auto-detected | EDK2 AAVMF firmware path |

Logs go to `build/run/serial-<tag>.log` (and `serial-latest.log`), with QEMU
and Lantern logs beside them.

## 6. Verify the build gates

The project's CI checks can be run locally:

```bash
ci/build.sh
ci/test.sh
make -C trestle test
```

`ci/build.sh` compiles Gatehouse, Trestle, the service, reims-vgpu and checks
Python/shell syntax. `ci/test.sh` runs Trestle unit tests, the service works
gate and the shipping size gates.

## Relationship to `buildnrun`

If a manual step fails, compare it with the matching `bnr/*.bnr` plugin and
`./buildnrun run <plugin>` output. The wizard's logs are stored under
`.bnr/logs/`; the plugin scripts are plain shell and can be inspected with:

```bash
./buildnrun doc deps
./buildnrun doc prepare
./buildnrun doc build
./buildnrun doc run
```
