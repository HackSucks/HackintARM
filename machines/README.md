# Machine descriptions

A machine is one directory, `machines/<id>/`.  `machine.toml` says where that
machine's hardware is and what it calls itself; the rest of the directory is
the co-located service's configuration for that machine (kernel fragment, Mesa
ICD, size budget).  Adding a machine should mean writing data files, not code.

```
machines/<id>/
  machine.toml        the hardware map and identity (this document)
  kernel.fragment     the service's Linux config   (if it runs the service)
  mesa.json           the one Vulkan ICD           (if it runs the service)
  budget.json         the service's size gates     (if it runs the service)
```

Everything that consumes `machine.toml` is machine-independent:

```
machines/<id>/machine.toml
        │
        ├── gatehouse/dt/build_adt.py     the ADT Gatehouse hands XNU
        │       └── --machine <id>
        │
        ├── machines/gen_trestle.py       generated C for Trestle
        │       └── trestle/build/machines_gen.inc
        │               └── trestle/src/machines.c
        │
        └── machines/gen_gh.py            Gatehouse's front-end constants
                └── gatehouse/build/gh_machine.h
```

Both ADT builders read the same file, so the two trees cannot drift (the
`trestle/Makefile`'s `adt-diff` target checks that they agree, node for node and
property for property).  `build_adt.py` builds the bring-up (QEMU-family) tree;
the AVP description exists for Trestle, which emulates the devices behind its
windows.

## One build is one machine

Gatehouse and Trestle are built for **one** machine at a time: the boot path
must be exactly that board's map, not a table of every machine.  The build sets
`MACHINE=<id>` (default `qemu-virt`):

```sh
make -C gatehouse MACHINE=pi5
make -C trestle   MACHINE=pi5
```

`gen_trestle.py --machine <id>` emits only that description plus
`trestle_machine_selected()`, which the boot calls; `gen_gh.py` emits only that
machine's console, GIC, DRAM, timer and paravirtual windows.  A machine the
loader cannot yet back (one without the windows Gatehouse needs) fails at
generation time, naming the missing window.  The model tests use
`gen_trestle.py --all` to build and compare every description.

## The file

`machine.toml` has scalars, the identity, the CPU/interrupt-controller geometry,
and device windows.  Addresses are **absolute physical addresses** (what a
board's manual gives you); each consumer subtracts the SoC base where its format
wants a relative one.

```toml
id = "qemu-virt"          # also the directory name
kind = "qemu"             # qemu, avp, or board (a hint for host tooling)
description = "..."

[identity]                # the strings iBoot would fill in on real hardware
model = "VirtualMac2,1"
target_type = "VMA2MACOS"
# ... see machines/qemu-virt/machine.toml for the full set

[soc]
base = 0x08000000         # gPESoCBasePhys: every device "reg" is relative to it
size = 0x38000000         # the /arm-io window, up to the start of RAM
timebase_hz = 62500000    # CNTFRQ: the kernel's whole time base

[ram]
base = 0x40000000         # a template; the boot's firmware map overrides it
size = 0x180000000

# The interrupt controller.  version = 3 (the default) is GICv3: a
# redistributor frame per CPU.  version = 2 is GICv2: no redistributor, a banked
# CPU interface instead.  XNU ships both drivers (AppleARMGICv3/v2); the tree
# publishes the matching compatible strings and the second "reg" region.
[gic]
version = 3
dist = 0x08000000
dist_size = 0x10000
redist = 0x080A0000        # GICv3 only
redist_frame = 0x20000     # one 128 KiB frame per CPU (GICv3 only)
# cpu = 0x...              # GICv2 only: the banked CPU interface
# cpu_size = 0x2000
cpus = 6

# A heterogeneous SoC lists its clusters.  Each CPU node then gets its MPIDR
# affinity level 1 (aff1 = the cluster), its linear cpu-id, and the Apple
# topology properties XNU's ml_parse_cpu_topology() reads.  A homogeneous
# machine omits this table and gets one implicit linear cluster, which is
# exactly what the reference platform describes.
# [[cpu-cluster]]
# name = "efficiency"
# count = 4
# aff1 = 0                 # MPIDR_EL1 affinity level 1
# type = "E"              # "cluster-type" (optional)
# frequency_hz = 1800000000
# die = 0                  # "die-cluster-id" (optional, default 0)
# l2_cache_size = 0x100000 # "l2-cache-size" (optional)
# compatible = "ARM,v8"    # optional, default ARM,v8

[panic]                   # iBoot's panic region; boot layout may override
base = 0x86804000
size = 0x80000
kernel_img_base = 0x81004000

[pcie]
fold_intx_lines = 4       # 0 = every slot has its own INTx line
passthrough = false       # QEMU bring-up uses true; boards use false

[nvram]
size = 8192

# Optional boot-time audio controller for Gatehouse's startup sound.  Leave
# out for PCI-HDA-only machines.  `dw-i2s` and `dw-tdm` drive a DesignWare I2S
# block in PIO mode; `slots`/`slot_width`/`frame_offset` select TDM framing.
# Stereo TDM uses slots 0 and 1 of `slots`; `frame_offset` is the DSP_A/B
# frame offset (0 = DSP_B, 1 = DSP_A).  `slot_width` is 16, 24 or 32 bits.
# [audio]
# kind = "dw-i2s"       # none | hda | dw-i2s | dw-tdm
# base = 0x...          # controller MMIO window
# size = 0x1000
# slots = 2
# slot_width = 16
# frame_offset = 0
# fifo_th = 8
# clock_hz = 0

[[window]]                # one per device; the names are the contract
name = "uart0"
phys = 0x09000000
size = 0x1000
irq = 0                   # raw interrupt id (a GIC id, not an SPI number)

[[window]]
name = "pcie-mmio"        # a bus window: pci is the PCI-side address
phys = 0x10000000
size = 0x2eff0000
pci = 0x10000000
```

The `--check` mode of each generator fails if the committed output would
change; the loader (`machines/machine.py`) validates sizes, overlaps, that every
non-bus window and GIC region is inside the SoC window, and that cluster ids are
unique.

## Adding a machine

1. Copy the closest `machines/<id>/machine.toml` and change the hardware.
2. If it runs the co-located service, add `kernel.fragment`, `mesa.json` and
   `budget.json` beside it in the same directory.
3. Provide a boot/flash path for it (`boot_lantern.sh` is QEMU; Pi 4/5 use the
   `combined.img` + `esp.img` image flow and `tools/bnr/pi5-install.sh`, while
   a board-specific service DTB/display path is still a seam).
4. `make -C trestle adt-diff` and `ci/build.sh` prove the two trees still agree
   and every description loads.

`machines/pi5` (BCM2712) and `machines/pi4` (BCM2711) are the Raspberry Pi
bring-up boards: board detection, runtime CPU topology/ADT rewriting, SD/NVMe
and RP1/VL805 USB HID/mass-storage backends, the V3DV service build and the
image/install flow are written and simulator-tested, but the first hardware
boot is still to be done. Pi 4 also exercises the Cortex-A72 compatibility
paths (LSE emulation and 4K shadow tables). `machines/rk3588` is the planned
heterogeneous board (4x Cortex-A55 + 4x Cortex-A76). These descriptions
exercise schema pieces the QEMU bring-up does not (Pi 4/5 are GICv2); addresses
marked "VERIFY" in the board files are checked against the board on the bench.

## The virtual root complex on a board

Trestle's virtual PCIe root complex is always linked. The machine file's
`pcie`, `pcie-mmio`, optional `pcie-mmio64` and `gic-msi-frame` windows tell it
where the guest's ECAM and BAR apertures are. The physical host bridge is
hidden from macOS; a board registers its real storage or other boot-critical
hardware as a Trestle backend (see [`docs/backends.md`](../docs/backends.md)).

`[pcie] passthrough = true` is only for the QEMU bring-up: it forwards config
accesses for unowned slots to QEMU's GPEX at the same address so QEMU's own
devices stay reachable. Board descriptions must leave it `false`.

## What is still machine-specific code (the road to bare metal)

The machine file covers both device trees, the loader's front-end constants and
the root complex windows. The remaining coupling, in the order a board port
retires it:

| Where | What | Next step |
|---|---|---|
| `trestle/src/boot.c`, `trestle/src/platform_nodes.c` | the registered device-model list; nodes are already conditional on the machine's windows | a board supplies only the models it has; a board with no PCIe omits the window |
| `gatehouse/src/main.c` | the EDK2 VirtioGpuDxe GOP shim | keep it behind a firmware/board `kind`; a native loader or a board UEFI needs its own framebuffer discovery |
| `boot_lantern.sh`, `qemu/run.sh`, `dt/build_service_dtb.py` | the QEMU boot/flash flow and the service DTB derived from QEMU's dumped tree | Pi 4/5 have the image/install flow (`tools/bnr/pi5-install.sh`); a real board FDT source for the service DTB and hardware validation remain |
| `gatehouse/src/pci.c` | the built-in QEMU RAM test disk | a board registers its real `trestle_block_ops` backend instead; no trap code changes |

GICv2 and GICv3 are both supported by Gatehouse/Trestle and the VMApple XNU
path. None of these are needed to add a *machine description*: the description
is already the input both tree builders use.