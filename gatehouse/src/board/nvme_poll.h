// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/nvme_poll.h - an NVMe controller as a Trestle block
// backend.  Polled, one admin queue + one I/O queue, one command in flight,
// no interrupts (INTMS masks every vector; the endpoint's MSI-X is never
// enabled).  Works for any NVM Express 1.x controller whose BAR0 is reachable.
//
// Addressing: the caller supplies `dma_offset`, the number to add to a CPU
// physical address to get the address the controller must DMA to.  On
// BCM2712 that is brcm_pcie_dma_offset() (0x10_0000_0000 for the window
// brcm_pcie.c programs).  Queue memory and data bounce buffers live inside
// the nvme_poll object, so the object must outlive the device and be at a
// stable address (a static).
//
// Namespace: NSID 1, LBA format with no metadata.  512 B and 4 KiB logical
// blocks are supported; the backend always presents 512 B sectors to
// Trestle (`num_blocks` is in 512 B units) and does read-modify-write for
// sub-block writes on a 4 KiB namespace.
#ifndef GH_BOARD_NVME_POLL_H
#define GH_BOARD_NVME_POLL_H

#include "virtio_blk.h"

#define NVME_QD        16u               // entries per queue
#define NVME_POOL_PAGES 8u               // asq acq isq icq data[2] ident + slack

typedef struct {
    u64 bar;                // CPU address of BAR0
    u64 dma_offset;
    u32 dstrd;              // doorbell stride exponent (CAP.DSTRD)
    u32 timeout_ms;         // CAP.TO * 500, clamped
    u32 sector_shift;       // log2 of the namespace's logical block size
    u32 vwc;                // volatile write cache present
    u64 num_blocks;         // in 512 B units
    u64 ns_blocks;          // in native logical blocks
    char model[41];

    // queue state
    u32 asq_tail, acq_head, acq_phase;
    u32 isq_tail, icq_head, icq_phase;
    u32 cid;
    int ready;

    // memory (see nvme_poll.c); `pool` is carved into page-aligned areas at
    // init so no linker alignment is relied upon.
    u8 pool[NVME_POOL_PAGES * 4096u];
    u8 *asq, *acq, *isq, *icq, *data, *ident;
} nvme_poll;

// Bring the controller up and identify namespace 1.  Returns 0 or a negative
// NVME_E_* code.  Init-time only.
int nvme_poll_init(nvme_poll *n, u64 bar_cpu, u64 dma_offset);

void nvme_poll_fill_ops(nvme_poll *n, trestle_block_ops *ops);

int nvme_poll_read(void *ctx, u64 lba, void *buf, u32 blocks);
int nvme_poll_write(void *ctx, u64 lba, const void *buf, u32 blocks);
int nvme_poll_flush(void *ctx);

#define NVME_E_ARG       (-1)
#define NVME_E_TIMEOUT   (-2)   // controller did not become ready / disabled
#define NVME_E_FATAL     (-3)   // CSTS.CFS
#define NVME_E_PAGESIZE  (-4)   // CAP.MPSMIN > 4 KiB
#define NVME_E_CMD       (-5)   // an admin command failed
#define NVME_E_NS        (-6)   // namespace 1 absent or in an unsupported format

#endif // GH_BOARD_NVME_POLL_H
