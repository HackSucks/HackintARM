# Machines & Boards

HackintARM describes each target in data, not per-board code. A machine is a
directory under `machines/<id>/`:

```text
machines/<id>/
  machine.toml        hardware map and identity
  kernel.fragment     service Linux config (if it runs the service)
  mesa.json           the one Vulkan ICD (if it runs the service)
  budget.json         service size gates (if it runs the service)
```

## What's in the tree

| ID | Kind | Status | Why it exists |
|---|---|---|---|
| `qemu-virt` | QEMU | <span class="status-ok">Supported</span> | QEMU `virt` + GICv3 under EDK2 AAVMF. The working reference target. |
| `qemu-virt-gicv2` | QEMU | <span class="status-partial">Developer target</span> | QEMU `virt` + GICv2/GICv2m; proves the GICv2 path for Pi 4/5. Not in wizard choices. |
| `avp` | Reference | <span class="status-partial">Design reference</span> | Apple virtual platform windows Trestle emulates. |
| `pi5` | Board | <span class="status-partial">Bring-up (untested)</span> | Pi 5 (BCM2712): board detection, runtime CPU/ADT rewriting, SD/NVMe, RP1 USB HID + mass storage, V3DV/simpledrm service build, generated service DTB, single-USB image/install flow. Simulator-tested. |
| `pi4` | Board | <span class="status-partial">Bring-up (untested)</span> | Pi 4 (BCM2711): Cortex-A72 LSE emulation + 4K shadow tables, board detection, runtime CPU/ADT rewriting, EMMC2 microSD, CM4 NVMe, VL805 USB HID + mass storage, V3DV service build, image/install flow. Simulator-tested. |
| `rk3588` | Board | <span class="status-planned">Planned</span> | RK3588: 4×A55 + 4×A76, GIC-600/GICv3. |

Only `qemu-virt` boots the full desktop today. Pi 4 and Pi 5 are the boards
with bring-up front-ends, storage/USB backends, runtime CPU/ADT rewriting, V3DV
service builds and an install flow (`tools/bnr/pi5-install.sh` + the
[Pi 4 page](../installation/raspberry-pi-4.md) and
[Pi 5 page](../installation/raspberry-pi-5.md)). They still need their first
hardware boot. RK3588 is still just a description.

## Picking a machine

Gatehouse and Trestle build for **one** machine at a time. The wizard defaults
to `qemu-virt`; pass it explicitly if you like:

```bash
./buildnrun -s build.machine=qemu-virt
```

The wizard's **Run** stage defaults to `run.machine=auto`, so it follows
whatever machine the last **Build** used. By hand:

```bash
make -C gatehouse MACHINE=qemu-virt
make -C trestle   MACHINE=qemu-virt
```

!!! warning "Pi 4 and Pi 5 are ready to test, not proven"

    `machines/pi4` and `machines/pi5` compile into Gatehouse, their
    SD/NVMe/USB backends pass simulator tests in CI, and the build produces
    install images (Pi 5: one GPT `combined.img` with the ESP embedded, plus
    raw `esp.img`; Pi 4: `combined.img` + `esp.img`). None of it has booted on
    a physical Pi 4 or Pi 5 yet. `rk3588` is only a description.

## What's in `machine.toml`

The same file feeds both device-tree builders:

- `gatehouse/dt/build_adt.py` builds the ADT Gatehouse hands XNU;
- `machines/gen_trestle.py` generates Trestle's machine description;
- `machines/gen_gh.py` generates Gatehouse's front-end constants.

Key sections:

| Section | Contents |
|---|---|
| `id`, `kind`, `description` | Identity and tooling hint (`qemu`, `avp`, `board`) |
| `[identity]` | VMApple model, target type, serials, boot UUID, boot args |
| `[soc]` | SoC window base/size and timebase frequency |
| `[ram]` | DRAM template (firmware map overrides it) |
| `[gic]` | `version = 2` or `3`, distributor/redistributor/CPU interface addresses, CPU count |
| `[[cpu-cluster]]` | Optional heterogeneous clusters (e.g. RK3588 A55/A76) |
| `[panic]` | Panic region and kernel image base template |
| `[pcie]` | INTx folding and QEMU passthrough flag |
| `[nvram]` | NVRAM size |
| `[[window]]` | Per-device physical window: name, address, size, IRQ, optional PCI address |
| `[boot]` | QEMU `-M`/`-cpu` and service earlycon (QEMU machines only) |

Window names are a contract between Trestle models and the ADT builder —
`uart0`, `pl031-rtc`, `pcie`, `pcie-mmio`, `aes0`, `aes1`, `gfx`,
`iosurface-mapper`.

## Adding a board

1. Copy the closest `machines/<id>/machine.toml` and update the SoC facts.
2. If the board runs the co-located service, add `kernel.fragment`,
   `mesa.json` and `budget.json` beside it.
3. Add a boot/flash front-end (QEMU uses `boot_lantern.sh`; a board needs its
   own launcher).
4. Validate:

   ```bash
   make -C trestle adt-diff
   ci/build.sh
   ```

## What's still missing per board

| Area | Missing |
|---|---|
| Boot front-end | Pi 4/5 image/install flow exists (Pi 5 single-USB with eotics UEFI/DTBs and generated board service DTB); hardware validation remains |
| Physical storage | `trestle_block_ops` over NVMe/SATA/USB/SD (Pi 4/5 SD/NVMe/USB mass storage code exists) |
| Physical GPU | Pi 4/5 V3DV build exists; physical DRM/KMS display and Pi 5 service DTB (simpledrm/V3D) need validation |
| Physical input | xHCI/USB HID and/or native PS/2 / I2C drivers (Pi 4/5 USB HID exists; USB 2 hubs supported) |
| Board services | Pi 5 board service DTB generation exists; Pi 4 service DTB and hardware validation remain |

See [Hardware Requirements](../getting-started/hardware-requirements.md) and
the repo's `docs/baremetal.md` / `docs/backends.md` for the porting contracts.

## QEMU passthrough note

QEMU machine descriptions set `[pcie] passthrough = true` so config accesses
for slots the virtual root complex doesn't own are forwarded to QEMU's GPEX. A
real board must leave passthrough **false** and expose hardware through Trestle
functions and backends.
