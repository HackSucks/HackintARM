// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/rpi_hw.h - the few hardware primitives the Raspberry Pi
// backends need: MMIO, a microsecond clock, and cache maintenance for DMA.
//
// Two contexts run this code, and both must work:
//   * init, from gh_pci_init(), still under UEFI (MMU and caches on);
//   * the block callbacks, in the EL2 trap path (MMU and caches off).
// Everything here is therefore written to be correct in either: accesses are
// plain aligned volatile loads/stores (the build uses -mstrict-align), and DMA
// buffers are cleaned+invalidated to the point of coherency around every
// device access, which is what trestle/src/virtio.c's dma_sync() does too.
//
// Defining GH_RPI_HOSTTEST swaps all of it for functions provided by the host
// test harness (gatehouse/tests/board), so the drivers can be exercised
// against a register-level simulator without hardware.
#ifndef GH_BOARD_RPI_HW_H
#define GH_BOARD_RPI_HW_H

#include "trestle.h"

#ifdef GH_RPI_HOSTTEST

u32  rpi_rd32(u64 addr);
u16  rpi_rd16(u64 addr);
u8   rpi_rd8(u64 addr);
void rpi_wr32(u64 addr, u32 v);
void rpi_wr16(u64 addr, u16 v);
void rpi_wr8(u64 addr, u8 v);
u64  rpi_now_us(void);
void rpi_udelay(u32 us);
void rpi_dma_sync(const void *p, u32 len);
void rpi_barrier(void);

#else

static inline u32 rpi_rd32(u64 a) { return *(volatile u32 *)(usize)a; }
static inline u16 rpi_rd16(u64 a) { return *(volatile u16 *)(usize)a; }
static inline u8  rpi_rd8(u64 a)  { return *(volatile u8 *)(usize)a; }
static inline void rpi_wr32(u64 a, u32 v) { *(volatile u32 *)(usize)a = v; }
static inline void rpi_wr16(u64 a, u16 v) { *(volatile u16 *)(usize)a = v; }
static inline void rpi_wr8(u64 a, u8 v)   { *(volatile u8 *)(usize)a = v; }

static inline void rpi_barrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

// Microseconds from the ARM generic counter.  CNTFRQ_EL0 is 54 MHz on both
// BCM2711 and BCM2712; fall back to that if firmware left it zero.
static inline u64 rpi_now_us(void)
{
    u64 cnt, frq;

    __asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(cnt) :: "memory");
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
    if (frq == 0)
        frq = 54000000ull;
    return (cnt / frq) * 1000000ull + ((cnt % frq) * 1000000ull) / frq;
}

static inline void rpi_udelay(u32 us)
{
    u64 end = rpi_now_us() + us;

    while (rpi_now_us() < end)
        ;
}

// Clean+invalidate [p, p+len) to the point of coherency.  Use it after the CPU
// has written a buffer the device will read, and again before the CPU reads a
// buffer the device has written.
static inline void rpi_dma_sync(const void *p, u32 len)
{
    u64 ctr, line, a, end;

    if (!len)
        return;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    line = 4ull << ((ctr >> 16) & 0xf);         // CTR_EL0.DminLine
    a = (u64)(usize)p & ~(line - 1);
    end = (u64)(usize)p + len;
    for (; a < end; a += line)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

#endif // GH_RPI_HOSTTEST

// Diagnostics.  Implemented by board_rpi.c on top of gh_log()/gh_loghex(); the
// host tests print them.  Init-time use only: never from the block hot path.
void rpi_log(const char *s);
void rpi_loghex(const char *tag, u64 v);

// Poll `cond` (an expression using only `addr`-style reads) until it is true
// or `timeout_us` passes.  Evaluates to 0 on success, -1 on timeout.
#define RPI_WAIT(cond, timeout_us, step_us)                         \
    ({                                                              \
        u64 _end = rpi_now_us() + (u64)(timeout_us);                \
        int _rc = -1;                                               \
        for (;;) {                                                  \
            if (cond) { _rc = 0; break; }                           \
            if (rpi_now_us() >= _end) break;                        \
            rpi_udelay(step_us);                                    \
        }                                                           \
        _rc;                                                        \
    })

#endif // GH_BOARD_RPI_HW_H
