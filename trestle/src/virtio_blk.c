// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/virtio_blk.c - virtio-blk over a trestle_block_ops backend.
#include "virtio_blk.h"

#define VIRTIO_BLK_T_IN        0u
#define VIRTIO_BLK_T_OUT       1u
#define VIRTIO_BLK_T_FLUSH     4u
#define VIRTIO_BLK_F_BLK_SIZE  (1ull << 6)
#define VIRTIO_BLK_F_FLUSH     (1ull << 9)
#define VIRTIO_BLK_S_OK        0u
#define VIRTIO_BLK_S_IOERR     1u
#define VIRTIO_BLK_S_UNSUPP    2u

#define BLK_BOUNCE 4096u

static void blk_le64(u8 *p, u64 v)
{
    for (u32 i = 0; i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

static void blk_le32(u8 *p, u32 v)
{
    for (u32 i = 0; i < 4; i++)
        p[i] = (u8)(v >> (8 * i));
}

static u32 blk_le32_rd(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static u64 blk_le64_rd(const u8 *p)
{
    u64 v = 0;

    for (u32 i = 0; i < 8; i++)
        v |= (u64)p[i] << (8 * i);
    return v;
}

static void blk_set_status(u64 addr, u8 status)
{
    trestle_dma_write(addr, &status, 1);
}

static int blk_backend_read(trestle_virtio_blk *blk, u64 lba, u8 *buf,
                            u32 sectors)
{
    if (lba >= blk->ops->num_blocks ||
        sectors > blk->ops->num_blocks - lba)
        return -1;
    if (!sectors)
        return 0;
    if (!blk->ops->read)
        return -1;
    return blk->ops->read(blk->ctx, lba, buf, sectors);
}

static int blk_backend_write(trestle_virtio_blk *blk, u64 lba,
                             const u8 *buf, u32 sectors)
{
    if (lba >= blk->ops->num_blocks ||
        sectors > blk->ops->num_blocks - lba)
        return -1;
    if (!sectors)
        return 0;
    if (!blk->ops->write)
        return -1;
    return blk->ops->write(blk->ctx, lba, buf, sectors);
}

static int blk_transfer_in(trestle_virtio_blk *blk, u64 lba,
                           const trestle_virtio_buf *bufs, u32 first,
                           u32 last_write_idx, u8 *bounce, u32 *used)
{
    u64 sector = lba;

    for (u32 i = first; i < last_write_idx; i++) {
        u64 done = 0;

        if (!bufs[i].write)
            continue;
        if ((bufs[i].len & (TRESTLE_BLOCK_SIZE - 1)) != 0)
            return -1;
        while (done < bufs[i].len) {
            u32 chunk = bufs[i].len - (u32)done;
            if (chunk > BLK_BOUNCE)
                chunk = BLK_BOUNCE;
            if (blk_backend_read(blk, sector, bounce,
                                 chunk / TRESTLE_BLOCK_SIZE) != 0)
                return -1;
            trestle_dma_write(bufs[i].addr + done, bounce, chunk);
            done += chunk;
            sector += chunk / TRESTLE_BLOCK_SIZE;
            *used += chunk;
        }
    }
    return 0;
}

static int blk_transfer_out(trestle_virtio_blk *blk, u64 lba,
                            const trestle_virtio_buf *bufs, u32 first,
                            u32 last_write_idx, u8 *bounce)
{
    u64 sector = lba;

    for (u32 i = first; i < last_write_idx; i++) {
        u64 done = 0;

        if (bufs[i].write)
            continue;
        if ((bufs[i].len & (TRESTLE_BLOCK_SIZE - 1)) != 0)
            return -1;
        while (done < bufs[i].len) {
            u32 chunk = bufs[i].len - (u32)done;
            if (chunk > BLK_BOUNCE)
                chunk = BLK_BOUNCE;
            trestle_dma_read(bufs[i].addr + done, bounce, chunk);
            if (blk_backend_write(blk, sector, bounce,
                                  chunk / TRESTLE_BLOCK_SIZE) != 0)
                return -1;
            done += chunk;
            sector += chunk / TRESTLE_BLOCK_SIZE;
        }
    }
    return 0;
}

static u32 blk_handle(void *ctx, trestle_virtio_dev *vdev, u32 qidx,
                      u16 head, const trestle_virtio_buf *bufs,
                      u32 nbufs)
{
    trestle_virtio_blk *blk = (trestle_virtio_blk *)ctx;
    u8 hdr[16];
    u32 hdr_len = 0;
    u32 status_idx = 0;
    int have_status = 0;
    u32 type, used = 0;
    u64 sector;
    u8 bounce[BLK_BOUNCE];
    u8 status = VIRTIO_BLK_S_UNSUPP;

    (void)vdev;
    (void)qidx;
    (void)head;
    if (!blk || !blk->ops || nbufs == 0)
        return 0;

    // Header: the first descriptor chain entry (or entries) up to 16 bytes.
    for (u32 i = 0; i < nbufs && hdr_len < 16; i++) {
        u32 take;

        if (bufs[i].write)
            break;
        take = bufs[i].len;
        if (take > 16 - hdr_len)
            take = 16 - hdr_len;
        trestle_dma_read(bufs[i].addr, hdr + hdr_len, take);
        hdr_len += take;
    }
    if (hdr_len < 16)
        return 0;

    // Status: the last writable descriptor, at least one byte.
    for (u32 i = nbufs; i > 0; i--) {
        if (bufs[i - 1].write && bufs[i - 1].len >= 1) {
            status_idx = i - 1;
            have_status = 1;
            break;
        }
    }
    if (!have_status)
        return 0;

    type = blk_le32_rd(hdr + 0);
    sector = blk_le64_rd(hdr + 8);

    switch (type) {
    case VIRTIO_BLK_T_IN:
        if (status_idx == 0) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        if (blk_transfer_in(blk, sector, bufs, 0, status_idx,
                            bounce, &used) == 0)
            status = VIRTIO_BLK_S_OK;
        else
            status = VIRTIO_BLK_S_IOERR;
        break;
    case VIRTIO_BLK_T_OUT:
        if (status_idx == 0) {
            status = VIRTIO_BLK_S_IOERR;
            break;
        }
        if (blk_transfer_out(blk, sector, bufs, 1, status_idx,
                             bounce) == 0)
            status = VIRTIO_BLK_S_OK;
        else
            status = VIRTIO_BLK_S_IOERR;
        break;
    case VIRTIO_BLK_T_FLUSH:
        if (blk->ops->flush && blk->ops->flush(blk->ctx) != 0)
            status = VIRTIO_BLK_S_IOERR;
        else
            status = VIRTIO_BLK_S_OK;
        break;
    default:
        status = VIRTIO_BLK_S_UNSUPP;
        break;
    }

    blk_set_status(bufs[status_idx].addr, status);
    if (type == VIRTIO_BLK_T_IN)
        return used + 1u;
    return 1u;
}

static const trestle_virtio_ops blk_virtio_ops = {
    .handle = blk_handle,
    .reset = 0,
    .config_write = 0,
};

trestle_status trestle_virtio_blk_init(trestle_virtio_blk *blk,
                                       const char *name,
                                       const trestle_block_ops *ops,
                                       void *ctx)
{
    u8 cfg[TRESTLE_VIRTIO_CONFIG_MAX];
    u64 features;

    if (!blk || !ops)
        return TRESTLE_ERR_INVAL;
    blk->ops = ops;
    blk->ctx = ctx;
    if (trestle_virtio_init(&blk->vdev, name, 2, &blk_virtio_ops, blk) !=
        TRESTLE_OK)
        return TRESTLE_ERR_INVAL;
    blk->ops = ops;
    blk->ctx = ctx;
    blk->vdev.class_code = 0x01;
    blk->vdev.class_subclass = 0x00;
    blk->vdev.class_prog_if = 0x00;
    features = VIRTIO_BLK_F_BLK_SIZE;
    if (ops->flush)
        features |= VIRTIO_BLK_F_FLUSH;
    trestle_virtio_set_features(&blk->vdev, features);
    for (u32 i = 0; i < sizeof(cfg); i++)
        cfg[i] = 0;
    blk_le64(cfg + 0, ops->num_blocks);
    blk_le32(cfg + 20, TRESTLE_BLOCK_SIZE);
    trestle_virtio_set_config(&blk->vdev, cfg, 24);
    return TRESTLE_OK;
}

trestle_status trestle_virtio_blk_add(trestle_virtio_blk *blk,
                                      trestle_pci_host *host, int slot)
{
    if (!blk || !host)
        return TRESTLE_ERR_INVAL;
    return trestle_virtio_add(host, &blk->vdev, slot);
}

void trestle_virtio_blk_update(trestle_virtio_blk *blk,
                               const trestle_block_ops *ops, void *ctx)
{
    if (!blk || !ops)
        return;
    blk->ops = ops;
    blk->ctx = ctx;
    blk_le64(blk->vdev.config + 0, ops->num_blocks);
    trestle_virtio_notify_config(&blk->vdev);
}

// ---------------------------------------------------------------------------
// RAM-backed block backend (bring-up/tests).
// ---------------------------------------------------------------------------
static int memblk_read(void *ctx, u64 lba, void *buf, u32 blocks)
{
    trestle_memblock *m = (trestle_memblock *)ctx;
    u8 *dst = (u8 *)buf;
    u64 off = lba * TRESTLE_BLOCK_SIZE;
    u64 len = (u64)blocks * TRESTLE_BLOCK_SIZE;

    if (!m || !m->data || off + len > m->size)
        return -1;
    for (u64 i = 0; i < len; i++)
        dst[i] = m->data[off + i];
    return 0;
}

static int memblk_write(void *ctx, u64 lba, const void *buf, u32 blocks)
{
    trestle_memblock *m = (trestle_memblock *)ctx;
    const u8 *src = (const u8 *)buf;
    u64 off = lba * TRESTLE_BLOCK_SIZE;
    u64 len = (u64)blocks * TRESTLE_BLOCK_SIZE;

    if (!m || !m->data || off + len > m->size)
        return -1;
    for (u64 i = 0; i < len; i++)
        m->data[off + i] = src[i];
    return 0;
}

static int memblk_flush(void *ctx)
{
    (void)ctx;
    return 0;
}

trestle_status trestle_memblock_init(trestle_memblock *mem, u8 *data,
                                     u64 size, trestle_block_ops *ops)
{
    if (!mem || !data || !ops)
        return TRESTLE_ERR_INVAL;
    mem->data = data;
    mem->size = size;
    ops->num_blocks = size / TRESTLE_BLOCK_SIZE;
    ops->read = memblk_read;
    ops->write = memblk_write;
    ops->flush = memblk_flush;
    return TRESTLE_OK;
}
