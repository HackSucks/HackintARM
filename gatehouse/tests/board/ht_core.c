// SPDX-License-Identifier: GPL-2.0-or-later
// Fake address space, clock and logging for the host tests.
#include "hosttest.h"
#include "rpi_hw.h"

#define MAXDEV 8
static mmio_dev *g_dev[MAXDEV];
static int g_ndev;
static uint64_t g_now_us;
static void (*g_tick)(void *);
static void *g_tick_arg;
int ht_failures;

void ht_register(mmio_dev *d) { g_dev[g_ndev++] = d; }
void ht_reset(void) { g_ndev = 0; g_now_us = 1000; g_tick = 0; }
uint64_t ht_now(void) { return g_now_us; }
void ht_tick_hook(void (*fn)(void *), void *arg) { g_tick = fn; g_tick_arg = arg; }

void ht_advance_us(uint64_t us)
{
    g_now_us += us;
    if (g_tick)
        g_tick(g_tick_arg);
}

static mmio_dev *find(uint64_t a)
{
    for (int i = 0; i < g_ndev; i++)
        if (a >= g_dev[i]->base && a < g_dev[i]->base + g_dev[i]->size)
            return g_dev[i];
    return 0;
}

static uint32_t rd(uint64_t a, unsigned w)
{
    mmio_dev *d = find(a);

    if (!d) {
        printf("  FAIL: read of unmapped %#llx\n", (unsigned long long)a);
        ht_failures++;
        return 0xffffffffu;
    }
    return d->rd(d->self, a - d->base, w);
}

static void wr(uint64_t a, unsigned w, uint32_t v)
{
    mmio_dev *d = find(a);

    if (!d) {
        printf("  FAIL: write to unmapped %#llx\n", (unsigned long long)a);
        ht_failures++;
        return;
    }
    d->wr(d->self, a - d->base, w, v);
}

u32  rpi_rd32(u64 a) { return rd(a, 4); }
u16  rpi_rd16(u64 a) { return (u16)rd(a, 2); }
u8   rpi_rd8(u64 a)  { return (u8)rd(a, 1); }
void rpi_wr32(u64 a, u32 v) { wr(a, 4, v); }
void rpi_wr16(u64 a, u16 v) { wr(a, 2, v); }
void rpi_wr8(u64 a, u8 v)   { wr(a, 1, v); }
u64  rpi_now_us(void) { return g_now_us; }
void rpi_udelay(u32 us) { ht_advance_us(us ? us : 1); }
void rpi_dma_sync(const void *p, u32 len) { (void)p; (void)len; }
void rpi_barrier(void) {}
void rpi_log(const char *s) { printf("    [log] %s", s); }
void rpi_loghex(const char *t, u64 v)
{
    printf("    [log] %s%#llx\n", t, (unsigned long long)v);
}
