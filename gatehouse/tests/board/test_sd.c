// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: sdhci_brcm against the register-level SD simulator.
#include "hosttest.h"
#include "sdhci_brcm.h"
#include "rpi_hw.h"

static void fill(uint8_t *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)((seed * 2654435761u + i * 40503u) >> 13);
}

static void rw_roundtrip(sdhci_brcm *s, sim_sd *sim, uint64_t lba, uint32_t n)
{
    uint8_t *w = calloc((size_t)n, 512), *r = calloc((size_t)n, 512);

    fill(w, (size_t)n * 512, (uint32_t)lba + n);
    CHECK(sdhci_brcm_write(s, lba, w, n) == 0);
    CHECK(memcmp(sim_sd_media(sim) + lba * 512, w, (size_t)n * 512) == 0);
    memset(r, 0xa5, (size_t)n * 512);
    CHECK(sdhci_brcm_read(s, lba, r, n) == 0);
    CHECK(memcmp(r, w, (size_t)n * 512) == 0);
    free(w);
    free(r);
}

static void t_sdhc_highspeed(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;
    uint8_t buf[512];

    printf("sdhc + high speed (BCM2712 map)\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 131072, 1, 1);   // 64 MiB SDHC
    memset(sim_sd_media(sim), 0, 512);
    memcpy(sim_sd_media(sim), "HACKINTARM-LBA0", 15);

    CHECK(sdhci_brcm_init(&s, c) == 0);
    CHECK(s.num_blocks == 131072);
    CHECK(s.ccs == 1);
    CHECK(s.bus4 == 1);
    CHECK(s.hispeed == 1);
    CHECK(sim_sd_bus_width(sim) == 4);
    CHECK(sim_sd_highspeed(sim));
    CHECK(sim_sd_clock_hz(sim) == 50000000u);
    CHECK((sim_sd_cfg_pin_sel(sim) & 3) == 2);          // SD pin select
    CHECK(sim_sd_forced_present(sim));                  // CD overridden

    CHECK(sdhci_brcm_read(&s, 0, buf, 1) == 0);
    CHECK(memcmp(buf, "HACKINTARM-LBA0", 15) == 0);

    rw_roundtrip(&s, sim, 1, 1);
    rw_roundtrip(&s, sim, 100, 8);
    rw_roundtrip(&s, sim, 2000, 64);        // exactly one chunk
    rw_roundtrip(&s, sim, 5000, 150);       // three chunks (64+64+22)
    rw_roundtrip(&s, sim, 131072 - 3, 3);   // last blocks
    CHECK(sim_sd_stop_cmds(sim) == 0);      // auto-CMD12 ended every transfer
    CHECK(sdhci_brcm_flush(&s) == 0);

    // Bounds.
    CHECK(sdhci_brcm_read(&s, 131072, buf, 1) != 0);
    CHECK(sdhci_brcm_read(&s, 131071, buf, 2) != 0);
    CHECK(sdhci_brcm_write(&s, 131072, buf, 1) != 0);

    trestle_block_ops ops;
    sdhci_brcm_fill_ops(&s, &ops);
    CHECK(ops.num_blocks == 131072 && ops.read && ops.write && ops.flush);
}

void sim_sd_set_strict32(sim_sd *s);

static void t_bcm2711(int sdhc)
{
    sdhci_brcm_cfg c = sdhci_cfg_bcm2711_emmc2;
    static sdhci_brcm s;
    sim_sd *sim;

    printf("BCM2711 EMMC2: 32-bit register access only (%s)\n", sdhc ? "SDHC" : "SDSC");
    ht_reset();
    memset(&s, 0, sizeof(s));
    c.base_clk_hz = 200000000u;                     // the simulator's
    sim = sim_sd_new(c.host, 0, sdhc ? 131072 : 262144, sdhc, sdhc);
    sim_sd_set_strict32(sim);
    CHECK(sdhci_brcm_init(&s, &c) == 0);
    rw_roundtrip(&s, sim, 0, 1);
    rw_roundtrip(&s, sim, 100, 8);
    rw_roundtrip(&s, sim, 7, 300);
}

static void t_no_hs(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;

    printf("card without high speed stays at 25 MHz\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 8192, 1, 0);
    CHECK(sdhci_brcm_init(&s, c) == 0);
    CHECK(s.hispeed == 0);
    CHECK(sim_sd_clock_hz(sim) == 25000000u);
    rw_roundtrip(&s, sim, 10, 5);
}

static void t_flag_no_hs(void)
{
    sdhci_brcm_cfg c = sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;

    printf("SDHCI_BRCM_F_NO_HISPEED honoured\n");
    ht_reset();
    c.flags |= SDHCI_BRCM_F_NO_HISPEED;
    sim = sim_sd_new(c.host, c.cfg, 8192, 1, 1);
    CHECK(sdhci_brcm_init(&s, &c) == 0);
    CHECK(s.hispeed == 0);
    CHECK(sim_sd_clock_hz(sim) == 25000000u);
}

static void t_sdsc(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;

    printf("SDSC (v1 card, byte addressing, CSD v1)\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 262144, 0, 0);    // 128 MiB
    CHECK(sdhci_brcm_init(&s, c) == 0);
    CHECK(s.ccs == 0);
    CHECK(s.num_blocks == 262144);
    rw_roundtrip(&s, sim, 7, 3);
    rw_roundtrip(&s, sim, 200000, 70);
}

static void t_1v8(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;

    printf("firmware left the card at 1.8 V\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 8192, 1, 1);
    sim_sd_set_1v8(sim, 1);
    CHECK(sdhci_brcm_init(&s, c) == 0);
    CHECK(s.sig_1v8 == 1);
    CHECK(s.hispeed == 1);
    rw_roundtrip(&s, sim, 3, 9);
}

static void t_nocard(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;

    printf("no card / not an SD card\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 8192, 1, 1);
    sim_sd_set_fail_cmd(sim, 55);
    CHECK(sdhci_brcm_init(&s, c) == SDHCI_E_NOCARD);
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 8192, 1, 1);
    sim_sd_set_fail_cmd(sim, 0);
    CHECK(sdhci_brcm_init(&s, c) == SDHCI_E_NOCARD);
    CHECK(sdhci_brcm_init(0, c) == SDHCI_E_ARG);
}

static void t_error_recovery(void)
{
    const sdhci_brcm_cfg *c = &sdhci_cfg_bcm2712_sdio1;
    sdhci_brcm s;
    sim_sd *sim;
    uint8_t buf[4096];

    printf("command error is reported and the controller recovers\n");
    ht_reset();
    sim = sim_sd_new(c->host, c->cfg, 8192, 1, 1);
    CHECK(sdhci_brcm_init(&s, c) == 0);
    sim_sd_set_fail_cmd(sim, 18);
    CHECK(sdhci_brcm_read(&s, 0, buf, 8) != 0);
    sim_sd_set_fail_cmd(sim, -1);
    CHECK(sdhci_brcm_read(&s, 0, buf, 8) == 0);
    sim_sd_set_fail_cmd(sim, 25);
    CHECK(sdhci_brcm_write(&s, 0, buf, 8) != 0);
    sim_sd_set_fail_cmd(sim, -1);
    CHECK(sdhci_brcm_write(&s, 0, buf, 8) == 0);
}

int main(void)
{
    t_sdhc_highspeed();
    t_no_hs();
    t_flag_no_hs();
    t_sdsc();
    t_bcm2711(1);
    t_bcm2711(0);
    t_1v8();
    t_nocard();
    t_error_recovery();
    printf("%s (%d failure%s)\n", ht_failures ? "FAILED" : "ok", ht_failures,
           ht_failures == 1 ? "" : "s");
    return ht_failures != 0;
}
