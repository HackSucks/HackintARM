// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/nvme_poll.c - see nvme_poll.h.  Register and command
// layouts are from the NVM Express Base Specification (rev 1.4 subset).
#include "nvme_poll.h"
#include "rpi_hw.h"

// Controller registers.
#define NVME_CAP     0x00            // 64-bit
#define NVME_VS      0x08
#define NVME_INTMS   0x0c
#define NVME_CC      0x14
#define NVME_CSTS    0x1c
#define NVME_AQA     0x24
#define NVME_ASQ     0x28            // 64-bit
#define NVME_ACQ     0x30            // 64-bit
#define NVME_DB      0x1000

#define CC_EN        (1u << 0)
#define CC_IOSQES(x) ((u32)(x) << 16)
#define CC_IOCQES(x) ((u32)(x) << 20)
#define CSTS_RDY     (1u << 0)
#define CSTS_CFS     (1u << 1)

// Opcodes.
#define ADM_DEL_IOSQ    0x00
#define ADM_CRT_IOSQ    0x01
#define ADM_DEL_IOCQ    0x04
#define ADM_CRT_IOCQ    0x05
#define ADM_IDENTIFY    0x06
#define ADM_SET_FEAT    0x09
#define NVM_FLUSH       0x00
#define NVM_WRITE       0x01
#define NVM_READ        0x02

#define PAGE            4096u
#define XFER_MAX        (2u * PAGE)      // PRP1 + PRP2, no PRP list
#define SQE_DW          16u
#define CQE_DW          4u

static u32 rd(const nvme_poll *n, u32 off) { return rpi_rd32(n->bar + off); }
static void wr(const nvme_poll *n, u32 off, u32 v) { rpi_wr32(n->bar + off, v); }

static u64 dma_of(const nvme_poll *n, const void *p)
{
    return (u64)(usize)p + n->dma_offset;
}

static u32 db_off(const nvme_poll *n, u32 qid, int cq)
{
    return NVME_DB + (2u * qid + (cq ? 1u : 0u)) * (4u << n->dstrd);
}

static void zero(void *p, u32 len)
{
    volatile u8 *b = (volatile u8 *)p;

    for (u32 i = 0; i < len; i++)
        b[i] = 0;
}

static void copy_out(const void *src, void *dst, u32 len)
{
    const u8 *s = (const u8 *)src;
    u8 *d = (u8 *)dst;

    for (u32 i = 0; i < len; i++)
        d[i] = s[i];
}

// Wait for CSTS.RDY to equal `want`.
static int wait_rdy(const nvme_poll *n, u32 want, u32 timeout_ms)
{
    u64 end = rpi_now_us() + (u64)timeout_ms * 1000u;

    for (;;) {
        u32 st = rd(n, NVME_CSTS);

        if ((st & CSTS_RDY) == want)
            return 0;
        if ((st & CSTS_CFS) && want)
            return NVME_E_FATAL;
        if (rpi_now_us() >= end)
            return NVME_E_TIMEOUT;
        rpi_udelay(50);
    }
}

// Submit one command on queue `qid` (0 admin, 1 I/O) and poll for its
// completion.  Returns the NVMe status field (0 = success), or a negative
// NVME_E_TIMEOUT.
static int submit(nvme_poll *n, u32 qid, u32 opc, u32 nsid, u32 cdw10,
                  u32 cdw11, u32 cdw12, u64 prp1, u64 prp2, u32 timeout_ms)
{
    volatile u32 *sq, *cq;
    u32 *tail, *head, *phase;
    u32 slot, cid, dw3;
    u64 end;

    if (qid == 0) {
        sq = (volatile u32 *)n->asq;
        cq = (volatile u32 *)n->acq;
        tail = &n->asq_tail;
        head = &n->acq_head;
        phase = &n->acq_phase;
    } else {
        sq = (volatile u32 *)n->isq;
        cq = (volatile u32 *)n->icq;
        tail = &n->isq_tail;
        head = &n->icq_head;
        phase = &n->icq_phase;
    }

    cid = ++n->cid & 0xffffu;
    slot = *tail;
    for (u32 i = 0; i < SQE_DW; i++)
        sq[slot * SQE_DW + i] = 0;
    sq[slot * SQE_DW + 0] = opc | (cid << 16);
    sq[slot * SQE_DW + 1] = nsid;
    sq[slot * SQE_DW + 6] = (u32)prp1;
    sq[slot * SQE_DW + 7] = (u32)(prp1 >> 32);
    sq[slot * SQE_DW + 8] = (u32)prp2;
    sq[slot * SQE_DW + 9] = (u32)(prp2 >> 32);
    sq[slot * SQE_DW + 10] = cdw10;
    sq[slot * SQE_DW + 11] = cdw11;
    sq[slot * SQE_DW + 12] = cdw12;
    rpi_dma_sync((const void *)&sq[slot * SQE_DW], SQE_DW * 4);

    *tail = (slot + 1) % NVME_QD;
    wr(n, db_off(n, qid, 0), *tail);

    end = rpi_now_us() + (u64)timeout_ms * 1000u;
    for (;;) {
        volatile u32 *e = &cq[*head * CQE_DW];

        rpi_dma_sync((const void *)e, CQE_DW * 4);
        dw3 = e[3];
        if (((dw3 >> 16) & 1u) == *phase)
            break;
        if (rpi_now_us() >= end)
            return NVME_E_TIMEOUT;
        rpi_udelay(5);
    }
    *head = (*head + 1) % NVME_QD;
    if (*head == 0)
        *phase ^= 1u;
    wr(n, db_off(n, qid, 1), *head);
    if ((dw3 & 0xffffu) != (cid & 0xffffu))
        return 0x7fff;                   // completion for another command
    return (int)((dw3 >> 17) & 0x7fffu);
}

static int admin(nvme_poll *n, u32 opc, u32 nsid, u32 cdw10, u32 cdw11,
                 u64 prp1)
{
    int rc = submit(n, 0, opc, nsid, cdw10, cdw11, 0, prp1, 0, 5000);

    return rc == 0 ? 0 : (rc < 0 ? rc : NVME_E_CMD);
}

static void carve(nvme_poll *n)
{
    usize a = ((usize)&n->pool[0] + PAGE - 1) & ~(usize)(PAGE - 1);

    n->asq = (u8 *)a;
    n->acq = (u8 *)(a + 1 * PAGE);
    n->isq = (u8 *)(a + 2 * PAGE);
    n->icq = (u8 *)(a + 3 * PAGE);
    n->data = (u8 *)(a + 4 * PAGE);       // two pages
    n->ident = (u8 *)(a + 6 * PAGE);
}

int nvme_poll_init(nvme_poll *n, u64 bar_cpu, u64 dma_offset)
{
    u32 cap_lo, cap_hi, cc, mqes, cap_to;
    u32 lbaf_idx, lbads, ms;
    u64 nsze;
    int rc;

    if (!n || !bar_cpu)
        return NVME_E_ARG;
    n->ready = 0;
    n->bar = bar_cpu;
    n->dma_offset = dma_offset;
    n->asq_tail = n->acq_head = n->isq_tail = n->icq_head = 0;
    n->acq_phase = n->icq_phase = 1;
    n->cid = 0;
    n->model[0] = 0;
    carve(n);

    cap_lo = rd(n, NVME_CAP);
    cap_hi = rd(n, NVME_CAP + 4);
    mqes = cap_lo & 0xffffu;
    cap_to = (cap_lo >> 24) & 0xffu;
    n->dstrd = cap_hi & 0xfu;
    if (((cap_hi >> 16) & 0xfu) != 0)        // MPSMIN > 4 KiB
        return NVME_E_PAGESIZE;
    if (mqes + 1u < NVME_QD)                 // MQES is zero-based
        return NVME_E_ARG;
    n->timeout_ms = cap_to ? cap_to * 500u : 5000u;
    if (n->timeout_ms > 20000u)
        n->timeout_ms = 20000u;

    // Disable: this also stops anything firmware's own driver left running.
    wr(n, NVME_INTMS, 0xffffffffu);
    cc = rd(n, NVME_CC);
    if (cc & CC_EN) {
        wr(n, NVME_CC, cc & ~CC_EN);
    }
    rc = wait_rdy(n, 0, n->timeout_ms);
    if (rc != 0)
        return rc;

    zero(n->asq, PAGE);
    zero(n->acq, PAGE);
    zero(n->isq, PAGE);
    zero(n->icq, PAGE);
    rpi_dma_sync(n->asq, PAGE);
    rpi_dma_sync(n->acq, PAGE);
    rpi_dma_sync(n->isq, PAGE);
    rpi_dma_sync(n->icq, PAGE);

    wr(n, NVME_AQA, ((NVME_QD - 1u) << 16) | (NVME_QD - 1u));
    wr(n, NVME_ASQ, (u32)dma_of(n, n->asq));
    wr(n, NVME_ASQ + 4, (u32)(dma_of(n, n->asq) >> 32));
    wr(n, NVME_ACQ, (u32)dma_of(n, n->acq));
    wr(n, NVME_ACQ + 4, (u32)(dma_of(n, n->acq) >> 32));

    // 64-byte SQEs (2^6), 16-byte CQEs (2^4), 4 KiB pages (MPS 0), NVM
    // command set, round-robin.
    wr(n, NVME_CC, CC_EN | CC_IOSQES(6) | CC_IOCQES(4));
    rc = wait_rdy(n, CSTS_RDY, n->timeout_ms);
    if (rc != 0)
        return rc;

    // Identify controller.
    rc = admin(n, ADM_IDENTIFY, 0, 1, 0, dma_of(n, n->ident));
    if (rc != 0)
        return rc;
    rpi_dma_sync(n->ident, PAGE);
    n->vwc = n->ident[525] & 1u;
    for (u32 i = 0; i < 40; i++) {
        u8 c = n->ident[24 + i];

        n->model[i] = (c >= 0x20 && c < 0x7f) ? (char)c : ' ';
    }
    n->model[40] = 0;

    // One I/O queue pair.
    rc = admin(n, ADM_SET_FEAT, 0, 0x07, 0, 0);     // number of queues: 1+1
    if (rc != 0)
        return rc;
    // Create I/O CQ 1: contiguous, interrupts disabled.
    rc = admin(n, ADM_CRT_IOCQ, 0, ((NVME_QD - 1u) << 16) | 1u, 1u,
               dma_of(n, n->icq));
    if (rc != 0)
        return rc;
    // Create I/O SQ 1 bound to CQ 1: contiguous, medium priority.
    rc = admin(n, ADM_CRT_IOSQ, 0, ((NVME_QD - 1u) << 16) | 1u,
               (1u << 16) | 1u, dma_of(n, n->isq));
    if (rc != 0)
        return rc;

    // Namespace 1.
    rc = admin(n, ADM_IDENTIFY, 1, 0, 0, dma_of(n, n->ident));
    if (rc != 0)
        return NVME_E_NS;
    rpi_dma_sync(n->ident, PAGE);
    nsze = 0;
    for (u32 i = 0; i < 8; i++)
        nsze |= (u64)n->ident[i] << (8 * i);
    lbaf_idx = n->ident[26] & 0xfu;                  // FLBAS low nibble
    lbads = n->ident[128 + 4 * lbaf_idx + 2];
    ms = (u32)n->ident[128 + 4 * lbaf_idx] |
         ((u32)n->ident[128 + 4 * lbaf_idx + 1] << 8);
    if (nsze == 0 || ms != 0 || (lbads != 9 && lbads != 12))
        return NVME_E_NS;
    n->sector_shift = lbads;
    n->ns_blocks = nsze;
    n->num_blocks = nsze << (lbads - 9);
    n->ready = 1;
    return 0;
}

// One transfer of `count` native blocks, at most XFER_MAX bytes, through
// n->data.  `write`: the data area already holds the payload.
static int xfer(nvme_poll *n, int write, u64 slba, u32 count)
{
    u32 bytes = count << n->sector_shift;
    u64 p1 = dma_of(n, n->data);
    u64 p2 = bytes > PAGE ? p1 + PAGE : 0;
    int rc;

    if (bytes == 0 || bytes > XFER_MAX)
        return -1;
    if (write)
        rpi_dma_sync(n->data, bytes);
    rc = submit(n, 1, write ? NVM_WRITE : NVM_READ, 1, (u32)slba,
                (u32)(slba >> 32), count - 1u, p1, p2, 10000);
    if (rc != 0)
        return -1;
    if (!write)
        rpi_dma_sync(n->data, bytes);
    return 0;
}

int nvme_poll_read(void *ctx, u64 lba, void *buf, u32 blocks)
{
    nvme_poll *n = (nvme_poll *)ctx;
    u8 *out = (u8 *)buf;

    if (!n || !n->ready || !buf || lba >= n->num_blocks ||
        blocks > n->num_blocks - lba)
        return -1;
    if (n->sector_shift == 9) {
        while (blocks) {
            u32 c = blocks > XFER_MAX / 512u ? XFER_MAX / 512u : blocks;

            if (xfer(n, 0, lba, c) != 0)
                return -1;
            copy_out(n->data, out, c * 512u);
            out += c * 512u;
            lba += c;
            blocks -= c;
        }
        return 0;
    }
    while (blocks) {                          // 4 KiB logical blocks
        u32 off = (u32)(lba & 7u);
        u32 take = 8u - off > blocks ? blocks : 8u - off;

        if (xfer(n, 0, lba >> 3, 1) != 0)
            return -1;
        copy_out(n->data + off * 512u, out, take * 512u);
        out += take * 512u;
        lba += take;
        blocks -= take;
    }
    return 0;
}

int nvme_poll_write(void *ctx, u64 lba, const void *buf, u32 blocks)
{
    nvme_poll *n = (nvme_poll *)ctx;
    const u8 *in = (const u8 *)buf;

    if (!n || !n->ready || !buf || lba >= n->num_blocks ||
        blocks > n->num_blocks - lba)
        return -1;
    if (n->sector_shift == 9) {
        while (blocks) {
            u32 c = blocks > XFER_MAX / 512u ? XFER_MAX / 512u : blocks;

            copy_out(in, n->data, c * 512u);
            if (xfer(n, 1, lba, c) != 0)
                return -1;
            in += c * 512u;
            lba += c;
            blocks -= c;
        }
        return 0;
    }
    while (blocks) {
        u32 off = (u32)(lba & 7u);
        u32 take = 8u - off > blocks ? blocks : 8u - off;

        if (take != 8u && xfer(n, 0, lba >> 3, 1) != 0)   // read-modify-write
            return -1;
        copy_out(in, n->data + off * 512u, take * 512u);
        if (xfer(n, 1, lba >> 3, 1) != 0)
            return -1;
        in += take * 512u;
        lba += take;
        blocks -= take;
    }
    return 0;
}

int nvme_poll_flush(void *ctx)
{
    nvme_poll *n = (nvme_poll *)ctx;

    if (!n || !n->ready)
        return -1;
    if (!n->vwc)
        return 0;                            // write-through device
    return submit(n, 1, NVM_FLUSH, 1, 0, 0, 0, 0, 0, 10000) == 0 ? 0 : -1;
}

void nvme_poll_fill_ops(nvme_poll *n, trestle_block_ops *ops)
{
    ops->num_blocks = n->num_blocks;
    ops->read = nvme_poll_read;
    ops->write = nvme_poll_write;
    ops->flush = nvme_poll_flush;
}
