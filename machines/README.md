# Machine descriptions

A machine is one directory, `machines/<id>/`, whose `machine.toml` says where
that machine's hardware is and what it calls itself.  Adding a machine should
mean writing that file (and, for the co-located service, the small
`targets/<id>/` config), not writing new code.  Everything that consumes the
description is machine-independent:

```
machines/<id>/machine.toml
        │
        ├── gatehouse/dt/build_adt.py     the ADT Gatehouse hands XNU today
        │       └── --machine <id>        (byte-for-byte the same tree as before)
        │
        └── machines/gen_trestle.py       generated C for Trestle
                └── trestle/build/machines_gen.inc
                        └── trestle/src/machines.c
```

Both consumers read the same file, so the two device trees can no longer drift
(the `trestle/Makefile`'s `adt-diff` target checks that they agree, node for
node and property for property).

`build_adt.py` builds the bring-up (QEMU-family) tree and needs the windows
that tree publishes; the AVP description exists for Trestle, which emulates the
devices behind those windows.

## The file

`machine.toml` has three kinds of thing: scalars, the identity, and device
windows.  Addresses are **absolute physical addresses** (what a board's manual
gives you); each consumer subtracts the SoC base where its format wants a
relative one.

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
timebase_hz = 1000000000  # CNTFRQ: the kernel's whole time base

[ram]
base = 0x40000000         # a template; the boot's firmware map overrides it
size = 0x180000000

[gic]                     # GICv3 distributor and redistributor frames
dist = 0x08000000
dist_size = 0x10000
redist = 0x080A0000
redist_frame = 0x20000     # one 128 KiB frame per CPU
cpus = 6

[panic]                   # iBoot's panic region; boot layout may override
base = 0x86804000
size = 0x80000
kernel_img_base = 0x81004000

[pcie]
fold_intx_lines = 4       # 0 = every slot has its own INTx line

[nvram]
size = 8192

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

The `--check` mode of the generator fails if the committed description does not
regenerate; the loader (`machines/machine.py`) validates sizes, overlaps and
that every non-bus window is inside the SoC window.

## Adding a machine

1. Copy the closest `machines/<id>/machine.toml` and change the hardware.
2. If it runs the co-located service, add `targets/<id>/` (kernel fragment,
   `mesa.json`, `budget.json`); the two share the id.
3. Provide a boot/flash path for it (today `boot_lantern.sh` is QEMU; a board's
   is the next piece of the port, see below).
4. `make -C trestle adt-diff` and `ci/build.sh` prove the two trees still agree
   and every description loads.

## What is still machine-specific code (the road to bare metal)

The machine file covers the ADT and Trestle.  The remaining QEMU coupling, in
the order it has to be retired for a board:

| Where | What | Next step |
|---|---|---|
| `gatehouse/include/gh.h`, `src/uart.c`, `src/stage2.c`, `src/svgic.c`, `src/pvirq.c`, `src/sched.c`, `src/lib.c` | compile-time addresses (GIC bases, PL011, AES, Lantern windows, RAM bounds) | have Gatehouse select a `trestle_machine` at boot and read these from it (`lantern.c` already does this for the Lantern windows) |
| `trestle/src/boot.c`, `trestle/src/platform_nodes.c` | the device list and the irq-controller/MSI-frame *kind* | put the device set and the irqchip kind on `trestle_machine`; add an AIC-over-GIC shim for XNU on non-Apple hardware |
| `gatehouse/src/main.c` | the EDK2 VirtioGpuDxe GOP shim | keep it behind a firmware/board `kind`; a native loader or a board UEFI needs its own framebuffer discovery |
| `boot_lantern.sh`, `qemu/run.sh`, `dt/build_service_dtb.py` | the QEMU boot/flash flow and the service DTB derived from QEMU's dumped tree | a per-machine `boot` script and a real board FDT source for the service |
| `targets/<id>` | separate from `machines/<id>` today | fold the service target into the machine directory |

None of those are needed to add a *machine description*: the description is
already the input both tree builders use.