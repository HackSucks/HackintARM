// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/virtio_input.c - see include/virtio_input.h.
#include "virtio_input.h"

#define VINPUT_CFG_HDR   8u             // select, subsel, size, 5 reserved
#define VINPUT_CFG_UNION 128u
#define VINPUT_CFG_TOTAL (VINPUT_CFG_HDR + VINPUT_CFG_UNION)

#define VIRTIO_ID_INPUT  18
#define VINPUT_EVENTQ    0u
#define VINPUT_STATUSQ   1u

static void le16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

// Recompute `size` and the union for the current select/subsel.
static void input_refresh_config(trestle_virtio_input *in)
{
    u8 *c = in->vdev.config;
    u8 select = c[0], subsel = c[1];
    u8 *u = c + VINPUT_CFG_HDR;
    u32 size = 0;

    for (u32 i = 0; i < VINPUT_CFG_UNION; i++)
        u[i] = 0;

    switch (select) {
    case TRESTLE_VIRTIO_INPUT_CFG_ID_NAME:
        while (in->name && in->name[size] && size < VINPUT_CFG_UNION) {
            u[size] = (u8)in->name[size];
            size++;
        }
        break;
    case TRESTLE_VIRTIO_INPUT_CFG_ID_DEVIDS:
        le16(u + 0, 0x0006);            // BUS_VIRTUAL
        le16(u + 2, 0x1af4);
        le16(u + 4, in->product);
        le16(u + 6, 0x0001);
        size = 8;
        break;
    case TRESTLE_VIRTIO_INPUT_CFG_EV_BITS:
        for (u32 i = 0; i < TRESTLE_INPUT_MAX_EVTYPES; i++) {
            const trestle_input_evbits *e = &in->evbits[i];

            if (e->type == subsel && e->len) {
                for (u32 b = 0; b < e->len; b++)
                    u[b] = e->bits[b];
                size = e->len;
                break;
            }
        }
        break;
    default:
        break;                          // serial, props, abs info: size 0
    }
    c[2] = (u8)size;
}

static void input_config_write(void *ctx, trestle_virtio_dev *vdev, u32 off,
                               const u8 *buf, u32 len)
{
    trestle_virtio_input *in = (trestle_virtio_input *)ctx;

    (void)vdev;
    (void)buf;
    (void)len;
    // Only select/subsel are writable; size and the union are device-owned.
    if (off < 2)
        input_refresh_config(in);
}

static void input_reset(void *ctx, trestle_virtio_dev *vdev)
{
    trestle_virtio_input *in = (trestle_virtio_input *)ctx;

    (void)vdev;
    in->head = 0;
    in->count = 0;
    vdev->config[0] = 0;
    vdev->config[1] = 0;
    input_refresh_config(in);
}

// Status queue: the driver reports LED state and similar.  Accept and ignore.
static u32 input_handle(void *ctx, trestle_virtio_dev *vdev, u32 qidx,
                        u16 head, const trestle_virtio_buf *bufs, u32 nbufs)
{
    (void)ctx;
    (void)vdev;
    (void)qidx;
    (void)head;
    (void)bufs;
    (void)nbufs;
    return 0;
}

static const trestle_virtio_ops input_ops = {
    .handle = input_handle,
    .reset = input_reset,
    .config_write = input_config_write,
};

trestle_status trestle_virtio_input_init(trestle_virtio_input *in,
                                         const char *name, u16 product,
                                         int is_keyboard)
{
    u8 zero[VINPUT_CFG_TOTAL];

    if (!in)
        return TRESTLE_ERR_INVAL;
    // trestle_virtio_init() clears the embedded vdev; clear the rest by hand.
    in->name = name;
    in->product = product;
    in->head = in->count = in->dropped = 0;
    for (u32 i = 0; i < TRESTLE_INPUT_MAX_EVTYPES; i++)
        in->evbits[i].type = in->evbits[i].len = 0;

    if (trestle_virtio_init(&in->vdev, name, VIRTIO_ID_INPUT, &input_ops,
                            in) != TRESTLE_OK)
        return TRESTLE_ERR_INVAL;
    trestle_virtio_set_class(&in->vdev, 0x09, is_keyboard ? 0x00 : 0x02, 0x00);
    trestle_virtio_set_features(&in->vdev, 0);          // VERSION_1 only
    trestle_virtio_set_queues(&in->vdev, 2);            // eventq, statusq
    trestle_virtio_set_deferred(&in->vdev, 1u << VINPUT_EVENTQ);
    for (u32 i = 0; i < sizeof(zero); i++)
        zero[i] = 0;
    trestle_virtio_set_config(&in->vdev, zero, sizeof(zero));
    input_refresh_config(in);
    return TRESTLE_OK;
}

trestle_status trestle_virtio_input_set_evbits(trestle_virtio_input *in,
                                               u8 ev_type, const u8 *bitmap,
                                               u8 len)
{
    if (!in || !bitmap || len == 0 || len > TRESTLE_INPUT_BITMAP_MAX ||
        ev_type == 0)
        return TRESTLE_ERR_INVAL;
    for (u32 i = 0; i < TRESTLE_INPUT_MAX_EVTYPES; i++) {
        trestle_input_evbits *e = &in->evbits[i];

        if (e->type == 0 || e->type == ev_type) {
            e->type = ev_type;
            e->len = len;
            for (u32 b = 0; b < len; b++)
                e->bits[b] = bitmap[b];
            return TRESTLE_OK;
        }
    }
    return TRESTLE_ERR_INVAL;
}

trestle_status trestle_virtio_input_add(trestle_virtio_input *in,
                                        trestle_pci_host *host, int slot)
{
    if (!in || !host)
        return TRESTLE_ERR_INVAL;
    return trestle_virtio_add(host, &in->vdev, slot);
}

void trestle_virtio_input_send(trestle_virtio_input *in, u16 type, u16 code,
                               u32 value)
{
    trestle_input_event *e;

    if (!in)
        return;
    if (in->count == TRESTLE_INPUT_RING) {
        in->head = (in->head + 1) % TRESTLE_INPUT_RING;     // drop the oldest
        in->count--;
        in->dropped++;
    }
    e = &in->ring[(in->head + in->count) % TRESTLE_INPUT_RING];
    e->type = type;
    e->code = code;
    e->value = value;
    in->count++;
}

u32 trestle_virtio_input_flush(trestle_virtio_input *in)
{
    u32 delivered = 0;

    if (!in || in->count == 0)
        return 0;
    while (in->count) {
        trestle_virtio_buf bufs[TRESTLE_VIRTIO_MAX_BUFS];
        const trestle_input_event *e;
        u32 nbufs = 0;
        u16 head;
        u8 raw[8];
        int rc = trestle_virtio_queue_take(&in->vdev, VINPUT_EVENTQ, &head,
                                           bufs, &nbufs);

        if (rc == -1)
            break;                      // no parked buffer: keep the rest queued
        if (rc == -2)
            continue;                   // malformed chain, already completed
        if (nbufs == 0 || !bufs[0].write || bufs[0].len < 8) {
            trestle_virtio_queue_complete(&in->vdev, VINPUT_EVENTQ, head, 0);
            continue;
        }
        e = &in->ring[in->head];
        le16(raw + 0, e->type);
        le16(raw + 2, e->code);
        raw[4] = (u8)e->value;
        raw[5] = (u8)(e->value >> 8);
        raw[6] = (u8)(e->value >> 16);
        raw[7] = (u8)(e->value >> 24);
        trestle_dma_write(bufs[0].addr, raw, 8);
        trestle_virtio_queue_complete(&in->vdev, VINPUT_EVENTQ, head, 8);
        in->head = (in->head + 1) % TRESTLE_INPUT_RING;
        in->count--;
        delivered++;
    }
    if (delivered)
        trestle_virtio_queue_kick(&in->vdev, VINPUT_EVENTQ);
    return delivered;
}
