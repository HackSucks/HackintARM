// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/brcm_pcie.h - the BCM2712 PCIe root complex, as far as
// a polled storage backend needs it.
//
// BCM2712 has three Synopsys-based PCIe controllers behind a Broadcom STB
// wrapper (Linux: pcie-brcmstb.c, "brcm,bcm2712-pcie"):
//     pcie0  0x10_00100000  not routed on Pi 5
//     pcie1  0x10_00110000  the external x1 connector (M.2 HAT / NVMe)
//     pcie2  0x10_00120000  the on-board RP1 southbridge (USB, Ethernet, GPIO)
//
// SCOPE.  This file ADOPTS a link that firmware already trained.  It does not
// do the cold bring-up (reset controller + PHY MDIO programming + PERST
// sequencing + link training): that is ~600 lines of PHY-specific code that
// cannot be validated without the board, and a half-right version fails by
// hanging.  What it does do, always and in this order:
//   1. confirm the controller is a root port with the link up;
//   2. program one outbound window (CPU -> PCI memory) and one inbound window
//      (PCI -> all of DRAM), so DMA addressing is known rather than assumed;
//   3. set up the root port's bridge window and enable it;
//   4. find the NVMe endpoint on bus 1, size and assign BAR0, enable memory
//      decode and bus mastering (INTx masked: the NVMe driver polls).
// Firmware must therefore have the link up (config.txt `dtparam=pciex1` for
// the Raspberry Pi firmware, or a UEFI that trains it for NVMe boot).
#ifndef GH_BOARD_BRCM_PCIE_H
#define GH_BOARD_BRCM_PCIE_H

#include "trestle.h"

typedef struct {
    const char *name;
    u64 rc_base;        // controller register window
    u64 cpu_mem_base;   // outbound: CPU address of the window ...
    u64 pci_mem_base;   // ... that maps to this PCI memory address
    u64 mem_size;       // size of the outbound window we program
    u64 dma_pci_base;   // inbound: PCI address that maps to CPU address 0
    u64 dma_size;       // inbound window size
    u8  bcm2711;        // BCM2711 register layout for the inbound window
} brcm_pcie_cfg;

#define BRCM_PCIE_MAX_BARS 6u

typedef struct {
    brcm_pcie_cfg cfg;
    u64 next_bar;       // next free PCI memory address for BAR assignment
    u32 vendor, device, class_code;
    u64 bar_cpu[BRCM_PCIE_MAX_BARS];    // CPU address of each assigned BAR
    u64 bar_size[BRCM_PCIE_MAX_BARS];   // 0 = absent / not a memory BAR
    u64 bar0_cpu;       // == bar_cpu[0], kept for the NVMe path
    u64 bar0_size;
} brcm_pcie;

// Does this endpoint (vendor | device << 16, class code 0xCCSSPP) belong to us?
typedef int (*brcm_pcie_match_fn)(u32 vendor_device, u32 class_code);

#define BRCM_VID_RP1   0x1de4u         // Raspberry Pi Ltd; RP1 is 1de4:0001
#define BRCM_DID_RP1   0x0001u

// BCM2712 controller tables.
extern const brcm_pcie_cfg brcm_pcie_bcm2712_pcie1;   // external connector
extern const brcm_pcie_cfg brcm_pcie_bcm2712_pcie2;   // RP1 (not driven here)

// Adopt the controller, find the endpoint at bus 1, device 0, function 0 that
// `match` accepts, and assign every memory BAR it has (64-bit BARs included)
// inside the outbound window, in BAR order, naturally aligned.  Memory decode
// and bus mastering are enabled with INTx masked.  Returns 0 or a BRCM_E_*.
int brcm_pcie_adopt(brcm_pcie *p, const brcm_pcie_cfg *cfg,
                    brcm_pcie_match_fn match);

// Match helpers.
int brcm_pcie_match_nvme(u32 vendor_device, u32 class_code);
int brcm_pcie_match_rp1(u32 vendor_device, u32 class_code);
int brcm_pcie_match_xhci(u32 vendor_device, u32 class_code);    // Pi 4 VL805

// BCM2711's only controller.  Carries the VL805 on a Pi 4B/400, or whatever
// is in a CM4 carrier's x1 slot.
extern const brcm_pcie_cfg brcm_pcie_bcm2711;

// Adopt the controller and bring the NVMe endpoint on bus 1 to the point
// where BAR0 is mapped at p->bar0_cpu.  Returns 0 or a BRCM_E_* code.
int brcm_pcie_adopt_nvme(brcm_pcie *p, const brcm_pcie_cfg *cfg);

// The offset to add to a CPU physical address to get the address the endpoint
// must DMA to (inbound window).
static inline u64 brcm_pcie_dma_offset(const brcm_pcie *p)
{
    return p->cfg.dma_pci_base;
}

#define BRCM_E_ARG      (-1)
#define BRCM_E_NOLINK   (-2)   // not a root port, or link not up: firmware
                               // did not train it (cold bring-up not done)
#define BRCM_E_NODEV    (-3)   // nothing answers at bus 1, device 0
#define BRCM_E_NOMATCH  (-4)   // endpoint is not the one asked for
#define BRCM_E_NOTNVME  BRCM_E_NOMATCH   // (NVMe path: not class 01:08:02)
#define BRCM_E_BAR      (-5)   // BAR0 not a usable memory BAR

#endif // GH_BOARD_BRCM_PCIE_H
