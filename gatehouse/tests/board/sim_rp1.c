// SPDX-License-Identifier: GPL-2.0-or-later
// Model of the BCM2712 PCIe controller (link status, window registers, root-
// port and indirect endpoint config access) with a configurable multi-BAR
// endpoint on bus 1: used for RP1 (1de4:0001, BAR1 = the 4 MiB peripheral
// block).  The endpoint's BARs are sized and assigned through config space
// exactly as a real device's would be.
#include "hosttest.h"
#include "brcm_pcie.h"

typedef struct { uint64_t size; int is64, io; uint64_t addr; int sizing_lo, sizing_hi; } bar_t;

typedef struct sim_rp1 {
    mmio_dev rc;
    brcm_pcie_cfg cfg;
    uint32_t rcreg[0x9310 / 4];
    int link_up, present;
    uint32_t ep_index, vid_did, class_rev, ep_cmd;
    bar_t bar[6];
} sim_rp1;

#define RC(s, off) ((s)->rcreg[(off) / 4])

static uint32_t bar_rd(sim_rp1 *s, unsigned reg)
{
    unsigned i = (reg - 0x10) / 4;
    bar_t *b = &s->bar[i];

    if (i > 0 && s->bar[i - 1].is64 && s->bar[i - 1].size) {        // upper half
        bar_t *lo = &s->bar[i - 1];
        return lo->sizing_hi ? (uint32_t)(~(lo->size - 1) >> 32) : (uint32_t)(lo->addr >> 32);
    }
    if (!b->size)
        return 0;
    if (b->io)
        return (uint32_t)(b->addr | 1u);
    if (b->sizing_lo)
        return (uint32_t)(~(b->size - 1) & 0xfffffff0u) | (b->is64 ? 4u : 0u);
    return (uint32_t)b->addr | (b->is64 ? 4u : 0u);
}

static void bar_wr(sim_rp1 *s, unsigned reg, uint32_t v)
{
    unsigned i = (reg - 0x10) / 4;
    bar_t *b = &s->bar[i];

    if (i > 0 && s->bar[i - 1].is64 && s->bar[i - 1].size) {
        bar_t *lo = &s->bar[i - 1];
        if (v == 0xffffffffu) lo->sizing_hi = 1;
        else { lo->sizing_hi = 0; lo->addr = (lo->addr & 0xffffffffull) | ((uint64_t)v << 32); }
        return;
    }
    if (!b->size)
        return;
    if (v == 0xffffffffu) { b->sizing_lo = 1; return; }
    b->sizing_lo = 0;
    b->addr = (b->addr & ~0xffffffffull) | (v & ~0xfu);
}

static uint32_t ep_rd(sim_rp1 *s, uint32_t reg)
{
    if (!s->present) return 0xffffffffu;
    if (reg == 0x00) return s->vid_did;
    if (reg == 0x04) return s->ep_cmd;
    if (reg == 0x08) return s->class_rev;
    if (reg >= 0x10 && reg <= 0x24) return bar_rd(s, reg);
    return 0;
}

static void ep_wr(sim_rp1 *s, uint32_t reg, uint32_t v)
{
    if (reg == 0x04) s->ep_cmd = v;
    if (reg >= 0x10 && reg <= 0x24) bar_wr(s, reg, v);
}

static uint32_t rc_rd(void *self, uint64_t off, unsigned w)
{
    sim_rp1 *s = self;

    (void)w;
    if (off == 0x4068) return s->link_up ? 0xb0u : 0x80u;
    if (off >= 0x8000 && off < 0x9000) {
        if (!s->link_up) { printf("  FAIL: endpoint config access with link down\n"); ht_failures++; return 0xffffffffu; }
        return s->ep_index == (1u << 20) ? ep_rd(s, (uint32_t)(off - 0x8000)) : 0xffffffffu;
    }
    return off < 0x9310 ? RC(s, off) : 0;
}

static void rc_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_rp1 *s = self;

    (void)w;
    if (off == 0x9000) { s->ep_index = v; return; }
    if (off >= 0x8000 && off < 0x9000) {
        if (s->link_up && s->ep_index == (1u << 20)) ep_wr(s, (uint32_t)(off - 0x8000), v);
        return;
    }
    if (off < 0x9310) RC(s, off) = v;
}

sim_rp1 *sim_rp1_new(const brcm_pcie_cfg *cfg)
{
    sim_rp1 *s = calloc(1, sizeof(*s));

    s->cfg = *cfg;
    s->link_up = 1;
    s->present = 1;
    s->vid_did = 0x00011de4u;                       // 1de4:0001
    s->class_rev = 0x02800000u;                     // network/other: RP1 is a multi-function ASIC
    // BAR slots as Linux numbers them (resource index == config slot):
    // slot 0 a 16 KiB 32-bit BAR, slot 1 the 4 MiB peripheral block (64-bit, so
    // slot 2 is its upper half), slot 3 a 64 KiB 32-bit BAR.
    s->bar[0] = (bar_t){ 0x4000, 0, 0, 0, 0, 0 };
    s->bar[1] = (bar_t){ 0x400000, 1, 0, 0, 0, 0 };
    s->bar[3] = (bar_t){ 0x10000, 0, 0, 0, 0, 0 };
    s->rc = (mmio_dev){ cfg->rc_base, 0x9310, rc_rd, rc_wr, s };
    ht_register(&s->rc);
    return s;
}

void sim_rp1_link(sim_rp1 *s, int up) { s->link_up = up; }
void sim_rp1_present(sim_rp1 *s, int p) { s->present = p; }
void sim_rp1_ids(sim_rp1 *s, uint32_t vid_did, uint32_t class_rev) { s->vid_did = vid_did; s->class_rev = class_rev; }
void sim_rp1_set_bar(sim_rp1 *s, int i, uint64_t size, int is64, int io)
{
    memset(&s->bar[i], 0, sizeof(bar_t));
    s->bar[i].size = size; s->bar[i].is64 = is64; s->bar[i].io = io;
}
uint64_t sim_rp1_bar_addr(sim_rp1 *s, int i) { return s->bar[i].addr; }
uint32_t sim_rp1_ep_cmd(sim_rp1 *s) { return s->ep_cmd; }
