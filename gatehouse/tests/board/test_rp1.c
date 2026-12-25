// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: RP1 adoption through brcm_pcie, then the xHCI driver running on
// the xHCI simulator mapped where the adopted BAR1 puts it (+0x200000).
#include "sim_xhci.h"
#include "brcm_pcie.h"
#include "xhci_poll.h"
#include "rpi_hw.h"

typedef struct sim_rp1 sim_rp1;
sim_rp1 *sim_rp1_new(const brcm_pcie_cfg *cfg);
void sim_rp1_link(sim_rp1 *s, int up);
void sim_rp1_present(sim_rp1 *s, int p);
void sim_rp1_ids(sim_rp1 *s, uint32_t vid_did, uint32_t class_rev);
void sim_rp1_set_bar(sim_rp1 *s, int i, uint64_t size, int is64, int io);
uint64_t sim_rp1_bar_addr(sim_rp1 *s, int i);
uint32_t sim_rp1_ep_cmd(sim_rp1 *s);

static brcm_pcie g_pcie;
static xhci g_x;

static const uint8_t kbd_cfg[] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 1, 1, 0,
    9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0,
    7, 5, 0x81, 3, 8, 0, 10 };

typedef struct { int n, kind; uint8_t d[8]; } cap_t;
static void cb(void *c, int kind, const u8 *d, u32 len)
{
    cap_t *x = c;
    x->n++;
    x->kind = kind;
    memcpy(x->d, d, len > 8 ? 8 : len);
}

static void t_adopt_and_usb(void)
{
    const brcm_pcie_cfg *c = &brcm_pcie_bcm2712_pcie2;
    sim_rp1 *rp1;
    sim_xhci *xs;
    sim_usb kbd;
    cap_t cap;
    uint64_t bar1;

    printf("RP1: adopt pcie2, find BAR1, run the xHCI driver on it\n");
    ht_reset();
    memset(&cap, 0, sizeof(cap));
    memset(&g_x, 0, sizeof(g_x));
    rp1 = sim_rp1_new(c);
    // Window starts at PCI 1 MiB: slot0 16K @1M, slot1 4M @4M, slot3 64K @8M.
    xs = sim_xhci_new(c->cpu_mem_base + 0x400000 + 0x200000, c->dma_pci_base, 32, 1, 2);

    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == 0);
    CHECK(g_pcie.vendor == 0x1de4 && g_pcie.device == 0x0001);
    CHECK(g_pcie.bar_size[0] == 0x4000 && g_pcie.bar_size[1] == 0x400000 && g_pcie.bar_size[3] == 0x10000);
    CHECK(g_pcie.bar_size[2] == 0 && g_pcie.bar_size[4] == 0);              // 64-bit upper half is not a BAR
    CHECK(g_pcie.bar_cpu[1] == c->cpu_mem_base + 0x400000);
    CHECK((g_pcie.bar_cpu[1] & (g_pcie.bar_size[1] - 1)) == 0);             // naturally aligned
    CHECK(g_pcie.bar_cpu[0] + g_pcie.bar_size[0] <= g_pcie.bar_cpu[1]);     // no overlap
    CHECK(g_pcie.bar_cpu[1] + g_pcie.bar_size[1] <= g_pcie.bar_cpu[3]);
    CHECK(sim_rp1_bar_addr(rp1, 1) == 0x400000);
    CHECK((sim_rp1_ep_cmd(rp1) & 0x0406) == 0x0406);                        // MEM | MASTER | INTx off
    CHECK(brcm_pcie_dma_offset(&g_pcie) == 0x1000000000ull);

    bar1 = g_pcie.bar_cpu[1];
    CHECK(bar1 + 0x200000 == c->cpu_mem_base + 0x600000);                   // where the xHCI sim lives
    memset(&kbd, 0, sizeof(kbd));
    kbd.speed = 2; kbd.cfg_desc = kbd_cfg; kbd.cfg_len = sizeof(kbd_cfg);
    kbd.dev_desc[0] = 18; kbd.dev_desc[1] = 1; kbd.dev_desc[2] = 0; kbd.dev_desc[3] = 2; kbd.dev_desc[7] = 8;
    sim_xhci_attach(xs, 1, &kbd);

    g_x.dwc3 = 1;
    CHECK(xhci_init(&g_x, bar1 + 0x200000, brcm_pcie_dma_offset(&g_pcie)) == 0);
    CHECK(xhci_enumerate(&g_x) == 1);
    {
        uint8_t r[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };

        sim_xhci_report(xs, 1, 0x81, r, 8);
        CHECK(xhci_poll(&g_x, cb, &cap) == 1 && cap.kind == XHCI_KIND_KEYBOARD && cap.d[2] == 0x04);
    }
}

static void t_adopt_errors(void)
{
    const brcm_pcie_cfg *c = &brcm_pcie_bcm2712_pcie2;
    sim_rp1 *rp1;

    printf("RP1: link down, absent, wrong device, bad BARs\n");
    ht_reset();
    rp1 = sim_rp1_new(c);
    sim_rp1_link(rp1, 0);
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == BRCM_E_NOLINK);

    ht_reset();
    rp1 = sim_rp1_new(c);
    sim_rp1_present(rp1, 0);
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == BRCM_E_NODEV);

    ht_reset();
    rp1 = sim_rp1_new(c);
    sim_rp1_ids(rp1, 0xa80a144du, 0x01080201u);                             // an NVMe drive, not RP1
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == BRCM_E_NOMATCH);
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_nvme) == 0);         // same endpoint matches as NVMe

    ht_reset();
    rp1 = sim_rp1_new(c);
    sim_rp1_set_bar(rp1, 1, 0x10000000ull, 1, 0);                           // 256 MiB: does not fit the window
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == BRCM_E_BAR);

    ht_reset();
    rp1 = sim_rp1_new(c);
    sim_rp1_set_bar(rp1, 0, 0x100, 0, 1);                                   // an I/O BAR is skipped, not fatal
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_rp1) == 0);
    CHECK(g_pcie.bar_size[0] == 0 && g_pcie.bar_size[1] == 0x400000);
    CHECK(brcm_pcie_adopt(&g_pcie, c, 0) == BRCM_E_ARG);
}

// Pi 4: BCM2711 register layout, a VL805 with one 64-bit 4 KiB BAR, DMA 1:1.
static void t_bcm2711_vl805(void)
{
    const brcm_pcie_cfg *c = &brcm_pcie_bcm2711;
    sim_rp1 *ep;
    sim_xhci *xs;
    sim_usb kbd;

    printf("BCM2711: adopt, VL805 BAR0, xHCI with no DMA offset\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    ep = sim_rp1_new(c);
    sim_rp1_ids(ep, 0x34831106u, 0x0c033001u);
    sim_rp1_set_bar(ep, 0, 0x1000, 1, 0);
    sim_rp1_set_bar(ep, 1, 0, 0, 0);
    sim_rp1_set_bar(ep, 3, 0, 0, 0);
    xs = sim_xhci_new(c->cpu_mem_base, 0, 32, 0, 31);
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_nvme) == BRCM_E_NOMATCH);
    CHECK(brcm_pcie_adopt(&g_pcie, c, brcm_pcie_match_xhci) == 0);
    CHECK(g_pcie.vendor == 0x1106 && g_pcie.device == 0x3483);
    CHECK(g_pcie.bar_cpu[0] == 0x600000000ull && g_pcie.bar_size[0] == 0x1000);
    CHECK(sim_rp1_bar_addr(ep, 0) == 0xf8000000ull);
    CHECK(brcm_pcie_dma_offset(&g_pcie) == 0);
    CHECK(rpi_rd32(c->rc_base + 0x4034) == 0x11);           // RC_BAR2: 4 GiB at 0
    CHECK(rpi_rd32(c->rc_base + 0x4038) == 0);
    CHECK((rpi_rd32(c->rc_base + 0x4008) & 0xf8001000u) == (uint32_t)((17u << 27) | 0x1000u));
    CHECK(rpi_rd32(c->rc_base + 0x402c) == 0 && rpi_rd32(c->rc_base + 0x40ac) == 0);
    CHECK(rpi_rd32(c->rc_base + 0x400c) == 0xf8000000u);    // outbound PCI base
    memset(&kbd, 0, sizeof(kbd));
    kbd.speed = 2; kbd.cfg_desc = kbd_cfg; kbd.cfg_len = sizeof(kbd_cfg);
    kbd.dev_desc[0] = 18; kbd.dev_desc[1] = 1; kbd.dev_desc[3] = 2; kbd.dev_desc[7] = 8;
    sim_xhci_attach(xs, 1, &kbd);
    CHECK(xhci_init(&g_x, g_pcie.bar_cpu[0], 0) == 0);
    CHECK(xhci_enumerate(&g_x) == 1);
}

int main(void)
{
    t_adopt_and_usb();
    t_bcm2711_vl805();
    t_adopt_errors();
    printf("%s (%d failure%s)\n", ht_failures ? "FAILED" : "ok", ht_failures, ht_failures == 1 ? "" : "s");
    return ht_failures != 0;
}
