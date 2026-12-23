// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: brcm_pcie (adoption) + nvme_poll against the PCIe/NVMe simulator.
#include "hosttest.h"
#include "brcm_pcie.h"
#include "nvme_poll.h"

typedef struct sim_nvme sim_nvme;
sim_nvme *sim_nvme_new(const brcm_pcie_cfg *cfg, uint64_t ns_blocks, uint32_t lba_shift);
void sim_nvme_link(sim_nvme *s, int up);
void sim_nvme_present(sim_nvme *s, int present);
void sim_nvme_class(sim_nvme *s, int nvme);
void sim_nvme_vwc(sim_nvme *s, int v);
void sim_nvme_fail_io(sim_nvme *s, int f);
uint8_t *sim_nvme_ns(sim_nvme *s);
int sim_nvme_flushes(sim_nvme *s);
int sim_nvme_ios(sim_nvme *s);
uint64_t sim_nvme_bar_addr(sim_nvme *s);
uint32_t sim_nvme_ep_cmd(sim_nvme *s);
uint32_t sim_nvme_rp_cmd(sim_nvme *s);
uint32_t sim_nvme_rp_bus(sim_nvme *s);
void sim_nvme_preenable(sim_nvme *s);

// Static, so the "DMA address" (host pointer + offset) stays inside the
// 64 GiB inbound window the simulator enforces (tests link with -no-pie).
static int g_pre_vwc = 1;
static nvme_poll g_nvme;
static brcm_pcie g_pcie;

static void fill(uint8_t *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)((seed * 2246822519u + i * 3266489917u) >> 11);
}

static void rt(uint64_t lba, uint32_t n, sim_nvme *sim, uint32_t shift)
{
    uint8_t *w = calloc(n, 512), *r = calloc(n, 512);

    fill(w, (size_t)n * 512, (uint32_t)(lba * 31 + n));
    CHECK(nvme_poll_write(&g_nvme, lba, w, n) == 0);
    CHECK(memcmp(sim_nvme_ns(sim) + lba * 512, w, (size_t)n * 512) == 0);
    memset(r, 0x5a, (size_t)n * 512);
    CHECK(nvme_poll_read(&g_nvme, lba, r, n) == 0);
    CHECK(memcmp(r, w, (size_t)n * 512) == 0);
    free(w);
    free(r);
    (void)shift;
}

static int bring_up(sim_nvme **simp, uint64_t native_blocks, uint32_t shift)
{
    const brcm_pcie_cfg *c = &brcm_pcie_bcm2712_pcie1;
    int rc;

    ht_reset();
    *simp = sim_nvme_new(c, native_blocks, shift);
    sim_nvme_vwc(*simp, g_pre_vwc);
    rc = brcm_pcie_adopt_nvme(&g_pcie, c);
    if (rc != 0)
        return rc;
    return nvme_poll_init(&g_nvme, g_pcie.bar0_cpu, brcm_pcie_dma_offset(&g_pcie));
}

static void t_512(void)
{
    sim_nvme *sim;
    trestle_block_ops ops;

    printf("NVMe, 512-byte namespace (BCM2712 pcie1 map)\n");
    CHECK(bring_up(&sim, 65536, 9) == 0);                // 32 MiB
    CHECK(g_pcie.vendor == 0x144d && g_pcie.class_code == 0x010802);
    CHECK(g_pcie.bar0_size == 0x4000);
    CHECK(g_pcie.bar0_cpu >= 0x1b00000000ull + 0x100000ull);
    CHECK(g_pcie.bar0_cpu == 0x1b00000000ull + sim_nvme_bar_addr(sim));
    CHECK((g_pcie.bar0_cpu & 0x3fff) == 0);
    CHECK((sim_nvme_ep_cmd(sim) & 0x0406) == 0x0406);    // MEM | MASTER | INTx off
    CHECK((sim_nvme_rp_cmd(sim) & 6) == 6);
    CHECK(sim_nvme_rp_bus(sim) == 0x00010100u);
    CHECK(brcm_pcie_dma_offset(&g_pcie) == 0x1000000000ull);
    CHECK(g_nvme.num_blocks == 65536 && g_nvme.sector_shift == 9);
    CHECK(strncmp(g_nvme.model, "SIMULATED NVME", 14) == 0);

    rt(0, 1, sim, 9);
    rt(1, 8, sim, 9);
    rt(100, 16, sim, 9);        // exactly one 8 KiB transfer
    rt(101, 17, sim, 9);        // 8 KiB + 512
    rt(5000, 200, sim, 9);      // many transfers
    rt(65536 - 5, 5, sim, 9);   // last sectors
    for (int i = 0; i < 70; i++)    // wrap both queues (depth 16) several times
        rt((uint64_t)i * 3, 2, sim, 9);
    CHECK(sim_nvme_ios(sim) > 100);

    nvme_poll_fill_ops(&g_nvme, &ops);
    CHECK(ops.num_blocks == 65536 && ops.read && ops.write && ops.flush);
    CHECK(nvme_poll_flush(&g_nvme) == 0 && sim_nvme_flushes(sim) == 1);

    uint8_t b[512];
    CHECK(nvme_poll_read(&g_nvme, 65536, b, 1) != 0);
    CHECK(nvme_poll_read(&g_nvme, 65535, b, 2) != 0);
    CHECK(nvme_poll_write(&g_nvme, 65536, b, 1) != 0);
}

static void t_4k(void)
{
    sim_nvme *sim;
    uint8_t *before, one[512];

    printf("NVMe, 4 KiB-block namespace (512 B presented, RMW)\n");
    CHECK(bring_up(&sim, 8192, 12) == 0);                // 32 MiB native 4K
    CHECK(g_nvme.sector_shift == 12);
    CHECK(g_nvme.num_blocks == 65536);                   // in 512 B units
    fill(sim_nvme_ns(sim), 8192u * 4096u, 7);
    before = malloc(8192u * 4096u);
    memcpy(before, sim_nvme_ns(sim), 8192u * 4096u);

    // Unaligned write in the middle of one native block: neighbours survive.
    uint8_t w[3 * 512];
    fill(w, sizeof(w), 99);
    CHECK(nvme_poll_write(&g_nvme, 5, w, 3) == 0);
    CHECK(memcmp(sim_nvme_ns(sim) + 5 * 512, w, sizeof(w)) == 0);
    CHECK(memcmp(sim_nvme_ns(sim), before, 5 * 512) == 0);
    CHECK(memcmp(sim_nvme_ns(sim) + 8 * 512, before + 8 * 512, 8192u * 4096u - 8 * 512) == 0);

    // Spanning several native blocks with ragged ends.
    uint8_t w2[21 * 512], r2[21 * 512];
    fill(w2, sizeof(w2), 5);
    CHECK(nvme_poll_write(&g_nvme, 1001, w2, 21) == 0);
    CHECK(nvme_poll_read(&g_nvme, 1001, r2, 21) == 0);
    CHECK(memcmp(w2, r2, sizeof(w2)) == 0);
    CHECK(memcmp(sim_nvme_ns(sim) + 1000 * 512, before + 1000 * 512, 512) == 0);
    CHECK(memcmp(sim_nvme_ns(sim) + 1022 * 512, before + 1022 * 512, 512) == 0);

    CHECK(nvme_poll_read(&g_nvme, 65535, one, 1) == 0);
    CHECK(nvme_poll_read(&g_nvme, 65536, one, 1) != 0);
    free(before);
}

static void t_errors(void)
{
    sim_nvme *sim;

    printf("link down / no endpoint / wrong class\n");
    ht_reset();
    sim = sim_nvme_new(&brcm_pcie_bcm2712_pcie1, 1024, 9);
    sim_nvme_link(sim, 0);
    CHECK(brcm_pcie_adopt_nvme(&g_pcie, &brcm_pcie_bcm2712_pcie1) == BRCM_E_NOLINK);

    ht_reset();
    sim = sim_nvme_new(&brcm_pcie_bcm2712_pcie1, 1024, 9);
    sim_nvme_present(sim, 0);
    CHECK(brcm_pcie_adopt_nvme(&g_pcie, &brcm_pcie_bcm2712_pcie1) == BRCM_E_NODEV);

    ht_reset();
    sim = sim_nvme_new(&brcm_pcie_bcm2712_pcie1, 1024, 9);
    sim_nvme_class(sim, 0);
    CHECK(brcm_pcie_adopt_nvme(&g_pcie, &brcm_pcie_bcm2712_pcie1) == BRCM_E_NOTNVME);

    CHECK(brcm_pcie_adopt_nvme(0, &brcm_pcie_bcm2712_pcie1) == BRCM_E_ARG);
    CHECK(nvme_poll_init(&g_nvme, 0, 0) == NVME_E_ARG);
}

static void t_preenabled(void)
{
    sim_nvme *sim;
    const brcm_pcie_cfg *c = &brcm_pcie_bcm2712_pcie1;

    printf("controller left enabled by firmware\n");
    ht_reset();
    sim = sim_nvme_new(c, 4096, 9);
    sim_nvme_preenable(sim);
    CHECK(brcm_pcie_adopt_nvme(&g_pcie, c) == 0);
    CHECK(nvme_poll_init(&g_nvme, g_pcie.bar0_cpu, brcm_pcie_dma_offset(&g_pcie)) == 0);
    rt(10, 4, sim, 9);
}

static void t_flush_and_io_error(void)
{
    sim_nvme *sim;
    uint8_t b[512];

    printf("no volatile write cache -> flush is a no-op; I/O errors surface\n");
    g_pre_vwc = 0;
    CHECK(bring_up(&sim, 2048, 9) == 0);
    CHECK(nvme_poll_flush(&g_nvme) == 0);
    CHECK(sim_nvme_flushes(sim) == 0);
    g_pre_vwc = 1;
    CHECK(bring_up(&sim, 2048, 9) == 0);
    CHECK(nvme_poll_flush(&g_nvme) == 0);
    CHECK(sim_nvme_flushes(sim) == 1);

    sim_nvme_fail_io(sim, 1);
    CHECK(nvme_poll_read(&g_nvme, 0, b, 1) != 0);
    CHECK(nvme_poll_write(&g_nvme, 0, b, 1) != 0);
    sim_nvme_fail_io(sim, 0);
    CHECK(nvme_poll_read(&g_nvme, 0, b, 1) == 0);   // queue still healthy
}

int main(void)
{
    t_512();
    t_4k();
    t_errors();
    t_preenabled();
    t_flush_and_io_error();
    printf("%s (%d failure%s)\n", ht_failures ? "FAILED" : "ok", ht_failures,
           ht_failures == 1 ? "" : "s");
    return ht_failures != 0;
}
