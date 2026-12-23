// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/virtio_blk.h - virtio-blk on top of a block backend.
//
// This is the pattern for "real hardware as virtio": a backend implements
// read/write/flush over whatever the board actually has (NVMe, SATA, USB,
// SD, ...), and virtio_blk.c turns it into the standard virtio-blk device the
// macOS AppleVirtIOBlockStorageDevice driver already understands.  A new
// storage controller is therefore a backend, not a new PCI or virtio stack.
#ifndef TRESTLE_VIRTIO_BLK_H
#define TRESTLE_VIRTIO_BLK_H

#include "virtio.h"

#define TRESTLE_BLOCK_SIZE 512u

typedef struct {
    u64 num_blocks;             // in TRESTLE_BLOCK_SIZE units
    // All callbacks are synchronous and return 0 on success.
    int (*read)(void *ctx, u64 lba, void *buf, u32 blocks);
    int (*write)(void *ctx, u64 lba, const void *buf, u32 blocks);
    int (*flush)(void *ctx);
} trestle_block_ops;

typedef struct {
    trestle_virtio_dev vdev;
    const trestle_block_ops *ops;
    void *ctx;
} trestle_virtio_blk;

trestle_status trestle_virtio_blk_init(trestle_virtio_blk *blk,
                                       const char *name,
                                       const trestle_block_ops *ops,
                                       void *ctx);
trestle_status trestle_virtio_blk_add(trestle_virtio_blk *blk,
                                      trestle_pci_host *host, int slot);

// Update the block backend and capacity of a live virtio-blk device (for
// example when a removable USB disk is replaced) and notify the guest with a
// configuration-change interrupt.  The guest driver may still need to rescan.
void trestle_virtio_blk_update(trestle_virtio_blk *blk,
                               const trestle_block_ops *ops, void *ctx);

// A small RAM-backed backend for bring-up and the model tests.
typedef struct {
    u8 *data;
    u64 size;
} trestle_memblock;

trestle_status trestle_memblock_init(trestle_memblock *mem, u8 *data,
                                     u64 size, trestle_block_ops *ops);

#endif // TRESTLE_VIRTIO_BLK_H
