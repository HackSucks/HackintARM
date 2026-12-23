// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/virtio.c - modern virtio-pci transport and virtqueue core.
#include "virtio.h"

static void vzero(u8 *p, usize n)
{
    for (usize i = 0; i < n; i++)
        p[i] = 0;
}

static u16 vrd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static u32 vrd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static void vwr16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void vwr32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void vwr24(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
}

// ---------------------------------------------------------------------------
// Guest DMA and cache maintenance.
// ---------------------------------------------------------------------------
#if defined(__aarch64__)
static void dma_sync(u64 pa, u32 len)
{
    u64 start = pa & ~63ull;
    u64 end = (pa + len + 63ull) & ~63ull;

    for (u64 p = start; p < end; p += 64ull)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}
#else
static void dma_sync(u64 pa, u32 len)
{
    (void)pa;
    (void)len;
}
#endif

void trestle_dma_read(u64 pa, void *dst, u32 len)
{
    u8 *d = (u8 *)dst;
    const volatile u8 *s = (const volatile u8 *)(usize)pa;

    if (!len)
        return;
    dma_sync(pa, len);
    for (u32 i = 0; i < len; i++)
        d[i] = s[i];
}

void trestle_dma_write(u64 pa, const void *src, u32 len)
{
    const u8 *s = (const u8 *)src;
    volatile u8 *d = (volatile u8 *)(usize)pa;

    if (!len)
        return;
    dma_sync(pa, len);
    for (u32 i = 0; i < len; i++)
        d[i] = s[i];
    dma_sync(pa, len);
}

// ---------------------------------------------------------------------------
// PCI config / capabilities for a virtio function.
// ---------------------------------------------------------------------------
static void virtio_build_pci_caps(trestle_virtio_dev *v)
{
    u8 *c = v->pci.config;
    u32 cap = 0x40;

    // 0x40: common config.
    c[cap + 0] = 0x09;
    c[cap + 1] = (u8)(cap + 0x10);
    c[cap + 2] = 0x10;
    c[cap + 3] = 0x01;
    c[cap + 4] = 0x00;
    vwr32(c + cap + 8, TRESTLE_VIRTIO_COMMON_OFF);
    vwr32(c + cap + 12, TRESTLE_VIRTIO_COMMON_LEN);
    cap += 0x10;

    // 0x50: notify config (with the 32-bit off multiplier).
    c[cap + 0] = 0x09;
    c[cap + 1] = (u8)(cap + 0x14);
    c[cap + 2] = 0x14;
    c[cap + 3] = 0x02;
    c[cap + 4] = 0x00;
    vwr32(c + cap + 8, TRESTLE_VIRTIO_NOTIFY_OFF);
    vwr32(c + cap + 12, TRESTLE_VIRTIO_NOTIFY_LEN);
    vwr32(c + cap + 16, 4); // notify_off_multiplier
    cap += 0x14;

    // 0x64: ISR.
    c[cap + 0] = 0x09;
    c[cap + 1] = (u8)(cap + 0x10);
    c[cap + 2] = 0x10;
    c[cap + 3] = 0x03;
    c[cap + 4] = 0x00;
    vwr32(c + cap + 8, TRESTLE_VIRTIO_ISR_OFF);
    vwr32(c + cap + 12, TRESTLE_VIRTIO_ISR_LEN);
    cap += 0x10;

    // 0x74: device config.
    c[cap + 0] = 0x09;
    c[cap + 1] = (u8)(cap + 0x10);
    c[cap + 2] = 0x10;
    c[cap + 3] = 0x04;
    c[cap + 4] = 0x00;
    vwr32(c + cap + 8, TRESTLE_VIRTIO_DEVICE_OFF);
    vwr32(c + cap + 12, TRESTLE_VIRTIO_DEVICE_LEN);
    cap += 0x10;

    // 0x84: MSI-X capability (table and PBA live in BAR1).
    v->pci.msix_cap = (u16)cap;
    v->pci.msix_bar = 1;
    v->pci.msix_table_off = TRESTLE_VIRTIO_MSIX_TABLE_OFF;
    v->pci.msix_pba_off = TRESTLE_VIRTIO_MSIX_PBA_OFF;
    c[cap + 0] = 0x11;
    c[cap + 1] = 0x00;
    vwr16(c + cap + 2, (u16)((v->pci.msix_vectors - 1) & 0x7ff));
    c[cap + 4] = 0x01; // table BIR: BAR1
    vwr24(c + cap + 5, TRESTLE_VIRTIO_MSIX_TABLE_OFF);
    c[cap + 8] = 0x01; // PBA BIR: BAR1
    vwr24(c + cap + 9, TRESTLE_VIRTIO_MSIX_PBA_OFF);
    c[0x34] = 0x40;
}

trestle_status trestle_virtio_init(trestle_virtio_dev *vdev,
                                   const char *name, u16 virtio_id,
                                   const trestle_virtio_ops *ops, void *ctx)
{
    if (!vdev)
        return TRESTLE_ERR_INVAL;
    vzero((u8 *)vdev, sizeof(*vdev));
    vdev->ops = ops;
    vdev->ctx = ctx;
    vdev->virtio_id = virtio_id;
    vdev->class_code = 0x01;    // mass storage by default; classes override
    vdev->class_subclass = 0x00;
    vdev->class_prog_if = 0x00;
    vdev->max_queues = 1;
    vdev->max_queue_size = TRESTLE_VIRTIO_MAX_QUEUE_SIZE;
    vdev->msix_config = 0xffff;
    vdev->device_features = TRESTLE_VIRTIO_F_VERSION_1 |
                            TRESTLE_VIRTIO_F_RING_INDIRECT_DESC;
    vdev->config_generation = 0;
    for (u32 i = 0; i < TRESTLE_VIRTIO_MAX_QUEUES; i++) {
        vdev->queues[i].size = (u16)vdev->max_queue_size;
        vdev->queues[i].msix_vector = 0xffff;
        vdev->queues[i].notify_off = (u16)i;
    }
    vdev->pci.name = name;
    trestle_pci_make_endpoint(&vdev->pci, 0x1af4,
                              (u16)(0x1040u + virtio_id),
                              vdev->class_code, vdev->class_subclass,
                              vdev->class_prog_if, 0x01, 0x1af4, 0x1100);
    vdev->pci.bar_size[0] = TRESTLE_VIRTIO_BAR_SIZE;
    vdev->pci.bar_flags[0] = 0x0; // 32-bit, non-prefetchable
    vdev->pci.bar_is64[0] = 0;
    vdev->pci.bar_size[1] = TRESTLE_VIRTIO_MSIX_BAR_SIZE;
    vdev->pci.bar_flags[1] = 0x0;
    vdev->pci.bar_is64[1] = 0;
    vdev->pci.msix_vectors = 4;
    vdev->pci.bar_read = 0; // filled below
    vdev->pci.bar_write = 0;
    virtio_build_pci_caps(vdev);
    return TRESTLE_OK;
}

void trestle_virtio_set_features(trestle_virtio_dev *vdev, u64 features)
{
    if (vdev)
        vdev->device_features = features | TRESTLE_VIRTIO_F_VERSION_1;
}

void trestle_virtio_set_class(trestle_virtio_dev *vdev, u8 class_code,
                              u8 subclass, u8 prog_if)
{
    if (!vdev)
        return;
    vdev->class_code = class_code;
    vdev->class_subclass = subclass;
    vdev->class_prog_if = prog_if;
    vdev->pci.config[0x09] = prog_if;
    vdev->pci.config[0x0a] = subclass;
    vdev->pci.config[0x0b] = class_code;
}

void trestle_virtio_set_queues(trestle_virtio_dev *vdev, u32 queues)
{
    u16 vectors;

    if (!vdev)
        return;
    if (queues < 1)
        queues = 1;
    if (queues > TRESTLE_VIRTIO_MAX_QUEUES)
        queues = TRESTLE_VIRTIO_MAX_QUEUES;
    vdev->max_queues = queues;
    vectors = (u16)(queues + 1); // one config vector plus one per queue
    if (vectors > TRESTLE_PCI_MAX_MSIX)
        vectors = TRESTLE_PCI_MAX_MSIX;
    vdev->pci.msix_vectors = vectors;
    if (vdev->pci.msix_cap)
        vwr16(vdev->pci.config + vdev->pci.msix_cap + 2,
              (u16)((vectors - 1) & 0x7ff));
}

void trestle_virtio_set_config(trestle_virtio_dev *vdev,
                               const void *data, u32 len)
{
    const u8 *s = (const u8 *)data;

    if (!vdev || !data)
        return;
    if (len > TRESTLE_VIRTIO_CONFIG_MAX)
        len = TRESTLE_VIRTIO_CONFIG_MAX;
    for (u32 i = 0; i < len; i++)
        vdev->config[i] = s[i];
    vdev->config_size = len;
}

void trestle_virtio_notify_config(trestle_virtio_dev *vdev)
{
    if (!vdev)
        return;
    vdev->config_generation++;
    vdev->isr |= 2u;                    // ISR bit 1: configuration changed
    trestle_pci_raise(&vdev->pci, vdev->msix_config);
}

// ---------------------------------------------------------------------------
// Common config register file.
// ---------------------------------------------------------------------------
static trestle_virtio_queue *virtio_sel_queue(trestle_virtio_dev *v)
{
    if (v->queue_select >= v->max_queues ||
        v->queue_select >= TRESTLE_VIRTIO_MAX_QUEUES)
        return 0;
    return &v->queues[v->queue_select];
}

static const trestle_virtio_queue *virtio_sel_queue_c(
    const trestle_virtio_dev *v)
{
    if (v->queue_select >= v->max_queues ||
        v->queue_select >= TRESTLE_VIRTIO_MAX_QUEUES)
        return 0;
    return &v->queues[v->queue_select];
}

static void virtio_common_snapshot(trestle_virtio_dev *v, u8 *b)
{
    const trestle_virtio_queue *q = virtio_sel_queue_c(v);

    vzero(b, 0x40);
    vwr32(b + 0x00, v->device_feature_select);
    if (v->device_feature_select < 2)
        vwr32(b + 0x04,
              (u32)(v->device_features >> (32 * v->device_feature_select)));
    vwr32(b + 0x08, v->driver_feature_select);
    if (v->driver_feature_select < 2)
        vwr32(b + 0x0c,
              (u32)(v->driver_features >> (32 * v->driver_feature_select)));
    vwr16(b + 0x10, v->msix_config);
    vwr16(b + 0x12, (u16)v->max_queues);
    b[0x14] = v->status;
    b[0x15] = v->config_generation;
    vwr16(b + 0x16, v->queue_select);
    if (q) {
        vwr16(b + 0x18, q->size);
        vwr16(b + 0x1a, q->msix_vector);
        vwr16(b + 0x1c, q->enable);
        vwr16(b + 0x1e, q->notify_off);
        vwr32(b + 0x20, (u32)q->desc);
        vwr32(b + 0x24, (u32)(q->desc >> 32));
        vwr32(b + 0x28, (u32)q->avail);
        vwr32(b + 0x2c, (u32)(q->avail >> 32));
        vwr32(b + 0x30, (u32)q->used);
        vwr32(b + 0x34, (u32)(q->used >> 32));
    }
}

static void virtio_do_reset(trestle_virtio_dev *v)
{
    v->status = 0;
    v->isr = 0;
    v->device_feature_select = 0;
    v->driver_feature_select = 0;
    v->driver_features = 0;
    v->msix_config = 0xffff;
    v->queue_select = 0;
    for (u32 i = 0; i < TRESTLE_VIRTIO_MAX_QUEUES; i++) {
        v->queues[i].size = (u16)v->max_queue_size;
        v->queues[i].enable = 0;
        v->queues[i].msix_vector = 0xffff;
        v->queues[i].last_avail = 0;
        v->queues[i].last_used = 0;
        v->queues[i].desc = 0;
        v->queues[i].avail = 0;
        v->queues[i].used = 0;
    }
    trestle_pci_intx_deassert(&v->pci);
    if (v->ops && v->ops->reset)
        v->ops->reset(v->ctx, v);
}

static void virtio_set_status(trestle_virtio_dev *v, u8 status)
{
    if (status == 0) {
        virtio_do_reset(v);
        return;
    }
    v->status = status;
}

static void virtio_common_write4(trestle_virtio_dev *v, u32 off, u32 val)
{
    trestle_virtio_queue *q = virtio_sel_queue(v);

    switch (off) {
    case 0x00:
        v->device_feature_select = val;
        break;
    case 0x08:
        v->driver_feature_select = val;
        break;
    case 0x0c:
        if (v->driver_feature_select < 2) {
            u32 sh = 32 * v->driver_feature_select;
            v->driver_features &= ~(0xffffffffull << sh);
            v->driver_features |= (u64)val << sh;
        }
        break;
    case 0x10:
        v->msix_config = (u16)val;
        break;
    case 0x14:
        virtio_set_status(v, (u8)val);
        break;
    case 0x18:
        if (q) {
            u16 sz = (u16)val;
            if (sz && sz <= v->max_queue_size)
                q->size = sz;
        }
        break;
    case 0x1c:
        if (q) {
            if (val & 1u)
                q->enable = 1;
            else
                q->enable = 0;
        }
        break;
    case 0x20:
        if (q)
            q->desc = (q->desc & 0xffffffff00000000ull) | val;
        break;
    case 0x24:
        if (q)
            q->desc = (q->desc & 0xffffffffull) | ((u64)val << 32);
        break;
    case 0x28:
        if (q)
            q->avail = (q->avail & 0xffffffff00000000ull) | val;
        break;
    case 0x2c:
        if (q)
            q->avail = (q->avail & 0xffffffffull) | ((u64)val << 32);
        break;
    case 0x30:
        if (q)
            q->used = (q->used & 0xffffffff00000000ull) | val;
        break;
    case 0x34:
        if (q)
            q->used = (q->used & 0xffffffffull) | ((u64)val << 32);
        break;
    default:
        break;
    }
}

static void virtio_common_write(trestle_virtio_dev *v, u32 off, u32 size,
                                u64 value)
{
    trestle_virtio_queue *q = virtio_sel_queue(v);

    if (off == 0x10 && size == 2) {
        v->msix_config = (u16)value;
        return;
    }
    if (off == 0x14 && size == 1) {
        virtio_set_status(v, (u8)value);
        return;
    }
    if (off == 0x16 && size == 2) {
        v->queue_select = (u16)value;
        return;
    }
    if (off == 0x18 && size == 2) {
        if (q && value && value <= v->max_queue_size)
            q->size = (u16)value;
        return;
    }
    if (off == 0x1a && size == 2) {
        if (q)
            q->msix_vector = (u16)value;
        return;
    }
    if (off == 0x1c && size == 2) {
        if (q)
            q->enable = (value & 1) ? 1 : 0;
        return;
    }
    if (size == 8) {
        virtio_common_write4(v, off, (u32)value);
        virtio_common_write4(v, off + 4, (u32)(value >> 32));
        return;
    }
    if (size == 4) {
        virtio_common_write4(v, off, (u32)value);
        return;
    }
    // Remaining sub-word writes are uncommon; reject them quietly.
}

// ---------------------------------------------------------------------------
// Virtqueue processing.
// ---------------------------------------------------------------------------
struct virtq_desc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
};

#define VIRTQ_DESC_F_NEXT     1u
#define VIRTQ_DESC_F_WRITE    2u
#define VIRTQ_DESC_F_INDIRECT 4u

static int virtio_read_desc(trestle_virtio_dev *v, trestle_virtio_queue *q,
                            u64 table, u32 count, u32 idx,
                            struct virtq_desc *d)
{
    u8 raw[16];

    (void)v;
    if (idx >= count)
        return -1;
    trestle_dma_read(table + (u64)idx * 16ull, raw, 16);
    d->addr = (u64)vrd32(raw + 0) | ((u64)vrd32(raw + 4) << 32);
    d->len = vrd32(raw + 8);
    d->flags = vrd16(raw + 12);
    d->next = vrd16(raw + 14);
    (void)q;
    return 0;
}

static int virtio_walk_chain(trestle_virtio_dev *v, trestle_virtio_queue *q,
                             u64 table, u32 count, u32 start, int depth,
                             trestle_virtio_buf *bufs, u32 *nbufs)
{
    u32 idx = start;

    for (u32 steps = 0; steps < count; steps++) {
        struct virtq_desc d;

        if (virtio_read_desc(v, q, table, count, idx, &d) != 0)
            return -1;
        if (d.flags & VIRTQ_DESC_F_INDIRECT) {
            if (depth != 0 || (d.len & 15u) != 0)
                return -1;
            if (virtio_walk_chain(v, q, d.addr, d.len / 16u, 0,
                                  depth + 1, bufs, nbufs) != 0)
                return -1;
            if (!(d.flags & VIRTQ_DESC_F_NEXT))
                return 0;
            idx = d.next;
            continue;
        }
        if (*nbufs >= TRESTLE_VIRTIO_MAX_BUFS)
            return -1;
        bufs[*nbufs].addr = d.addr;
        bufs[*nbufs].len = d.len;
        bufs[*nbufs].write = (d.flags & VIRTQ_DESC_F_WRITE) ? 1 : 0;
        (*nbufs)++;
        if (!(d.flags & VIRTQ_DESC_F_NEXT))
            return 0;
        idx = d.next;
    }
    return -1;
}

static void virtio_notify_queue(trestle_virtio_dev *v, u32 qidx)
{
    trestle_virtio_queue *q;
    u8 b2[2];
    u16 avail_idx, avail_flags;
    int did = 0;

    if (qidx >= v->max_queues || qidx >= TRESTLE_VIRTIO_MAX_QUEUES)
        return;
    if (v->deferred_mask & (1u << qidx))
        return;                     // the class pulls from this queue
    q = &v->queues[qidx];
    if (!q->enable || !q->size || !q->desc || !q->avail || !q->used)
        return;

    trestle_dma_read(q->avail + 0, b2, 2);
    avail_flags = vrd16(b2);
    trestle_dma_read(q->avail + 2, b2, 2);
    avail_idx = vrd16(b2);

    while (q->last_avail != avail_idx) {
        u16 head;
        trestle_virtio_buf bufs[TRESTLE_VIRTIO_MAX_BUFS];
        u32 nbufs = 0;
        u32 used_len = 0;
        u8 used[8];

        trestle_dma_read(q->avail + 4ull +
                         (u64)(q->last_avail % q->size) * 2ull, b2, 2);
        head = vrd16(b2);
        if (virtio_walk_chain(v, q, q->desc, q->size, head, 0,
                              bufs, &nbufs) == 0) {
            if (v->ops && v->ops->handle)
                used_len = v->ops->handle(v->ctx, v, qidx, head,
                                          bufs, nbufs);
        }
        vwr32(used + 0, head);
        vwr32(used + 4, used_len);
        trestle_dma_write(q->used + 4ull +
                          (u64)(q->last_used % q->size) * 8ull,
                          used, 8);
        q->last_used++;
        trestle_dma_write(q->used + 2, &q->last_used, 2);
        q->last_avail++;
        did = 1;
        // Don't let one notification monopolise EL2.
        if (q->last_avail == avail_idx)
            break;
    }

    if (did && !(avail_flags & 1u)) {
        v->isr |= 1u;
        trestle_pci_raise(&v->pci, q->msix_vector);
    }
}

// ---------------------------------------------------------------------------
// Device-initiated queues (see virtio.h).
// ---------------------------------------------------------------------------
void trestle_virtio_set_deferred(trestle_virtio_dev *vdev, u32 queue_mask)
{
    if (vdev)
        vdev->deferred_mask = queue_mask;
}

static trestle_virtio_queue *virtio_running_queue(trestle_virtio_dev *v,
                                                  u32 qidx)
{
    trestle_virtio_queue *q;

    if (!v || qidx >= v->max_queues || qidx >= TRESTLE_VIRTIO_MAX_QUEUES)
        return 0;
    q = &v->queues[qidx];
    if (!q->enable || !q->size || !q->desc || !q->avail || !q->used)
        return 0;
    return q;
}

void trestle_virtio_queue_complete(trestle_virtio_dev *vdev, u32 qidx,
                                   u16 head, u32 used_len)
{
    trestle_virtio_queue *q = virtio_running_queue(vdev, qidx);
    u8 used[8];

    if (!q)
        return;
    vwr32(used + 0, head);
    vwr32(used + 4, used_len);
    trestle_dma_write(q->used + 4ull + (u64)(q->last_used % q->size) * 8ull,
                      used, 8);
    q->last_used++;
    trestle_dma_write(q->used + 2, &q->last_used, 2);
}

int trestle_virtio_queue_take(trestle_virtio_dev *vdev, u32 qidx, u16 *head,
                              trestle_virtio_buf *bufs, u32 *nbufs)
{
    trestle_virtio_queue *q = virtio_running_queue(vdev, qidx);
    u8 b2[2];
    u16 avail_idx, h;

    if (!q || !head || !bufs || !nbufs)
        return -1;
    trestle_dma_read(q->avail + 2, b2, 2);
    avail_idx = vrd16(b2);
    if (q->last_avail == avail_idx)
        return -1;
    trestle_dma_read(q->avail + 4ull + (u64)(q->last_avail % q->size) * 2ull,
                     b2, 2);
    h = vrd16(b2);
    q->last_avail++;
    *head = h;
    *nbufs = 0;
    if (virtio_walk_chain(vdev, q, q->desc, q->size, h, 0, bufs, nbufs) != 0) {
        trestle_virtio_queue_complete(vdev, qidx, h, 0);
        return -2;
    }
    return 0;
}

void trestle_virtio_queue_kick(trestle_virtio_dev *vdev, u32 qidx)
{
    trestle_virtio_queue *q = virtio_running_queue(vdev, qidx);
    u8 b2[2];

    if (!q)
        return;
    trestle_dma_read(q->avail + 0, b2, 2);
    if (vrd16(b2) & 1u)
        return;                     // VRING_AVAIL_F_NO_INTERRUPT
    vdev->isr |= 1u;
    trestle_pci_raise(&vdev->pci, q->msix_vector);
}

// ---------------------------------------------------------------------------
// BAR MMIO.
// ---------------------------------------------------------------------------
static trestle_status virtio_bar_read(trestle_pci_dev *pdev, u8 bar,
                                      u64 off, u32 size, u64 *value)
{
    trestle_virtio_dev *v = (trestle_virtio_dev *)pdev;

    if (bar != 0)
        return TRESTLE_ERR_NOTFOUND;
    if (size != 1 && size != 2 && size != 4 && size != 8)
        return TRESTLE_ERR_INVAL;

    if (off >= TRESTLE_VIRTIO_COMMON_OFF &&
        off < TRESTLE_VIRTIO_COMMON_OFF + TRESTLE_VIRTIO_COMMON_LEN) {
        u32 rel = (u32)(off - TRESTLE_VIRTIO_COMMON_OFF);
        u8 snap[0x40];
        u64 val = 0;

        virtio_common_snapshot(v, snap);
        if (rel < sizeof(snap)) {
            for (u32 i = 0; i < size && rel + i < sizeof(snap); i++)
                val |= (u64)snap[rel + i] << (8 * i);
        }
        *value = val;
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_ISR_OFF &&
        off < TRESTLE_VIRTIO_ISR_OFF + TRESTLE_VIRTIO_ISR_LEN) {
        *value = (off == TRESTLE_VIRTIO_ISR_OFF) ? v->isr : 0;
        if (off == TRESTLE_VIRTIO_ISR_OFF) {
            v->isr = 0;
            trestle_pci_intx_deassert(&v->pci);
        }
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_DEVICE_OFF &&
        off < TRESTLE_VIRTIO_DEVICE_OFF + TRESTLE_VIRTIO_DEVICE_LEN) {
        u32 rel = (u32)(off - TRESTLE_VIRTIO_DEVICE_OFF);
        u64 val = 0;

        for (u32 i = 0; i < size && rel + i < v->config_size; i++)
            val |= (u64)v->config[rel + i] << (8 * i);
        *value = val;
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_NOTIFY_OFF &&
        off < TRESTLE_VIRTIO_NOTIFY_OFF + TRESTLE_VIRTIO_NOTIFY_LEN) {
        *value = 0;
        return TRESTLE_OK;
    }
    return TRESTLE_ERR_NOTFOUND;
}

static trestle_status virtio_bar_write(trestle_pci_dev *pdev, u8 bar,
                                       u64 off, u32 size, u64 value)
{
    trestle_virtio_dev *v = (trestle_virtio_dev *)pdev;

    if (bar != 0)
        return TRESTLE_ERR_NOTFOUND;
    if (size != 1 && size != 2 && size != 4 && size != 8)
        return TRESTLE_ERR_INVAL;

    if (off >= TRESTLE_VIRTIO_COMMON_OFF &&
        off < TRESTLE_VIRTIO_COMMON_OFF + TRESTLE_VIRTIO_COMMON_LEN) {
        u32 rel = (u32)(off - TRESTLE_VIRTIO_COMMON_OFF);
        virtio_common_write(v, rel, size, value);
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_ISR_OFF &&
        off < TRESTLE_VIRTIO_ISR_OFF + TRESTLE_VIRTIO_ISR_LEN) {
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_DEVICE_OFF &&
        off < TRESTLE_VIRTIO_DEVICE_OFF + TRESTLE_VIRTIO_DEVICE_LEN) {
        u32 rel = (u32)(off - TRESTLE_VIRTIO_DEVICE_OFF);
        u8 tmp[8];

        for (u32 i = 0; i < size; i++)
            tmp[i] = (u8)(value >> (8 * i));
        if (rel < v->config_size) {
            u32 n = size;
            if (rel + n > v->config_size)
                n = v->config_size - rel;
            for (u32 i = 0; i < n; i++)
                v->config[rel + i] = tmp[i];
            if (v->ops && v->ops->config_write)
                v->ops->config_write(v->ctx, v, rel, tmp, n);
        }
        return TRESTLE_OK;
    }
    if (off >= TRESTLE_VIRTIO_NOTIFY_OFF &&
        off < TRESTLE_VIRTIO_NOTIFY_OFF + TRESTLE_VIRTIO_NOTIFY_LEN) {
        u32 qidx = (u32)(value & 0xffffu);
        virtio_notify_queue(v, qidx);
        return TRESTLE_OK;
    }
    return TRESTLE_ERR_NOTFOUND;
}

trestle_status trestle_virtio_add(trestle_pci_host *host,
                                  trestle_virtio_dev *vdev, int slot)
{
    if (!host || !vdev)
        return TRESTLE_ERR_INVAL;
    vdev->pci.bar_read = virtio_bar_read;
    vdev->pci.bar_write = virtio_bar_write;
    return trestle_pci_host_add(host, &vdev->pci, slot, 0);
}
