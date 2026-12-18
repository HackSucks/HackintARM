// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/trestle.h - core types for the Trestle platform.
//
// Trestle is the HackintARM platform layer.  It provides the Apple virtual
// platform ("AVP") semantics that XNU expects on machines that are not Apple
// Silicon: the device tree, the platform devices, and the services the kernel
// looks up by name or by device-tree path.  It is deliberately freestanding
// and machine-portable -- see docs/design.md.
//
// The split is the point of the design:
//
//   * a *device model* implements one piece of the platform (a real PL031, a
//     power manager, a panic device) and knows nothing about where it lives;
//   * the *machine description* says where each device's registers are, how
//     much RAM the machine has, where the SoC window starts, and what the
//     machine calls itself;
//   * the *platform* owns the registry and the device tree, and is the only
//     thing that knows both halves.
//
// Moving Trestle to another machine is therefore a new machine description,
// not a new set of device models.
#ifndef TRESTLE_H
#define TRESTLE_H

typedef unsigned char      u8;
typedef signed char        s8;
typedef unsigned short     u16;
typedef signed short       s16;
typedef unsigned int       u32;
typedef signed int         s32;
// Fixed-width on every ABI, not "whatever long is": the same objects are
// built for aarch64 ELF (the bring-up library) and aarch64 COFF (linked
// into the UEFI boot image), and those disagree on long.
typedef unsigned long long u64;
typedef signed long long   s64;
typedef unsigned long long usize;

#define TRESTLE_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define TRESTLE_UNUSED(x)     ((void)(x))

typedef enum {
    TRESTLE_OK = 0,
    TRESTLE_ERR_INVAL,       // bad argument
    TRESTLE_ERR_NOMEM,       // out of space
    TRESTLE_ERR_NOTFOUND,    // no such device/node
    TRESTLE_ERR_NOTSUP,      // unsupported operation
} trestle_status;

// The device tree builder (include/adt.h).  Devices publish their nodes into
// it; the platform owns it.
struct trestle_adt;
typedef struct trestle_adt trestle_adt;

// A window of MMIO the machine provides for a named device.  `offset` is
// relative to the SoC base -- that is the form /arm-io "ranges" publishes and
// the form every device-tree "reg" in Apple's trees uses -- and `irq` is the
// GIC interrupt id (0 when the device publishes none).
typedef struct {
    const char *name;        // the device-tree node name, e.g. "pl031-rtc"
    u64         offset;      // from soc_base
    u64         size;
    u32         irq;
} trestle_machine_window;

// One cluster of CPUs.  A homogeneous machine leaves the machine's table NULL
// and the platform lays its CPUs out as one linear cluster (what the AVP
// describes).  A heterogeneous SoC lists its clusters: each CPU node then gets
// the MPIDR affinity level 1 for its cluster, and the Apple topology
// properties (die-cluster-id, cluster-core-id, and cluster-type/l2-cache-size
// when the machine supplies them) that XNU's ml_parse_cpu_topology() reads.
typedef struct {
    const char *name;          // "efficiency"/"performance", for logs
    u32         first_cpu;     // linear CPU index of the cluster's first CPU
    u32         count;
    u32         aff1;          // MPIDR_EL1 affinity level 1 (the cluster id)
    u32         cpu_version;
    u32         frequency_hz;  // 0 -> the machine's timebase
    const char *const *compatible;
    u32         compatible_count;
    const char *type;          // "cluster-type"; NULL omits it
    const char *state;         // "running"/"waiting"; NULL = boot CPU only
    u32         die;           // "die-cluster-id"
    u32         l2_cache_size; // "l2-cache-size"; 0 omits it
} trestle_cpu_cluster;

// The machine's identity, as the platform expert publishes it
// (IOPlatformSerialNumber, hw.model, ...).  iBoot fills these in from the
// syscfg region on a real Apple machine; a machine port supplies its own.
typedef struct {
    const char *model;
    const char *target_type;
    const char *target_sub_type;
    const char *manufacturer;
    const char *device_tree_tag;
    const char *serial_number;
    const char *mlb_serial_number;
    const char *region_info;
    const char *model_number;
    const char *config_number;
    const char *regulatory_model_number;
    const char *country_of_origin;
    const char *model_config;
    const char *secure_root_prefix;
    const char *time_stamp;
    // The kernel command line, published on /chosen.
    const char *boot_args;
    // The UUID of the volume the machine boots from, published on /chosen as
    // "boot-uuid".  This is a boot policy value rather than a property of the
    // silicon: iBoot selects the boot volume and hands its UUID to the kernel,
    // which is how IOKitBSDInit (IOKit/IOKitBSDInit.cpp) locates the root media
    // -- it waits for an IOMedia whose UUID matches, and when none ever does it
    // writes "boot-picker-bringup-reason" to NVRAM and parks in the boot
    // picker.  A port supplies the UUID of whatever it boots from; a 36
    // character string (the kernel truncates the value at 37 bytes).
    const char *boot_uuid;
    // /product's identity; see the platform nodes.
    const char *product_name;
    const char *unique_model;
    const char *fdr_product_type;
} trestle_machine_identity;

// The machine Trestle is running on.  Everything a device model needs to know
// about the machine arrives through here; a device never reaches for a fixed
// physical address itself.
typedef struct {
    u64  ram_base;
    u64  ram_size;

    // Where the platform hands XNU its device tree, and how big it is.
    u64  dt_base;
    u64  dt_size;
    u64  dt_capacity;

    // gPESoCBasePhys: the base of the SoC's device window.  Every device's
    // "reg" offset is relative to this, and pe_identify_machine() reads it out
    // of /arm-io "ranges".
    u64  soc_base;
    u64  soc_size;

    // The interrupt controller's two regions, as offsets from soc_base:
    // pe_init_fiq() maps exactly these two out of /arm-io/gic's "reg".  On a
    // GICv3 those are the distributor and the redistributor; on a GICv2 the
    // second region is the banked CPU interface and gic_cpu_* is set instead.
    u64  gic_dist_offset;
    u64  gic_dist_size;
    u64  gic_redist_offset;
    u64  gic_redist_size;
    u32  gic_version;         // 2 or 3
    u64  gic_cpu_offset;      // GICv2 CPU interface; 0 on a GICv3
    u64  gic_cpu_size;

    // How many CPUs the platform publishes.  One "cpuN" node is built per CPU,
    // and the count also sizes the GIC redistributor region (one 128 KiB frame
    // per CPU) and the cpus= boot argument, so the three always agree.
    u32  cpu_count;

    // The CPU topology.  NULL means one implicit linear cluster; a
    // heterogeneous machine lists its clusters here.
    const trestle_cpu_cluster *cpu_clusters;
    usize                       cpu_cluster_count;

    // How many INTx lines the root complex folds a slot onto, published as
    // /arm-io/pcie "interrupt-line-count".  A standard four-line complex makes
    // a device in slot >= 4 share the line of the slot four below; 0 means the
    // machine gives every slot its own line and the guest must not fold.
    u32  intx_line_count;

    // Bring-up switch for a machine whose host physical ECAM already exists:
    // the virtual root complex owns its virtual functions and forwards every
    // other config access to the ECAM at the same address.  Boards present
    // real hardware as virtio functions and leave this zero.
    int  pcie_passthrough;

    const trestle_machine_window *windows;
    usize                         window_count;

    // The architected-timer frequency the CPU nodes declare.
    u32  timebase_hz;

    // The panic log the platform reserved: published as /pram's "reg" and as
    // /chosen "embedded-panic-log-size".
    u64  panic_phys;
    u64  panic_size;

    // Boot entropy.  PE_get_random_seed() panics when this is absent, empty or
    // all zero, and its consumer wants the full 256 bytes.
    const u8 *random_seed;
    usize     random_seed_size;

    const trestle_machine_identity *identity;

    // Platform log sink (may be NULL).
    void (*log_write)(const char *message);
} trestle_machine;

// Find a device's MMIO window in the machine description, or NULL.
const trestle_machine_window *trestle_machine_find_window(const trestle_machine *m,
                                                     const char *name);

// The offset of a window from the SoC base, or 0 when the machine has no such
// window.
u64 trestle_machine_window_offset(const trestle_machine *m, const char *name);

struct trestle_platform;

// A device model.  Every model implements the same contract regardless of the
// machine it runs on; the *transport* (EL2 trap, MMIO window, ...) is supplied
// by the platform, not the device.
typedef struct trestle_device {
    const char             *name;
    trestle_status        (*init)(struct trestle_device *dev,
                                  const trestle_machine *m);
    // Publish this device's device-tree nodes and properties.  The device adds
    // nodes wherever they belong (usually under /arm-io, /chosen or /product),
    // using the builder's path lookups; it must tolerate the machine not
    // having the hardware it models.
    trestle_status        (*adt_contribute)(struct trestle_device *dev,
                                            trestle_adt *adt);
    // MMIO access, `addr` being the physical address of the access.  Devices
    // that are not memory mapped leave these NULL.
    trestle_status        (*mmio_read)(struct trestle_device *dev, u64 addr,
                                       usize size, u64 *value);
    trestle_status        (*mmio_write)(struct trestle_device *dev, u64 addr,
                                        usize size, u64 value);
    void                  (*deinit)(struct trestle_device *dev);
} trestle_device;

// Platform registry.  Platforms are little more than an ordered list of
// devices plus the machine description.
typedef struct trestle_platform {
    const trestle_machine          *machine;
    const trestle_device          **devices;
    usize                           count;
    usize                           capacity;
} trestle_platform;

trestle_status trestle_platform_init(trestle_platform *p,
                                     const trestle_machine *m,
                                     const trestle_device **devices,
                                     usize capacity);
trestle_status trestle_platform_register(trestle_platform *p,
                                         const trestle_device *dev);
trestle_status trestle_platform_start(trestle_platform *p);

// Have every registered device publish its nodes into `adt`.
trestle_status trestle_platform_contribute(const trestle_platform *p,
                                           trestle_adt *adt);

// Entry point.  Called once the machine description is known, before XNU runs.
// Builds the platform's device tree into machine->dt_base (bounded by
// dt_capacity) and returns its serialised size in *written_out, which the
// caller needs for boot_args->deviceTreeSize.  written_out may be null.
trestle_status trestle_main(const trestle_machine *machine, usize *written_out);

#endif // TRESTLE_H
