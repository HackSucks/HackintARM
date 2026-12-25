# Adding devices and backends

This is the developer guide for making a new device visible to macOS under
HackintARM. It covers the two places a device can live:

- a **Trestle virtio class** — the protocol macOS already has a driver for; or
- a **physical backend** — the code that makes real hardware serve that class.

It also covers the small amount of PCI/machine wiring involved. The short rule:
**do not add another trap layer.** Gatehouse routes ECAM and BAR accesses once;
everything below that is a Trestle class or a backend.

For macOS-side drivers that are not virtio devices, see
[`kexts.md`](kexts.md). For the board hardware map, see
[`../machines/README.md`](../machines/README.md).

## 1. Where the device sits

```
macOS / XNU
  AppleVirtIOBlockStorageDevice, AppleVirtIONetwork, AppleVirtIOInput*, ...
        │  standard virtio-pci
  Trestle virtio transport                     trestle/src/virtio.c
        │  trestle_virtio_ops / trestle_block_ops
  Trestle device class                         trestle/src/virtio_blk.c, ...
        │  board-specific read/write/control
  Physical backend                             NVMe, SATA, USB, SD, NIC, ...
        │
  Real hardware
```

The layers above the backend are machine-independent:

| Layer | File | Responsibility |
|---|---|---|
| PCI root complex | `trestle/src/pci.c` | ECAM, config space, BAR sizing/assignment, MSI-X, INTx |
| virtio transport | `trestle/src/virtio.c` | capabilities, feature negotiation, queues, descriptors, used ring, ISR |
| device class | `trestle/src/virtio_*.c` | the virtio device protocol |
| backend | board code | real hardware access |
| EL2 bridge | `gatehouse/src/pci.c` | stage-2 holes, trap routing, GIC MSI/INTx |

`trestle/include/virtio.h` is the class interface. `trestle/include/virtio_blk.h`
is the storage backend interface and the best example to copy.

## 2. Add a physical storage backend

This is the common case for a board: the SoC has an NVMe, SATA, USB or SD
controller, and macOS should see the familiar `AppleVirtIOBlockStorageDevice`.

### 2.1 The contract

A block backend implements `trestle_block_ops`:

```c
typedef struct {
    u64 num_blocks;             /* in 512-byte units */
    int (*read)(void *ctx, u64 lba, void *buf, u32 blocks);
    int (*write)(void *ctx, u64 lba, const void *buf, u32 blocks);
    int (*flush)(void *ctx);
} trestle_block_ops;
```

Rules:

- `num_blocks` is the size in **512-byte sectors**, even if the hardware uses
  4K sectors. Translate in the backend.
- `read` fills `buf` with `blocks * 512` bytes; `write` consumes the same.
  Return `0` on success, non-zero on failure.
- `flush` may be `NULL`; virtio then does not advertise `VIRTIO_BLK_F_FLUSH`.
- The callbacks are **synchronous** and run in the EL2 trap path while the
  virtual root complex lock is held. Do not sleep, block on a thread, or call
  into the guest. Poll the controller's completion register if it is not
  interrupt-driven yet.
- `ctx` is the pointer passed to `trestle_virtio_blk_init()`; it must stay alive
  for the lifetime of the device. Use static storage or board-owned memory, not
  a stack object.
- The class already does range checking and bounces in 4 KiB pieces. The
  backend receives a normal EL2 buffer, not a guest virtual address. If it
  programs a DMA engine, clean/invalidate the buffer around the transfer and
  use its physical address (Trestle runs with the EL2 MMU off on the boot path).
- Do not print from the hot path unless it is a bounded bring-up diagnostic;
  this is the guest's disk I/O.

### 2.2 A skeleton

```c
#include "virtio_blk.h"

typedef struct {
    volatile u8 *regs;
    u64 sectors;
} board_nvme;

static int board_nvme_read(void *ctx, u64 lba, void *buf, u32 blocks)
{
    board_nvme *nvme = (board_nvme *)ctx;

    /* Poll the controller until this command completes. */
    return board_nvme_command(nvme, NVME_READ, lba, buf, blocks);
}

static int board_nvme_write(void *ctx, u64 lba, const void *buf, u32 blocks)
{
    board_nvme *nvme = (board_nvme *)ctx;

    return board_nvme_command(nvme, NVME_WRITE, lba, buf, blocks);
}

static int board_nvme_flush(void *ctx)
{
    board_nvme *nvme = (board_nvme *)ctx;

    return board_nvme_command(nvme, NVME_FLUSH, 0, 0, 0);
}

static board_nvme g_nvme;
static trestle_block_ops g_nvme_ops;
static trestle_virtio_blk g_root_blk;
```

Initialise the controller first (in Gatehouse, before the root complex is
published), then register the virtual function:

```c
g_nvme_ops.num_blocks = g_nvme.sectors;
g_nvme_ops.read = board_nvme_read;
g_nvme_ops.write = board_nvme_write;
g_nvme_ops.flush = board_nvme_flush;

if (trestle_virtio_blk_init(&g_root_blk, "virtio-blk-root",
                            &g_nvme_ops, &g_nvme) != TRESTLE_OK)
    return;
if (trestle_virtio_blk_add(&g_root_blk, &g_rc.host, slot) != TRESTLE_OK)
    return;
```

The current registration point is `gh_pci_init()` in `gatehouse/src/pci.c`.
The QEMU bring-up RAM disk is registered there only when
`pci.passthrough` is true; a board should register its own backend
unconditionally (or under its own machine/board condition) and leave
passthrough off. There is no need to touch `gatehouse/src/stage2.c` or
`gatehouse/src/lib.c`: assigning the virtual BAR calls the host `bar_map`
callback, which unmaps the range from stage 2.

Choose a free bus-0 slot. Slot 0 function 0 is the virtual host bridge; QEMU's
bring-up uses slots 1–4 and the test endpoint uses 16. A board can use any slot
that does not collide with another Trestle function.

### 2.3 Backends for other device classes

The same split applies to a NIC, entropy source or input device:

- the **class** owns virtio semantics (queues, feature bits, config space,
  descriptor layout, status);
- the **backend** owns registers, DMA, clocks, resets and firmware.

A backend should not know about PCI config space, MSI-X tables or BAR probing.
Those belong to `trestle/src/pci.c` and `trestle/src/virtio.c`.

## 3. Add a new virtio class

Use this when the device is not storage, or when a new virtio device type has a
macOS front end. The macOS kernel collection already contains front ends for
block, net, input, entropy, sound, FS/9P, balloon, console and socket. Check the
kernel collection before writing a class; if there is no Apple front end, a
native kext is usually the better answer.

### 3.1 The interface

A class implements `trestle_virtio_ops`:

```c
typedef struct {
    u32 (*handle)(void *ctx, trestle_virtio_dev *vdev, u32 qidx,
                  u16 head, const trestle_virtio_buf *bufs, u32 nbufs);
    void (*reset)(void *ctx, trestle_virtio_dev *vdev);
    void (*config_write)(void *ctx, trestle_virtio_dev *vdev,
                         u32 off, const u8 *buf, u32 len);
} trestle_virtio_ops;
```

- `handle` processes one available descriptor chain. `bufs[i].write` is the
  virtio `VRING_DESC_F_WRITE` bit: set for buffers the device writes back to the
  guest. Return the number of bytes the device wrote (the used-ring length).
- `reset` restores class state when the driver writes status 0.
- `config_write` receives writes to the device-specific config region. Most
  classes do not need it.
- The transport already handles indirect descriptors, the used ring, ISR and
  interrupt delivery. Do not reimplement them.

### 3.2 Initialise, configure, add

A class init function should follow this order:

```c
static const trestle_virtio_ops foo_ops = {
    .handle = foo_handle,
    .reset = foo_reset,
    .config_write = 0,
};

trestle_status foo_init(trestle_virtio_dev *v, void *ctx)
{
    u8 cfg[/* <= TRESTLE_VIRTIO_CONFIG_MAX */];

    if (trestle_virtio_init(v, "virtio-foo", VIRTIO_ID_FOO,
                            &foo_ops, ctx) != TRESTLE_OK)
        return TRESTLE_ERR_INVAL;

    trestle_virtio_set_class(v, class_code, subclass, prog_if);
    trestle_virtio_set_queues(v, 2);       /* up to 4 */
    trestle_virtio_set_features(v, VIRTIO_FOO_F_SOMETHING);
    /* Fill cfg little-endian, then: */
    trestle_virtio_set_config(v, cfg, sizeof(cfg));
    return TRESTLE_OK;
}
```

Then attach it to the host:

```c
trestle_virtio_add(&g_rc.host, v, slot);
```

Device IDs from the virtio specification:

| Device | virtio ID |
|---|---:|
| network | 1 |
| block | 2 |
| console | 3 |
| entropy / RNG | 4 |
| balloon | 5 |
| 9P | 9 |
| input | 18 |
| sound | 25 |
| filesystem | 26 |

Use `trestle_virtio_set_class()` to present the PCI class/subclass the guest
driver expects. The virtio vendor/device ID is the reliable match; a front end
that also checks class bytes needs the values it expects, not a generic guess.

### 3.3 Queues and interrupts

- `TRESTLE_VIRTIO_MAX_QUEUES` is 4. Use
  `trestle_virtio_set_queues(v, n)` before `trestle_virtio_add()`.
- The MSI-X table has one vector per queue plus one for config; the number is
  clamped to `TRESTLE_PCI_MAX_MSIX` (8).
- The transport raises the queue's MSI-X vector after it completes a
  notification if the driver did not suppress interrupts. For asynchronous
  completions, the class calls:

  ```c
  trestle_pci_raise(&v->pci, queue_msix_vector);
  ```

  MSI-X masking and INTx fallback are handled by `pci.c`.
- Device config is at most `TRESTLE_VIRTIO_CONFIG_MAX` (256) bytes. The modern
  config regions are in BAR0; MSI-X table/PBA are in BAR1, matching QEMU's
  modern virtio-pci layout.

### 3.4 Test the class

`trestle/tests/pcie_test.c` is the model test. It drives config space, BAR
probing, the virtqueue and both interrupt paths without a guest. Add assertions
for the new class there, or add a sibling test and wire it into
`trestle/Makefile`'s `test` target. At minimum, test:

1. config-space IDs and the class bytes;
2. BAR sizing and assignment;
3. one descriptor chain through `handle()`, including a write-back buffer;
4. that the used-ring length and status are correct;
5. MSI-X delivery, masking and INTx fallback.

## 4. Machine and root-complex wiring

A board supplies the root complex's location through `machine.toml`; the code
does not hard-code it.

```toml
[pcie]
fold_intx_lines = 4
# boards leave this false; see below
passthrough = false

[[window]]
name = "pcie"             # ECAM
phys = 0x...
size = 0x...
irq = ...                 # first INTx GIC id

[[window]]
name = "pcie-mmio"        # 32-bit BAR aperture
phys = 0x...
size = 0x...
pci = 0x...

# optional
[[window]]
name = "pcie-mmio64"      # 64-bit BAR aperture
phys = 0x...
size = 0x...
pci = 0x...

[[window]]
name = "gic-msi-frame"    # GICv2m-shaped MSI frame, if the board has one
phys = 0x...
size = 0x...
```

`trestle_pcie_start()` turns those windows into `trestle_pci_host`; the ADT
builder publishes the same values to macOS. The host bridge is synthesised at
bus 0 device 0 function 0 with the GPEX IDs macOS expects (`1b36:0008`,
subsystem `1af4:1100`). `trestle_pci_make_endpoint()` fills an endpoint's
standard header, and `trestle_pci_host_add()` puts it on bus 0.

For a non-virtio virtual device, implement `bar_read`/`bar_write` and the
standard config template, then add it directly. For a virtio device, use
`trestle_virtio_add()` and let the transport own the BARs.

### `passthrough` is bring-up only

With `[pcie] passthrough = true`, config accesses for functions the virtual
root complex does not own are forwarded to the physical ECAM at the same
address. That is what lets the QEMU bring-up keep using QEMU's host devices
(`scsi@4`, xHCI, NIC) while the virtual bridge takes over ECAM. It is not a
bare-metal design: a board must leave it false and expose its hardware through
Trestle functions and backends. Do not add a board with passthrough on.

For a board, keep the guest's virtual ECAM/BAR apertures separate from the
physical controller windows that the backend drives. The backend runs at EL2
with the MMU off and can access physical registers directly; the guest must see
only Trestle's model.

### Alignment

Trestle's CFLAGS and COFF_CFLAGS include `-mstrict-align`. The EL2 runtime runs
with its MMU and caches off, so every access is Device-nGnRnE and an unaligned
access is an alignment fault. The optimiser will otherwise merge adjacent
stores into a wider unaligned store. Do not remove this flag from
`trestle/Makefile` or `gatehouse/Makefile`.

## 5. Validation checklist

```sh
make -C trestle test
make -C trestle adt-diff
ci/build.sh
```

Then boot:

```sh
ROOTIMG=/path/to/overlay.qcow2 ROOTFMT=qcow2 TAG=mydev ./boot_lantern.sh
```

Look for:

- `pci ecam`, `pci mmio`, `pci msi frame`, `pci passthrough` at Gatehouse init;
- `[ PCI configuration end, bridges 1, devices N ]` in the XNU log;
- the virtual endpoint's driver probing and completing a request;
- no `Kernel data abort`, no `panic(cpu ...)`, and a `hello, launchd` line.

For a boot-critical device, test a cold boot, not just a warm reset. For a
storage backend, verify a read at LBA 0, a write/read round trip, and a flush.
For an interrupt-driven device, verify both MSI-X and the INTx fallback.

## 6. Checklist

- [ ] The device is a Trestle class plus a backend, not a new Gatehouse trap.
- [ ] The backend is synchronous, bounded, and does not sleep.
- [ ] `num_blocks` is in 512-byte units.
- [ ] The class sets its virtio ID, class bytes, features, queues and config.
- [ ] MSI-X vectors are queues + config, within 8.
- [ ] The machine file has `pcie`, `pcie-mmio`, optional `pcie-mmio64`/MSI frame.
- [ ] `passthrough = false` on a board.
- [ ] `make -C trestle test`, `make -C trestle adt-diff` and `ci/build.sh` pass.
- [ ] A QEMU boot with the new device reaches `launchd` without a data abort.
- [ ] The test covers a descriptor chain and both interrupt paths.

Board-specific backends: [boards-rpi.md](boards-rpi.md) (Raspberry Pi 4/5: microSD, NVMe and USB).
