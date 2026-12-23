# Machines & Boards

HackintARM describes each target machine in data, not in per-board code. A
machine directory lives under `machines/<id>/`.

```text
machines/<id>/
  machine.toml        hardware map and identity
  kernel.fragment     service Linux config (if the machine runs the service)
  mesa.json           the one Vulkan ICD (if it runs the service)
  budget.json         service size gates (if it runs the service)
```

## Current machines

| ID | Kind | Status | Purpose |
|---|---|---|---|
| `qemu-virt` | QEMU | <span class="status-ok">Supported</span> | QEMU `virt` with GICv3 under EDK2 AAVMF. The working reference target. |
| `qemu-virt-gicv2` | QEMU | <span class="status-partial">Developer target</span> | QEMU `virt` with GICv2 + GICv2m; proves the GICv2 path for Pi 5. Not in the buildnrun machine choices. |
| `avp` | Reference | <span class="status-partial">Design reference</span> | The Apple virtual platform device-tree windows that Trestle emulates. |
| `pi5` | Board | <span class="status-partial">Bring-up (untested on hardware)</span> | Raspberry Pi 5 (BCM2712), 4× Cortex-A76, GIC-400/GICv2; board detection, runtime CPU topology/ADT rewriting, SD/NVMe and RP1 USB HID/mass-storage backends, V3DV service build and the Pi 5 image/install flow exist and are simulator-tested. |
| `rk3588` | Board | <span class="status-planned">Planned</span> | Rockchip RK3588, 4× Cortex-A55 + 4× Cortex-A76, GIC-600/GICv3. |

Only `qemu-virt` boots the full macOS desktop today. Pi 5 is the first board
with a bring-up front-end, physical storage/USB backends, runtime CPU/ADT
rewriting, a V3DV service build and a bare-metal image/install flow
(`tools/bnr/pi5-install.sh` and the [Pi 5 installation page](../installation/raspberry-pi-5.md)).
It still needs its first hardware boot. RK3588 remains a planned description.

## Selecting a machine

Gatehouse and Trestle are built for **one** machine at a time. The QEMU wizard
defaults to `qemu-virt`; you can pass it explicitly:

```bash
./buildnrun -s build.machine=qemu-virt
```

`buildnrun` sets `MACHINE=<id>` for Gatehouse/Trestle and builds the
machine's ADT and service config. To build by hand:

```bash
make -C gatehouse MACHINE=qemu-virt
make -C trestle   MACHINE=qemu-virt
```

!!! warning "Pi 5 is ready to test on hardware, not yet proven"

    `machines/pi5` compiles into Gatehouse for that board, its SD, NVMe and
    RP1 USB HID/mass-storage backends pass simulator tests in CI, and the
    build produces separate `combined.img`/`esp.img` install images. None of it
    has booted on a Pi 5 yet; the board launcher prepares and writes the images
    but cannot validate hardware. `rk3588` is still only a machine description.
    Do not expect a ready-made installation on either board yet.

## What is in `machine.toml`

The file is shared by both device-tree builders:

- `gatehouse/dt/build_adt.py` builds the ADT Gatehouse hands XNU;
- `machines/gen_trestle.py` generates Trestle's machine description;
- `machines/gen_gh.py` generates Gatehouse's front-end constants.

Key sections:

| Section | Contents |
|---|---|
| `id`, `kind`, `description` | Identity and tooling hint (`qemu`, `avp`, `board`) |
| `[identity]` | VMApple model, target type, serials, boot UUID, boot args |
| `[soc]` | SoC window base/size and timebase frequency |
| `[ram]` | DRAM template (the boot firmware map overrides it) |
| `[gic]` | `version = 2` or `3`, distributor/redistributor/CPU interface addresses, CPU count |
| `[[cpu-cluster]]` | Optional heterogeneous clusters (e.g. RK3588 A55/A76 topology) |
| `[panic]` | Panic region and kernel image base template |
| `[pcie]` | INTx folding and QEMU passthrough flag |
| `[nvram]` | NVRAM size |
| `[[window]]` | Per-device physical window: name, address, size, IRQ, optional PCI address |
| `[boot]` | QEMU `-M`/`-cpu` and service earlycon (QEMU machines only) |

The window names are a contract between Trestle device models and the ADT
builder — for example `uart0`, `pl031-rtc`, `pcie`, `pcie-mmio`, `aes0`,
`aes1`, `gfx`, `iosurface-mapper`.

## Adding a board description

1. Copy the closest `machines/<id>/machine.toml` and update the SoC facts.
2. If the board runs the co-located service, add `kernel.fragment`,
   `mesa.json` and `budget.json` beside it.
3. Add a boot/flash front-end for the board (for QEMU this is
   `boot_lantern.sh`; a board needs its own launcher).
4. Validate with:

   ```bash
   make -C trestle adt-diff
   ci/build.sh
   ```

## What still needs machine-specific work

The machine description covers the device trees, loader constants and root
complex windows. Taking a board to a booting machine still requires:

| Area | What is missing |
|---|---|
| Boot front-end | Board image/install flow exists for Pi 5 (`tools/bnr/pi5-install.sh`); a board service DTB source and hardware validation remain |
| Physical storage | A `trestle_block_ops` backend over NVMe/SATA/USB/SD (Pi 5: SD/NVMe/USB mass-storage bring-up code exists) |
| Physical GPU | Pi 5 V3DV service build exists; physical DRM/KMS display and board service DTB remain to be validated |
| Physical input | xHCI/USB HID and/or native PS/2 / I2C drivers (Pi 5: RP1 USB HID bring-up code exists) |
| Physical board services | Board-specific service device tree and memory window setup |

See the [Hardware Requirements](../getting-started/hardware-requirements.md)
and the repository's `docs/baremetal.md` and `docs/backends.md` for the full
porting contracts.

## QEMU passthrough note

QEMU machine descriptions set `[pcie] passthrough = true` so config accesses
for slots the virtual root complex does not own are forwarded to QEMU's GPEX.
A real board must leave passthrough **false** and expose its hardware through
Trestle functions and backends.
