// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/board_rpi.h - Raspberry Pi board hooks for Gatehouse.
#ifndef GH_BOARD_RPI_H
#define GH_BOARD_RPI_H

#include "efi.h"
#include "trestle.h"
#include "pci.h"
#include "cpu_topology.h"

// Call once from efi_main() after the system table is known, before
// gh_pci_init(): finds the firmware device tree and identifies the board.
void gh_board_rpi_early(EFI_SYSTEM_TABLE *st);

// Whether the firmware published an EFI_DTB_TABLE_GUID configuration table.
// A Pi UEFI left in ACPI (System Table) mode does not, and board detection
// cannot work without it.
int gh_board_rpi_dtb_present(void);

// The CPU topology found in the firmware device tree, or NULL when the board
// was not identified or its tree published no usable CPU nodes.  Gatehouse
// uses this to rewrite /cpus, the GIC geometry and cpus= at boot.
const gh_cpu_topology *gh_board_rpi_cpu_topology(void);

// Call from gh_pci_init() once the virtual root complex exists: registers the
// board's physical devices as virtio functions on the virtual bus: storage
// (virtio-blk) and USB input (virtio-input).  Returns the number of functions
// added (0 on a non-Pi machine).
int gh_board_rpi_register_devices(trestle_pci_host *host);

// Service the board's polled hardware: drain the USB controllers, decode HID
// reports, and hand events to the guest.  Called from gh_pci_poll() with the
// PCI lock held, from every place EL2 gets control (idle WFI trap, virtual
// PCI access).  Rate-limited and cheap when idle; never logs.
void gh_board_rpi_poll(void);

#endif // GH_BOARD_RPI_H
