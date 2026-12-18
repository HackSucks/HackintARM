# Trestle

Trestle is the HackintARM **platform layer**. Gatehouse boots; Trestle provides
the machine.

macOS on Apple Silicon is not a general-purpose kernel: it expects the Apple
virtual platform (AVP) around it — a device tree describing AVP devices, the
services those devices expose, and a handful of named nodes the kernel looks up
by path early in bring-up. On real Apple hardware that platform is the SoC and
the firmware. On anything else it has to be synthesised. That is Trestle.

Trestle is:

* **Machine-portable.** Device models never touch a fixed physical address;
  the machine description is passed in (`trestle_machine`).
* **Freestanding.** No C library, no allocator assumptions, builds as a
  static library to link into a bare-metal image.
* **Device-oriented.** The unit of work is a *device model* implementing a
  small, uniform contract (`trestle_device`), whether it is emulated in
  software, paravirtualised, or forwarded to host hardware.

## Status

| Piece | State |
|-------|-------|
| Device-model framework (`trestle_device`, `trestle_platform`) | done |
| NVRAM device model (the `/chosen` store contract) | done, host-tested |
| Device tree builder (`adt.c`) | done, host-tested |
| The platform's own nodes (`platform_nodes.c`) | done, host-tested |
| Early platform devices (RTC, power manager, panic log, CTRR) | done, host-tested |
| Machine descriptions (QEMU virt, the AVP, Pi 5, RK3588) | done — generated from `machines/*/machine.toml` |
| GICv2 and GICv3 controllers | done — `[gic] version` selects the compatible strings and the second `reg` region |
| Heterogeneous CPU topology | done — `[[cpu-cluster]]` supplies the MPIDR affinities and Apple topology properties |
| EL2 trap layer (MMIO routing to device models) | done in Gatehouse (`src/el2.S`, `lib.c`, `stage2.c`, `lantern.c`); Trestle's default boot path uses that implementation |
| Bring-up tree parity with `gatehouse/dt/build_adt.py` | done — `make adt-diff` reports 45 nodes in agreement |
| Trestle on the boot path | done, opt-in — Gatehouse builds the tree with `trestle_main` under `make TRESTLE_TREE=1` (linking `libtrestle-coff.a`); the default build still reads the ESP's `gatehouse.adt` |

## Build

```sh
make            # libtrestle.a (aarch64-none-elf)
make test       # host-side model tests
make adt-diff   # cross-check the bring-up tree against dt/build_adt.py's
```

The same sources also build for the UEFI boot image. Gatehouse is a
`aarch64-unknown-windows` PE/COFF application, not an ELF one, so Trestle is
compiled with that target and linked in as a static library; the only thing
that needed changing for it is that `u64`/`s64`/`usize` are fixed-width rather
than `long`, which LLP64 and LP64 disagree about.

```sh
make coff       # libtrestle-coff.a, the static library Gatehouse links
```

`make test` builds both machine descriptions' trees and checks the properties
the boot path depends on. `make adt-diff` writes the bring-up tree out and has
`../tools/adt_diff.py` compare it, node for node and property for property,
with the one `gatehouse/dt/build_adt.py` generates for the same machine
(`--cpus 6 --gsrp syscfg`). The two have to agree, or the port would
boot differently depending on which one produced the tree:

```sh
make adt-diff
./tests/adt_test /tmp/trestle.adt
../tools/adt_diff.py ../build/gatehouse.adt /tmp/trestle.adt
```

## The NVRAM device

The first device is the smallest one on the boot critical path. XNU reaches
non-volatile storage through `IONVRAM`, which takes its store from the device
tree: `/chosen`'s `nvram-bank-size` is the image size and `nvram-proxy-data` is
the image itself (`iokit/Kernel/IONVRAM.cpp`). The factory accepts it only when
it is a V3 image — the CHRP branch builds a handler that faults on first use.
The device model in `src/nvram.c` owns that image, builds a well-formed,
factory-empty one, and publishes it. See `docs/design.md`.

## Layout

```
include/trestle.h        core types, device contract, machine description
include/adt.h            the device tree builder
include/machines.h       the machine descriptions
include/nvram.h          NVRAM store
include/rtc.h            PL031 and the AVP RTC
include/pmgr.h           the power manager and the PSCI conduit
include/panic.h          the panic log (/pram) and pvpanic
include/aprr.h           CTRR and the sealed registers
src/boot.c               the platform's device list, assembled
src/platform.c           the device registry and window lookup
src/adt.c                building and serialising the tree
src/platform_nodes.c     the platform's own nodes (identity, /chosen, ...)
src/machines.c           where each machine's hardware is
src/main.c               entry point
tests/                   host-side model tests
docs/design.md           architecture
```

## Licence

GPL-2.0-or-later, like the rest of HackintARM. See `../LICENSING.md`.
