// SPDX-License-Identifier: GPL-2.0-or-later
// See sim_xhci.h.  Strict where the xHCI spec is strict: TRB cycle bits, Link
// TRB toggling, context layout for 32- and 64-byte contexts, halted endpoints
// that need Reset Endpoint + Set TR Dequeue Pointer, the "write 1 to PED
// disables the port" trap, and DMA addresses that must carry the inbound
// offset.
#include "sim_xhci.h"

#define PORTS 4
#define HUBPORTS 8
#define DEVS (PORTS + HUBPORTS)
#define MAXSLOT 8
#define EVT_TRBS 256

typedef struct { int valid; uint64_t deq; int cycle; int halted; int armed_trb; unsigned type; } ep_state;

typedef struct {
    int used, port, root, speed, addressed;   // port: index into sim port[]
    uint64_t out_ctx;                // DMA address from DCBAA
    ep_state ep[32];
    uint8_t ep_cfg_interval[32];
    unsigned ep0_mps;
} slot_state;

typedef struct {
    sim_usb *usb;
    sim_disk *disk;
    uint32_t portsc;
    int configured;
    int boot[8], idle_seen[8];
    int idle_stalled;
    int next_err[32], err_pending[32];
    uint8_t rep[32][32][16]; unsigned replen[32][32]; unsigned nrep[32];  // per DCI queue
} port_state;

struct sim_xhci {
    mmio_dev dev;
    uint64_t base, dma_off;
    unsigned csz;
    int dwc3, scratch;
    uint32_t usbcmd, usbsts, config, gctl;
    uint64_t dcbaap, crcr, erstba, erdp;
    uint32_t erstsz, iman;
    int running, crcr_rcs;
    // command ring consumer
    uint64_t cmd_deq; int cmd_cycle;
    // event ring producer
    uint64_t evt_base; unsigned evt_enq; int evt_cycle; uint64_t events;
    slot_state slot[MAXSLOT + 1];
    port_state port[DEVS + 1];       // root ports, then hub ports
    uint16_t hub_st[HUBPORTS + 1], hub_chg[HUBPORTS + 1];
    int cmds[64];
    int fails;
};

static sim_xhci *g;

static uint8_t *hp(sim_xhci *s, uint64_t dma)
{
    if (dma < s->dma_off) {
        printf("  FAIL: DMA address %#llx lacks the inbound offset\n", (unsigned long long)dma);
        ht_failures++;
        return 0;
    }
    return (uint8_t *)(uintptr_t)(dma - s->dma_off);
}

#define F(msg) do { printf("  FAIL (xhci sim): %s\n", msg); ht_failures++; } while (0)

// ---- events ----------------------------------------------------------------
static void post_event(sim_xhci *s, uint64_t ptr, uint32_t status, uint32_t ctrl_no_cycle)
{
    volatile uint32_t *t = (volatile uint32_t *)hp(s, s->evt_base + (uint64_t)s->evt_enq * 16);

    if (!t)
        return;
    t[0] = (uint32_t)ptr;
    t[1] = (uint32_t)(ptr >> 32);
    t[2] = status;
    t[3] = ctrl_no_cycle | (uint32_t)s->evt_cycle;
    if (++s->evt_enq == EVT_TRBS) {
        s->evt_enq = 0;
        s->evt_cycle ^= 1;
    }
    s->events++;
}

// ---- USB device model ------------------------------------------------------
// Returns bytes of data (IN) written to `out`, or -1 for STALL.
static int usb_control(sim_xhci *s, port_state *p, const uint8_t *setup, uint8_t *out, unsigned outmax)
{
    sim_usb *u = p->usb;
    uint8_t bm = setup[0], req = setup[1];
    unsigned wval = setup[2] | (setup[3] << 8), widx = setup[4] | (setup[5] << 8);
    unsigned wlen = setup[6] | (setup[7] << 8);

    if (u->hub_ports) {                                    // hub class requests
        unsigned n = widx & 0xff;

        if (bm == 0xa0 && req == 6 && wval == 0x2900) {
            uint8_t d[9] = { 9, 0x29, (uint8_t)u->hub_ports, 0, 0, 50, 100, 0, 0xff };
            unsigned len = wlen < 9 ? wlen : 9;

            memcpy(out, d, len);
            return (int)len;
        }
        if (bm == 0xa3 && req == 0) {                      // GET_PORT_STATUS
            if (n < 1 || n > (unsigned)u->hub_ports) return -1;
            out[0] = s->hub_st[n] & 0xff; out[1] = s->hub_st[n] >> 8;
            out[2] = s->hub_chg[n] & 0xff; out[3] = s->hub_chg[n] >> 8;
            return 4;
        }
        if (bm == 0x23) {
            if (n < 1 || n > (unsigned)u->hub_ports) return -1;
            if (req == 3 && wval == 8) {                   // PORT_POWER
                s->hub_st[n] |= 0x100;
                if (s->port[PORTS + n].usb) { s->hub_st[n] |= 1; s->hub_chg[n] |= 1; }
                return 0;
            }
            if (req == 3 && wval == 4) {                   // PORT_RESET
                sim_usb *c = s->port[PORTS + n].usb;

                if (!(s->hub_st[n] & 0x100)) F("reset of an unpowered hub port");
                if (c) {
                    s->hub_st[n] |= 2;
                    s->hub_st[n] &= ~0x600;
                    if (c->speed == 2) s->hub_st[n] |= 0x200;
                    if (c->speed == 3) s->hub_st[n] |= 0x400;
                    s->hub_chg[n] |= 0x10;
                }
                return 0;
            }
            if (req == 1 && wval == 16) { s->hub_chg[n] &= ~1; return 0; }
            if (req == 1 && wval == 20) { s->hub_chg[n] &= ~0x10; return 0; }
            return -1;
        }
    }
    if (bm == 0x80 && req == 6) {                          // GET_DESCRIPTOR
        unsigned type = wval >> 8;
        unsigned n;

        if (type == 1) {
            n = wlen < 18 ? wlen : 18;
            memcpy(out, u->dev_desc, n);
            return (int)n;
        }
        if (type == 2) {
            n = wlen < u->cfg_len ? wlen : u->cfg_len;
            if (n > outmax) n = outmax;
            memcpy(out, u->cfg_desc, n);
            return (int)n;
        }
        return -1;
    }
    if (bm == 0x00 && req == 9) {                          // SET_CONFIGURATION
        if (u->fail_config) return -1;
        p->configured = (int)wval;
        return 0;
    }
    if (bm == 0x21 && req == 0xff) {                       // Bulk-Only Mass Storage Reset
        if (!p->disk) return -1;
        p->disk->resets++;
        p->disk->phase = 0;
        return 0;
    }
    if (bm == 0x02 && req == 1 && wval == 0) {             // CLEAR_FEATURE(ENDPOINT_HALT)
        if (!p->disk) return -1;
        p->disk->clear_halts++;
        return 0;
    }
    if (bm == 0x21 && req == 0x0b) {                       // SET_PROTOCOL
        if (widx < 8) p->boot[widx] = (wval == 0);
        return 0;
    }
    if (bm == 0x21 && req == 0x0a) {                       // SET_IDLE
        if (widx < 8) p->idle_seen[widx] = 1;
        if (u->stall_set_idle && !p->idle_stalled) { p->idle_stalled = 1; return -1; }
        return 0;
    }
    return -1;
}

// ---- transfer rings --------------------------------------------------------
static int ring_fetch(sim_xhci *s, ep_state *e, uint32_t *t /*4*/, uint64_t *ptr)
{
    for (;;) {
        volatile uint32_t *r = (volatile uint32_t *)hp(s, e->deq);

        if (!r)
            return 0;
        if ((int)(r[3] & 1) != e->cycle)
            return 0;                                      // not ours yet
        if (((r[3] >> 10) & 0x3f) == 6) {                  // Link
            if (!(r[3] & 2)) F("transfer-ring Link TRB without TC");
            e->deq = (uint64_t)r[0] | ((uint64_t)r[1] << 32);
            e->cycle ^= 1;
            continue;
        }
        t[0] = r[0]; t[1] = r[1]; t[2] = r[2]; t[3] = r[3];
        *ptr = e->deq;
        e->deq += 16;
        return 1;
    }
}

static void post_port_event(sim_xhci *s, int port)
{
    if (!s->running)
        return;
    post_event(s, (uint64_t)((uint32_t)port << 24), 1u << 24, 34u << 10);
}

static void run_control(sim_xhci *s, int slot_id)
{
    slot_state *sl = &s->slot[slot_id];
    ep_state *e = &sl->ep[1];
    port_state *p = &s->port[sl->port];
    uint32_t t[4];
    uint64_t ptr;

    while (!e->halted && ring_fetch(s, e, t, &ptr)) {
        uint8_t setup[8], data[2048];
        uint32_t type = (t[3] >> 10) & 0x3f;
        int len, dlen = 0, in = 0;
        uint64_t dptr = 0;
        uint32_t dreq = 0;

        if (type != 2 || !(t[3] & (1 << 6))) { F("control TD must start with an IDT Setup TRB"); return; }
        memcpy(setup, t, 8);
        if (t[2] != 8) F("setup TRB length != 8");
        len = 0;
        // Optional data stage.
        {
            uint32_t d[4]; uint64_t dp;
            uint32_t trt = (t[3] >> 16) & 3;

            if (trt) {
                if (!ring_fetch(s, e, d, &dp) || ((d[3] >> 10) & 0x3f) != 3) { F("expected Data stage TRB"); return; }
                in = (d[3] >> 16) & 1;
                if (in != (trt == 3)) F("data DIR disagrees with TRT");
                dptr = (uint64_t)d[0] | ((uint64_t)d[1] << 32);
                dreq = d[2] & 0x1ffff;
            }
        }
        {
            uint32_t st[4]; uint64_t sp;
            int stall;

            if (!ring_fetch(s, e, st, &sp) || ((st[3] >> 10) & 0x3f) != 4) { F("expected Status stage TRB"); return; }
            if (!(st[3] & (1 << 5))) F("status stage without IOC");
            len = usb_control(s, p, setup, data, sizeof(data));
            stall = len < 0;
            if (!stall && dptr) {
                dlen = len < (int)dreq ? len : (int)dreq;
                if (in) memcpy(hp(s, dptr), data, (size_t)dlen);
                if (in && (int)dreq > dlen) { /* short packet: allowed */ }
            }
            if (stall) {
                e->halted = 1;
                post_event(s, sp, (6u << 24), (32u << 10) | ((uint32_t)slot_id << 24) | (1u << 16));
            } else {
                post_event(s, sp, (1u << 24), (32u << 10) | ((uint32_t)slot_id << 24) | (1u << 16));
            }
        }
    }
}

static void deliver_intr(sim_xhci *s, int slot_id, int dci)
{
    slot_state *sl = &s->slot[slot_id];
    ep_state *e = &sl->ep[dci];
    port_state *p = &s->port[sl->port];
    uint32_t t[4];
    uint64_t ptr;

    if (!e->valid || e->halted || !p->usb)
        return;
    while (p->nrep[dci] || p->err_pending[dci]) {
        uint64_t save_deq = e->deq; int save_cycle = e->cycle;

        if (!ring_fetch(s, e, t, &ptr)) { e->deq = save_deq; e->cycle = save_cycle; return; }
        if (((t[3] >> 10) & 0x3f) != 1) { F("interrupt ring holds a non-Normal TRB"); return; }
        if (p->err_pending[dci]) {
            int cc = p->next_err[dci];
            p->err_pending[dci] = 0;
            e->halted = (cc == 6);
            post_event(s, ptr, ((uint32_t)cc << 24) | (t[2] & 0xffffff), (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
            continue;
        }
        {
            unsigned n = p->replen[dci][0], want = t[2] & 0x1ffff;
            uint8_t *buf = hp(s, (uint64_t)t[0] | ((uint64_t)t[1] << 32));
            uint32_t cc = 1, resid = 0;

            if (n > want) n = want;
            if (buf) memcpy(buf, p->rep[dci][0], n);
            if (n < want) { cc = 13; resid = want - n; }
            // pop the queue
            for (unsigned i = 1; i < p->nrep[dci]; i++) {
                memcpy(p->rep[dci][i - 1], p->rep[dci][i], 16);
                p->replen[dci][i - 1] = p->replen[dci][i];
            }
            p->nrep[dci]--;
            post_event(s, ptr, (cc << 24) | resid, (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
        }
    }
}


// ---- bulk-only mass storage ------------------------------------------------
typedef struct { uint64_t addr; uint32_t len; uint32_t ctrl; uint64_t ptr; } td_trb;

static int fetch_td(sim_xhci *s, ep_state *e, td_trb *trbs, int *n, int want_isp)
{
    uint32_t t[4];
    uint64_t ptr;

    *n = 0;
    for (;;) {
        td_trb *x;

        if (!ring_fetch(s, e, t, &ptr))
            return *n ? -1 : 0;                              // empty, or torn TD
        if (((t[3] >> 10) & 0x3f) != 1) { F("bulk ring holds a non-Normal TRB"); return -1; }
        if (*n >= 16) { F("bulk TD longer than 16 TRBs"); return -1; }
        x = &trbs[(*n)++];
        x->addr = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
        x->len = t[2] & 0x1ffff;
        x->ctrl = t[3];
        x->ptr = ptr;
        if (x->len == 0 || x->len > 4096) F("bulk TRB length not in (0, 4096]");
        if (((x->addr & 0xffff) + x->len) > 0x10000) F("bulk TRB crosses a 64 KiB boundary");
        if (want_isp && !(t[3] & (1u << 2))) F("IN TRB without ISP");
        if (!(t[3] & (1u << 4))) {                           // last TRB of the TD
            if (!(t[3] & (1u << 5))) F("last TRB of a bulk TD without IOC");
            return 1;
        }
        if (t[3] & (1u << 5)) F("chained TRB with IOC");
    }
}

static unsigned td_total(const td_trb *t, int n) { unsigned s = 0; for (int i = 0; i < n; i++) s += t[i].len; return s; }

static void be32w(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void be64w(uint8_t *p, uint64_t v) { be32w(p, (uint32_t)(v >> 32)); be32w(p + 4, (uint32_t)v); }
static uint32_t be32r(const uint8_t *p) { return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3]; }
static uint64_t be64r(const uint8_t *p) { return ((uint64_t)be32r(p) << 32) | be32r(p + 4); }

static void disk_fail(sim_disk *d, uint8_t key, uint8_t asc, uint8_t ascq)
{
    d->csw_status = 1; d->sense[0] = key; d->sense[1] = asc; d->sense[2] = ascq;
}

static void disk_command(sim_disk *d, const uint8_t *cbw)
{
    const uint8_t *cdb = cbw + 15;
    uint32_t dlen = cbw[8] | (cbw[9] << 8) | (cbw[10] << 16) | ((uint32_t)cbw[11] << 24);
    int dir_in = (cbw[12] & 0x80) != 0;
    uint8_t op = cdb[0];
    uint64_t lba = 0;
    unsigned nblk = 0;

    d->tag = cbw[4] | (cbw[5] << 8) | (cbw[6] << 16) | ((uint32_t)cbw[7] << 24);
    d->dlen = dlen;
    d->in_len = d->in_pos = 0;
    d->csw_status = 0;
    d->stall_in = 0;
    memcpy(d->last_cmd, cdb, 16);

    if (d->phase_error_next) { d->phase_error_next = 0; d->csw_status = 2; d->phase = 3; return; }
    switch (op) {
    case 0x00:                                              // TEST UNIT READY
        d->tur_count++;
        if (d->ua_pending) { d->ua_pending = 0; disk_fail(d, 6, 0x29, 0); }
        else if (d->not_ready > 0) { d->not_ready--; disk_fail(d, 2, 0x04, 0x01); }
        d->phase = 3;
        return;
    case 0x03: {                                            // REQUEST SENSE
        memset(d->in_data, 0, 18);
        d->in_data[0] = 0x70; d->in_data[2] = d->sense[0]; d->in_data[7] = 10;
        d->in_data[12] = d->sense[1]; d->in_data[13] = d->sense[2];
        d->in_len = cdb[4] < 18 ? cdb[4] : 18;
        memset(d->sense, 0, 3);
        d->phase = 1;
        return;
    }
    case 0x12:                                              // INQUIRY
        memset(d->in_data, 0, 36);
        d->in_data[0] = 0x00; d->in_data[1] = 0x80; d->in_data[3] = 2; d->in_data[4] = 31;
        memcpy(d->in_data + 8, "SIMVEND ", 8);
        memcpy(d->in_data + 16, "SIM USB DISK    ", 16);
        memcpy(d->in_data + 32, "1.0 ", 4);
        d->in_len = cdb[4] < 36 ? cdb[4] : 36;
        d->phase = 1;
        return;
    case 0x25:                                              // READ CAPACITY (10)
        be32w(d->in_data, d->blocks - 1 > 0xffffffffull ? 0xffffffffu : (uint32_t)(d->blocks - 1));
        be32w(d->in_data + 4, d->bsz);
        d->in_len = 8; d->phase = 1;
        return;
    case 0x9e:                                              // SERVICE ACTION IN: READ CAPACITY (16)
        if ((cdb[1] & 0x1f) != 0x10) { disk_fail(d, 5, 0x20, 0); d->phase = 3; return; }
        memset(d->in_data, 0, 32);
        be64w(d->in_data, d->blocks - 1);
        be32w(d->in_data + 8, d->bsz);
        d->in_len = 32; d->phase = 1;
        return;
    case 0x28: lba = be32r(cdb + 2); nblk = (cdb[7] << 8) | cdb[8]; goto rw_read;
    case 0x88: lba = be64r(cdb + 2); nblk = be32r(cdb + 10); goto rw_read;
    case 0x2a: lba = be32r(cdb + 2); nblk = (cdb[7] << 8) | cdb[8]; goto rw_write;
    case 0x8a: lba = be64r(cdb + 2); nblk = be32r(cdb + 10); goto rw_write;
    case 0x35:                                              // SYNCHRONIZE CACHE (10)
        if (d->no_sync_cache) disk_fail(d, 5, 0x20, 0); else d->syncs++;
        d->phase = 3;
        return;
    default:
        disk_fail(d, 5, 0x20, 0);
        d->phase = 3;
        return;
    }
rw_read:
    d->reads++;
    if (!dir_in || (uint64_t)nblk * d->bsz != dlen) { d->csw_status = 2; d->phase = 3; return; }
    if (lba + nblk > d->blocks || lba + nblk > d->media_blocks || (uint64_t)nblk * d->bsz > sizeof(d->in_data)) {
        disk_fail(d, 3, 0x11, 0); d->phase = 3; return;
    }
    memcpy(d->in_data, d->media + lba * d->bsz, (size_t)nblk * d->bsz);
    d->in_len = nblk * d->bsz;
    if (d->stall_next_read) { d->stall_next_read = 0; d->stall_in = 1; disk_fail(d, 3, 0x11, 0); }
    d->phase = 1;
    return;
rw_write:
    d->writes++;
    if (dir_in || (uint64_t)nblk * d->bsz != dlen) { d->csw_status = 2; d->phase = 3; return; }
    if (lba + nblk > d->blocks || lba + nblk > d->media_blocks) { disk_fail(d, 3, 0x11, 0); d->phase = 3; return; }
    d->out_lba = lba; d->out_blocks = nblk;
    d->phase = 2;
}

static void run_bulk_out(sim_xhci *s, int slot_id, int dci)
{
    ep_state *e = &s->slot[slot_id].ep[dci];
    port_state *p = &s->port[s->slot[slot_id].port];
    sim_disk *d = p->disk;
    td_trb trbs[16];
    int n;

    while (!e->halted && d && fetch_td(s, e, trbs, &n, 0) > 0) {
        unsigned total = td_total(trbs, n), got = 0;
        uint8_t buf[65536];

        if (total > sizeof(buf)) { F("bulk OUT TD too large"); return; }
        for (int i = 0; i < n; i++) { memcpy(buf + got, hp(s, trbs[i].addr), trbs[i].len); got += trbs[i].len; }
        if (d->phase == 0) {
            if (total != 31 || (buf[0] | buf[1] << 8 | buf[2] << 16 | (uint32_t)buf[3] << 24) != 0x43425355u) F("CBW malformed");
            disk_command(d, buf);
        } else if (d->phase == 2) {
            if (total != d->out_blocks * d->bsz) F("write data length != CBW length");
            if (d->fail_next_write) { d->fail_next_write = 0; disk_fail(d, 3, 0x11, 0); }
            else memcpy(d->media + d->out_lba * d->bsz, buf, total);
            d->phase = 3;
        } else {
            F("unexpected OUT TD for the BOT phase");
        }
        post_event(s, trbs[n - 1].ptr, 1u << 24, (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
    }
}

static void run_bulk_in(sim_xhci *s, int slot_id, int dci)
{
    ep_state *e = &s->slot[slot_id].ep[dci];
    port_state *p = &s->port[s->slot[slot_id].port];
    sim_disk *d = p->disk;
    td_trb trbs[16];
    int n;

    while (!e->halted && d) {
        uint64_t sd = e->deq; int sc = e->cycle;
        unsigned total, deliver = 0, off = 0;
        uint8_t csw[13];
        const uint8_t *src;
        uint32_t cc = 1, resid = 0, ev_idx = 0;

        if (fetch_td(s, e, trbs, &n, 1) <= 0) { e->deq = sd; e->cycle = sc; return; }
        total = td_total(trbs, n);
        if (d->phase == 1) {
            if (d->stall_in) {                               // the endpoint halts mid-data
                e->halted = 1; d->stall_in = 0; d->phase = 3;
                post_event(s, trbs[0].ptr, (6u << 24) | total, (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
                return;
            }
            deliver = d->in_len < total ? d->in_len : total;
            src = d->in_data;
            d->residue = d->dlen - deliver;
            d->phase = 3;
        } else if (d->phase == 3) {
            if (total != 13) {                               // host expects data the device has none of:
                e->halted = 1;                               // BOT case (4)/(9): stall bulk-IN, then send the CSW
                post_event(s, trbs[0].ptr, (6u << 24) | total, (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
                return;
            }
            csw[0] = 'U'; csw[1] = 'S'; csw[2] = 'B'; csw[3] = 'S';
            memcpy(csw + 4, &d->tag, 4);
            if (d->csw_status == 1 && d->in_len == 0) d->residue = d->dlen;
            memcpy(csw + 8, &d->residue, 4);
            csw[12] = (uint8_t)d->csw_status;
            src = csw; deliver = 13; d->phase = 0; d->residue = 0;
        } else {
            e->deq = sd; e->cycle = sc;                      // nothing to say yet: leave the TD queued
            return;
        }
        for (int i = 0; i < n && off < deliver; i++) {
            unsigned c = trbs[i].len < deliver - off ? trbs[i].len : deliver - off;
            memcpy(hp(s, trbs[i].addr), src + off, c);
            off += c;
            ev_idx = (uint32_t)i;
        }
        if (deliver < total) {                               // short packet: event on the TRB where data ended
            unsigned before = 0;
            for (uint32_t i = 0; i < ev_idx; i++) before += trbs[i].len;
            cc = 13; resid = trbs[ev_idx].len - (deliver - before);
        } else {
            ev_idx = (uint32_t)(n - 1);
        }
        post_event(s, trbs[ev_idx].ptr, (cc << 24) | resid, (32u << 10) | ((uint32_t)slot_id << 24) | ((uint32_t)dci << 16));
    }
}

// ---- command ring ----------------------------------------------------------
static void complete_cmd(sim_xhci *s, uint64_t ptr, uint32_t cc, uint32_t slot)
{
    post_event(s, ptr, cc << 24, (33u << 10) | (slot << 24));
}

static uint32_t *ctxp(sim_xhci *s, uint8_t *base, unsigned idx) { return (uint32_t *)(base + (size_t)idx * s->csz); }

static void cmd_address(sim_xhci *s, uint64_t ptr, uint32_t slot_id, uint64_t in_dma)
{
    slot_state *sl = &s->slot[slot_id];
    uint8_t *in = hp(s, in_dma);
    uint32_t *ic = ctxp(s, in, 0), *sc = ctxp(s, in, 1), *e0 = ctxp(s, in, 2);
    uint8_t *out;
    unsigned speed = (sc[0] >> 20) & 0xf, entries = sc[0] >> 27, port = (sc[1] >> 16) & 0xff;

    if (!sl->used || !in) { complete_cmd(s, ptr, 11, slot_id); return; }
    if (ic[0] != 0 || ic[1] != 3) { F("Address Device: add flags must be A0|A1, drop 0"); complete_cmd(s, ptr, 17, slot_id); return; }
    unsigned route = sc[0] & 0xfffff, dev = route ? PORTS + (route & 0xf) : port;

    if (route) {                                        // behind the hub
        sim_usb *h = (port >= 1 && port <= PORTS) ? s->port[port].usb : 0;
        unsigned n = route & 0xf, hslot = 0, tt = sc[2] & 0xffff, want = 0;

        for (int i = 1; i <= MAXSLOT; i++)
            if (s->slot[i].used && s->slot[i].addressed && s->slot[i].port == (int)port) hslot = i;
        if (!h || !h->hub_ports || (route >> 4) || n < 1 || n > (unsigned)h->hub_ports || !hslot || !(s->hub_st[n] & 2))
            F("Address Device behind a hub: bad route or port not reset");
        else if (h->speed == 3 && speed != 3)
            want = hslot | (n << 8);
        if (tt != want) F("TT hub slot / port wrong");
    }
    if (entries < 1 || port < 1 || port > PORTS || !s->port[dev].usb || (int)speed != s->port[dev].usb->speed) {
        printf("  FAIL (xhci sim): Address Device slot ctx wrong (speed=%u port=%u entries=%u)\n", speed, port, entries);
        ht_failures++; complete_cmd(s, ptr, 17, slot_id); return;
    }
    if (((e0[1] >> 3) & 7) != 4 || ((e0[1] >> 1) & 3) != 3 || (e0[1] >> 16) == 0 || !(e0[2] & 1) || (e0[2] & 0x3e)) {
        printf("  FAIL (xhci sim): Address Device EP0 ctx wrong (dw1=%#x dw2=%#x)\n", e0[1], e0[2]);
        ht_failures++; complete_cmd(s, ptr, 17, slot_id); return;
    }
    {
        uint64_t dcbaa_e = *(uint64_t *)hp(s, s->dcbaap + (uint64_t)slot_id * 8);
        if (!dcbaa_e || (dcbaa_e & 63)) { F("DCBAA entry missing/misaligned at Address Device"); complete_cmd(s, ptr, 17, slot_id); return; }
        sl->out_ctx = dcbaa_e;
    }
    out = hp(s, sl->out_ctx);
    memcpy(ctxp(s, out, 0), sc, s->csz);
    memcpy(ctxp(s, out, 1), e0, s->csz);
    ctxp(s, out, 0)[3] = slot_id | (2u << 27);              // address, state Addressed
    sl->port = (int)dev; sl->root = (int)port; sl->speed = (int)speed; sl->addressed = 1;
    sl->ep0_mps = e0[1] >> 16;
    sl->ep[1].valid = 1;
    sl->ep[1].deq = ((uint64_t)e0[2] | ((uint64_t)e0[3] << 32)) & ~0xfull;
    sl->ep[1].cycle = e0[2] & 1;
    complete_cmd(s, ptr, 1, slot_id);
}

static void cmd_configure(sim_xhci *s, uint64_t ptr, uint32_t slot_id, uint64_t in_dma)
{
    slot_state *sl = &s->slot[slot_id];
    uint8_t *in = hp(s, in_dma), *out;
    uint32_t *ic = ctxp(s, in, 0), *sc = ctxp(s, in, 1);
    unsigned maxdci = 0;

    if (!sl->used || !sl->addressed || !in) { complete_cmd(s, ptr, 11, slot_id); return; }
    out = hp(s, sl->out_ctx);
    if (!(ic[1] & 1) || ic[0] != 0) { F("Configure Endpoint needs A0 and no drop flags"); complete_cmd(s, ptr, 17, slot_id); return; }
    for (unsigned dci = 2; dci < 32; dci++)
        if (ic[1] & (1u << dci)) if (dci > maxdci) maxdci = dci;
    if ((sc[0] >> 27) < maxdci) { F("slot context entries < highest added DCI"); complete_cmd(s, ptr, 17, slot_id); return; }
    if ((sc[1] >> 16 & 0xff) != (uint32_t)sl->root) { F("Configure Endpoint slot ctx lost the root port number"); complete_cmd(s, ptr, 17, slot_id); return; }
    for (unsigned dci = 2; dci < 32; dci++) {
        uint32_t *ep;
        if (!(ic[1] & (1u << dci))) continue;
        ep = ctxp(s, in, dci + 1);
        {
            unsigned ty = (ep[1] >> 3) & 7;
            int in_dir = dci & 1;
            int ok = in_dir ? (ty == 7 || ty == 6) : (ty == 2 || ty == 3);

            if (!ok) { printf("  FAIL (xhci sim): EP%u type %u disagrees with its direction\n", dci, ty); ht_failures++; }
            sl->ep[dci].type = ty;
        }
        if (((ep[1] >> 3) & 7) < 2 || (ep[1] >> 16) == 0 || !(ep[2] & 1) || (ep[2] & 0x3e)) {
            printf("  FAIL (xhci sim): Configure EP%u ctx wrong (dw1=%#x dw2=%#x)\n", dci, ep[1], ep[2]);
            ht_failures++; complete_cmd(s, ptr, 17, slot_id); return;
        }
        memcpy(ctxp(s, out, dci), ep, s->csz);
        sl->ep[dci].valid = 1;
        sl->ep[dci].deq = ((uint64_t)ep[2] | ((uint64_t)ep[3] << 32)) & ~0xfull;
        sl->ep[dci].cycle = ep[2] & 1;
        sl->ep[dci].halted = 0;
        sl->ep_cfg_interval[dci] = (ep[0] >> 16) & 0xff;
    }
    if (s->port[sl->port].usb && s->port[sl->port].usb->hub_ports &&
        (!(sc[0] & (1u << 26)) || (sc[1] >> 24) != (uint32_t)s->port[sl->port].usb->hub_ports))
        F("hub configured without the Hub bit / port count");
    memcpy(ctxp(s, out, 0), sc, s->csz);
    ctxp(s, out, 0)[3] = slot_id | (3u << 27);              // Configured
    complete_cmd(s, ptr, 1, slot_id);
}

static void cmd_eval(sim_xhci *s, uint64_t ptr, uint32_t slot_id, uint64_t in_dma)
{
    slot_state *sl = &s->slot[slot_id];
    uint8_t *in = hp(s, in_dma);
    uint32_t *ic = ctxp(s, in, 0), *e0 = ctxp(s, in, 2);

    if (!sl->used || !sl->addressed || !in) { complete_cmd(s, ptr, 11, slot_id); return; }
    if (ic[1] != 2 || ic[0] != 0) { F("Evaluate Context for EP0 must be A1 only"); complete_cmd(s, ptr, 17, slot_id); return; }
    sl->ep0_mps = e0[1] >> 16;
    ctxp(s, hp(s, sl->out_ctx), 1)[1] = (ctxp(s, hp(s, sl->out_ctx), 1)[1] & 0xffff) | (e0[1] & 0xffff0000u);
    complete_cmd(s, ptr, 1, slot_id);
}

static void process_cmds(sim_xhci *s)
{
    for (;;) {
        volatile uint32_t *t = (volatile uint32_t *)hp(s, s->cmd_deq);
        uint32_t type, slot_id;
        uint64_t ptr = s->cmd_deq, param;

        if (!t || (int)(t[3] & 1) != s->cmd_cycle)
            return;
        type = (t[3] >> 10) & 0x3f;
        slot_id = t[3] >> 24;
        param = (uint64_t)t[0] | ((uint64_t)t[1] << 32);
        if (type == 6) {                                    // Link
            if (!(t[3] & 2)) F("command-ring Link TRB without TC");
            s->cmd_deq = param & ~0xfull;
            s->cmd_cycle ^= 1;
            continue;
        }
        s->cmd_deq += 16;
        s->cmds[type & 63]++;
        switch (type) {
        case 9: {                                           // Enable Slot
            int id = 0;
            for (int i = 1; i <= MAXSLOT; i++) if (!s->slot[i].used) { id = i; break; }
            if (!id) { complete_cmd(s, ptr, 9, 0); break; }
            memset(&s->slot[id], 0, sizeof(s->slot[id]));
            s->slot[id].used = 1;
            complete_cmd(s, ptr, 1, (uint32_t)id);
            break;
        }
        case 10:                                            // Disable Slot
            if (slot_id <= MAXSLOT && s->slot[slot_id].used) { s->slot[slot_id].used = 0; complete_cmd(s, ptr, 1, slot_id); }
            else complete_cmd(s, ptr, 11, slot_id);
            break;
        case 11: cmd_address(s, ptr, slot_id, param); break;
        case 12: cmd_configure(s, ptr, slot_id, param); break;
        case 13: cmd_eval(s, ptr, slot_id, param); break;
        case 14: {                                          // Reset Endpoint
            unsigned dci = (t[3] >> 16) & 0x1f;
            if (slot_id <= MAXSLOT && s->slot[slot_id].used && s->slot[slot_id].ep[dci].halted) {
                s->slot[slot_id].ep[dci].halted = 2;        // stopped, awaiting dequeue
                complete_cmd(s, ptr, 1, slot_id);
            } else {
                F("Reset Endpoint on an endpoint that is not halted (a real xHC says Context State Error)");
                complete_cmd(s, ptr, 19, slot_id);          // context state error
            }
            break;
        }
        case 16: {                                          // Set TR Dequeue Pointer
            unsigned dci = (t[3] >> 16) & 0x1f;
            ep_state *e = &s->slot[slot_id].ep[dci];
            if (slot_id <= MAXSLOT && s->slot[slot_id].used && e->halted == 2) {
                e->deq = param & ~0xfull;
                e->cycle = (int)(param & 1);
                e->halted = 0;
                complete_cmd(s, ptr, 1, slot_id);
            } else {
                complete_cmd(s, ptr, 19, slot_id);
            }
            break;
        }
        default:
            F("unknown command TRB type");
            complete_cmd(s, ptr, 5, slot_id);
        }
    }
}

// ---- registers -------------------------------------------------------------
#define CAPLEN 0x20
#define DBOFF  0x2000
#define RTSOFF 0x1000
#define XECP   0x2000       // dwords -> byte 0x8000

static uint32_t cap_rd(sim_xhci *s, uint64_t off)
{
    switch (off) {
    case 0x00: return 0x01000000u | CAPLEN;                       // HCIVERSION 1.00
    case 0x04: return 16u | (1u << 8) | ((uint32_t)PORTS << 24);
    case 0x08: return ((uint32_t)(s->scratch & 0x1f) << 27) | ((uint32_t)(s->scratch >> 5) << 21);
    case 0x0c: return 0;
    case 0x10: return 1u | (s->csz == 64 ? 4u : 0u) | ((uint32_t)XECP << 16);
    case 0x14: return DBOFF;
    case 0x18: return RTSOFF;
    }
    return 0;
}

static uint32_t extcap_rd(uint64_t off)
{
    // cap 1 @0x8000: USB 2.0, ports 1..2, next=4 dwords; cap 2 @0x8010: USB 3.0, ports 3..4
    switch (off - 0x8000) {
    case 0x00: return 2u | (4u << 8) | (0x00u << 16) | (2u << 24);
    case 0x04: return 0x20425355u;
    case 0x08: return 1u | (2u << 8);
    case 0x10: return 2u | (0u << 8) | (0x00u << 16) | (3u << 24);
    case 0x14: return 0x20425355u;
    case 0x18: return 3u | (2u << 8);
    }
    return 0;
}

static uint32_t sim_rd(void *self, uint64_t off, unsigned w)
{
    sim_xhci *s = self;
    uint64_t op = CAPLEN;
    uint32_t v = 0;

    (void)w;
    if (off < 0x20) return cap_rd(s, off & ~3ull);
    if (off >= 0x8000 && off < 0x8020) return extcap_rd(off & ~3ull);
    if (off >= op && off < op + 0x40) {
        switch (off - op) {
        case 0x00: return s->usbcmd;
        case 0x04: return s->usbsts;
        case 0x08: return 1;                                     // 4 KiB pages
        case 0x18: return (uint32_t)(s->crcr & 8 ? 8 : 0);
        case 0x30: return (uint32_t)s->dcbaap;
        case 0x34: return (uint32_t)(s->dcbaap >> 32);
        case 0x38: return s->config;
        }
        return 0;
    }
    if (off >= op + 0x400 && off < op + 0x400 + 0x10 * PORTS) {
        unsigned p = (unsigned)((off - op - 0x400) / 0x10) + 1, r = (unsigned)((off - op - 0x400) % 0x10);

        if (r == 0) return s->port[p].portsc;
        return 0;
    }
    if (off >= RTSOFF + 0x20 && off < RTSOFF + 0x40) {
        switch (off - RTSOFF - 0x20) {
        case 0x00: return s->iman;
        case 0x08: return s->erstsz;
        case 0x10: return (uint32_t)s->erstba;
        case 0x14: return (uint32_t)(s->erstba >> 32);
        case 0x18: return (uint32_t)s->erdp;
        case 0x1c: return (uint32_t)(s->erdp >> 32);
        }
        return 0;
    }
    if (s->dwc3) {
        if (off == 0xc120) return 0x55330000u | 0x330a;           // GSNPSID: DWC3
        if (off == 0xc110) return s->gctl;
    }
    (void)v;
    return 0;
}

static void port_write(sim_xhci *s, unsigned p, uint32_t v)
{
    port_state *ps = &s->port[p];
    uint32_t *r = &ps->portsc;
    int usb3 = p >= 3;

    if (v & (1u << 1)) {                                          // write-1-to-PED = disable
        printf("  FAIL (xhci sim): PORTSC write with PED=1 (would disable port %u)\n", p);
        ht_failures++;
        *r &= ~(1u << 1);
    }
    *r &= ~(v & 0x00fe0000u);                                     // RW1C change bits
    if (v & (1u << 9)) *r |= (1u << 9);
    if ((v & (1u << 4)) && !usb3 && (*r & 1)) {                   // port reset
        *r |= (1u << 1) | (1u << 21);                             // enabled, PRC
        *r &= ~(1u << 4);
        post_port_event(s, (int)p);
    }
    if ((v & (1u << 31)) && usb3 && (*r & 1)) {                   // warm reset
        *r |= (1u << 1) | (1u << 19);                             // enabled, WRC
        ps->usb->needs_wpr = 0;
        post_port_event(s, (int)p);
    }
}

static void sim_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_xhci *s = self;
    uint64_t op = CAPLEN;

    (void)w;
    if (off >= op && off < op + 0x40) {
        switch (off - op) {
        case 0x00:
            if (v & 2) {                                          // HCRST
                s->running = 0; s->usbsts = 1; s->usbcmd = 0;
                s->dcbaap = s->crcr = s->erstba = s->erdp = 0; s->erstsz = 0; s->config = 0;
                for (int i = 1; i <= MAXSLOT; i++) s->slot[i].used = 0;
                return;
            }
            if ((v & 1) && !(s->usbcmd & 1)) {
                if (!s->dcbaap || !s->crcr || !s->erstba || !s->erdp || s->erstsz != 1 || !s->config)
                    F("RS set before DCBAAP/CRCR/ERST/ERDP/CONFIG were programmed");
                if (s->scratch && !*(uint64_t *)hp(s, s->dcbaap)) F("scratchpad array missing from DCBAA[0]");
                if (!(s->crcr & 1)) F("CRCR.RCS not set");
                s->cmd_deq = s->crcr & ~0x3full; s->cmd_cycle = 1;
                {
                    uint8_t *seg = hp(s, s->erstba);
                    s->evt_base = *(uint64_t *)seg;
                    if (*(uint32_t *)(seg + 8) != EVT_TRBS) F("ERST segment size != 256");
                }
                s->evt_enq = 0; s->evt_cycle = 1;
                s->running = 1; s->usbsts &= ~1u;
            }
            if (!(v & 1)) { s->running = 0; s->usbsts |= 1; }
            s->usbcmd = v;
            return;
        case 0x18: s->crcr = (s->crcr & ~0xffffffffull) | v; return;
        case 0x1c: s->crcr = (s->crcr & 0xffffffffull) | ((uint64_t)v << 32); return;
        case 0x30: s->dcbaap = (s->dcbaap & ~0xffffffffull) | v; return;
        case 0x34: s->dcbaap = (s->dcbaap & 0xffffffffull) | ((uint64_t)v << 32); return;
        case 0x38: s->config = v; return;
        }
        return;
    }
    if (off >= op + 0x400 && off < op + 0x400 + 0x10 * PORTS) {
        unsigned p = (unsigned)((off - op - 0x400) / 0x10) + 1;
        if ((off - op - 0x400) % 0x10 == 0) port_write(s, p, v);
        return;
    }
    if (off >= RTSOFF + 0x20 && off < RTSOFF + 0x40) {
        switch (off - RTSOFF - 0x20) {
        case 0x00: s->iman = v; return;
        case 0x08: s->erstsz = v; return;
        case 0x10: s->erstba = (s->erstba & ~0xffffffffull) | v; return;
        case 0x14: s->erstba = (s->erstba & 0xffffffffull) | ((uint64_t)v << 32); return;
        case 0x18: s->erdp = (s->erdp & ~0xffffffffull) | v; return;
        case 0x1c: s->erdp = (s->erdp & 0xffffffffull) | ((uint64_t)v << 32); return;
        }
        return;
    }
    if (off >= DBOFF && off < DBOFF + 4 * (MAXSLOT + 1)) {
        unsigned n = (unsigned)((off - DBOFF) / 4);

        if (!s->running) { F("doorbell rung while the controller is halted"); return; }
        if (n == 0) { process_cmds(s); return; }
        if (n <= MAXSLOT && s->slot[n].used) {
            if (v == 1) run_control(s, (int)n);
            else if (v >= 2 && v < 32) {
                unsigned ty = s->slot[n].ep[v].type;
                if (ty == 6) run_bulk_in(s, (int)n, (int)v);
                else if (ty == 2) run_bulk_out(s, (int)n, (int)v);
                else deliver_intr(s, (int)n, (int)v);
            }
            else F("doorbell target invalid");
        } else {
            F("doorbell for an unused slot");
        }
        return;
    }
    if (s->dwc3 && off == 0xc110) { s->gctl = v; return; }
}

sim_xhci *sim_xhci_new(uint64_t base, uint64_t dma_offset, unsigned csz, int dwc3, int scratchpads)
{
    sim_xhci *s = calloc(1, sizeof(*s));

    s->base = base; s->dma_off = dma_offset; s->csz = csz; s->dwc3 = dwc3; s->scratch = scratchpads;
    s->usbsts = 1;
    s->gctl = 2u << 12;                                          // device mode: driver must fix
    s->dev = (mmio_dev){ base, 0x10000, sim_rd, sim_wr, s };
    ht_register(&s->dev);
    g = s;
    return s;
}

void sim_xhci_attach(sim_xhci *s, int port, sim_usb *dev)
{
    port_state *ps = &s->port[port];

    ps->usb = dev;
    ps->portsc = 1u | (1u << 9) | (1u << 17);                     // CCS | PP | CSC
    if (port >= 3 && !dev->needs_wpr)
        ps->portsc |= (1u << 1);                                  // SS trains by itself
    ps->portsc |= (uint32_t)dev->speed << 10;
    post_port_event(s, port);                                     // a hot-plug if running
}

void sim_xhci_attach_disk(sim_xhci *s, int port, sim_usb *dev, sim_disk *disk)
{
    s->port[port].disk = disk;
    sim_xhci_attach(s, port, dev);
}

void sim_xhci_detach(sim_xhci *s, int port)
{
    port_state *ps = &s->port[port];

    ps->usb = 0;
    ps->disk = 0;
    ps->portsc = (ps->portsc & ~((1u << 0) | (1u << 1) | (0xfu << 10))) | (1u << 17) | (1u << 9);
    post_port_event(s, port);
}

void sim_xhci_hub_attach(sim_xhci *s, int n, sim_usb *dev)
{
    s->port[PORTS + n].usb = dev;
    s->port[PORTS + n].configured = 0;
    if (s->hub_st[n] & 0x100) { s->hub_st[n] |= 1; s->hub_chg[n] |= 1; }
}

void sim_xhci_hub_detach(sim_xhci *s, int n)
{
    s->port[PORTS + n].usb = 0;
    if (s->hub_st[n] & 1) s->hub_chg[n] |= 1;
    s->hub_st[n] &= 0x100;
}

int sim_xhci_slot_for_port(sim_xhci *s, int port)
{
    for (int i = 1; i <= MAXSLOT; i++)
        if (s->slot[i].used && s->slot[i].port == port)
            return i;
    return 0;
}

static int ep_dci(int ep_addr) { return (ep_addr & 0xf) * 2 + ((ep_addr & 0x80) ? 1 : 0); }

void sim_xhci_report(sim_xhci *s, int port, int ep_addr, const uint8_t *data, unsigned len)
{
    port_state *p = &s->port[port];
    int dci = ep_dci(ep_addr);
    unsigned n = p->nrep[dci];

    memcpy(p->rep[dci][n], data, len);
    p->replen[dci][n] = len;
    p->nrep[dci] = n + 1;
    for (int i = 1; i <= MAXSLOT; i++)
        if (s->slot[i].used && s->slot[i].port == port)
            deliver_intr(s, i, dci);
}

void sim_xhci_ep_error(sim_xhci *s, int port, int ep_addr, int cc)
{
    port_state *p = &s->port[port];
    int dci = ep_dci(ep_addr);

    p->next_err[dci] = cc;
    p->err_pending[dci] = 1;
    for (int i = 1; i <= MAXSLOT; i++)
        if (s->slot[i].used && s->slot[i].port == port)
            deliver_intr(s, i, dci);
}

int sim_xhci_running(sim_xhci *s) { return s->running; }
int sim_xhci_slots_in_use(sim_xhci *s) { int n = 0; for (int i = 1; i <= MAXSLOT; i++) n += s->slot[i].used; return n; }
int sim_xhci_cmd_count(sim_xhci *s, int type) { return s->cmds[type & 63]; }
int sim_xhci_configured(sim_xhci *s, int port) { return s->port[port].configured; }
int sim_xhci_boot_protocol(sim_xhci *s, int port, int iface) { return s->port[port].boot[iface]; }
int sim_xhci_set_idle_seen(sim_xhci *s, int port, int iface) { return s->port[port].idle_seen[iface]; }
int sim_xhci_ep_interval(sim_xhci *s, int port, int ep_addr)
{
    for (int i = 1; i <= MAXSLOT; i++)
        if (s->slot[i].used && s->slot[i].port == port)
            return s->slot[i].ep_cfg_interval[ep_dci(ep_addr)];
    return -1;
}
int sim_xhci_ep0_mps(sim_xhci *s, int port)
{
    for (int i = 1; i <= MAXSLOT; i++)
        if (s->slot[i].used && s->slot[i].port == port)
            return (int)s->slot[i].ep0_mps;
    return -1;
}
int sim_xhci_erdp_ok(sim_xhci *s)
{
    // ERDP must point at the next unread event: the producer's position, once
    // the driver has consumed everything.
    uint64_t want = s->evt_base + (uint64_t)s->evt_enq * 16;
    return (s->erdp & ~0xfull) == want;
}
uint64_t sim_xhci_events(sim_xhci *s) { return s->events; }
