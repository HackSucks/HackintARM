// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/xhci_poll.c - see xhci_poll.h.  Structure layouts follow
// the eXtensible Host Controller Interface for USB, revision 1.2.
#include "xhci_poll.h"
#include "rpi_hw.h"

// ---- capability / operational / runtime registers --------------------------
#define CAP_HCSPARAMS1   0x04
#define CAP_HCSPARAMS2   0x08
#define CAP_HCCPARAMS1   0x10
#define CAP_DBOFF        0x14
#define CAP_RTSOFF       0x18

#define OP_USBCMD        0x00
#define OP_USBSTS        0x04
#define OP_PAGESIZE      0x08
#define OP_CRCR          0x18
#define OP_DCBAAP        0x30
#define OP_CONFIG        0x38
#define OP_PORT(n)       (0x400u + 0x10u * ((n) - 1u))

#define CMD_RS           (1u << 0)
#define CMD_HCRST        (1u << 1)
#define STS_HCH          (1u << 0)
#define STS_CNR          (1u << 11)

#define RT_IR0           0x20
#define IR_IMAN          0x00
#define IR_ERSTSZ        0x08
#define IR_ERSTBA        0x10
#define IR_ERDP          0x18
#define ERDP_EHB         (1u << 3)

#define PORTSC_CCS       (1u << 0)
#define PORTSC_PED       (1u << 1)
#define PORTSC_PR        (1u << 4)
#define PORTSC_PP        (1u << 9)
#define PORTSC_CHANGES   0x00fe0000u        // CSC PEC WRC OCC PRC PLC CEC
#define PORTSC_CSC       (1u << 17)
#define PORTSC_PRC       (1u << 21)
#define PORTSC_WPR       (1u << 31)
#define PORTSC_KEEP      ((1u << 9) | (7u << 25))   // PP and the wake enables

// ---- TRBs ------------------------------------------------------------------
#define TRB_NORMAL       1u
#define TRB_SETUP        2u
#define TRB_DATA         3u
#define TRB_STATUS       4u
#define TRB_LINK         6u
#define TRB_CMD_ENABLE_SLOT   9u
#define TRB_CMD_DISABLE_SLOT  10u
#define TRB_CMD_ADDRESS_DEV   11u
#define TRB_CMD_CONFIG_EP     12u
#define TRB_CMD_EVAL_CTX      13u
#define TRB_CMD_RESET_EP      14u
#define TRB_CMD_SET_TR_DEQ    16u
#define TRB_EV_TRANSFER       32u
#define TRB_EV_CMD_COMPLETE   33u
#define TRB_EV_PORT_CHANGE    34u

#define TRB_IOC          (1u << 5)
#define TRB_IDT          (1u << 6)
#define TRB_ISP          (1u << 2)
#define TRB_CHAIN        (1u << 4)
#define TRB_DIR_IN       (1u << 16)
#define TRB_TC           (1u << 1)

#define CC_SUCCESS       1u
#define CC_STALL         6u
#define CC_SHORT         13u

#define EVT_TRBS         256u
#define PAGE             4096u

#define SPEED_FS 1u
#define SPEED_LS 2u
#define SPEED_HS 3u
#define SPEED_SS 4u

#define DWC3_GCTL        0xc110
#define DWC3_GSNPSID     0xc120

// ---- helpers ---------------------------------------------------------------
static u32 rd(const xhci *x, u64 a) { return rpi_rd32(a); }
static void wr(const xhci *x, u64 a, u32 v) { rpi_wr32(a, v); }
static void wr64(const xhci *x, u64 a, u64 v)
{
    rpi_wr32(a, (u32)v);
    rpi_wr32(a + 4, (u32)(v >> 32));
}

static u64 dma_of(const xhci *x, const void *p)
{
    return (u64)(usize)p + x->dma_offset;
}

static void zero(void *p, u32 len)
{
    volatile u8 *b = (volatile u8 *)p;

    for (u32 i = 0; i < len; i++)
        b[i] = 0;
}

static void copy(void *dst, const void *src, u32 len)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;

    for (u32 i = 0; i < len; i++)
        d[i] = s[i];
}

static u8 *pool_page(xhci *x)
{
    usize a = ((usize)&x->pool[0] + PAGE - 1) & ~(usize)(PAGE - 1);
    u8 *p;

    if (x->pool_off + PAGE > XHCI_POOL_PAGES * PAGE)
        return 0;
    p = (u8 *)(a + x->pool_off);
    x->pool_off += PAGE;
    zero(p, PAGE);
    rpi_dma_sync(p, PAGE);
    return p;
}

static void db(const xhci *x, u32 n, u32 target)
{
    rpi_barrier();
    wr(x, x->db + 4u * n, target);
}

// ---- rings -----------------------------------------------------------------
// Push one TRB on a producer ring; handles the Link TRB.  Returns the DMA
// address of the TRB written (the value events name it by).
static u64 ring_push(xhci *x, u8 *ring, u32 *enq, u32 *cycle, u32 lo, u32 hi,
                     u32 status, u32 ctrl)
{
    volatile u32 *t;

    if (*enq == XHCI_RING_TRBS - 1u) {
        u64 base = dma_of(x, ring);

        t = (volatile u32 *)(ring + *enq * 16u);
        t[0] = (u32)base;
        t[1] = (u32)(base >> 32);
        t[2] = 0;
        t[3] = (TRB_LINK << 10) | TRB_TC | *cycle;
        rpi_dma_sync((const void *)t, 16);
        *cycle ^= 1u;
        *enq = 0;
    }
    t = (volatile u32 *)(ring + *enq * 16u);
    t[0] = lo;
    t[1] = hi;
    t[2] = status;
    t[3] = ctrl | *cycle;
    rpi_dma_sync((const void *)t, 16);
    {
        u64 a = dma_of(x, (const void *)t);

        (*enq)++;
        return a;
    }
}

// ---- events ----------------------------------------------------------------
static void ev_ack(xhci *x)
{
    u64 p = dma_of(x, x->evt_ring + x->evt_deq * 16u);

    wr64(x, x->rt + RT_IR0 + IR_ERDP, p | ERDP_EHB);
}

static int ev_next(xhci *x, u32 *e)
{
    volatile u32 *t = (volatile u32 *)(x->evt_ring + x->evt_deq * 16u);

    rpi_dma_sync((const void *)t, 16);
    if ((t[3] & 1u) != x->evt_cycle)
        return 0;
    e[0] = t[0];
    e[1] = t[1];
    e[2] = t[2];
    e[3] = t[3];
    if (++x->evt_deq == EVT_TRBS) {
        x->evt_deq = 0;
        x->evt_cycle ^= 1u;
    }
    return 1;
}

static void intr_arm(xhci *x, xhci_intr *ie)
{
    ring_push(x, ie->ring, &ie->enq, &ie->cycle, (u32)dma_of(x, ie->buf),
              (u32)(dma_of(x, ie->buf) >> 32), ie->mps,
              (TRB_NORMAL << 10) | TRB_IOC);
    db(x, ie->slot, ie->dci);
}

static void pend_push(xhci *x, int kind, const u8 *data, u32 len)
{
    xhci_report *r;

    if (len > sizeof(r->data))
        len = sizeof(r->data);
    if (x->pend_count == XHCI_PENDING) {
        x->pend_head = (x->pend_head + 1) % XHCI_PENDING;   // drop the oldest
        x->pend_count--;
    }
    r = &x->pend[(x->pend_head + x->pend_count) % XHCI_PENDING];
    r->kind = (u8)kind;
    r->len = (u8)len;
    for (u32 i = 0; i < len; i++)
        r->data[i] = data[i];
    x->pend_count++;
}

// An event nobody is waiting for.
static void ev_dispatch(xhci *x, const u32 *e)
{
    u32 type = (e[3] >> 10) & 0x3fu;

    if (type == TRB_EV_PORT_CHANGE) {
        u32 port = e[0] >> 24;

        if (port >= 1 && port <= XHCI_MAX_PORTS)
            x->port_dirty |= 1ull << port;
        return;
    }
    if (type != TRB_EV_TRANSFER)
        return;
    {
        u32 slot = e[3] >> 24, dci = (e[3] >> 16) & 0x1fu;
        u32 cc = e[2] >> 24, resid = e[2] & 0xffffffu;

        for (u32 i = 0; i < XHCI_MAX_INTR; i++) {
            xhci_intr *ie = &x->intr[i];

            if (!ie->alive || ie->slot != slot || ie->dci != dci)
                continue;
            if (cc == CC_SUCCESS || cc == CC_SHORT) {
                u32 n = resid <= ie->mps ? ie->mps - resid : 0;

                rpi_dma_sync(ie->buf, 64);
                if (n)
                    pend_push(x, ie->kind, ie->buf, n);
                ie->errors = 0;
                x->reports++;
                intr_arm(x, ie);
            } else {
                // Stall / transaction error / device gone.  No recovery in
                // v1: stop polling this endpoint rather than spin on it.
                x->last_cc = cc;
                ie->alive = 0;
                x->dead_eps++;
            }
            return;
        }
    }
}

// Wait for the event of `type` that names TRB `ptr` (0 = any of that type).
static int ev_wait(xhci *x, u32 type, u64 ptr, u32 timeout_us, u32 *out)
{
    u64 end = rpi_now_us() + timeout_us;

    for (;;) {
        u32 e[4];

        while (ev_next(x, e)) {
            u64 p = (u64)e[0] | ((u64)e[1] << 32);

            ev_ack(x);
            if (((e[3] >> 10) & 0x3fu) == type && (ptr == 0 || p == ptr)) {
                for (u32 i = 0; i < 4; i++)
                    out[i] = e[i];
                return 0;
            }
            ev_dispatch(x, e);
        }
        if (rpi_now_us() >= end)
            return XHCI_E_TIMEOUT;
        rpi_udelay(20);
    }
}

// ---- commands --------------------------------------------------------------
static int cmd(xhci *x, u32 type, u64 param, u32 ctrl, u32 *slot_out)
{
    u32 e[4], cc;
    u64 ptr;
    int rc;

    ptr = ring_push(x, x->cmd_ring, &x->cmd_enq, &x->cmd_cycle, (u32)param,
                    (u32)(param >> 32), 0, (type << 10) | ctrl);
    db(x, 0, 0);
    rc = ev_wait(x, TRB_EV_CMD_COMPLETE, ptr, 1000000, e);
    if (rc != 0)
        return rc;
    cc = e[2] >> 24;
    if (slot_out)
        *slot_out = e[3] >> 24;
    if (cc != CC_SUCCESS) {
        x->last_cc = cc;
        return XHCI_E_CMD;
    }
    return 0;
}

// ---- bring-up --------------------------------------------------------------
static void scan_protocols(xhci *x, u32 hccp1)
{
    u32 off = (hccp1 >> 16) & 0xffffu;      // dwords from `base`
    u32 guard = 0;

    for (u32 i = 0; i <= XHCI_MAX_PORTS; i++)
        x->port_usb3[i] = 0;
    while (off && guard++ < 64) {
        u64 a = x->base + (u64)off * 4u;
        u32 h = rd(x, a), id = h & 0xffu, next = (h >> 8) & 0xffu;

        if (id == 2) {                      // Supported Protocol
            u32 major = h >> 24;
            u32 w2 = rd(x, a + 8);
            u32 first = w2 & 0xffu, count = (w2 >> 8) & 0xffu;

            for (u32 p = first; p < first + count && p <= XHCI_MAX_PORTS; p++)
                x->port_usb3[p] = (major >= 3) ? 1 : 0;
        }
        if (!next)
            break;
        off += next;
    }
}

int xhci_init(xhci *x, u64 base_cpu, u64 dma_offset)
{
    u32 hcs1, hcs2, hccp1, ver, snps;

    if (!x || !base_cpu)
        return XHCI_E_NOTXHCI;
    x->base = base_cpu;
    x->dma_offset = dma_offset;
    x->pool_off = 0;
    x->running = 0;
    x->pend_head = x->pend_count = 0;
    x->last_cc = 0;
    x->reports = x->dead_eps = 0;
    x->hub_scanned = 0;
    for (u32 i = 0; i < XHCI_MAX_DEV; i++) {
        xhci_dev *d = &x->dev[i];

        d->used = 0;
        d->slot = 0;
        d->out_ctx = d->in_ctx = d->ep0_ring = d->buf = 0;
    }
    for (u32 i = 0; i < XHCI_MAX_INTR; i++) {
        x->intr[i].used = x->intr[i].alive = 0;
        x->intr[i].ring = 0;
    }
    for (u32 i = 0; i < XHCI_MAX_MSC; i++) {
        xhci_msc *m = &x->msc[i];

        m->used = m->alive = 0;
        m->ring_in = m->ring_out = m->buf = m->bounce = 0;
        m->gen = 0;
    }
    for (u32 i = 0; i <= XHCI_MAX_PORTS; i++) {
        x->port_state[i] = XHCI_PORT_NONE;
        x->port_since[i] = 0;
    }
    x->port_dirty = 0;

    ver = rd(x, base_cpu) >> 16;                    // HCIVERSION
    if (ver < 0x0090u || ver > 0x0120u)
        return XHCI_E_NOTXHCI;
    x->caplen = rd(x, base_cpu) & 0xffu;
    hcs1 = rd(x, base_cpu + CAP_HCSPARAMS1);
    hcs2 = rd(x, base_cpu + CAP_HCSPARAMS2);
    hccp1 = rd(x, base_cpu + CAP_HCCPARAMS1);
    x->max_slots = hcs1 & 0xffu;
    x->max_ports = hcs1 >> 24;
    if (x->max_ports > XHCI_MAX_PORTS)
        x->max_ports = XHCI_MAX_PORTS;
    x->scratch = (((hcs2 >> 21) & 0x1fu) << 5) | ((hcs2 >> 27) & 0x1fu);
    x->csz = (hccp1 & (1u << 2)) ? 64u : 32u;
    if (!(hccp1 & 1u))
        return XHCI_E_NO64;
    if (x->max_slots == 0 || x->max_ports == 0)
        return XHCI_E_NOTXHCI;
    x->op = base_cpu + x->caplen;
    x->db = base_cpu + (rd(x, base_cpu + CAP_DBOFF) & ~3u);
    x->rt = base_cpu + (rd(x, base_cpu + CAP_RTSOFF) & ~0x1fu);
    scan_protocols(x, hccp1);

    if (x->dwc3) {
        // RP1's xHCI is a Synopsys DWC3 core.  Its global registers share the
        // window; make sure it is in host mode (firmware normally did this).
        snps = rd(x, base_cpu + DWC3_GSNPSID);
        rpi_loghex("usb: DWC3 GSNPSID    : ", snps);
        if ((snps >> 16) == 0x5533u || (snps >> 16) == 0x3331u) {
            u32 gctl = rd(x, base_cpu + DWC3_GCTL);

            if (((gctl >> 12) & 3u) != 1u) {
                rpi_log("usb: DWC3 not in host mode; setting it\n");
                gctl = (gctl & ~(3u << 12)) | (1u << 12);
                wr(x, base_cpu + DWC3_GCTL, gctl);
            }
        }
    }

    // Halt, then reset.
    if (rd(x, x->op + OP_USBCMD) & CMD_RS) {
        wr(x, x->op + OP_USBCMD, rd(x, x->op + OP_USBCMD) & ~CMD_RS);
        if (RPI_WAIT(rd(x, x->op + OP_USBSTS) & STS_HCH, 100000, 100) != 0)
            return XHCI_E_TIMEOUT;
    }
    wr(x, x->op + OP_USBCMD, CMD_HCRST);
    if (RPI_WAIT(!(rd(x, x->op + OP_USBCMD) & CMD_HCRST) &&
                 !(rd(x, x->op + OP_USBSTS) & STS_CNR), 1000000, 100) != 0)
        return XHCI_E_TIMEOUT;
    if (!(rd(x, x->op + OP_PAGESIZE) & 1u))
        return XHCI_E_NOTXHCI;                      // needs 4 KiB pages

    // Memory.
    x->dcbaa = pool_page(x);
    x->cmd_ring = pool_page(x);
    x->evt_ring = pool_page(x);
    x->erst = pool_page(x);
    if (!x->dcbaa || !x->cmd_ring || !x->evt_ring || !x->erst)
        return XHCI_E_NOMEM;
    if (x->scratch) {
        u64 *arr;

        x->scratch_arr = pool_page(x);
        if (!x->scratch_arr || x->scratch > PAGE / 8u)
            return XHCI_E_NOMEM;
        arr = (u64 *)x->scratch_arr;
        for (u32 i = 0; i < x->scratch; i++) {
            u8 *pg = pool_page(x);

            if (!pg)
                return XHCI_E_NOMEM;
            arr[i] = dma_of(x, pg);
        }
        rpi_dma_sync(x->scratch_arr, PAGE);
        ((u64 *)x->dcbaa)[0] = dma_of(x, x->scratch_arr);
    }
    rpi_dma_sync(x->dcbaa, PAGE);

    x->cmd_enq = 0;
    x->cmd_cycle = 1;
    x->evt_deq = 0;
    x->evt_cycle = 1;
    {
        volatile u32 *seg = (volatile u32 *)x->erst;
        u64 er = dma_of(x, x->evt_ring);

        seg[0] = (u32)er;
        seg[1] = (u32)(er >> 32);
        seg[2] = EVT_TRBS;
        seg[3] = 0;
        rpi_dma_sync((const void *)seg, 16);
    }

    {
        u32 slots = x->max_slots > 8u ? 8u : x->max_slots;

        wr(x, x->op + OP_CONFIG, slots);
    }
    wr64(x, x->op + OP_DCBAAP, dma_of(x, x->dcbaa));
    wr64(x, x->op + OP_CRCR, dma_of(x, x->cmd_ring) | 1u);

    wr(x, x->rt + RT_IR0 + IR_IMAN, 0);             // interrupts stay off
    wr(x, x->rt + RT_IR0 + IR_ERSTSZ, 1);
    wr64(x, x->rt + RT_IR0 + IR_ERDP, dma_of(x, x->evt_ring));
    wr64(x, x->rt + RT_IR0 + IR_ERSTBA, dma_of(x, x->erst));

    wr(x, x->op + OP_USBCMD, CMD_RS);               // run, INTE off
    if (RPI_WAIT(!(rd(x, x->op + OP_USBSTS) & STS_HCH), 100000, 100) != 0)
        return XHCI_E_TIMEOUT;
    x->running = 1;
    return 0;
}

// ---- control transfers -----------------------------------------------------
static u32 *ctx_at(const xhci *x, u8 *base, u32 index)
{
    return (u32 *)(base + (usize)index * x->csz);
}

// Un-halt an endpoint after a STALL: Reset Endpoint, then move the dequeue
// pointer past the failed TD to where the next TRB will be written.
static int ep_recover(xhci *x, u32 slot, u32 dci, u8 *ring, u32 enq,
                      u32 cycle)
{
    u64 deq = dma_of(x, ring + enq * 16u) | cycle;
    u32 ctl = (slot << 24) | (dci << 16);

    if (enq == XHCI_RING_TRBS - 1u)             // the next push wraps first
        deq = dma_of(x, ring) | (cycle ^ 1u);
    if (cmd(x, TRB_CMD_RESET_EP, 0, ctl, 0) != 0)
        return XHCI_E_CMD;
    return cmd(x, TRB_CMD_SET_TR_DEQ, deq, ctl, 0);
}

static int ctrl_xfer(xhci *x, xhci_dev *d, u8 bm, u8 req, u16 wval, u16 widx,
                     u16 wlen)
{
    int in = (bm & 0x80u) != 0;
    u32 setup_lo, setup_hi, trt;
    u64 stat_ptr;
    u32 e[4], cc;
    int rc;

    setup_lo = (u32)bm | ((u32)req << 8) | ((u32)wval << 16);
    setup_hi = (u32)widx | ((u32)wlen << 16);
    trt = wlen == 0 ? 0u : (in ? 3u : 2u);

    if (wlen && !in)
        rpi_dma_sync(d->buf, wlen);
    ring_push(x, d->ep0_ring, &d->ep0_enq, &d->ep0_cycle, setup_lo, setup_hi,
              8, (TRB_SETUP << 10) | TRB_IDT | (trt << 16));
    if (wlen) {
        u64 b = dma_of(x, d->buf);

        ring_push(x, d->ep0_ring, &d->ep0_enq, &d->ep0_cycle, (u32)b,
                  (u32)(b >> 32), wlen,
                  (TRB_DATA << 10) | (in ? (TRB_DIR_IN | TRB_ISP) : 0));
    }
    stat_ptr = ring_push(x, d->ep0_ring, &d->ep0_enq, &d->ep0_cycle, 0, 0, 0,
                         (TRB_STATUS << 10) | TRB_IOC |
                         ((wlen == 0 || !in) ? TRB_DIR_IN : 0));
    db(x, d->slot, 1);
    rc = ev_wait(x, TRB_EV_TRANSFER, stat_ptr, 1000000, e);
    if (rc != 0)
        return rc;
    cc = e[2] >> 24;
    if (cc != CC_SUCCESS && cc != CC_SHORT) {
        x->last_cc = cc;
        if (cc == CC_STALL)
            ep_recover(x, d->slot, 1, d->ep0_ring, d->ep0_enq, d->ep0_cycle);
        return XHCI_E_XFER;
    }
    if (wlen && in)
        rpi_dma_sync(d->buf, wlen);
    return 0;
}

static int get_desc(xhci *x, xhci_dev *d, u8 type, u8 idx, u16 len)
{
    return ctrl_xfer(x, d, 0x80, 6, (u16)((type << 8) | idx), 0, len);
}

// ---- device setup ----------------------------------------------------------
static u16 ep0_mps(u32 speed)
{
    switch (speed) {
    case SPEED_SS: return 512;
    case SPEED_HS: return 64;
    default:       return 8;
    }
}

// A per-device page: allocated the first time, zeroed and reused afterwards.
static u8 *page_for(xhci *x, u8 **slot)
{
    if (!*slot) {
        *slot = pool_page(x);
        return *slot;
    }
    zero(*slot, PAGE);
    rpi_dma_sync(*slot, PAGE);
    return *slot;
}

// Tear a device down: stop reporting its endpoints (and tell the consumer),
// release its slot, free its table entries.  Pages stay allocated for reuse.
static void dev_remove(xhci *x, xhci_dev *d)
{
    u8 idx = (u8)(d - x->dev);

    // Whatever hangs off a hub goes first.
    for (u32 i = 0; i < XHCI_MAX_DEV; i++)
        if (x->dev[i].used && x->dev[i].parent == idx + 1)
            dev_remove(x, &x->dev[i]);
    for (u32 i = 0; i < XHCI_MAX_INTR; i++) {
        xhci_intr *ie = &x->intr[i];

        if (ie->used && ie->dev == idx) {
            if (ie->alive)
                pend_push(x, ie->kind, 0, 0);       // "gone"
            ie->alive = 0;
            ie->used = 0;
        }
    }
    for (u32 i = 0; i < XHCI_MAX_MSC; i++) {
        xhci_msc *m = &x->msc[i];

        if (m->used && m->dev == idx) {
            m->alive = 0;
            m->used = 0;
        }
    }
    if (d->slot) {
        cmd(x, TRB_CMD_DISABLE_SLOT, 0, (u32)d->slot << 24, 0);
        ((u64 *)x->dcbaa)[d->slot] = 0;
        rpi_dma_sync(x->dcbaa, PAGE);
    }
    d->used = 0;
    d->slot = 0;
    d->hub_ports = 0;
}

static xhci_intr *intr_alloc(xhci *x)
{
    for (u32 i = 0; i < XHCI_MAX_INTR; i++)
        if (!x->intr[i].used)
            return &x->intr[i];
    return 0;
}

static int msc_pages(xhci *x, xhci_msc *m)
{
    if (!m->ring_in) {
        m->ring_in = pool_page(x);
        m->ring_out = pool_page(x);
        m->buf = pool_page(x);
        m->bounce = pool_page(x);
        if (!m->ring_in || !m->ring_out || !m->buf || !m->bounce)
            return XHCI_E_NOMEM;
        for (u32 k = 1; k < XHCI_MSC_BOUNCE / PAGE; k++)
            if (pool_page(x) != m->bounce + (usize)k * PAGE)
                return XHCI_E_NOMEM;
        return 0;
    }
    page_for(x, &m->ring_in);
    page_for(x, &m->ring_out);
    page_for(x, &m->buf);
    return 0;
}

static void bulk_ctx(const xhci *x, u8 *in_ctx, u32 dci, u32 type, u32 mps,
                     u8 *ring)
{
    u32 *c = ctx_at(x, in_ctx, dci + 1);

    c[0] = 0;
    c[1] = (3u << 1) | (type << 3) | (mps << 16);
    c[2] = (u32)dma_of(x, ring) | 1u;
    c[3] = (u32)(dma_of(x, ring) >> 32);
    c[4] = mps;
}

// Where a device sits.
typedef struct {
    u8  port;                       // root port
    u8  speed;
    u8  tt_slot, tt_port;
    u8  parent, parent_port;
    u32 route;
} usb_place;

static int hub_setup(xhci *x, xhci_dev *d, u8 config_value);

static int setup_device(xhci *x, const usb_place *at)
{
    u32 port = at->port, speed = at->speed;
    xhci_dev *d = 0;
    u32 slot = 0, didx = 0;
    u32 *c;
    u16 mps;
    xhci_hid_if hid[4];
    xhci_msc_if mi;
    xhci_msc *msc = 0;
    u32 nh, nm, total, cfgval;
    int is_hub = 0, rc;

    for (u32 i = 0; i < XHCI_MAX_DEV; i++)
        if (!x->dev[i].used) {
            d = &x->dev[i];
            didx = i;
            break;
        }
    if (!d)
        return XHCI_E_NOMEM;
    rc = cmd(x, TRB_CMD_ENABLE_SLOT, 0, 0, &slot);
    if (rc != 0)
        return rc;
    d->slot = (u8)slot;
    d->port = (u8)port;
    d->speed = (u8)speed;
    d->vid = d->pid = 0;
    d->dev_class = 0;
    d->route = at->route;
    d->tt_slot = at->tt_slot;
    d->tt_port = at->tt_port;
    d->parent = at->parent;
    d->parent_port = at->parent_port;
    d->hub_ports = 0;
    d->used = 1;
    if (!page_for(x, &d->out_ctx) || !page_for(x, &d->in_ctx) ||
        !page_for(x, &d->ep0_ring) || !page_for(x, &d->buf)) {
        rc = XHCI_E_NOMEM;
        goto fail;
    }
    d->ep0_enq = 0;
    d->ep0_cycle = 1;
    mps = ep0_mps(speed);

    c = ctx_at(x, d->in_ctx, 0);
    c[1] = (1u << 0) | (1u << 1);                       // add slot + EP0
    c = ctx_at(x, d->in_ctx, 1);
    c[0] = at->route | (speed << 20) | (1u << 27);
    c[1] = port << 16;
    c[2] = (u32)at->tt_slot | ((u32)at->tt_port << 8);
    c = ctx_at(x, d->in_ctx, 2);                        // EP0 (DCI 1)
    c[1] = (3u << 1) | (4u << 3) | ((u32)mps << 16);
    c[2] = (u32)dma_of(x, d->ep0_ring) | 1u;
    c[3] = (u32)(dma_of(x, d->ep0_ring) >> 32);
    c[4] = 8;
    rpi_dma_sync(d->in_ctx, PAGE);
    ((u64 *)x->dcbaa)[slot] = dma_of(x, d->out_ctx);
    rpi_dma_sync(x->dcbaa, PAGE);

    rc = cmd(x, TRB_CMD_ADDRESS_DEV, dma_of(x, d->in_ctx),
             (u32)slot << 24, 0);
    if (rc != 0)
        goto fail;

    // The first 8 bytes of the device descriptor carry the real EP0 size.
    rc = get_desc(x, d, 1, 0, 8);
    if (rc != 0)
        goto fail;
    {
        u32 want = d->buf[7];

        if (speed == SPEED_SS)
            want = want < 16 ? (1u << want) : 0;
        if (want && want != mps) {
            zero(d->in_ctx, PAGE);
            c = ctx_at(x, d->in_ctx, 0);
            c[1] = 1u << 1;                             // evaluate EP0 only
            c = ctx_at(x, d->in_ctx, 2);
            c[1] = (3u << 1) | (4u << 3) | (want << 16);
            rpi_dma_sync(d->in_ctx, PAGE);
            rc = cmd(x, TRB_CMD_EVAL_CTX, dma_of(x, d->in_ctx),
                     (u32)slot << 24, 0);
            if (rc != 0)
                goto fail;
        }
    }
    rc = get_desc(x, d, 1, 0, 18);
    if (rc != 0)
        goto fail;
    d->dev_class = d->buf[4];
    d->vid = (u16)(d->buf[8] | (d->buf[9] << 8));
    d->pid = (u16)(d->buf[10] | (d->buf[11] << 8));

    rc = get_desc(x, d, 2, 0, 9);                       // configuration, header
    if (rc != 0)
        goto fail;
    total = (u32)d->buf[2] | ((u32)d->buf[3] << 8);
    if (total < 9 || total > 2000)
        total = total < 9 ? 9 : 2000;
    rc = get_desc(x, d, 2, 0, (u16)total);
    if (rc != 0)
        goto fail;
    nh = xhci_parse_hid(d->buf, total, hid, 4, &is_hub);
    nm = xhci_parse_msc(d->buf, total, &mi);
    if (nm) {
        for (u32 i = 0; i < XHCI_MAX_MSC; i++)
            if (!x->msc[i].used) {
                msc = &x->msc[i];
                break;
            }
        if (!msc) {
            rpi_log("usb: mass-storage slots full; device ignored\n");
            nm = 0;
        }
    }
    if (is_hub || d->dev_class == 9) {
        rc = hub_setup(x, d, d->buf[5]);
        if (rc >= 0)
            return rc;
        goto fail;
    }
    if (nh == 0 && nm == 0) {
        dev_remove(x, d);                               // nothing we drive
        return 0;
    }

    cfgval = nh ? hid[0].config_value : mi.config_value;
    rc = ctrl_xfer(x, d, 0x00, 9, (u16)cfgval, 0, 0);           // SET_CONFIG
    if (rc != 0)
        goto fail;

    // Boot protocol + infinite idle.  SET_IDLE is optional and commonly
    // stalled; ignore its failure (the stall is recovered inside ctrl_xfer).
    for (u32 i = 0; i < nh; i++) {
        ctrl_xfer(x, d, 0x21, 0x0b, 0, hid[i].iface, 0);        // SET_PROTOCOL
        ctrl_xfer(x, d, 0x21, 0x0a, 0, hid[i].iface, 0);        // SET_IDLE
    }

    // Configure every endpoint we will drive in one command.
    {
        u32 add = 1u, maxdci = 1u, nint = 0;
        xhci_intr *used_intr[4];

        zero(d->in_ctx, PAGE);
        for (u32 i = 0; i < nh; i++) {
            xhci_intr *ie = intr_alloc(x);
            u32 dci = ((u32)(hid[i].ep_addr & 0x0fu) * 2u) + 1u;
            u32 mp = hid[i].mps & 0x7ffu;

            if (!ie)
                break;
            if (mp == 0 || mp > 64)
                mp = 8;
            if (!page_for(x, &ie->ring)) {
                rc = XHCI_E_NOMEM;
                goto fail;
            }
            ie->buf = d->buf + 2048u + 64u * nint;
            ie->dev = (u8)didx;
            ie->slot = (u8)slot;
            ie->dci = (u8)dci;
            ie->kind = hid[i].protocol == 1 ? XHCI_KIND_KEYBOARD
                                            : XHCI_KIND_MOUSE;
            ie->mps = (u16)mp;
            ie->enq = 0;
            ie->cycle = 1;
            ie->errors = 0;
            ie->alive = 0;
            ie->used = 1;
            c = ctx_at(x, d->in_ctx, dci + 1);
            c[0] = xhci_interval_exp(speed, hid[i].interval) << 16;
            c[1] = (3u << 1) | (7u << 3) | (mp << 16);
            c[2] = (u32)dma_of(x, ie->ring) | 1u;
            c[3] = (u32)(dma_of(x, ie->ring) >> 32);
            c[4] = mp | (mp << 16);
            add |= 1u << dci;
            if (dci > maxdci)
                maxdci = dci;
            used_intr[nint++] = ie;
        }
        if (nm) {
            xhci_msc *m = msc;
            u32 in_dci = ((u32)(mi.in_ep & 0x0fu) * 2u) + 1u;
            u32 out_dci = (u32)(mi.out_ep & 0x0fu) * 2u;

            rc = msc_pages(x, m);
            if (rc != 0)
                goto fail;
            m->dev = (u8)didx;
            m->slot = (u8)slot;
            m->iface = mi.iface;
            m->in_dci = (u8)in_dci;
            m->out_dci = (u8)out_dci;
            m->in_mps = mi.in_mps;
            m->out_mps = mi.out_mps;
            m->enq_in = m->enq_out = 0;
            m->cyc_in = m->cyc_out = 1;
            m->in_halted = m->out_halted = 0;
            m->used = 1;
            m->alive = 0;
            bulk_ctx(x, d->in_ctx, in_dci, 6u, mi.in_mps & 0x7ffu,
                     m->ring_in);
            bulk_ctx(x, d->in_ctx, out_dci, 2u, mi.out_mps & 0x7ffu,
                     m->ring_out);
            add |= (1u << in_dci) | (1u << out_dci);
            if (in_dci > maxdci)
                maxdci = in_dci;
            if (out_dci > maxdci)
                maxdci = out_dci;
        }
        if (nint == 0 && !nm) {
            rc = XHCI_E_NOMEM;
            goto fail;
        }
        // The input slot context starts as a copy of the device's.
        rpi_dma_sync(d->out_ctx, PAGE);
        copy(ctx_at(x, d->in_ctx, 1), ctx_at(x, d->out_ctx, 0), x->csz);
        c = ctx_at(x, d->in_ctx, 1);
        c[0] = (c[0] & 0x07ffffffu) | (maxdci << 27);
        c = ctx_at(x, d->in_ctx, 0);
        c[1] = add;
        rpi_dma_sync(d->in_ctx, PAGE);
        rc = cmd(x, TRB_CMD_CONFIG_EP, dma_of(x, d->in_ctx),
                 (u32)slot << 24, 0);
        if (rc != 0)
            goto fail;
        for (u32 i = 0; i < nint; i++) {
            used_intr[i]->alive = 1;
            intr_arm(x, used_intr[i]);
        }
        if (nm) {
            msc->alive = 1;
            msc->gen++;
            rpi_loghex("usb: mass-storage device vid:pid : ",
                       ((u64)d->vid << 16) | d->pid);
        }
        if (nint)
            rpi_loghex("usb: HID device vid:pid : ",
                       ((u64)d->vid << 16) | d->pid);
        return (int)nint;
    }

fail:
    rpi_loghex("usb: device setup failed, code ", (u64)(long long)rc);
    rpi_loghex("usb:   last completion code : ", x->last_cc);
    dev_remove(x, d);
    return rc;
}

// ---- hubs (USB 2) ----------------------------------------------------------
#define HUB_GET_STATUS      0
#define HUB_CLEAR_FEATURE   1
#define HUB_SET_FEATURE     3
#define HUB_F_PORT_RESET    4u
#define HUB_F_PORT_POWER    8u
#define HUB_F_C_CONNECTION  16u
#define HUB_F_C_RESET       20u
#define HUB_S_CONNECTION    0x0001u
#define HUB_S_ENABLE        0x0002u
#define HUB_S_LOW_SPEED     0x0200u
#define HUB_S_HIGH_SPEED    0x0400u
#define HUB_C_CONNECTION    0x0001u
#define HUB_C_RESET         0x0010u

static int hub_status(xhci *x, xhci_dev *h, u32 p, u32 *st, u32 *chg)
{
    int rc = ctrl_xfer(x, h, 0xa3, HUB_GET_STATUS, 0, (u16)p, 4);

    if (rc != 0)
        return rc;
    *st = (u32)h->buf[0] | ((u32)h->buf[1] << 8);
    *chg = (u32)h->buf[2] | ((u32)h->buf[3] << 8);
    return 0;
}

static int hub_feature(xhci *x, xhci_dev *h, u8 req, u32 feature, u32 p)
{
    return ctrl_xfer(x, h, 0x23, req, (u16)feature, (u16)p, 0);
}

// Reset a connected hub port and set up what is on it.  Returns HID endpoints
// started (>= 0) or a negative code.
static int hub_enum_port(xhci *x, xhci_dev *h, u32 p)
{
    usb_place at = { 0 };
    u32 st = 0, chg = 0, shift = 0;
    int rc;

    rc = hub_feature(x, h, HUB_SET_FEATURE, HUB_F_PORT_RESET, p);
    if (rc != 0)
        return rc;
    for (u32 ms = 0;; ms += 10) {
        rpi_udelay(10000);
        rc = hub_status(x, h, p, &st, &chg);
        if (rc != 0)
            return rc;
        if (chg & HUB_C_RESET)
            break;
        if (ms >= 500)
            return XHCI_E_TIMEOUT;
    }
    hub_feature(x, h, HUB_CLEAR_FEATURE, HUB_F_C_RESET, p);
    rpi_udelay(10000);                          // reset recovery
    rc = hub_status(x, h, p, &st, &chg);
    if (rc != 0)
        return rc;
    if (!(st & HUB_S_CONNECTION) || !(st & HUB_S_ENABLE))
        return XHCI_E_NODEV;

    at.port = h->port;
    at.speed = (st & HUB_S_LOW_SPEED) ? SPEED_LS :
               (st & HUB_S_HIGH_SPEED) ? SPEED_HS : SPEED_FS;
    while (shift < 20 && ((h->route >> shift) & 0xfu))
        shift += 4;
    if (shift >= 20)
        return XHCI_E_NODEV;                    // USB's five-hub limit
    at.route = h->route | (p << shift);
    if (at.speed != SPEED_HS) {
        if (h->speed == SPEED_HS) {             // this hub translates
            at.tt_slot = h->slot;
            at.tt_port = (u8)p;
        } else {                                // one further up does
            at.tt_slot = h->tt_slot;
            at.tt_port = h->tt_port;
        }
    }
    at.parent = (u8)(h - x->dev + 1);
    at.parent_port = (u8)p;
    rpi_loghex("usb: device on hub port : ", p);
    rpi_loghex("usb:   speed id         : ", at.speed);
    return setup_device(x, &at);
}

static void hub_remove_port(xhci *x, xhci_dev *h, u32 p)
{
    u8 parent = (u8)(h - x->dev + 1);

    for (u32 i = 0; i < XHCI_MAX_DEV; i++)
        if (x->dev[i].used && x->dev[i].parent == parent &&
            x->dev[i].parent_port == p) {
            rpi_loghex("usb: device removed from hub port : ", p);
            dev_remove(x, &x->dev[i]);
        }
}

// Configure a hub, power its ports and set up what is already plugged in.
static int hub_setup(xhci *x, xhci_dev *d, u8 config_value)
{
    u32 nports, ttt, good_us, st, chg, *c;
    int rc, started = 0;

    if (d->speed == SPEED_SS) {
        rpi_log("usb: SuperSpeed hub: not supported, ignored\n");
        dev_remove(x, d);
        return 0;
    }
    rc = ctrl_xfer(x, d, 0x00, 9, config_value, 0, 0);
    if (rc != 0)
        return rc;
    rc = ctrl_xfer(x, d, 0xa0, 6, 0x2900, 0, 8);        // hub descriptor
    if (rc != 0)
        return rc;
    nports = d->buf[2];
    if (nports > XHCI_HUB_PORTS)
        nports = XHCI_HUB_PORTS;
    ttt = (d->buf[3] >> 5) & 3u;
    good_us = (u32)d->buf[5] * 2000u;

    // Tell the controller this slot is a hub, or it will not split-transact
    // for the devices behind it.
    zero(d->in_ctx, PAGE);
    rpi_dma_sync(d->out_ctx, PAGE);
    copy(ctx_at(x, d->in_ctx, 1), ctx_at(x, d->out_ctx, 0), x->csz);
    c = ctx_at(x, d->in_ctx, 1);
    c[0] |= 1u << 26;
    c[1] = (c[1] & 0x00ffffffu) | (nports << 24);
    if (d->speed == SPEED_HS)
        c[2] = (c[2] & ~(3u << 16)) | (ttt << 16);
    c[3] = 0;
    c = ctx_at(x, d->in_ctx, 0);
    c[1] = 1u;                                          // slot context only
    rpi_dma_sync(d->in_ctx, PAGE);
    rc = cmd(x, TRB_CMD_CONFIG_EP, dma_of(x, d->in_ctx),
             (u32)d->slot << 24, 0);
    if (rc != 0)
        return rc;

    d->hub_ports = (u8)nports;
    for (u32 p = 1; p <= nports; p++) {
        d->hub_state[p] = XHCI_PORT_NONE;
        hub_feature(x, d, HUB_SET_FEATURE, HUB_F_PORT_POWER, p);
    }
    rpi_loghex("usb: hub ports          : ", nports);
    rpi_udelay(good_us + 100000u);                      // power good + debounce
    for (u32 p = 1; p <= nports; p++) {
        if (hub_status(x, d, p, &st, &chg) != 0 || !(st & HUB_S_CONNECTION))
            continue;
        hub_feature(x, d, HUB_CLEAR_FEATURE, HUB_F_C_CONNECTION, p);
        rc = hub_enum_port(x, d, p);
        d->hub_state[p] = XHCI_PORT_HANDLED;
        if (rc > 0)
            started += rc;
    }
    return started;
}

// Hot-plug behind one hub: the same three states as a root port.
static void hub_scan(xhci *x, xhci_dev *h)
{
    for (u32 p = 1; p <= h->hub_ports; p++) {
        u64 now = rpi_now_us();
        u32 st, chg;
        int conn, changed;

        if (hub_status(x, h, p, &st, &chg) != 0)
            return;                     // the hub itself is probably gone
        conn = (st & HUB_S_CONNECTION) != 0;
        changed = (chg & HUB_C_CONNECTION) != 0;
        if (changed)
            hub_feature(x, h, HUB_CLEAR_FEATURE, HUB_F_C_CONNECTION, p);
        if (h->hub_state[p] == XHCI_PORT_HANDLED && (!conn || changed)) {
            hub_remove_port(x, h, p);
            h->hub_state[p] = XHCI_PORT_NONE;
        }
        if (h->hub_state[p] == XHCI_PORT_NONE) {
            if (conn) {
                h->hub_state[p] = XHCI_PORT_DEBOUNCE;
                h->hub_since[p] = now;
            }
        } else if (h->hub_state[p] == XHCI_PORT_DEBOUNCE) {
            if (!conn) {
                h->hub_state[p] = XHCI_PORT_NONE;
            } else if (changed) {
                h->hub_since[p] = now;
            } else if (now - h->hub_since[p] >= 100000u) {
                hub_enum_port(x, h, p);
                h->hub_state[p] = XHCI_PORT_HANDLED;
            }
        }
    }
}

// ---- ports: enumeration and hot-plug ---------------------------------------
static u32 portsc_neutral(u32 v)
{
    return v & PORTSC_KEEP;
}

// Bring one connected port to the Enabled state and set the device up.
// Returns HID endpoints started (>= 0) or a negative code.
static int enum_port(xhci *x, u32 p)
{
    u64 pa = x->op + OP_PORT(p);
    u32 ps = rd(x, pa), speed;

    if (!(ps & PORTSC_CCS))
        return 0;
    if (!(ps & PORTSC_PP)) {
        wr(x, pa, portsc_neutral(ps) | PORTSC_PP);
        rpi_udelay(20000);
    }
    if (x->port_usb3[p]) {
        // SuperSpeed trains to U0 on its own; give it time, then a warm
        // reset if it did not.
        if (RPI_WAIT((rd(x, pa) & PORTSC_PED) != 0, 500000, 1000) != 0) {
            wr(x, pa, portsc_neutral(rd(x, pa)) | PORTSC_WPR);
            if (RPI_WAIT((rd(x, pa) & PORTSC_PED) != 0, 500000, 1000) != 0)
                return XHCI_E_TIMEOUT;
        }
    } else {
        wr(x, pa, portsc_neutral(ps) | PORTSC_PR);
        if (RPI_WAIT((rd(x, pa) & PORTSC_PRC) != 0, 500000, 500) != 0)
            return XHCI_E_TIMEOUT;
        wr(x, pa, portsc_neutral(rd(x, pa)) | PORTSC_PRC);
        rpi_udelay(10000);                      // reset recovery
    }
    wr(x, pa, portsc_neutral(rd(x, pa)) | (rd(x, pa) & PORTSC_CHANGES));
    ps = rd(x, pa);
    if (!(ps & PORTSC_PED) || !(ps & PORTSC_CCS))
        return XHCI_E_NODEV;
    speed = (ps >> 10) & 0xfu;
    rpi_loghex("usb: device on port     : ", p);
    rpi_loghex("usb:   speed id         : ", speed);
    {
        usb_place at = { 0 };

        at.port = (u8)p;
        at.speed = (u8)speed;
        return setup_device(x, &at);
    }
}

int xhci_enumerate(xhci *x)
{
    int started = 0;

    if (!x || !x->running)
        return XHCI_E_NODEV;
    for (u32 p = 1; p <= x->max_ports; p++) {
        int rc;

        if (!(rd(x, x->op + OP_PORT(p)) & PORTSC_CCS))
            continue;
        rc = enum_port(x, p);
        x->port_state[p] = XHCI_PORT_HANDLED;   // do not retry until replugged
        if (rc > 0)
            started += rc;
    }
    return started;
}

static void remove_port(xhci *x, u32 p)
{
    for (u32 i = 0; i < XHCI_MAX_DEV; i++)
        if (x->dev[i].used && x->dev[i].port == p) {
            rpi_loghex("usb: device removed from port : ", p);
            dev_remove(x, &x->dev[i]);
        }
}

#define USB_DEBOUNCE_US 100000u

static void port_service(xhci *x, u32 p)
{
    u64 pa = x->op + OP_PORT(p);
    u32 ps = rd(x, pa);
    u64 now = rpi_now_us();
    int conn = (ps & PORTSC_CCS) != 0, csc = (ps & PORTSC_CSC) != 0;

    if (ps & PORTSC_CHANGES)
        wr(x, pa, portsc_neutral(ps) | (ps & PORTSC_CHANGES));
    x->port_dirty &= ~(1ull << p);

    switch (x->port_state[p]) {
    case XHCI_PORT_NONE:
        if (conn) {
            x->port_state[p] = XHCI_PORT_DEBOUNCE;
            x->port_since[p] = now;
        }
        break;
    case XHCI_PORT_DEBOUNCE:
        if (!conn) {
            x->port_state[p] = XHCI_PORT_NONE;
        } else if (csc) {
            x->port_since[p] = now;             // still bouncing
        } else if (now - x->port_since[p] >= USB_DEBOUNCE_US) {
            enum_port(x, p);                    // a failure is logged inside
            x->port_state[p] = XHCI_PORT_HANDLED;
        }
        break;
    default:                                    // HANDLED
        if (!conn) {
            remove_port(x, p);
            x->port_state[p] = XHCI_PORT_NONE;
        } else if (csc) {                       // unplugged and replugged
            remove_port(x, p);
            x->port_state[p] = XHCI_PORT_DEBOUNCE;
            x->port_since[p] = now;
        }
        break;
    }
}

u32 xhci_poll(xhci *x, xhci_report_cb cb, void *cb_ctx)
{
    u32 e[4], n = 0, budget = 64;

    if (!x || !x->running)
        return 0;
    while (budget-- && ev_next(x, e)) {
        ev_ack(x);
        ev_dispatch(x, e);
    }
    for (u32 p = 1; p <= x->max_ports; p++)
        if (((x->port_dirty >> p) & 1u) ||
            x->port_state[p] == XHCI_PORT_DEBOUNCE)
            port_service(x, p);
    if (rpi_now_us() - x->hub_scanned >= XHCI_HUB_SCAN_US) {
        x->hub_scanned = rpi_now_us();
        for (u32 i = 0; i < XHCI_MAX_DEV; i++)
            if (x->dev[i].used && x->dev[i].hub_ports)
                hub_scan(x, &x->dev[i]);
    }
    while (x->pend_count) {
        xhci_report *r = &x->pend[x->pend_head];

        x->pend_head = (x->pend_head + 1) % XHCI_PENDING;
        x->pend_count--;
        if (cb)
            cb(cb_ctx, r->kind, r->data, r->len);
        n++;
    }
    return n;
}

// ---- bulk transfers (mass storage) -----------------------------------------
static int ev_wait_xfer(xhci *x, u32 slot, u32 dci, u32 timeout_us, u32 *out)
{
    u64 end = rpi_now_us() + timeout_us;

    for (;;) {
        u32 e[4];

        while (ev_next(x, e)) {
            ev_ack(x);
            if (((e[3] >> 10) & 0x3fu) == TRB_EV_TRANSFER &&
                (e[3] >> 24) == slot && ((e[3] >> 16) & 0x1fu) == dci) {
                for (u32 i = 0; i < 4; i++)
                    out[i] = e[i];
                return 0;
            }
            ev_dispatch(x, e);
        }
        if (rpi_now_us() >= end)
            return XHCI_E_TIMEOUT;
        rpi_udelay(20);
    }
}

#define MSC_MAX_TRBS 12u

int xhci_msc_bulk(xhci *x, xhci_msc *m, int in, void *buf, u32 len,
                  u32 *actual)
{
    u8 *ring;
    u32 *enq, *cyc;
    u32 dci;
    u64 tptr[MSC_MAX_TRBS];
    u32 tlen[MSC_MAX_TRBS], ntrb = 0, left = len, e[4], cc, got;
    u8 *p = (u8 *)buf;
    int rc;

    if (!x || !m || !m->alive || !x->running)
        return XHCI_E_NODEV;
    ring = in ? m->ring_in : m->ring_out;
    enq = in ? &m->enq_in : &m->enq_out;
    cyc = in ? &m->cyc_in : &m->cyc_out;
    dci = in ? m->in_dci : m->out_dci;
    if (len == 0 || len > XHCI_MSC_BOUNCE)
        return XHCI_E_NOMEM;
    if (!in)
        rpi_dma_sync(buf, len);
    // One TD of page-sized TRBs: a TRB must not cross a 64 KiB boundary and
    // pages never do.
    while (left) {
        u64 a = dma_of(x, p);
        u32 room = PAGE - (u32)(a & (PAGE - 1u));
        u32 n = left < room ? left : room;
        u32 ctrl = (TRB_NORMAL << 10) | (in ? TRB_ISP : 0);

        if (ntrb == MSC_MAX_TRBS)
            return XHCI_E_NOMEM;
        ctrl |= (left > n) ? TRB_CHAIN : TRB_IOC;
        tptr[ntrb] = ring_push(x, ring, enq, cyc, (u32)a, (u32)(a >> 32), n,
                               ctrl);
        tlen[ntrb] = n;
        ntrb++;
        p += n;
        left -= n;
    }
    db(x, m->slot, dci);
    rc = ev_wait_xfer(x, m->slot, dci, 5000000, e);
    if (rc != 0) {
        m->alive = 0;                           // wedged: needs a replug
        return rc;
    }
    cc = e[2] >> 24;
    if (cc == CC_SUCCESS) {
        got = len;
    } else if (cc == CC_SHORT) {
        u64 ptr = (u64)e[0] | ((u64)e[1] << 32);
        u32 resid = e[2] & 0xffffffu, before = 0;

        got = len > resid ? len - resid : 0;
        for (u32 i = 0; i < ntrb; i++) {
            if (tptr[i] == ptr) {
                got = before + (tlen[i] > resid ? tlen[i] - resid : 0);
                break;
            }
            before += tlen[i];
        }
    } else if (cc == CC_STALL) {
        if (in)
            m->in_halted = 1;
        else
            m->out_halted = 1;
        return XHCI_E_STALL;
    } else {
        x->last_cc = cc;
        return XHCI_E_XFER;
    }
    if (in)
        rpi_dma_sync(buf, len);
    if (actual)
        *actual = got;
    return 0;
}

int xhci_msc_clear_halt(xhci *x, xhci_msc *m, int in)
{
    xhci_dev *d;
    u32 dci = in ? m->in_dci : m->out_dci;
    u16 addr = (u16)((dci >> 1) | (in ? 0x80u : 0u));
    u8 *halted = in ? &m->in_halted : &m->out_halted;
    int rc;

    if (!x || !m || !m->alive)
        return XHCI_E_NODEV;
    d = &x->dev[m->dev];
    rc = ctrl_xfer(x, d, 0x02, 1, 0, addr, 0);          // CLEAR_FEATURE(HALT)
    if (rc != 0)
        return rc;
    if (!*halted)
        return 0;                           // host side was never halted
    rc = in ? ep_recover(x, m->slot, dci, m->ring_in, m->enq_in, m->cyc_in)
            : ep_recover(x, m->slot, dci, m->ring_out, m->enq_out, m->cyc_out);
    if (rc == 0)
        *halted = 0;
    return rc;
}

int xhci_msc_reset(xhci *x, xhci_msc *m)
{
    int rc;

    if (!x || !m || !m->alive)
        return XHCI_E_NODEV;
    rc = ctrl_xfer(x, &x->dev[m->dev], 0x21, 0xff, 0, m->iface, 0);
    if (rc != 0)
        return rc;
    rc = xhci_msc_clear_halt(x, m, 1);
    if (rc != 0)
        return rc;
    return xhci_msc_clear_halt(x, m, 0);
}

// ---- descriptor parsing ----------------------------------------------------
u32 xhci_parse_hid(const u8 *cfg, u32 len, xhci_hid_if *out, u32 max,
                   int *is_hub)
{
    u32 off = 0, n = 0;
    u8 config_value = 0;
    int in_iface = 0, want = 0;
    xhci_hid_if cur;

    if (is_hub)
        *is_hub = 0;
    cur.config_value = cur.iface = cur.protocol = cur.ep_addr = 0;
    cur.mps = cur.interval = 0;
    while (off + 2 <= len) {
        u32 l = cfg[off], t = cfg[off + 1];

        if (l < 2 || off + l > len)
            break;
        if (t == 2 && l >= 9) {                         // configuration
            config_value = cfg[off + 5];
        } else if (t == 4 && l >= 9) {                  // interface
            in_iface = 1;
            want = cfg[off + 3] == 0 &&                 // alternate setting 0
                   cfg[off + 5] == 3 && cfg[off + 6] == 1 &&
                   (cfg[off + 7] == 1 || cfg[off + 7] == 2);
            if (is_hub && cfg[off + 5] == 9)
                *is_hub = 1;
            cur.config_value = config_value;
            cur.iface = cfg[off + 2];
            cur.protocol = cfg[off + 7];
            cur.ep_addr = 0;
        } else if (t == 5 && l >= 7 && in_iface && want) {  // endpoint
            u8 addr = cfg[off + 2], attr = cfg[off + 3];

            if ((addr & 0x80u) && (attr & 3u) == 3u && n < max &&
                cur.ep_addr == 0) {
                cur.ep_addr = addr;
                cur.mps = (u16)(cfg[off + 4] | (cfg[off + 5] << 8));
                cur.interval = cfg[off + 6];
                out[n++] = cur;
            }
        }
        off += l;
    }
    return n;
}

u32 xhci_interval_exp(u32 speed, u32 bi)
{
    u32 e = 0;

    if (bi == 0)
        bi = 1;
    if (speed >= SPEED_HS) {
        e = bi - 1u;
        return e > 15u ? 15u : e;
    }
    bi *= 8u;                                           // ms -> 125 us units
    while ((2u << e) <= bi)
        e++;                                            // floor(log2(bi))
    if (e < 3u)
        e = 3u;
    if (e > 10u)
        e = 10u;
    return e;
}

u32 xhci_parse_msc(const u8 *cfg, u32 len, xhci_msc_if *out)
{
    u32 off = 0, found = 0;
    u8 config_value = 0;
    int want = 0;
    xhci_msc_if cur;

    cur.config_value = cur.iface = cur.in_ep = cur.out_ep = 0;
    cur.in_mps = cur.out_mps = 0;
    while (off + 2 <= len) {
        u32 l = cfg[off], t = cfg[off + 1];

        if (l < 2 || off + l > len)
            break;
        if (t == 2 && l >= 9) {
            config_value = cfg[off + 5];
        } else if (t == 4 && l >= 9) {
            if (found)
                break;                  // keep the first matching interface
            want = cfg[off + 3] == 0 && cfg[off + 5] == 8 &&
                   cfg[off + 6] == 6 && cfg[off + 7] == 0x50;
            cur.config_value = config_value;
            cur.iface = cfg[off + 2];
            cur.in_ep = cur.out_ep = 0;
            cur.in_mps = cur.out_mps = 0;
        } else if (t == 5 && l >= 7 && want) {
            u8 addr = cfg[off + 2], attr = cfg[off + 3];
            u16 mp = (u16)(cfg[off + 4] | (cfg[off + 5] << 8));

            if ((attr & 3u) == 2u) {            // bulk
                if ((addr & 0x80u) && !cur.in_ep) {
                    cur.in_ep = addr;
                    cur.in_mps = mp;
                } else if (!(addr & 0x80u) && !cur.out_ep) {
                    cur.out_ep = addr;
                    cur.out_mps = mp;
                }
            }
            if (cur.in_ep && cur.out_ep) {
                *out = cur;
                found = 1;
                want = 0;
            }
        }
        off += l;
    }
    return found;
}
