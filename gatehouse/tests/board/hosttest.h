// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test harness for the Raspberry Pi board backends: a fake address space
// that routes MMIO to register-level simulators, a fake clock, and a fake RAM
// for DMA.  Built with -DGH_RPI_HOSTTEST.
#ifndef HOSTTEST_H
#define HOSTTEST_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// An MMIO device claims [base, base+size).
typedef struct mmio_dev {
    uint64_t base, size;
    uint32_t (*rd)(void *self, uint64_t off, unsigned width);
    void     (*wr)(void *self, uint64_t off, unsigned width, uint32_t v);
    void *self;
} mmio_dev;

void ht_register(mmio_dev *d);
void ht_reset(void);
uint64_t ht_now(void);
void ht_advance_us(uint64_t us);          // simulators may use it to age state
void ht_tick_hook(void (*fn)(void *), void *arg);   // called on every udelay

extern int ht_failures;
#define CHECK(cond)                                                      \
    do {                                                                 \
        if (!(cond)) {                                                   \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
            ht_failures++;                                               \
        }                                                                \
    } while (0)

// ---- simulators ----
typedef struct sim_sd sim_sd;
sim_sd *sim_sd_new(uint64_t host_base, uint64_t cfg_base, uint64_t blocks,
                   int sdhc, int supports_hs);
void sim_sd_set_fail_cmd(sim_sd *s, int cmd);       // make a command time out
uint8_t *sim_sd_media(sim_sd *s);
int sim_sd_highspeed(sim_sd *s);
int sim_sd_bus_width(sim_sd *s);
uint32_t sim_sd_clock_hz(sim_sd *s);
uint32_t sim_sd_cfg_pin_sel(sim_sd *s);
int sim_sd_forced_present(sim_sd *s);
int sim_sd_stop_cmds(sim_sd *s);
void sim_sd_set_1v8(sim_sd *s, int on);

#endif
