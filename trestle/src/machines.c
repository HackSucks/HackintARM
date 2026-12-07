// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/machines.c - the machine descriptions (see include/machines.h).
#include "machines.h"

// ---------------------------------------------------------------------------
// Identity.
//
// These are Gatehouse's own strings: this is not an Apple-serialised machine,
// so the serial and model numbers are ours (iBoot fills the reference
// platform's in from the syscfg region on a real one).  Everything else --
// target types, model, manufacturer, the device-tree tag -- is the reference
// platform's, because the platform expert and the AVP kexts compare against
// them.
// ---------------------------------------------------------------------------
static const trestle_machine_identity g_identity = {
    .model = "VirtualMac2,1",
    .target_type = "VMA2MACOS",
    .target_sub_type = "VMA2MACOSAP",
    .manufacturer = "Apple Inc.",
    .device_tree_tag = "EmbeddedDeviceTrees-12661.1.5",
    .serial_number = "HACKINTARM0001",
    .mlb_serial_number = "HACKINTARMMLB0001",
    .region_info = "LL/A",
    .model_number = "HACKINTARM1",
    .config_number = "HACKINTARM0001",
    .regulatory_model_number = "HACKINTARM1",
    .country_of_origin = "US",
    .model_config = "HackintARM",
    .secure_root_prefix = "md",
    .time_stamp = "Thu Jan 1 00:00:00 UTC 2026",
    .boot_args =
        "debug=0x14e -v -noprogress serial=3 cpus=1 kextlog=0xfff keepsyms=1 "
        "exe_boothash_salt=0",
    // The bring-up root volume's APFS volume UUID (sat in the APSB of
    // vmapple-rootfs).  iBoot reads the boot volume's UUID out of the boot
    // policy and publishes it here; Gatehouse has no boot policy, so the machine
    // states the volume it was told to boot.  Without it IOKitBSDInit never
    // matches the media and the boot stops in the picker.
    .boot_uuid = "20ED2DC7-B9F5-4DD3-8EE9-C6EF9AD3AD5A",
    .product_name = "HackintARM",
    .unique_model = "VMA2MACOSAP",
    .fdr_product_type = "VirtualMac2,1",
};

// ---------------------------------------------------------------------------
// Boot entropy.
//
// PE_get_random_seed() (pexpert/gen/pe_gen.c) panics when /chosen
// "random-seed" is absent, empty or all zero, and its consumer
// (prng_random.c) needs the full 256 bytes.  This is the same deterministic
// generator gatehouse/dt/build_adt.py uses, so that the bring-up tree and
// Trestle's carry the same seed and two runs are comparable.  A machine port
// with real entropy -- on Apple Silicon iBoot takes it from the SEP -- supplies
// its own; this one exists so that a bring-up run is reproducible.
// ---------------------------------------------------------------------------
static u8  g_seed[256];
static int g_seed_ready;

static void machine_seed(u8 *out, usize size)
{
    u64 state = 0x5EED123456789ABCull;

    for (usize i = 0; i < size; i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        out[i] = (u8)(state >> 33);
    }
}

static void machine_seed_once(void)
{
    if (!g_seed_ready) {
        machine_seed(g_seed, sizeof(g_seed));
        g_seed_ready = 1;
    }
}

// ---------------------------------------------------------------------------
// QEMU virt: the bring-up target.
//
// The addresses are QEMU's own (hw/arm/virt.c); the offsets are relative to
// the SoC base, which is the form /arm-io "ranges" and every device "reg"
// publish.
// ---------------------------------------------------------------------------
static const trestle_machine_window g_qemu_windows[] = {
    // name             offset from soc_base   size          GIC interrupt id
    { "uart0",          0x01000000ull,         0x1000ull,    0 },
    { "pl031-rtc",      0x01010000ull,         0x1000ull,    0 },
    // No "pl061-buttons" on this machine, and so no node for it in the tree.
    //
    // QEMU's own generated device tree still advertises pl061@9030000 with a
    // gpio-keys child, but the machine never instantiates the controller: it is
    // not a user-creatable device (-device pl061 is rejected), and "info mtree"
    // shows nothing between pl031@0x09010000 and acpi-ged@0x09080000.  A window
    // with no device behind it takes a synchronous external abort the first
    // time it is touched, and something does touch it: AppleVirtualPlatform's
    // GPIO driver binds to the node and writes GPIOIEV/GPIOIE (0x40c/0x410)
    // while it starts.  XNU routes a kernel external abort to its
    // implementation-specific-error handler, whose fallback reads IMPDEF
    // syndrome registers QEMU leaves unallocated:
    //
    //   panic(cpu 0 caller 0xfffffe000a0899e8): Undefined kernel instruction:
    //     pc=0xfffffe000a828b24 instr=d53ef008 @sleh.c:1930
    //
    // A node whose device no machine can back is worse than no node, so this
    // description leaves it out the same way it leaves out avp-rtc, avp-ctrr
    // and pvpanic.  The AVP description below carries it, because the real
    // platform has the controller; there XNU's "interrupts" cells are raw GIC
    // ids, so the reference platform's SPI 5 is 0x25.
    //
    // The PCIe host bridge is the opposite case: this machine does have one
    // (GPEX), and it is where the root disk is.  "pcie" is its ECAM, "pcie-mmio"
    // the CPU window its 32-bit bus decodes to, and the window's irq is the
    // first raw GIC id of the bridge's INTx lines -- QEMU wires INTx to SPI
    // 3..6, and XNU's ids are raw, so the base is 35.  "pcie-mmio64" is the
    // 64-bit aperture highmem adds (UEFI places the modern-only virtio 64-bit
    // BARs there, so the node must translate it or the guest cannot resolve
    // the root disk's transport).
    //
    // The ECAM offset is the machine's low one (0x3f000000, highmem-ecam=off).
    // It has to fall inside the SoC window, because the platform resolves a
    // device's "reg" through the parent chain and a device outside every
    // window gets no IODeviceMemory at all -- AppleVirtualPlatformPCIE::start()
    // then panics on "fEcamMM != NULL".  SoC-relative that is 0x37000000,
    // under the 0x38000000 window the machine description publishes.
    { "pcie",           0x37000000ull,         0x1000000ull, 35 },
    { "pcie-mmio",      0x08000000ull,         0x2eff0000ull, 0 },
    { "pcie-mmio64",    0x7ff8000000ull,       0x8000000000ull, 0 },
    // The machine backs a GICv2m (QEMU -M virt,msi=gicv2m, so the ITS is off),
    // published as the GIC's third "reg" region and selected by /arm-io/pcie
    // "msi-frame-index"; see build_adt.py's GICV2M_PHYS.  A virtio device's
    // MSI write lands in the v2m frame and raises the SPI, so the transport
    // does not need to share an INTx line.  Absent it the guest would map the
    // GIC's first region instead and the virtio transport would fall back to
    // INTx -- which this guest cannot share, so a fifth device stops the boot.
    { "gic-msi-frame",  0x00020000ull,         0x1000ull,    0 },
    // The virtual AES/XART crypto engine and the sealed-registers block the key
    // store waits for.  Their windows sit in the unused peripheral window below
    // the PCIe MMIO32 aperture, at the same SoC-relative offsets
    // gatehouse/dt/build_adt.py publishes (AES0/AES1/SEALED_PHYS); the devices
    // behind them are Trestle's to emulate (stage 2 traps them on the bring-up
    // machine, so their addresses stay clear of real devices).
    { "aes0",           0x03020000ull,         0x4000ull,    0x32 },
    { "aes1",           0x03032000ull,         0x4000ull,    0 },
    { "avp-sealed-registers", 0x03040000ull,   0x100ull,     0 },
    // Lantern's two paravirtual windows (gfx and the IOSurface mapper).  Stage 2
    // traps exactly these addresses, so this table and the page-table holes
    // have to agree; see build_adt.py's LANTERN_* and gatehouse/src/stage2.c.
    // The interrupt ids are raw GIC ids (0x31 = SPI 17, 0x30 = SPI 16), and the
    // node's "interrupts" is two cells because the GIC says #interrupt-cells=2.
    { "gfx",            0x03000000ull,         0x10000ull,   0x31 },
    { "iosurface-mapper", 0x03010000ull,       0x10000ull,   0x30 },
};

trestle_machine *trestle_machine_qemu_virt(void)
{
    static trestle_machine m;

    machine_seed_once();

    // Defaults for a tree built without a boot context (the model tests).
    // Gatehouse replaces them with the firmware map's largest usable run via
    // trestle_machine_set_memory() before trestle_main().  They match
    // gatehouse/dt/build_adt.py's RAM_BASE/RAM_SIZE template (the bring-up
    // QEMU MEM=6G).
    m.ram_base = 0x40000000ull;
    m.ram_size = 0x180000000ull;        // 6 GiB, the bring-up MEM=6G

    m.soc_base = 0x08000000ull;         // QEMU virt's GIC base
    m.soc_size = 0x38000000ull;         // up to the RAM base: the /arm-io window

    m.gic_dist_offset = 0x00000000ull;
    m.gic_dist_size = 0x00010000ull;
    // One 128 KiB redistributor frame per CPU: Apple's GICv3 driver refuses a
    // region whose size is not a multiple of 128K (AppleARMGICv3.cpp:182), and
    // the count is the machine's published CPU count.  QEMU's own region covers
    // its 123 possible vCPUs (0xF60000); describing just the frames we publish
    // keeps every byte of the region backed by a real redistributor.
    m.gic_redist_offset = 0x000a0000ull;
    m.gic_redist_size = 0x000c0000ull;  // cpu_count (6) * GICR_FRAME (0x20000)
    m.cpu_count = 6;

    // The GPEX root complex folds four INTx lines (INTA..INTD); see build_adt.py
    // PCIE_INTX_LINES.  Gatehouse reads this to rewrite the guest resolver's
    // line fold.
    m.intx_line_count = 4;

    m.windows = g_qemu_windows;
    m.window_count = TRESTLE_ARRAY_SIZE(g_qemu_windows);

    // The architected counter's frequency.  QEMU's `max` CPU clears
    // ARM_FEATURE_BACKCOMPAT_CNTFRQ, so this machine's CNTVCT runs at the
    // architectural 1 GHz, not the 62.5 MHz older QEMU used.  XNU reads this
    // value out of a machine description built from it (see TIMEBASE_HZ in
    // gatehouse/dt/build_adt.py for the whole path), so it must match the
    // counter the machine really runs or every kernel interval is scaled by
    // the error.  The AVP machine keeps the authentic 24 MHz.
    m.timebase_hz = 1000000000;

    // Gatehouse reserves this inside the boot-data window below
    // topOfKernelData (gh_panic_phys in gatehouse/main.c is the same value).
    m.panic_phys = 0x86804000ull;
    m.panic_size = 0x00080000ull;       // 512 KiB

    m.random_seed = g_seed;
    m.random_seed_size = sizeof(g_seed);
    m.identity = &g_identity;
    m.log_write = 0;
    return &m;
}

// ---------------------------------------------------------------------------
// The Apple virtual platform (VMA2MACOSAP).
//
// The windows are the offsets the reference device tree publishes -- they are
// relative to the SoC base, which is 0x10000000 on that platform -- and the
// devices behind them are the ones the AVP kexts bind to and Trestle has to
// emulate on real hardware.  The AVP's own panic port is the pvpanic-compatible
// device at 0x10070000.
// ---------------------------------------------------------------------------
static const trestle_machine_window g_avp_windows[] = {
    { "uart0",                0x10010000ull, 0x10000, 0 },
    { "pl031-rtc",            0x10050000ull, 0x1000,  0 },
    { "pl061-buttons",        0x10060000ull, 0x1000,  0x25 },
    { "pvpanic",              0x10070000ull, 0x1000,  0 },
    { "avp-rtc",              0x20240000ull, 0x1000,  0x33 },
    { "avp-ctrr",             0x20260000ull, 0x100,   0 },
    { "avp-sealed-registers", 0x20270000ull, 0x100,   0 },
    // The PCIe host bridge and the GIC's MSI frame.  The reference tree's
    // ECAM is 0x40000000 and its bus decodes 0x50000000 (hence the offsets
    // from the AVP's 0x10000000 SoC base), and its first INTx line is raw GIC
    // id 0x40.  The MSI frame is the GIC's third "reg" region: message-based
    // interrupts on this platform are a write of the SPI number to
    // frame+0x40, GICv2m-shaped, and "msi-frame-index" selects it.
    { "pcie",                 0x30000000ull, 0x10000000ull, 0x40 },
    { "pcie-mmio",            0x40000000ull, 0x2fff0000ull, 0 },
    { "gic-msi-frame",        0x0fff0000ull, 0x10000ull,   0 },
};

trestle_machine *trestle_machine_avp(void)
{
    static trestle_machine m;

    machine_seed_once();

    // RAM, the device tree's placement and the panic reservation are boot
    // facts: on this platform they come out of boot_args and Gatehouse fills
    // them in.  The defaults below match the reference platform's own
    // declarations so that a tree built without that context is still
    // well-formed.
    m.ram_base = 0x40000000ull;
    m.ram_size = 0x100000000ull;

    m.soc_base = 0x10000000ull;
    m.soc_size = 0x70000000ull;

    m.gic_dist_offset = 0x00000000ull;
    m.gic_dist_size = 0x01000000ull;
    // The reference platform declares 32 CPUs, so its redistributor region is
    // 32 * 128 KiB = 4 MiB (and therefore a multiple of 128K, as the driver
    // requires).  A port that publishes a different CPU count has to scale
    // this with it.
    m.gic_redist_offset = 0x00010000ull;
    m.gic_redist_size = 0x00400000ull;
    m.cpu_count = 32;                   // the reference platform's CPU count

    // The AVP gives every slot its own INTx line (its resolver adds the slot
    // with no fold), so the guest must not fold: 0 means "unique per slot".
    m.intx_line_count = 0;

    m.windows = g_avp_windows;
    m.window_count = TRESTLE_ARRAY_SIZE(g_avp_windows);

    m.timebase_hz = 24000000;

    m.panic_phys = 0;
    m.panic_size = 0;

    m.random_seed = g_seed;
    m.random_seed_size = sizeof(g_seed);
    m.identity = &g_identity;
    m.log_write = 0;
    return &m;
}

// The boot knows what memory the machine actually has; the description only
// knows what the machine usually has.  Keep the two coherent: DRAM is what
// boot_args says, and the /arm-io device window runs from the SoC base to the
// start of RAM (the tree's ranges property), so a machine that puts RAM
// somewhere else still resolves its device addresses.
void trestle_machine_set_memory(trestle_machine *m, u64 base, u64 size)
{
    if (m == 0 || size == 0)
        return;
    m->ram_base = base;
    m->ram_size = size;
    if (base > m->soc_base)
        m->soc_size = base - m->soc_base;
}

// The redistributor is a run of 128 KiB frames, one per CPU (AppleARMGICv3
// refuses a region that is not a multiple of 128K), so the count and the region
// move together.
void trestle_machine_set_cpus(trestle_machine *m, u32 count)
{
    if (m == 0 || count == 0)
        return;
    m->cpu_count = count;
    m->gic_redist_size = (u64)count * 0x20000ull;
}
