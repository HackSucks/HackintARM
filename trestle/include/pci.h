// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/pci.h - the virtual PCIe root complex.
//
// The root complex is a DesignWare/GPEX-shaped ECAM + BAR window model.  It
// does not depend on the board's real host bridge: a machine gives it an ECAM
// and decode windows, macOS's AppleVirtualPlatformPCIE enumerates it, and the
// endpoints on bus 0 are Trestle device models.  A virtio endpoint is just a
// trestle_pci_dev with a BAR and an MMIO callback; see virtio.h.
//
// The host bridge function (0:0.0) is synthesised here with the same IDs QEMU
// GPEX publishes (1b36:0008, subsystem 1af4:1100).  Standard PCI config
// space, BAR sizing/probing, MSI-X tables and INTx folding are handled here so
// device models only implement their own BAR registers.
#ifndef TRESTLE_PCI_H
#define TRESTLE_PCI_H

#include "trestle.h"

#define TRESTLE_PCI_MAX_DEVS   16
#define TRESTLE_PCI_MAX_BARS   6
#define TRESTLE_PCI_MAX_MSIX   8
#define TRESTLE_PCI_CFG_SIZE   256

struct trestle_pci_host;
typedef struct trestle_pci_host trestle_pci_host;
struct trestle_pci_dev;
typedef struct trestle_pci_dev trestle_pci_dev;

// Platform hooks.  Everything else is device-independent.
typedef struct {
    // Deliver an MSI-X vector: write `data` to the guest-programmed address.
    void (*msi)(void *ctx, u64 addr, u32 data);
    // Drive an INTx line (raw GIC id) level high/low.
    void (*intx)(void *ctx, u32 irq, int level);
    // A BAR was assigned (or moved) to [base, base + size).  The platform
    // leaves that range out of stage 2 so the access traps back here.
    void (*bar_map)(void *ctx, u64 base, u64 size);
    void *ctx;
} trestle_pci_ops;

struct trestle_pci_dev {
    const char *name;

    // 256-byte config space template.  The generic root complex owns the
    // header fields it must interpret (command/status, BARs, MSI-X control);
    // everything else is plain storage the device may keep up to date.
    u8 config[TRESTLE_PCI_CFG_SIZE];

    u32 bar_size[TRESTLE_PCI_MAX_BARS];
    u64 bar_base[TRESTLE_PCI_MAX_BARS];
    u8  bar_flags[TRESTLE_PCI_MAX_BARS]; // low type bits: 4=64-bit, 8=pref
    u8  bar_is64[TRESTLE_PCI_MAX_BARS];
    u8  bar_probe[TRESTLE_PCI_MAX_BARS];

    // MSI-X capability / table, when the device has one.
    u16 msix_cap;       // config-space offset, 0 when absent
    u8  msix_bar;       // BAR holding the table and PBA
    u32 msix_table_off;
    u32 msix_pba_off;
    u16 msix_vectors;
    u32 msix_table[TRESTLE_PCI_MAX_MSIX][4]; // addr_lo, addr_hi, data, ctrl
    u32 msix_pending;   // PBA bits

    u8 intx_pin;        // 1 = INTA, ...
    int intx_asserted;
    int slot;
    int fn;

    // BAR MMIO.  `off` is relative to the start of the selected BAR.
    trestle_status (*bar_read)(trestle_pci_dev *dev, u8 bar, u64 off,
                               u32 size, u64 *value);
    trestle_status (*bar_write)(trestle_pci_dev *dev, u8 bar, u64 off,
                                u32 size, u64 value);
    void (*reset)(trestle_pci_dev *dev);

    trestle_pci_host *host;
};

struct trestle_pci_host {
    u64 ecam_base;
    u64 ecam_size;
    u64 mmio_base;
    u64 mmio_size;
    u64 mmio64_base;
    u64 mmio64_size;
    u32 intx_base;
    u32 intx_lines;
    int passthrough;

    trestle_pci_ops ops;

    trestle_pci_dev *devs[TRESTLE_PCI_MAX_DEVS];
    u32 dev_count;
};

void trestle_pci_host_init(trestle_pci_host *h,
                           u64 ecam_base, u64 ecam_size,
                           u64 mmio_base, u64 mmio_size,
                           u64 mmio64_base, u64 mmio64_size,
                           u32 intx_base, u32 intx_lines,
                           int passthrough);

// Add a function on bus 0.  The device's config template and BAR sizes have
// already been filled; the caller keeps the storage alive.
trestle_status trestle_pci_host_add(trestle_pci_host *h, trestle_pci_dev *dev,
                                    int slot, int fn);

// Does this physical address belong to the root complex (ECAM or a virtual
// function's assigned BAR)?  Used by the trap layer to route quickly.
int trestle_pci_host_owns(const trestle_pci_host *h, u64 addr);

// ECAM config access.  Returns 1 when handled (virtual function or forwarded
// host function), 0 when the address is not ours.
int trestle_pci_config_read(trestle_pci_host *h, u32 bus, u32 dev, u32 fn,
                            u32 off, u32 size, u64 *value);
int trestle_pci_config_write(trestle_pci_host *h, u32 bus, u32 dev, u32 fn,
                             u32 off, u32 size, u64 value);

// BAR MMIO access (address is absolute physical).  Returns 1 when handled.
int trestle_pci_host_mmio(trestle_pci_host *h, u64 addr, u32 size,
                          int is_write, u64 *value);

// Fill the standard header and capability-list pointer for an endpoint.
void trestle_pci_make_endpoint(trestle_pci_dev *dev,
                               u16 vendor, u16 device,
                               u8 class_code, u8 subclass, u8 prog_if,
                               u8 revision, u16 subsys_vendor, u16 subsys);

// Raise a device interrupt on MSI-X `vector`, or INTx when MSI-X is absent
// or disabled.  MSI-X vectors that are masked stay pending in the PBA and
// fire when the guest unmasks them.
void trestle_pci_raise(trestle_pci_dev *dev, u16 vector);
void trestle_pci_intx_deassert(trestle_pci_dev *dev);

#endif // TRESTLE_PCI_H
