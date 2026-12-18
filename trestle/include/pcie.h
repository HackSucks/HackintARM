// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/pcie.h - the PCIe host bridge.
//
// The AVP's PCIe host is what the root disk is behind.  XNU's storage stack is
// AppleVirtIOStorageDevice sitting on AppleVirtIOTransport, and the transport
// that publishes it matches the *generic* virtio PCI ids (AppleVirtIOBlock
// carries IOVirtIOPrimaryMatch = 0x00021af4, i.e. virtio device type 2 vendor
// 0x1af4), so the disk itself is an ordinary virtio-blk.  What has to be right
// is the bridge: AppleVirtualPlatformPCIE matches a /arm-io child whose
// "compatible" is "pcie,vmapple1", maps its "reg" as the ECAM, takes its
// decode windows from "ranges", takes the first INTx GIC id from
// "interrupt-base", and resolves "device-interrupt-parent" to register the
// interrupt.
//
// The ADT node publishes the machine's ECAM, decode windows and interrupt
// geometry.  The runtime model in pci.c is the DesignWare/GPEX-shaped root
// complex itself: config space, BAR sizing/routing, MSI-X and INTx, with
// virtio endpoints added by Trestle device classes.  Gatehouse routes trapped
// ECAM/BAR accesses into it and leaves assigned BAR ranges out of stage 2.
// The QEMU bring-up machine can forward unowned config accesses to its GPEX
// with [pcie] passthrough = true; boards leave that off and expose their
// hardware as virtual functions.  A machine with no "pcie" window publishes
// nothing.
#ifndef TRESTLE_PCIE_H
#define TRESTLE_PCIE_H

#include "trestle.h"
#include "pci.h"

typedef struct {
    trestle_device device;

    // From the machine description.  Offsets are relative to the SoC base
    // (what "reg" and "ranges" publish); the CPU-side base is absolute.
    u64 ecam_offset;
    u64 ecam_size;
    u64 mmio_offset;
    u64 mmio_size;
    u64 mmio_pci_base;      // the CPU/PCI absolute base of that window
    u64 mmio64_offset;      // the 64-bit aperture highmem adds; 0 when none
    u64 mmio64_size;
    u64 mmio64_pci_base;
    u64 msi_frame_offset;
    u64 msi_frame_size;
    u32 intx_base;          // raw GIC id of INTx pin 0, e.g. 35 or 0x40
    u32 intx_line_count;    // 4 when the root complex folds a slot onto a line

    // The runtime root complex (ECAM/config, BARs, virtio functions).
    trestle_pci_host host;
} trestle_pcie;

// Install the model.  Nothing to configure: the windows come from the machine.
trestle_status trestle_pcie_install(trestle_pcie *pcie);

// Device contract: resolve this machine's windows and publish the node.
trestle_status trestle_pcie_start(trestle_device *dev,
                                  const trestle_machine *m);
trestle_status trestle_pcie_contribute(trestle_device *dev, trestle_adt *adt);

#endif // TRESTLE_PCIE_H
