// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/usb_msc.c - see usb_msc.h.  Protocol references: USB
// Mass Storage Class Bulk-Only Transport 1.0 and SCSI Primary/Block Commands.
#include "usb_msc.h"
#include "rpi_hw.h"

#define CBW_SIG 0x43425355u             // "USBC"
#define CSW_SIG 0x53425355u             // "USBS"

#define SCSI_TEST_UNIT_READY   0x00
#define SCSI_REQUEST_SENSE     0x03
#define SCSI_INQUIRY           0x12
#define SCSI_READ_CAPACITY_10  0x25
#define SCSI_READ_10           0x28
#define SCSI_WRITE_10          0x2a
#define SCSI_SYNC_CACHE_10     0x35
#define SCSI_READ_16           0x88
#define SCSI_WRITE_16          0x8a
#define SCSI_SERVICE_ACTION_IN 0x9e
#define SAI_READ_CAPACITY_16   0x10

static void le32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u32 rd_le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static void be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static u32 rd_be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static u64 rd_be64(const u8 *p)
{
    return ((u64)rd_be32(p) << 32) | rd_be32(p + 4);
}

// The controller still has the device this object attached to.
static int bound(const usb_msc *m)
{
    return m && m->x && m->ep && m->ep->alive && m->ep->gen == m->gen;
}

int usb_msc_alive(const usb_msc *m)
{
    return m && m->present && bound(m);
}

// One Bulk-Only transaction.  Data moves through m->ep->bounce (the caller
// fills it for OUT and reads it for IN).  Returns 0 (passed), 1 (the device
// reported "command failed": ask for sense), or a negative transport error.
static int bot(usb_msc *m, const u8 *cdb, u32 cdb_len, int dir_in, u32 dlen,
               u32 *actual)
{
    xhci *x = m->x;
    xhci_msc *e = m->ep;
    u8 *cbw = e->buf, *csw = e->buf + 64;
    u32 got = 0, n = 0, tag;
    int rc, stalled = 0;

    if (!bound(m))
        return USB_MSC_E_NODEV;
    for (u32 i = 0; i < 31; i++)
        cbw[i] = 0;
    tag = ++m->tag;
    le32(cbw + 0, CBW_SIG);
    le32(cbw + 4, tag);
    le32(cbw + 8, dlen);
    cbw[12] = dir_in ? 0x80 : 0x00;
    cbw[13] = 0;                                    // LUN 0
    cbw[14] = (u8)cdb_len;
    for (u32 i = 0; i < cdb_len && i < 16; i++)
        cbw[15 + i] = cdb[i];
    rc = xhci_msc_bulk(x, e, 0, cbw, 31, 0);
    if (rc != 0) {
        if (rc == XHCI_E_STALL)
            xhci_msc_reset(x, e);
        return USB_MSC_E_TRANSPORT;
    }

    if (dlen) {
        rc = xhci_msc_bulk(x, e, dir_in, e->bounce, dlen, &got);
        if (rc == XHCI_E_STALL) {
            stalled = 1;
            if (xhci_msc_clear_halt(x, e, dir_in) != 0) {
                xhci_msc_reset(x, e);
                return USB_MSC_E_TRANSPORT;
            }
        } else if (rc != 0) {
            return USB_MSC_E_TRANSPORT;
        }
    }

    // The status; one retry after a stall, as the BOT spec describes.
    for (u32 attempt = 0; attempt < 2; attempt++) {
        rc = xhci_msc_bulk(x, e, 1, csw, 13, &n);
        if (rc != XHCI_E_STALL)
            break;
        if (xhci_msc_clear_halt(x, e, 1) != 0)
            break;
    }
    if (rc != 0 || n != 13 || rd_le32(csw) != CSW_SIG ||
        rd_le32(csw + 4) != tag || csw[12] > 2) {
        xhci_msc_reset(x, e);
        return USB_MSC_E_TRANSPORT;
    }
    if (csw[12] == 2) {                             // phase error
        xhci_msc_reset(x, e);
        return USB_MSC_E_TRANSPORT;
    }
    if (actual)
        *actual = got;
    return (csw[12] == 1 || stalled) ? 1 : 0;
}

static int scsi_sense(usb_msc *m, u8 *key, u8 *asc)
{
    u8 cdb[6] = { SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0 };
    u32 got = 0;
    int rc = bot(m, cdb, 6, 1, 18, &got);

    *key = *asc = 0;
    if (rc == 0 && got >= 14) {
        const u8 *d = m->ep->bounce;

        *key = d[2] & 0x0f;
        *asc = d[12];
    }
    return rc;
}

static int scsi_xfer(usb_msc *m, int write, u64 lba, u32 nblk)
{
    u8 cdb[16];
    u32 dlen = nblk * m->bsz;

    for (u32 i = 0; i < 16; i++)
        cdb[i] = 0;
    if (lba + nblk <= 0x100000000ull && nblk <= 0xffffu) {
        cdb[0] = write ? SCSI_WRITE_10 : SCSI_READ_10;
        be32(cdb + 2, (u32)lba);
        cdb[7] = (u8)(nblk >> 8);
        cdb[8] = (u8)nblk;
        return bot(m, cdb, 10, !write, dlen, 0);
    }
    cdb[0] = write ? SCSI_WRITE_16 : SCSI_READ_16;
    be32(cdb + 2, (u32)(lba >> 32));
    be32(cdb + 6, (u32)lba);
    be32(cdb + 10, nblk);
    return bot(m, cdb, 16, !write, dlen, 0);
}

int usb_msc_attach(usb_msc *m, xhci *x, u32 idx)
{
    xhci_msc *ep;
    u8 cdb[16];
    u32 got = 0;
    int rc, ready = 0;

    if (!m || !x || idx >= XHCI_MAX_MSC || !x->msc[idx].alive)
        return USB_MSC_E_NODEV;
    ep = &x->msc[idx];
    m->x = x;
    m->ep = ep;
    m->present = 0;
    m->gen = ep->gen;
    m->tag = 0;
    m->vendor[0] = m->product[0] = 0;

    // Some units answer nothing useful until their first command has cleared
    // a power-on condition; INQUIRY is allowed regardless.
    for (u32 i = 0; i < 16; i++)
        cdb[i] = 0;
    cdb[0] = SCSI_INQUIRY;
    cdb[4] = 36;
    rc = bot(m, cdb, 6, 1, 36, &got);
    if (rc < 0)
        return USB_MSC_E_TRANSPORT;
    if (rc == 0 && got >= 36) {
        const u8 *d = ep->bounce;

        for (u32 i = 0; i < 8; i++)
            m->vendor[i] = (d[8 + i] >= 0x20 && d[8 + i] < 0x7f) ? (char)d[8 + i] : ' ';
        m->vendor[8] = 0;
        for (u32 i = 0; i < 16; i++)
            m->product[i] = (d[16 + i] >= 0x20 && d[16 + i] < 0x7f) ? (char)d[16 + i] : ' ';
        m->product[16] = 0;
        if ((d[0] & 0x1fu) != 0x00 && (d[0] & 0x1fu) != 0x0e)
            return USB_MSC_E_UNSUPP;            // not a disk
    }

    // Wait until the unit is ready (spin-up, unit attention, ...).
    for (u32 tries = 0; tries < 40 && !ready; tries++) {
        u8 key, asc;

        for (u32 i = 0; i < 16; i++)
            cdb[i] = 0;
        rc = bot(m, cdb, 6, 1, 0, 0);           // TEST UNIT READY
        if (rc < 0)
            return USB_MSC_E_TRANSPORT;
        if (rc == 0) {
            ready = 1;
            break;
        }
        if (scsi_sense(m, &key, &asc) < 0)
            return USB_MSC_E_TRANSPORT;
        rpi_udelay(150000);
    }
    if (!ready)
        return USB_MSC_E_NOTREADY;

    for (u32 i = 0; i < 16; i++)
        cdb[i] = 0;
    cdb[0] = SCSI_READ_CAPACITY_10;
    rc = bot(m, cdb, 10, 1, 8, &got);
    if (rc != 0 || got < 8)
        return rc < 0 ? USB_MSC_E_TRANSPORT : USB_MSC_E_NOTREADY;
    {
        const u8 *d = ep->bounce;
        u32 last = rd_be32(d);

        m->bsz = rd_be32(d + 4);
        m->blocks = (u64)last + 1u;
        if (last == 0xffffffffu) {              // > 2 TiB: READ CAPACITY (16)
            for (u32 i = 0; i < 16; i++)
                cdb[i] = 0;
            cdb[0] = SCSI_SERVICE_ACTION_IN;
            cdb[1] = SAI_READ_CAPACITY_16;
            be32(cdb + 10, 32);
            rc = bot(m, cdb, 16, 1, 32, &got);
            if (rc != 0 || got < 12)
                return rc < 0 ? USB_MSC_E_TRANSPORT : USB_MSC_E_NOTREADY;
            m->blocks = rd_be64(d) + 1u;
            m->bsz = rd_be32(d + 8);
        }
    }
    if ((m->bsz != 512 && m->bsz != 4096) || m->blocks == 0)
        return USB_MSC_E_UNSUPP;
    m->num_blocks = m->blocks * (m->bsz / 512u);
    m->present = 1;
    return 0;
}

// ---- block callbacks --------------------------------------------------------
static void copy(void *dst, const void *src, u32 len)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;

    for (u32 i = 0; i < len; i++)
        d[i] = s[i];
}

int usb_msc_read(void *ctx, u64 lba, void *buf, u32 blocks)
{
    usb_msc *m = (usb_msc *)ctx;
    u8 *out = (u8 *)buf;
    u8 *bounce;

    if (!usb_msc_alive(m) || !buf || lba >= m->num_blocks ||
        blocks > m->num_blocks - lba)
        return -1;
    bounce = m->ep->bounce;
    if (m->bsz == 512) {
        while (blocks) {
            u32 c = blocks > XHCI_MSC_BOUNCE / 512u ? XHCI_MSC_BOUNCE / 512u
                                                    : blocks;

            if (scsi_xfer(m, 0, lba, c) != 0)
                return -1;
            copy(out, bounce, c * 512u);
            out += c * 512u;
            lba += c;
            blocks -= c;
        }
        return 0;
    }
    while (blocks) {                            // 4 KiB logical blocks
        u32 off = (u32)(lba & 7u);
        u32 nat = (off + blocks + 7u) / 8u;
        u32 take;

        if (nat > XHCI_MSC_BOUNCE / 4096u)
            nat = XHCI_MSC_BOUNCE / 4096u;
        take = nat * 8u - off;
        if (take > blocks)
            take = blocks;
        if (scsi_xfer(m, 0, lba >> 3, nat) != 0)
            return -1;
        copy(out, bounce + off * 512u, take * 512u);
        out += take * 512u;
        lba += take;
        blocks -= take;
    }
    return 0;
}

int usb_msc_write(void *ctx, u64 lba, const void *buf, u32 blocks)
{
    usb_msc *m = (usb_msc *)ctx;
    const u8 *in = (const u8 *)buf;
    u8 *bounce;

    if (!usb_msc_alive(m) || !buf || lba >= m->num_blocks ||
        blocks > m->num_blocks - lba)
        return -1;
    bounce = m->ep->bounce;
    if (m->bsz == 512) {
        while (blocks) {
            u32 c = blocks > XHCI_MSC_BOUNCE / 512u ? XHCI_MSC_BOUNCE / 512u
                                                    : blocks;

            copy(bounce, in, c * 512u);
            if (scsi_xfer(m, 1, lba, c) != 0)
                return -1;
            in += c * 512u;
            lba += c;
            blocks -= c;
        }
        return 0;
    }
    while (blocks) {
        u32 off = (u32)(lba & 7u);

        if (off == 0 && blocks >= 8u) {         // whole native blocks
            u32 nat = blocks / 8u;

            if (nat > XHCI_MSC_BOUNCE / 4096u)
                nat = XHCI_MSC_BOUNCE / 4096u;
            copy(bounce, in, nat * 4096u);
            if (scsi_xfer(m, 1, lba >> 3, nat) != 0)
                return -1;
            in += nat * 4096u;
            lba += nat * 8u;
            blocks -= nat * 8u;
        } else {                                // partial: read-modify-write
            u32 take = 8u - off > blocks ? blocks : 8u - off;

            if (scsi_xfer(m, 0, lba >> 3, 1) != 0)
                return -1;
            copy(bounce + off * 512u, in, take * 512u);
            if (scsi_xfer(m, 1, lba >> 3, 1) != 0)
                return -1;
            in += take * 512u;
            lba += take;
            blocks -= take;
        }
    }
    return 0;
}

int usb_msc_flush(void *ctx)
{
    usb_msc *m = (usb_msc *)ctx;
    u8 cdb[16], key, asc;
    int rc;

    if (!usb_msc_alive(m))
        return -1;
    for (u32 i = 0; i < 16; i++)
        cdb[i] = 0;
    cdb[0] = SCSI_SYNC_CACHE_10;                // LBA 0, 0 blocks = everything
    rc = bot(m, cdb, 10, 1, 0, 0);
    if (rc == 0)
        return 0;
    if (rc < 0)
        return -1;
    // "Invalid command": a device without a volatile cache. Nothing to flush.
    if (scsi_sense(m, &key, &asc) == 0 && key == 5)
        return 0;
    return -1;
}

void usb_msc_fill_ops(usb_msc *m, trestle_block_ops *ops)
{
    ops->num_blocks = m->num_blocks;
    ops->read = usb_msc_read;
    ops->write = usb_msc_write;
    ops->flush = usb_msc_flush;
}
