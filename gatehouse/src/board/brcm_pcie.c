// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/brcm_pcie.c - see brcm_pcie.h.  Register names and
// offsets are from Raspberry Pi's Linux tree, drivers/pci/controller/
// pcie-brcmstb.c, the "bcm2712_cfg" / pcie_offsets_bcm7712 entries.
#include "brcm_pcie.h"
#include "rpi_hw.h"

// BCM7712-layout register offsets.
#define MISC_RC_BAR1_CONFIG_LO        0x402c    // + 8 per BAR (BAR1..3)
// BCM2711 ("generic" layout): the inbound window is RC_BAR2, sized again in
// MISC_CTRL.SCB0_SIZE.  There is no UBUS remap.
#define MISC_MISC_CTRL                0x4008
#define  MISC_CTRL_SCB_ACCESS_EN      (1u << 12)
#define  MISC_CTRL_SCB0_SIZE_MASK     0xf8000000u
#define  MISC_CTRL_SCB0_SIZE_SHIFT    27
#define MISC_RC_BAR2_CONFIG_LO        0x4034
#define MISC_RC_BAR3_CONFIG_LO        0x403c
#define MISC_UBUS_BAR1_CONFIG_REMAP   0x40ac    // + 8 per BAR
#define  UBUS_REMAP_ACCESS_EN         (1u << 0)
#define MISC_CPU_2_PCIE_MEM_WIN0_LO   0x400c    // + 8 per window
#define MISC_CPU_2_PCIE_MEM_WIN0_HI   0x4010
#define MISC_MEM_WIN0_BASE_LIMIT      0x4070    // + 4 per window
#define  WIN_BASE_MASK                0x0000fff0u
#define  WIN_LIMIT_MASK               0xfff00000u
#define MISC_MEM_WIN0_BASE_HI         0x4080    // + 8 per window
#define MISC_MEM_WIN0_LIMIT_HI        0x4084
#define  WIN_HI_MASK                  0xffu
#define MISC_PCIE_STATUS              0x4068
#define  STATUS_PORT                  0x80      // 1 = root port
#define  STATUS_DL_ACTIVE             0x20
#define  STATUS_PHYLINKUP             0x10
#define EXT_CFG_INDEX                 0x9000
#define EXT_CFG_DATA                  0x8000

// Standard PCI config offsets.
#define PCI_VENDOR_ID     0x00
#define PCI_COMMAND       0x04
#define PCI_CLASS_REV     0x08
#define PCI_BAR0          0x10
#define PCI_PRIMARY_BUS   0x18
#define PCI_MEM_BASE      0x20
#define PCI_MEM_LIMIT     0x22
#define PCI_CMD_MEM       0x0002
#define PCI_CMD_MASTER    0x0004
#define PCI_CMD_INTX_DIS  0x0400

const brcm_pcie_cfg brcm_pcie_bcm2712_pcie1 = {
    .name = "bcm2712-pcie1",
    .rc_base = 0x1000110000ull,
    // dts: ranges <0x02000000 0x0 0x0  0x1b 0x0  0x0 0xfffffffc>
    .cpu_mem_base = 0x1b00000000ull,
    .pci_mem_base = 0,
    .mem_size = 0x01000000ull,              // 16 MiB is ample for one SSD
    // dts: dma-ranges <0x03000000 0x10 0x0  0x0 0x0  0x10 0x0>: PCI
    // 0x10_0000_0000 -> CPU 0, 64 GiB
    .dma_pci_base = 0x1000000000ull,
    .dma_size = 0x1000000000ull,
};

const brcm_pcie_cfg brcm_pcie_bcm2712_pcie2 = {
    .name = "bcm2712-pcie2-rp1",
    .rc_base = 0x1000120000ull,
    // dts: ranges <0x02000000 0x0 0x0  0x1f 0x0  0x0 0xfffffffc>.  RP1's BAR1
    // (its 4 MiB peripheral block, xHCI at +0x200000 / +0x300000) is the one
    // that matters; 64 MiB is generous.
    .cpu_mem_base = 0x1f00000000ull,
    .pci_mem_base = 0,
    .mem_size = 0x04000000ull,
    .dma_pci_base = 0x1000000000ull,
    .dma_size = 0x1000000000ull,
};

const brcm_pcie_cfg brcm_pcie_bcm2711 = {
    .name = "bcm2711-pcie",
    .rc_base = 0xfd500000ull,
    // dts: ranges <0x02000000 0x0 0xf8000000  0x6 0x0  0x0 0x04000000>
    .cpu_mem_base = 0x600000000ull,
    .pci_mem_base = 0xf8000000ull,
    .mem_size = 0x04000000ull,
    // PCI 0 -> CPU 0.  The window is 4 GiB, as the Pi 4 UEFI programs it, but
    // the bridge cannot reach past 3 GiB (dts dma-ranges); board_rpi.c checks
    // that every DMA buffer is below that.
    .dma_pci_base = 0,
    .dma_size = 0x100000000ull,
    .bcm2711 = 1,
};

static u32 rc_rd(const brcm_pcie *p, u32 off) { return rpi_rd32(p->cfg.rc_base + off); }
static void rc_wr(const brcm_pcie *p, u32 off, u32 v) { rpi_wr32(p->cfg.rc_base + off, v); }

// Config access to the root port itself (bus 0): its registers sit at the
// start of the controller window.
static u32 rp_rd32(const brcm_pcie *p, u32 reg) { return rc_rd(p, reg & ~3u); }
static void rp_wr32(const brcm_pcie *p, u32 reg, u32 v) { rc_wr(p, reg & ~3u, v); }

// Config access to a device behind the port: select it through the index
// register, then use the data window (the same indirection Linux's
// brcm_pcie_map_bus() uses).
static u32 ep_rd32(const brcm_pcie *p, u32 bus, u32 devfn, u32 reg)
{
    rc_wr(p, EXT_CFG_INDEX, (bus << 20) | (devfn << 12));
    return rc_rd(p, EXT_CFG_DATA + (reg & 0xffcu));
}

static void ep_wr32(const brcm_pcie *p, u32 bus, u32 devfn, u32 reg, u32 v)
{
    rc_wr(p, EXT_CFG_INDEX, (bus << 20) | (devfn << 12));
    rc_wr(p, EXT_CFG_DATA + (reg & 0xffcu), v);
}

static int link_is_up(const brcm_pcie *p)
{
    u32 st = rc_rd(p, MISC_PCIE_STATUS);

    return (st & STATUS_PORT) && (st & STATUS_DL_ACTIVE) &&
           (st & STATUS_PHYLINKUP);
}

static u32 ilog2_u64(u64 v)
{
    u32 n = 0;

    while (v > 1) {
        v >>= 1;
        n++;
    }
    return n;
}

// Inbound-BAR size encoding (brcm_pcie_encode_ibar_size()).
static u32 encode_ibar_size(u64 size)
{
    u32 l = ilog2_u64(size);

    if (l >= 12 && l <= 15)
        return (l - 12) + 0x1c;
    if (l >= 16 && l <= 36)
        return l - 15;
    return 0;                       // disabled
}

static void set_outbound_win(const brcm_pcie *p, u32 win, u64 cpu, u64 pci,
                             u64 size)
{
    u64 base_mb = cpu >> 20;
    u64 limit_mb = (cpu + size - 1) >> 20;
    u32 t;

    rc_wr(p, MISC_CPU_2_PCIE_MEM_WIN0_LO + win * 8, (u32)pci);
    rc_wr(p, MISC_CPU_2_PCIE_MEM_WIN0_HI + win * 8, (u32)(pci >> 32));

    t = rc_rd(p, MISC_MEM_WIN0_BASE_LIMIT + win * 4);
    t &= ~(WIN_BASE_MASK | WIN_LIMIT_MASK);
    t |= (u32)((base_mb << 4) & WIN_BASE_MASK);
    t |= (u32)((limit_mb << 20) & WIN_LIMIT_MASK);
    rc_wr(p, MISC_MEM_WIN0_BASE_LIMIT + win * 4, t);

    // The upper bits of the MB numbers: the low field holds 12 bits.
    t = rc_rd(p, MISC_MEM_WIN0_BASE_HI + win * 8);
    t = (t & ~WIN_HI_MASK) | (u32)((base_mb >> 12) & WIN_HI_MASK);
    rc_wr(p, MISC_MEM_WIN0_BASE_HI + win * 8, t);
    t = rc_rd(p, MISC_MEM_WIN0_LIMIT_HI + win * 8);
    t = (t & ~WIN_HI_MASK) | (u32)((limit_mb >> 12) & WIN_HI_MASK);
    rc_wr(p, MISC_MEM_WIN0_LIMIT_HI + win * 8, t);
}

// One inbound window "BAR1" mapping PCI [dma_pci_base, +size) to CPU 0.  On
// 7712-class controllers the matching UBUS remap register must be set too
// (set_inbound_win_registers(), soc_base == BCM7712 branch).
static void set_inbound_win(const brcm_pcie *p, u64 pci_base, u64 size,
                            u64 cpu_base)
{
    u32 lo = (u32)pci_base;

    lo = (lo & ~0x1fu) | encode_ibar_size(size);
    rc_wr(p, MISC_RC_BAR1_CONFIG_LO, lo);
    rc_wr(p, MISC_RC_BAR1_CONFIG_LO + 4, (u32)(pci_base >> 32));
    rc_wr(p, MISC_UBUS_BAR1_CONFIG_REMAP,
          ((u32)cpu_base & ~0xfffu) | UBUS_REMAP_ACCESS_EN);
    rc_wr(p, MISC_UBUS_BAR1_CONFIG_REMAP + 4, (u32)(cpu_base >> 32));
}

// PCI -> CPU 0 through RC_BAR2.  RC_BAR1 and RC_BAR3 are disabled so that no
// stale window overlaps it.
static void set_inbound_win_2711(const brcm_pcie *p, u64 pci_base, u64 size)
{
    u32 v;

    rc_wr(p, MISC_RC_BAR1_CONFIG_LO, 0);
    rc_wr(p, MISC_RC_BAR3_CONFIG_LO, 0);
    rc_wr(p, MISC_RC_BAR2_CONFIG_LO,
          ((u32)pci_base & ~0x1fu) | encode_ibar_size(size));
    rc_wr(p, MISC_RC_BAR2_CONFIG_LO + 4, (u32)(pci_base >> 32));
    v = rc_rd(p, MISC_MISC_CTRL);
    v &= ~MISC_CTRL_SCB0_SIZE_MASK;
    v |= (ilog2_u64(size) - 15u) << MISC_CTRL_SCB0_SIZE_SHIFT;
    v |= MISC_CTRL_SCB_ACCESS_EN;
    rc_wr(p, MISC_MISC_CTRL, v);
}

int brcm_pcie_match_xhci(u32 vendor_device, u32 class_code)
{
    (void)vendor_device;
    return class_code == 0x0c0330u;
}

int brcm_pcie_match_nvme(u32 vendor_device, u32 class_code)
{
    (void)vendor_device;
    return class_code == 0x010802u;
}

int brcm_pcie_match_rp1(u32 vendor_device, u32 class_code)
{
    (void)class_code;
    return (vendor_device & 0xffffu) == BRCM_VID_RP1 &&
           (vendor_device >> 16) == BRCM_DID_RP1;
}

// Size and place every memory BAR of the endpoint at bus 1, device 0.
static int assign_bars(brcm_pcie *p, const brcm_pcie_cfg *cfg, u64 win_base,
                       u64 win_limit)
{
    u64 cursor = win_base;
    int any = 0;

    ep_wr32(p, 1, 0, PCI_COMMAND, 0);               // decode off while sizing
    for (u32 i = 0; i < BRCM_PCIE_MAX_BARS; i++) {
        u32 off = PCI_BAR0 + 4u * i;
        u32 orig = ep_rd32(p, 1, 0, off), lo, hi = 0;
        u64 mask, size, addr;
        int is64;

        p->bar_cpu[i] = 0;
        p->bar_size[i] = 0;
        if (orig & 1u)
            continue;                               // I/O BAR: not ours
        ep_wr32(p, 1, 0, off, 0xffffffffu);
        lo = ep_rd32(p, 1, 0, off);
        if ((lo & ~0xfu) == 0) {
            ep_wr32(p, 1, 0, off, orig);
            continue;                               // unimplemented
        }
        is64 = ((orig >> 1) & 3u) == 2u;
        mask = lo & ~0xfull;
        if (is64 && i + 1 < BRCM_PCIE_MAX_BARS) {
            ep_wr32(p, 1, 0, off + 4, 0xffffffffu);
            hi = ep_rd32(p, 1, 0, off + 4);
            mask |= (u64)hi << 32;
            size = ~mask + 1;
        } else {
            size = (u64)(u32)(~(u32)mask + 1u);
        }
        if (size < 0x1000ull || (size & (size - 1)))
            return BRCM_E_BAR;
        addr = (cursor + size - 1) & ~(size - 1);
        if (addr + size - 1 > win_limit)
            return BRCM_E_BAR;
        ep_wr32(p, 1, 0, off, (u32)addr | (orig & 0xfu));
        if (is64)
            ep_wr32(p, 1, 0, off + 4, (u32)(addr >> 32));
        p->bar_size[i] = size;
        p->bar_cpu[i] = cfg->cpu_mem_base + (addr - cfg->pci_mem_base);
        cursor = addr + size;
        any = 1;
        if (is64)
            i++;                                    // the upper half
    }
    p->next_bar = cursor;
    return any ? 0 : BRCM_E_BAR;
}

int brcm_pcie_adopt(brcm_pcie *p, const brcm_pcie_cfg *cfg,
                    brcm_pcie_match_fn match)
{
    u32 id, cls, cmd;
    u64 win_base, win_limit;
    int rc;

    if (!p || !cfg || !match || !cfg->rc_base || !cfg->mem_size ||
        !cfg->dma_size || (cfg->cpu_mem_base & 0xfffffull))
        return BRCM_E_ARG;
    p->cfg = *cfg;
    p->vendor = p->device = p->class_code = 0;
    p->bar0_cpu = p->bar0_size = 0;
    for (u32 i = 0; i < BRCM_PCIE_MAX_BARS; i++)
        p->bar_cpu[i] = p->bar_size[i] = 0;

    // 1. Firmware must have trained the link; without it any config access
    //    to a downstream device is a CPU abort.
    if (!link_is_up(p))
        return BRCM_E_NOLINK;

    // 2. Address windows.  PCI memory below 1 MiB of the outbound window is
    //    left unused so a BAR is never assigned address 0.
    set_outbound_win(p, 0, cfg->cpu_mem_base, cfg->pci_mem_base,
                     cfg->mem_size);
    if (cfg->bcm2711)
        set_inbound_win_2711(p, cfg->dma_pci_base, cfg->dma_size);
    else
        set_inbound_win(p, cfg->dma_pci_base, cfg->dma_size, 0);

    // 3. The root port as a PCI-PCI bridge: buses 0 -> 1, memory window.
    //    Where the window does not start at PCI 0, the first BAR goes at its
    //    base.  That is where the Pi 4 UEFI puts the VL805, and its xHCI
    //    driver is still polling that address while we are under it.
    win_base = cfg->pci_mem_base ? cfg->pci_mem_base : 0x100000ull;
    win_limit = cfg->pci_mem_base + cfg->mem_size - 1;
    rp_wr32(p, PCI_PRIMARY_BUS, 0x00010100u);       // pri 0, sec 1, sub 1
    rp_wr32(p, PCI_MEM_BASE,
            (u32)(((win_base >> 16) & 0xfff0u) |
                  (((win_limit >> 16) & 0xfff0u) << 16)));
    cmd = rp_rd32(p, PCI_COMMAND);
    cmd |= PCI_CMD_MEM | PCI_CMD_MASTER;
    rp_wr32(p, PCI_COMMAND, cmd);

    // 4. The endpoint.  Only bus 1, device 0, function 0: a device directly
    //    on the link.  (A switch or multi-function bridge is not handled.)
    id = ep_rd32(p, 1, 0, PCI_VENDOR_ID);
    if ((id & 0xffffu) == 0xffffu || id == 0 || id == 0xffffffffu)
        return BRCM_E_NODEV;
    p->vendor = id & 0xffffu;
    p->device = id >> 16;
    cls = ep_rd32(p, 1, 0, PCI_CLASS_REV);
    p->class_code = cls >> 8;
    if (!match(id, p->class_code))
        return BRCM_E_NOMATCH;

    rc = assign_bars(p, cfg, win_base, win_limit);
    if (rc != 0)
        return rc;
    p->bar0_cpu = p->bar_cpu[0];
    p->bar0_size = p->bar_size[0];

    // Memory decode + bus master; INTx masked (the drivers poll).
    ep_wr32(p, 1, 0, PCI_COMMAND,
            PCI_CMD_MEM | PCI_CMD_MASTER | PCI_CMD_INTX_DIS);
    return 0;
}

int brcm_pcie_adopt_nvme(brcm_pcie *p, const brcm_pcie_cfg *cfg)
{
    int rc = brcm_pcie_adopt(p, cfg, brcm_pcie_match_nvme);

    // NVMe registers are a 64-bit BAR0 of at least 16 KiB.
    if (rc == 0 && (p->bar0_size < 0x4000ull || p->bar0_cpu == 0))
        return BRCM_E_BAR;
    return rc;
}
