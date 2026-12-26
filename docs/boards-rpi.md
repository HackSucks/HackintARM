# Raspberry Pi boards

The storage backends and board detection for the Raspberry Pi 4 and 5 families
live in `gatehouse/src/board/`. They implement the contract in
[backends.md](backends.md): physical hardware is presented to macOS as
virtio-blk functions, and nothing below Gatehouse's root complex knows about
PCI.

> **Status: bring-up code for a real board, not just a design.** Board
> detection, microSD, NVMe (Pi 5 and CM4), RP1/VL805 USB HID and USB
> mass-storage backends exist and pass host tests against register-level
> simulators. **Never run on a board yet.** Section
> [What is and is not verified](#what-is-and-is-not-verified) lists exactly
> what that means. The next step is testing on Pi 4 or Pi 5 hardware: treat the
> first boot as bring-up, not as a regression.

## Which boards

| Board | SoC | Status |
|---|---|---|
| Pi 5, 2 / 4 / 8 / 16 GB | BCM2712 (C0, C1, D0), 4x Cortex-A76 | bring-up: `machines/pi5` (untested on hardware) |
| CM5, CM5 Lite, Pi 500 | BCM2712 | same SoC; storage wiring differs, not covered |
| Pi 4B, 400, CM4 | BCM2711, 4x Cortex-A72 | bring-up: `machines/pi4` (untested on hardware) |

## Pi 4 (BCM2711)

Build with `MACHINE=pi4`. **Not yet run on a board.**

**Firmware.** Use [pftf/RPi4](https://github.com/pftf/RPi4) with the Device
Tree selected in its setup menu (board detection reads it). UEFI trains the
PCIe link and loads the VL805 firmware; this code adopts both. Leave its 3 GiB
RAM limit on: the PCIe bridge cannot DMA above 3 GiB, and the NVMe or USB
backend is skipped with a log line if its buffers land higher.

**CPU.** Cortex-A72 is Armv8.0: LSE atomics are emulated with LL/SC
(`gatehouse/src/lse.c`), and without a 16 KiB granule the guest's page tables
are shadowed.

| Virtual slot | Backed by |
|---|---|
| 1 | NVMe in a CM4 carrier's PCIe slot (empty on a 4B/400) |
| 2 | microSD (`emmc2`, 0xFE340000; 32-bit register access only) |
| 3, 4 | USB keyboards, mice (VL805 xHCI) |
| 5-8 | USB drives (VL805 xHCI) |

On a Pi 4B every USB 2 device, keyboards included, sits behind an on-board hub,
so `xhci_poll` drives USB 2 hubs (both SoCs benefit). SuperSpeed hubs are
ignored: a USB 3 drive works in a root port, not behind an external USB 3 hub.
A CM4's own USB (the DWC2 OTG port) is not driven.

**VERIFY on the bench:** the EMMC2 base clock (100 MHz assumed), the console
UART pinmux, the guest-only windows and interrupts in `machines/pi4`, and that
UEFI maps `0x6_00000000` as Device memory.

**One machine file for the whole family.** Raspberry Pi's device trees for C0/C1
and D0 differ in GPIO naming, pinctrl and the VideoCore compatible
(`bcm2712d0-pinctrl`, `bcm2712d0-aon-pinctrl`, `bcm2712d0-vc6`). The nodes the
backends depend on (`sdio1`, `pcie1`, the GIC, the UART) are identical, and RAM
size is read from the firmware memory map at boot. So 2/4/8/16 GB and both
steppings use `machines/pi5`. `rpi_detect.c` still identifies the stepping, from
those `bcm2712d0` compatible strings and not from RAM size, and logs it, so a
stepping-specific workaround has somewhere to hook in. BCM2712 C0 and C1 cannot
be told apart from the device tree and are reported as `C0/C1`.

## Runtime CPU discovery and ADT rewriting

`machines/pi5/machine.toml` gives four CPUs as the build-time template, but the
board's firmware device tree is authoritative at boot. `rpi_detect.c` reads the
`/cpus` children directly (skipping `cpu-map` and disabled nodes), decodes
32- or 64-bit `reg` MPIDR affinities, `compatible` and `clock-frequency`, and
groups them by affinity level 1 into clusters. Gatehouse's runtime resolver
(`gatehouse/src/main.c`) prefers an explicit `cpus=N` from
`\gatehouse\config.txt`, then the firmware topology, then the template count,
and clamps the result to 1..32. `adt_cpu.c` rewrites the ADT's `/cpus`
children, GIC geometry (GICv3 redistributor run size; GICv2 geometry is fixed)
and `/chosen/boot-args` `cpus=N` before XNU sees the tree. A heterogeneous SoC
keeps its cluster properties and clock information.

## Service GPU path (V3DV and display)

`machines/pi5/kernel.fragment` enables the BCM2712 platform, V3D DRM driver,
`CONFIG_DRM_SIMPLEDRM`, the BCM2712 PM/power/reset support and the service's
threading/memory requirements while staying at the single-vCPU service shape.
`service/patches/0003-mfd-bcm2835-pm-add-BCM2712-power-and-reset.patch` adds
master's BCM2712 PM handling to the 6.18 service kernel so `bcm2835-power`
creates the V3D power domain/reset provider without ASB registers. The service
`/init` scans `/dev/dri/card*` and picks the KMS card that has a connector and
CRTC: V3D is render-only, while simpledrm exposes the firmware framebuffer.
`machines/pi5/mesa.json` selects V3DV; `service/build-mesa.sh` cross-builds the
aarch64-musl Mesa ICD and `service/Makefile` stages only that ICD closure (not
QEMU's lavapipe).

`gatehouse/dt/build_board_service_dtb.py` generates `\gatehouse\service.dtb`
from the D0 board DTB at build time. It keeps one CPU, the BCM2712 PM,
firmware mailbox/clocks/reset, PL011 and V3D nodes (`status = "okay"`), drops
PCIe/RP1 so XNU owns them, replaces the physical GIC with Gatehouse's
`lantern,irqchip` at the Pi 5 distributor address (0x10_7fff9000), and adds a
`simple-framebuffer` child under `/chosen`. Gatehouse rewrites that node's
`reg`, `width`, `height`, `stride` and pixel format from the UEFI GOP before
booting the service, so Linux `simpledrm` owns the display until V3DV takes
over. The physical display/GPU path still needs hardware validation.

## Pi 5 UEFI and single-USB image

A Pi 5 build stages the pinned `eotics-com/rpi5-uefi` release
(`tools/bnr/fetch-rpi5-uefi.sh`), both `bcm2712-rpi-5-b.dtb` and
`bcm2712d0-rpi-5-b.dtb` (the EEPROM bootloader auto-selects D0 on D0 boards),
and `config.txt` at the FAT root, together with Gatehouse and the service
files. The output `build/bnr/combined.img` is one GPT disk: FAT32 ESP first,
then `Apple_APFS_ISC` and `Apple_APFS`; `build/esp.img` remains the raw ESP
image for inspection. `tools/bnr/pi5-install.sh --disk /dev/sdX --yes` verifies
the GPT/FAT layout and writes the single image.

The eotics firmware defaults to ACPI System Table mode, which does not publish
the Device Tree table Gatehouse needs. Before the first macOS boot, enter UEFI
setup (<kbd>Esc</kbd>) and set **Device Manager → Raspberry Pi Configuration →
ACPI / Device Tree → System Table Mode → Device Tree**. The setting is written
back into `RPI_EFI.fd` on the USB (there is no EEPROM NVRAM); rebuilding the
image resets it. If DT mode is missing, Gatehouse displays the exact error
`System Table Mode is not DT mode!! Please reboot, go into UEFI settings and
select DT mode.` on HDMI/ConOut and saves its boot log to `\gatehouseoot.log`
on the FAT partition, so no UART is required to diagnose it. Pi 4 still uses
the two-image (ESP + macOS disk) flow.

## Files

| File | Role |
|---|---|
| `rpi_hw.h` | MMIO, microsecond clock, `dc civac` DMA sync, with a host-test switch |
| `rpi_detect.{h,c}` | revision code and firmware-DT decoding: SoC, stepping, RAM class |
| `gatehouse/dt/build_board_service_dtb.py` | builds the Pi 5 service DTB from the D0 board DTB |
| `sdhci_brcm.{h,c}` | microSD as a `trestle_block_ops` (polled PIO) |
| `brcm_pcie.{h,c}` | adopt a trained BCM2712/BCM2711 PCIe link, program windows, map the endpoint BAR |
| `nvme_poll.{h,c}` | NVMe as a `trestle_block_ops` (polled, one I/O queue) |
| `xhci_poll.{h,c}` | polled xHCI host driver: root-port/USB 2 hub enumeration, control, interrupt-IN and multiple bulk mass-storage endpoint pairs |
| `usb_hid.{h,c}` | HID boot-protocol keyboard and mouse reports -> Linux input events |
| `usb_msc.{h,c}` | USB mass storage (Bulk-Only Transport + SCSI) as a `trestle_block_ops`, one per device |
| `board_rpi.{h,c}` | detection at boot, registration into virtual slots, disk-slot hotplug service, the input poll |

Outside `src/board/`: `trestle/src/virtio_input.c` (a virtio-input device class,
plus a device-initiated-queue API in `virtio.c`) and the hooks below.

Hooks outside `src/board/`: two lines in `gatehouse/src/main.c`
(`gh_board_rpi_early`), one in `gatehouse/src/pci.c`
(`gh_board_rpi_register_devices`), `gh_pci_poll()` (see
[USB input](#usb-keyboard-and-mouse)), and a Makefile rule. The board files are
compiled with `-mgeneral-regs-only -fno-vectorize -fno-slp-vectorize`
because they run in the EL2 trap path with the MMU off, where the optimiser's
auto-vectorised `q`-register accesses are not safe; the rule is in the Makefile
and the host-test build does not need it.

## What registers where

| Virtual slot | Backed by | Needs |
|---|---|---|
| 1 | NVMe on the external PCIe x1 connector (`pcie1`, 0x10_00110000) | link trained by firmware |
| 2 | microSD (`sdio1`, 0x10_00FFF000, cfg 0x10_00FFF400) | a card |
| 3 | USB keyboards, virtio-input (RP1 xHCI) | RP1's PCIe link trained by firmware |
| 4 | USB mice, virtio-input (RP1 xHCI) | same |
| 5–8 | up to four USB drives, virtio-blk (RP1 xHCI) | drives present at boot get slots; see [USB mass storage](#usb-mass-storage-and-hot-plug) |

Either, both or neither may be present; each fails independently and logs why.
Which one macOS boots from is a property of the volume.

### USB caveats

These are limits of the current USB implementation, not just missing test
coverage:

- **USB 2 hubs only.** Hub ports are polled four times a second, at most
  eight ports per hub, eight USB devices per controller (hubs included).
  SuperSpeed hubs are logged and ignored.
- **No UAS.** Mass storage uses Bulk-Only Transport (BOT) with SCSI transparent
  commands. UAS-capable drives must offer their BOT alternate (the USB spec
  requires it for dual-mode devices) or they will not attach. Throughput is
  one BOT command in flight, not UAS.
- **Boot-protocol HID only.** No isochronous audio or video devices, no HID
  report descriptors beyond boot keyboard/mouse, and no LUNs other than LUN 0.

Both init paths run from `gh_pci_init()`, before the jump, still under UEFI (MMU
and caches on). The read/write callbacks run later in the EL2 trap path (MMU
and caches off). Everything is written to be correct in both, which is why all
DMA buffers are cleaned and invalidated by VA around every device access.

## The addresses

Raspberry Pi's device tree prints peripheral addresses as 32-bit *child*
addresses of `soc@107c000000`, whose `ranges` map them to `0x10_xxxxxxxx`.
The CPU sees the latter. The earlier `machines/pi5/machine.toml` carried the
child addresses (GIC at `0x7FFF9000`); it now carries physical ones
(`0x10_7FFF9000`). If you change a number, keep this in mind: copying from
`bcm2712.dtsi` verbatim is wrong.

| What | Physical address | Source |
|---|---|---|
| GIC-400 distributor / CPU interface | 0x10_7FFF9000 / 0x10_7FFFA000 | `gicv2@7fff9000` |
| Console (PL011, "uart10") | 0x10_7D001000 | `serial@7d001000` |
| SDHCI (microSD) | 0x10_00FFF000, cfg +0x400 | `mmc@fff000`, `sdio1` |
| PCIe1 controller | 0x10_00110000 | `pcie@110000` |
| PCIe1 outbound memory (CPU -> PCI 0) | 0x1B_00000000 | `ranges` of `pcie1` |
| PCIe1 inbound (PCI 0x10_0000_0000 -> CPU 0, 64 GiB) | | `dma-ranges` of `pcie1` |

The guest-visible *virtual* windows in `machine.toml` (ECAM, BAR apertures,
Lantern, AES, RTC) are placed in gaps no node of Raspberry Pi's trees uses.
They are guest-only (stage 2 traps them; EL2 never touches them), so a wrong
choice shadows hardware the guest cannot use anyway, but they are marked
`VERIFY` and should be checked with a bench scan.

## Backends

### SD (`sdhci_brcm`)

Standard SDHCI 3.0 register file plus the brcmstb `SDIO_CFG` wrapper
(pin select = SD, card-detect override when no card-detect is seen). Base clock
200 MHz. Identification (CMD0/8/55+41/2/3/9/7), 4-bit bus, then 25 MHz, or
50 MHz High Speed if CMD6 reports it. Polled PIO through the buffer data port:
no DMA, so no cache or bounce-buffer question on this path at all, and no
interrupts to route. Throughput is the cost.

- **Rails are the platform's.** The driver never touches the `SD_PWR_ON` /
  `SD_IOVDD_SEL` regulators. If firmware left the card in 1.8 V (UHS)
  signalling, that is detected before the controller reset and preserved, since
  a card stays at 1.8 V until power-cycled. Speeds above 50 MHz, DDR and tuning
  are not implemented.
- A write does not return until the card is back in Transfer state.
  `flush` confirms idle (SD has no flush command).

### PCIe (`brcm_pcie`)

**Adopts, does not cold-start.** It checks the controller is a root port with
the link up, then always programs its own windows (one outbound, one inbound
`BAR1`, with the BCM7712 UBUS remap), sets up the root port as a bridge on
buses 0 -> 1, finds an NVMe (class 01:08:02) at 01:00.0, sizes and assigns
BAR0, and enables memory decode and bus mastering with INTx masked.

The cold sequence (rescal/bridge reset, PHY MDIO programming, PERST timing,
link training) is deliberately **not** here: it is PHY-specific, cannot be
validated without the board, and a partly right version hangs the machine.
Firmware must train the link: `dtparam=pciex1` in `config.txt` for Raspberry
Pi's firmware, or a UEFI that brings it up for NVMe boot. If it did not,
`brcm_pcie_adopt_nvme()` returns `BRCM_E_NOLINK` before touching any endpoint
register, and the log says so.

DMA addressing: the endpoint must DMA to `cpu_phys + 0x10_0000_0000` with the
inbound window programmed here; `brcm_pcie_dma_offset()` returns that and
`nvme_poll_init()` takes it.

### NVMe (`nvme_poll`)

Disable, set up admin queues, enable (CC: 64 B SQE, 16 B CQE, 4 KiB pages),
Identify, create one I/O CQ and SQ (16 entries, interrupts off), Identify
namespace 1. Polled completion, phase tag, one command in flight. A transfer is
at most two 4 KiB pages (PRP1+PRP2, no PRP list) through a page-aligned
bounce area inside the object. 512 B and 4 KiB logical blocks are supported;
`num_blocks` is always in 512 B units and sub-block writes on a 4 KiB namespace
are read-modify-write. Flush is issued only if the controller reports a
volatile write cache. The controller is reset first, which also stops anything
firmware's own NVMe driver left running.

### USB keyboard and mouse

On a Pi 5 the USB-A ports are not on the SoC: they hang off the RP1
southbridge, a PCIe endpoint (`1de4:0001`) on the `pcie2` link. RP1 is a
multi-function ASIC, not a standard xHCI function, so macOS's own xHCI driver
cannot be pointed at it, and with no IOMMU a guest would program raw physical
DMA addresses. So the USB is driven from EL2 and the guest sees virtio-input,
which the macOS kernel collection already has front ends for
(`AppleVirtIOInputKeyboard`, `AppleVirtIOInputMouse`):

```
RP1 xHCI (DWC3) -> xhci_poll -> usb_hid -> trestle virtio-input -> macOS
```

- **`brcm_pcie_adopt()`** on `pcie2` finds RP1 and assigns its BARs (64-bit
  BARs included). BAR1 is the 4 MiB peripheral block; the two DWC3 xHCI cores
  are at BAR1 + 0x200000 and + 0x300000 (`rp1.dtsi`).
- **`xhci_poll`** resets each controller, sets up the command, event and
  transfer rings, enumerates root-port devices (USB 2 port reset, USB 3 warm
  reset if it did not train), reads descriptors, and starts an interrupt-IN
  endpoint for each *boot-protocol* HID interface or a bulk endpoint pair for
  each Bulk-Only mass-storage interface (up to four mass-storage devices per
  controller). It handles 32- and 64-byte contexts, EP0 resizing for
  full-speed devices, and recovery from the stalled `SET_IDLE` many keyboards
  produce. For the DWC3 core it checks `GSNPSID` and forces host mode in
  `GCTL` if firmware did not.
- **`usb_hid`** decodes 8-byte keyboard and 3/4-byte mouse reports into Linux
  `KEY_*`/`BTN_*`/`REL_*` events (releases, then modifiers, then presses; a
  rollover-error report is ignored).
- **virtio-input** is a new Trestle class. Its event queue is
  device-initiated: the guest parks empty 8-byte buffers and the device fills
  one per event. That needed three small additions to the virtio transport
  (`trestle_virtio_queue_take/complete/kick`) so the class, not the notify
  path, owns that queue. A keyboard and a mouse are two devices.

**When the USB is serviced.** Nothing arms a timer and nothing takes an
interrupt: XNU runs with `HCR_EL2.IMO/FMO` clear, so EL2 does not see its
interrupts. `gh_pci_poll()` is called where EL2 already gets control: the idle
WFI trap (next to the Lantern and AES polls) and after every virtual-PCI MMIO
access. It does a try-lock, so a core already in the root complex is never
waited on, and is rate-limited to 500 Hz. It logs only when the topology
changes (a device appearing or going away). The consequence: input
is delivered promptly while the guest idles or touches virtio, and is delayed
if it runs flat out without either. If that shows up, the next step is a real
interrupt (RP1 MSI-X -> MIP -> a group the guest does not own).

**Limits of the USB input path:**
- A **new** boot-protocol keyboard or mouse plugged in after boot works without
  a reboot: the guest's virtio-input devices are stable and the new USB
  device's reports route through them. Keys/buttons held by an unplugged device
  are released first.
- **Boot protocol only**: no report descriptors, so no wheel on mice that
  only report it in report mode, no media keys, no absolute devices.
- No LED output (CapsLock / NumLock lights), no key-repeat (the guest does it).
- An interrupt endpoint that errors is dropped rather than recovered; unplug
  and replug brings it back.

### USB mass storage and hot-plug

**Hot-plug.** `xhci_poll()` services the root ports as well as the event ring.
A connect is debounced (the line must be quiet for 100 ms), then the device is
reset and enumerated; a disconnect disables its slot and tells the consumer
that its endpoints are gone, so a key or mouse button the device was holding
down is released in the guest. A quick unplug-and-replug between two polls is
treated as both. A device that fails to enumerate is not retried until it is
unplugged. Memory is never freed: each per-device page is allocated the first
time its slot is used and reused after, so any number of plug cycles fit in
the fixed pool (the tests run twelve and check the pool does not grow).
**An enumeration runs inside the poll** and takes tens of milliseconds, with
the PCI lock held. That is a visible hiccup for one core, once, per plug.

**Mass storage.** A Bulk-Only interface (class 8, subclass 6, protocol 0x50)
is bound to a pair of bulk endpoints, and `usb_msc` speaks SCSI over it:
INQUIRY, TEST UNIT READY with REQUEST SENSE until the unit is ready (it waits
up to about six seconds for spin-up and clears a unit attention),
READ CAPACITY (10, or 16 above 2 TiB), READ/WRITE (10 or 16), and SYNCHRONIZE
CACHE. 512 B and 4 KiB logical blocks are supported; Trestle always sees 512 B
sectors, with read-modify-write for partial 4 KiB blocks. Each command moves up
to 32 KiB through a bounce area; a transfer is one TD of page-sized TRBs so it
never crosses a 64 KiB boundary. Errors follow the Bulk-Only recovery rules: a
stalled endpoint is cleared (ClearFeature, Reset Endpoint, Set TR Dequeue
Pointer) and the status read again; a phase error or a bad status block runs a
Bulk-Only Mass Storage Reset. A drive without a write cache that rejects
SYNCHRONIZE CACHE is treated as having nothing to flush.

**What the guest sees.** Up to **four** USB mass-storage drives present at
boot are registered as independent virtio-blk functions on slots 5–8, each
with its own vendor/product/sector count and its own I/O path. Then:
- **Unplug**: every I/O to that slot fails (the guest sees an I/O error),
  nothing hangs, and the virtio-blk function remains registered. Other USB
  drives keep working.
- **Replug a drive** (same drive, a different drive of the same size, or a
  different-sized drive): the replacement reuses the first vacant USB disk
  slot, is re-attached, and updates the virtio-blk capacity and config
  generation (with a config-change interrupt). The old slot is not left as a
  dangling PCI function.
- **A drive first plugged in after boot**: if a disk slot is free, a new
  virtio-blk function is added to the Trestle root complex and logged. Adding
  a *new PCI function* to a running macOS guest still requires a guest PCI
  rescan; `AppleVirtIOBlockStorageDevice` reads capacity at probe and this
  kernel collection has no storage config-change handler, so capacity-change
  hotplug is best-effort. For guaranteed visibility, attach the drives before
  power-on; a new **keyboard or mouse** has no such limitation because the
  virtio-input devices are already present.

**Limits.** Up to four USB mass-storage devices (slots 5–8; more are logged
and ignored). LUN 0 only. **Bulk-Only, not UAS:** UAS drives fall back to
Bulk-Only, which the USB spec requires them to offer, but throughput is
whatever BOT gives on one command in flight, a fraction of what the port can
do. Devices that need Linux's
`usb-storage` quirks are not handled. A drive that stops answering (a bulk
transfer outstanding for five seconds) is marked dead until replugged.

## Bring-up checklist

Read the serial log (the 3-pin debug connector, 115200). In order:

1. `board: Raspberry Pi, SoC BCM2712, stepping ...` and the revision. If absent,
   the firmware did not pass a device tree in the EFI configuration table.
2. A data abort *before* any `board:` storage line means UEFI does not map
   `0x10_00FFF000` / `0x10_00110000` / `0x1B_00000000` as Device memory. The
   init code runs under UEFI's MMU. Map them in the platform, or move init
   later.
3. `microSD ... code -4` is `SDHCI_E_NOCARD`; `-1` is a timeout. Compare against
   the codes in `sdhci_brcm.h`.
4. `NVMe ... code -2` is `BRCM_E_NOLINK` (firmware did not train the link),
   `-3` no device, `-4` not NVMe, `-5` BAR.
5. `board: RP1 BAR1 (cpu)`, `usb: DWC3 GSNPSID` (0x5533xxxx for DWC3), and
   per device `usb: device on port`, `usb: HID device vid:pid` or
   `usb: mass-storage device vid:pid`, then `board: USB disk` with its sector
   count. A missing line
   there tells you which step failed: `usb: device setup failed` carries the
   xHCI completion code (4 = transaction error, 6 = stall, 17 = parameter).
6. Then the guest: `virtio-blk slot 1/2 <- ...`, `virtio-input slot 3/4 <- ...`,
   `virtio-blk slot 5-8 <- USB disk` and the usual `hello, launchd`. After boot,
   `board: USB disk removed (slot ...)` / `re-attached (slot ...)` and
   `usb: device removed from port` mark hot-plug events.

If any of the "unverified" items below turns out wrong on silicon, the failure
should be loud and local (a code in the log), not a hang. The one exception is
step 2.

## What is and is not verified

Verified here, by `make -C gatehouse/tests/board` (all pass):

- Revision-code and firmware-DT decoding, including a D0 tree on an 8 GB board
  (stepping is not inferred from RAM), a Pi 4 tree, and
  malformed trees rejected.
- The SD driver against a register-level SDHCI + SD card model: SDHC and SDSC,
  CSD v1/v2 capacity, High Speed and 25 MHz fallback, a card left at 1.8 V,
  absent card, error recovery, multi-chunk transfers, bounds.
- The PCIe adoption and NVMe driver against a model of the BCM2712 controller,
  an NVMe endpoint and an NVMe controller that is strict about queue alignment,
  PRP rules, inbound-window addressing, BAR decode and phase tags: 512 B and 4 KiB
  namespaces, queue wrap, controller left enabled by firmware, link down, wrong
  class, I/O errors, flush with and without a write cache. Six deliberate
  mutations of the driver (drop the DMA offset, wrong initial phase, skip the
  outbound window, drop bus mastering, skip read-modify-write, wrong inbound size
  encoding) each fail the suite.
- Everything compiles for `aarch64-windows` with Gatehouse's flags and `-Werror`
  through the real Makefile rules, with no SIMD in the board objects, and
  `machines/pi5` loads, generates `gh_machine.h` and the Trestle tables, and
  builds an ADT.

- The xHCI driver against a register-level xHCI controller with USB devices
  behind it (LS keyboard, FS mouse needing an EP0 resize, SS composite dongle
  needing a warm reset, a hub that answers no class requests and must be released),
  with 32- and 64-byte contexts, a stalled `SET_IDLE`, the interrupt ring and
  the 256-entry event ring wrapped several times, and `ERDP` tracking. The
  model is strict about cycle bits, Link TRB toggling, context layout, halted
  endpoints and the "write 1 to PED disables the port" trap. Ten deliberate
  mutations of the driver (no `TC` on the Link TRB, no cycle toggle, wrong
  context stride, no stall recovery, writing `PED`, no `ERDP` update, a missing
  DMA offset, skipping `SET_PROTOCOL`, skipping the EP0 resize, wrong
  full-speed interval) each fail the suite.
- Hot-plug against the simulator: a connect is not enumerated until it has
  settled for 100 ms; unplug releases the slot and reports the endpoints gone;
  twelve plug/unplug cycles leave the memory pool exactly where the first
  left it; an unplug-and-replug between polls, a bouncing connector, a device
  that fails to configure (no retry storm, a good device afterwards works) and
  a hub that fails to configure and is then removed.
- USB 2 hubs (full- and high-speed, TT fields, hot-plug behind the hub, child
  teardown), a full house of hub, four disks, keyboard and mouse, BCM2711 PCIe
  adoption with a VL805, and the EMMC2 path against a model that rejects
  non-32-bit accesses.
- Multiple USB mass-storage devices on one controller: two independent drives
  read and written through separate endpoint pairs; unplugging one leaves the
  other working, and replacing it with a different-sized drive re-attaches via
  the freed mass-storage slot. Hotplug of HID devices is also covered across
  unplug/replug cycles.
- Mass storage against a Bulk-Only SCSI disk model: a unit that reports unit
  attention then not-ready before it comes ready; 512 B and 4 KiB blocks; a
  more-than-2 TiB drive (READ CAPACITY 16, 16-byte CDBs) alongside ordinary
  10-byte ones; transfers of one, 63, 64, 65 and 200 sectors and at the very end
  of the disk; a failed write, a bulk-IN stall mid-data, a CSW phase error
  (Reset Recovery), a missing SYNCHRONIZE CACHE, a unit that never gets
  ready; I/O failing cleanly after unplug and working after replug with the
  data intact. The model also enforces what a real xHC does: TRBs that cross 64
  KiB, an IN TD without ISP, a Reset Endpoint on an endpoint that is not halted,
  and a device that has no data stalling bulk-IN instead of inventing a short
  packet. Twelve deliberate mutations of the new code (no chain bit on a
  multi-page TD, no ISP, an unneeded Reset Endpoint, no halt recovery, no
  16-byte CDBs, a 4 KiB partial write that skips the read, an unscaled 4 KiB
  capacity, no debounce, no teardown on unplug, endpoint entries never freed,
  no replug handling, pages never reused) each fail the suite.
- RP1 adoption (multi-BAR sizing and assignment, 64-bit BARs, an I/O BAR
  skipped, an oversize BAR refused) feeding that xHCI driver at BAR1 + 0x200000.
- The HID decoder (ordering, rollover, all the table's letter keys distinct),
  descriptor parsing (composite devices, hubs, truncation) and interval math.
- Trestle's virtio-input: config pages the way Linux's and macOS's front ends
  read them, event delivery into parked buffers, a deferred queue that a
  notify does *not* drain, no-interrupt suppression, overflow, reset.

**Not verified, and the simulators are my own models, so passing them proves
the logic and the sequencing, not the silicon:**

- Any hardware behaviour. Register values for BCM2712's SDHCI wrapper and PCIe
  window registers are from Linux's `sdhci-brcmstb.c` and `pcie-brcmstb.c`
  (rpi-6.12.y), not from a datasheet (there is no public BCM2712 datasheet; Linux is the reference).
- Whether UEFI maps the peripherals the init path touches (checklist step 2),
  and whether PCIe DMA on this SoC needs the cache maintenance used (assumed
  non-coherent, so every buffer is cleaned/invalidated).
- That the unrouted pcie0 ranges and the peripheral-slice gap chosen for virtual
  windows are free.
- Whole-image link and boot on hardware: Gatehouse builds for `MACHINE=pi5`
  and `MACHINE=pi4` as a PE32+ image and `make -C trestle adt-diff` passes in
  CI, and the build produces separate `combined.img`/`esp.img` images with the
  `tools/bnr/pi5-install.sh` install flow, but the images have not been run on
  a Pi 4 or Pi 5. The board service DTB/display path still needs hardware
  bring-up.
- **Guest hotplug visibility.** A new keyboard or mouse should work through the
  already-present virtio-input devices. A newly plugged USB disk only appears
  instantly if a disk slot and the guest driver cooperate; a different-sized
  replacement updates the virtio config and raises the config-change interrupt
  (best effort). Attach drives before boot for predictable macOS disk
  enumeration.
- **RP1 on real hardware.** The xHCI offsets, the DWC3 host-mode assumption and
  the state UEFI leaves RP1 in are from `rp1.dtsi` and the Linux `dwc3` driver,
  not from a board. The community UEFI lists RP1 USB as working, which makes
  the link and the controller likely to be up, not certain to be adoptable.
- **That macOS accepts these virtio-input devices.** The front ends are named in
  the repo's kernel-collection notes; the events here follow the virtio spec and
  QEMU's evdev conventions, but no guest has seen them.
- **That a poll trigger arrives often enough.** See "When the USB is serviced".
  Mass-storage I/O is not affected (it runs inside the guest's own virtio
  request), but hot-plug detection and keyboard latency are.
- **Real drives.** Bulk-Only quirks (drives that need a delay after reset, that
  answer INQUIRY oddly, that stall on SYNCHRONIZE CACHE, bridges that claim a
  block size they do not use) are exactly what a simulator cannot show.
  Throughput is unmeasured.
- BCM2712 D0 PCIe "chicken bits" (`AXI_INTF_CTRL`, QoS timing) that Linux sets
  for sustained DMA are not set; a polled, single-queue device does not need
  them, but it is the first suspect if D0 shows DMA stalls under load.

## Next steps, in the order I would take them

1. Boot once with the SD backend only. It has the fewest dependencies. Input
   can wait: XNU's serial console works without it.
2. PCIe cold bring-up, ported from `brcm_pcie_setup()` in Linux, so NVMe does
   not depend on firmware having trained the link.
3. SD: SDMA/ADMA2 (needs the same DMA offset story as NVMe), then UHS-I.
4. NVMe: a PRP list for larger transfers and several in-flight commands.
5. USB: SuperSpeed hubs, UAS (the fast mass-storage protocol), an interrupt-driven path to
   replace the poll triggers, and a reliable hot-add path (likely PCIe
   hotplug or a guest helper) for a new disk after boot.
6. A second SD/eMMC-style controller (`sdio2`, the Wi-Fi SDIO) only if wanted;
   it is not storage.
