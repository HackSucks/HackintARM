// SPDX-License-Identifier: GPL-2.0-or-later
// Register-level model of: the BCM2712 PCIe controller (link status, windows,
// root-port and indirect endpoint config access), an NVMe endpoint on bus 1,
// and the NVMe controller itself (CC/CSTS state machine, admin and I/O queues,
// PRP1/PRP2 transfers, phase tags).  Strict about what real hardware is strict
// about: queue alignment, DMA addresses inside the inbound window, PRP limits,
// BAR decode only after the window and command bits are programmed.
#include "hosttest.h"
#include "brcm_pcie.h"
#include "nvme_poll.h"

typedef struct sim_nvme {
    mmio_dev rc, win;
    brcm_pcie_cfg cfg;
    uint32_t rcreg[0x9310 / 4];
    int link_up;
    uint32_t ep_index;
    // endpoint config
    int ep_present, ep_class_nvme;
    uint64_t bar_size, bar_addr;
    int bar_sizing_lo, bar_sizing_hi;
    uint32_t ep_cmd;
    // nvme
    uint32_t cc, csts_rdy, aqa, intms;
    uint64_t asq, acq;
    uint64_t rdy_at;
    int enabled;
    uint64_t iosq, iocq;
    uint32_t iosq_n, iocq_n, io_cq_ok;
    uint32_t sq_head[2], cq_tail[2], cq_phase[2];
    uint32_t sq_tail_db[2], cq_head_db[2];
    // namespace
    uint8_t *ns;
    uint64_t ns_blocks;
    uint32_t lba_shift;
    int vwc;
    int flushes, ios, admin_cmds;
    int fail_io;                 // return an error status for I/O
} sim_nvme;

#define RC(s, off) ((s)->rcreg[(off) / 4])

static int outbound_ok(sim_nvme *s)
{
    uint32_t bl = RC(s, 0x4070);
    uint64_t base_mb = ((bl >> 4) & 0xfff) | ((uint64_t)(RC(s, 0x4080) & 0xff) << 12);
    uint64_t lim_mb = ((bl >> 20) & 0xfff) | ((uint64_t)(RC(s, 0x4084) & 0xff) << 12);
    uint64_t pci = RC(s, 0x400c) | ((uint64_t)RC(s, 0x4010) << 32);

    return base_mb == (s->cfg.cpu_mem_base >> 20) &&
           lim_mb == ((s->cfg.cpu_mem_base + s->cfg.mem_size - 1) >> 20) &&
           pci == s->cfg.pci_mem_base;
}

static int inbound_ok(sim_nvme *s)
{
    uint32_t lo = RC(s, 0x402c), hi = RC(s, 0x4030);
    uint64_t pci = (lo & ~0x1fu) | ((uint64_t)hi << 32);

    return (lo & 0x1f) == 21 &&                   // 64 GiB
           pci == s->cfg.dma_pci_base &&
           (RC(s, 0x40ac) & 1) && (RC(s, 0x40ac) & ~0xfffu) == 0 &&
           RC(s, 0x40b0) == 0;
}

static uint32_t ep_cfg_rd(sim_nvme *s, uint32_t reg)
{
    if (!s->ep_present)
        return 0xffffffffu;
    switch (reg) {
    case 0x00: return 0xa80a144du;                 // 144d:a80a
    case 0x04: return s->ep_cmd;
    case 0x08: return s->ep_class_nvme ? 0x01080201u : 0x02000001u;
    case 0x10:
        if (s->bar_sizing_lo)
            return (uint32_t)(~(s->bar_size - 1) & 0xfffffff0u) | 4u;
        return (uint32_t)s->bar_addr | 4u;
    case 0x14:
        if (s->bar_sizing_hi)
            return (uint32_t)(~(s->bar_size - 1) >> 32);
        return (uint32_t)(s->bar_addr >> 32);
    default: return 0;
    }
}

static void ep_cfg_wr(sim_nvme *s, uint32_t reg, uint32_t v)
{
    switch (reg) {
    case 0x04: s->ep_cmd = v; break;
    case 0x10:
        if (v == 0xffffffffu) { s->bar_sizing_lo = 1; }
        else { s->bar_sizing_lo = 0; s->bar_addr = (s->bar_addr & ~0xffffffffull) | (v & ~0xfu); }
        break;
    case 0x14:
        if (v == 0xffffffffu) { s->bar_sizing_hi = 1; }
        else { s->bar_sizing_hi = 0; s->bar_addr = (s->bar_addr & 0xffffffffull) | ((uint64_t)v << 32); }
        break;
    }
}

static uint32_t rc_rd(void *self, uint64_t off, unsigned w)
{
    sim_nvme *s = self;

    (void)w;
    if (off == 0x4068)
        return s->link_up ? 0xb0u : 0x80u;
    if (off >= 0x8000 && off < 0x9000) {
        if (!s->link_up) {
            printf("  FAIL: endpoint config access with link down (CPU abort)\n");
            ht_failures++;
            return 0xffffffffu;
        }
        if (s->ep_index != (1u << 20))
            return 0xffffffffu;
        return ep_cfg_rd(s, (uint32_t)(off - 0x8000));
    }
    if (off < 0x9310)
        return RC(s, off);
    return 0;
}

static void rc_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_nvme *s = self;

    (void)w;
    if (off == 0x9000) { s->ep_index = v; return; }
    if (off >= 0x8000 && off < 0x9000) {
        if (!s->link_up || s->ep_index != (1u << 20))
            return;
        ep_cfg_wr(s, (uint32_t)(off - 0x8000), v);
        return;
    }
    if (off < 0x9310)
        RC(s, off) = v;
}

// ---- DMA ----
static uint8_t *dma(sim_nvme *s, uint64_t a, uint64_t len)
{
    if (!inbound_ok(s)) {
        printf("  FAIL: DMA with inbound window not programmed as expected\n");
        ht_failures++;
        return NULL;
    }
    if (a < s->cfg.dma_pci_base || a - s->cfg.dma_pci_base + len > s->cfg.dma_size) {
        printf("  FAIL: DMA address %#llx outside the inbound window\n",
               (unsigned long long)a);
        ht_failures++;
        return NULL;
    }
    return (uint8_t *)(uintptr_t)(a - s->cfg.dma_pci_base);
}

static void post(sim_nvme *s, int q, uint32_t cid, uint32_t status)
{
    uint64_t base = q == 0 ? s->acq : s->iocq;
    uint32_t n = q == 0 ? (s->aqa >> 16) + 1 : s->iocq_n;
    uint32_t *e = (uint32_t *)dma(s, base + (uint64_t)s->cq_tail[q] * 16, 16);

    if (!e)
        return;
    e[0] = 0;
    e[1] = 0;
    e[2] = s->sq_head[q] | ((uint32_t)q << 16);
    e[3] = cid | (s->cq_phase[q] << 16) | (status << 17);
    if (++s->cq_tail[q] == n) {
        s->cq_tail[q] = 0;
        s->cq_phase[q] ^= 1;
    }
}

static int prp_copy(sim_nvme *s, uint64_t p1, uint64_t p2, uint32_t len,
                    uint8_t *buf, int to_host)
{
    uint32_t off = (uint32_t)(p1 & 0xfff);
    uint32_t first = 4096 - off < len ? 4096 - off : len;
    uint8_t *a = dma(s, p1, first);

    if (!a)
        return -1;
    if (to_host) memcpy(a, buf, first); else memcpy(buf, a, first);
    if (len > first) {
        uint32_t rest = len - first;
        uint8_t *b;

        if (p2 & 0xfff || rest > 4096) {
            printf("  FAIL: PRP2 misaligned or transfer needs a PRP list\n");
            ht_failures++;
            return -1;
        }
        b = dma(s, p2, rest);
        if (!b)
            return -1;
        if (to_host) memcpy(b, buf + first, rest); else memcpy(buf + first, b, rest);
    }
    return 0;
}

static void do_admin(sim_nvme *s, const uint32_t *c)
{
    uint32_t opc = c[0] & 0xff, cid = c[0] >> 16, nsid = c[1];
    uint64_t p1 = c[6] | ((uint64_t)c[7] << 32);
    uint32_t status = 0;

    s->admin_cmds++;
    switch (opc) {
    case 0x06: {
        uint8_t id[4096] = { 0 };
        uint32_t cns = c[10] & 0xff;

        if (cns == 1) {
            memcpy(id + 24, "SIMULATED NVME DRIVE                    ", 40);
            id[77] = 5;
            id[525] = s->vwc;
        } else if (cns == 0 && nsid == 1) {
            for (int i = 0; i < 8; i++)
                id[i] = (uint8_t)(s->ns_blocks >> (8 * i));
            id[26] = 0;
            id[128 + 2] = (uint8_t)s->lba_shift;
        } else {
            status = 0x000b;
        }
        if (!status && prp_copy(s, p1, 0, 4096, id, 1) != 0)
            status = 0x0004;
        break;
    }
    case 0x09:
        if ((c[10] & 0xff) != 7) status = 0x0002;
        break;
    case 0x05:                                      // create I/O CQ
        if ((c[10] & 0xffff) != 1 || !(c[11] & 1) || (c[11] & 2) || (p1 & 0xfff)) {
            printf("  FAIL: bad Create I/O CQ (cdw10=%x cdw11=%x prp=%llx)\n",
                   c[10], c[11], (unsigned long long)p1);
            ht_failures++;
            status = 0x0002;
        } else {
            s->iocq = p1; s->iocq_n = (c[10] >> 16) + 1;
            s->io_cq_ok = 1; s->cq_tail[1] = 0; s->cq_phase[1] = 1;
        }
        break;
    case 0x01:                                      // create I/O SQ
        if (!s->io_cq_ok || (c[10] & 0xffff) != 1 || (c[11] >> 16) != 1 ||
            !(c[11] & 1) || (p1 & 0xfff)) {
            printf("  FAIL: bad Create I/O SQ (cdw10=%x cdw11=%x)\n", c[10], c[11]);
            ht_failures++;
            status = 0x0002;
        } else {
            s->iosq = p1; s->iosq_n = (c[10] >> 16) + 1; s->sq_head[1] = 0;
        }
        break;
    default:
        status = 0x0001;
    }
    post(s, 0, cid, status);
}

static void do_io(sim_nvme *s, const uint32_t *c)
{
    uint32_t opc = c[0] & 0xff, cid = c[0] >> 16, status = 0;
    uint64_t p1 = c[6] | ((uint64_t)c[7] << 32), p2 = c[8] | ((uint64_t)c[9] << 32);
    uint64_t slba = c[10] | ((uint64_t)c[11] << 32);
    uint32_t nlb = (c[12] & 0xffff) + 1;
    uint32_t bs = 1u << s->lba_shift;

    s->ios++;
    if (s->fail_io) {
        post(s, 1, cid, 0x0080);
        return;
    }
    if (c[1] != 1) { post(s, 1, cid, 0x000b); return; }
    if (opc == 0x00) {
        s->flushes++;
    } else if (opc == 0x01 || opc == 0x02) {
        if (slba + nlb > s->ns_blocks) {
            status = 0x0080;
        } else {
            uint8_t *tmp = malloc((size_t)nlb * bs);

            if (opc == 0x02) {
                memcpy(tmp, s->ns + slba * bs, (size_t)nlb * bs);
                if (prp_copy(s, p1, p2, nlb * bs, tmp, 1) != 0) status = 4;
            } else {
                if (prp_copy(s, p1, p2, nlb * bs, tmp, 0) != 0) status = 4;
                else memcpy(s->ns + slba * bs, tmp, (size_t)nlb * bs);
            }
            free(tmp);
        }
    } else {
        status = 1;
    }
    post(s, 1, cid, status);
}

static void process(sim_nvme *s, int q, uint32_t tail)
{
    uint64_t base = q == 0 ? s->asq : s->iosq;
    uint32_t n = q == 0 ? (s->aqa & 0xfff) + 1 : s->iosq_n;

    while (s->sq_head[q] != tail) {
        const uint32_t *c = (const uint32_t *)dma(s, base + (uint64_t)s->sq_head[q] * 64, 64);

        if (!c)
            return;
        s->sq_head[q] = (s->sq_head[q] + 1) % n;
        if (q == 0) do_admin(s, c); else do_io(s, c);
    }
}

static void nvme_reset(sim_nvme *s)
{
    s->enabled = 0; s->iosq = s->iocq = 0; s->io_cq_ok = 0;
    s->sq_head[0] = s->sq_head[1] = 0;
    s->cq_tail[0] = s->cq_tail[1] = 0;
    s->cq_phase[0] = s->cq_phase[1] = 1;
}

static int bar_decodes(sim_nvme *s)
{
    if (!(s->ep_cmd & 2)) {
        printf("  FAIL: BAR0 access with memory decode off\n");
        ht_failures++;
        return 0;
    }
    if (!outbound_ok(s)) {
        printf("  FAIL: BAR0 access but outbound window not programmed\n");
        ht_failures++;
        return 0;
    }
    return 1;
}

static uint32_t win_rd(void *self, uint64_t off, unsigned w)
{
    sim_nvme *s = self;
    uint64_t bar_off = off - (s->bar_addr - s->cfg.pci_mem_base);

    (void)w;
    if (!bar_decodes(s))
        return 0xffffffffu;
    if (off < s->bar_addr - s->cfg.pci_mem_base || bar_off >= s->bar_size) {
        printf("  FAIL: access %#llx outside BAR0\n", (unsigned long long)off);
        ht_failures++;
        return 0xffffffffu;
    }
    switch (bar_off) {
    case 0x00: return 0x00800000u | (1u << 16) | 0x03ff | (10u << 24);  // CAP lo: TO=10, CQR, MQES=1023
    case 0x04: return 0x00000020u;                                       // CAP hi: CSS
    case 0x08: return 0x00010400u;
    case 0x0c: return s->intms;
    case 0x14: return s->cc;
    case 0x1c: return (s->enabled && ht_now() >= s->rdy_at) ? 1u : 0u;
    case 0x24: return s->aqa;
    default: return 0;
    }
}

static void win_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_nvme *s = self;
    uint64_t bar_off = off - (s->bar_addr - s->cfg.pci_mem_base);

    (void)w;
    if (!bar_decodes(s))
        return;
    if (off < s->bar_addr - s->cfg.pci_mem_base || bar_off >= s->bar_size) {
        printf("  FAIL: write %#llx outside BAR0\n", (unsigned long long)off);
        ht_failures++;
        return;
    }
    if (bar_off >= 0x1000) {                         // doorbells, DSTRD=0
        uint32_t idx = (uint32_t)((bar_off - 0x1000) / 4);
        int q = (int)(idx / 2);

        if (!s->enabled || q > 1) { printf("  FAIL: doorbell %u while disabled/unknown\n", idx); ht_failures++; return; }
        if (idx & 1) s->cq_head_db[q] = v; else { s->sq_tail_db[q] = v; process(s, q, v); }
        return;
    }
    switch (bar_off) {
    case 0x0c: s->intms |= v; break;
    case 0x14:
        if ((v & 1) && !(s->cc & 1)) {
            if (!(s->aqa) || !s->asq || !s->acq || (s->asq & 0xfff) || (s->acq & 0xfff)) {
                printf("  FAIL: enabled with bad admin queue setup\n"); ht_failures++;
            }
            if (((v >> 16) & 0xf) != 6 || ((v >> 20) & 0xf) != 4 || ((v >> 7) & 0xf) != 0) {
                printf("  FAIL: bad CC %x\n", v); ht_failures++;
            }
            nvme_reset(s);
            s->enabled = 1; s->rdy_at = ht_now() + 3000;
        } else if (!(v & 1) && (s->cc & 1)) {
            nvme_reset(s);
        }
        s->cc = v;
        break;
    case 0x24: s->aqa = v; break;
    case 0x28: s->asq = (s->asq & ~0xffffffffull) | v; break;
    case 0x2c: s->asq = (s->asq & 0xffffffffull) | ((uint64_t)v << 32); break;
    case 0x30: s->acq = (s->acq & ~0xffffffffull) | v; break;
    case 0x34: s->acq = (s->acq & 0xffffffffull) | ((uint64_t)v << 32); break;
    }
}

sim_nvme *sim_nvme_new(const brcm_pcie_cfg *cfg, uint64_t ns_blocks, uint32_t lba_shift)
{
    sim_nvme *s = calloc(1, sizeof(*s));

    s->cfg = *cfg;
    s->link_up = 1;
    s->ep_present = 1;
    s->ep_class_nvme = 1;
    s->bar_size = 0x4000;
    s->lba_shift = lba_shift;
    s->ns_blocks = ns_blocks;
    s->ns = calloc(ns_blocks, (size_t)1 << lba_shift);
    s->vwc = 1;
    nvme_reset(s);
    s->rc = (mmio_dev){ cfg->rc_base, 0x9310, rc_rd, rc_wr, s };
    s->win = (mmio_dev){ cfg->cpu_mem_base, cfg->mem_size, win_rd, win_wr, s };
    ht_register(&s->rc);
    ht_register(&s->win);
    return s;
}

void sim_nvme_link(sim_nvme *s, int up) { s->link_up = up; }
void sim_nvme_present(sim_nvme *s, int present) { s->ep_present = present; }
void sim_nvme_class(sim_nvme *s, int nvme) { s->ep_class_nvme = nvme; }
void sim_nvme_vwc(sim_nvme *s, int v) { s->vwc = v; }
void sim_nvme_fail_io(sim_nvme *s, int f) { s->fail_io = f; }
uint8_t *sim_nvme_ns(sim_nvme *s) { return s->ns; }
int sim_nvme_flushes(sim_nvme *s) { return s->flushes; }
int sim_nvme_ios(sim_nvme *s) { return s->ios; }
uint64_t sim_nvme_bar_addr(sim_nvme *s) { return s->bar_addr; }
uint32_t sim_nvme_ep_cmd(sim_nvme *s) { return s->ep_cmd; }
uint32_t sim_nvme_rp_cmd(sim_nvme *s) { return RC(s, 0x04); }
uint32_t sim_nvme_rp_bus(sim_nvme *s) { return RC(s, 0x18); }
void sim_nvme_preenable(sim_nvme *s)
{
    // Firmware's driver left the controller running with its own queues.
    s->enabled = 1; s->cc = 1; s->rdy_at = 0; s->asq = 0xdead000; s->acq = 0xbeef000; s->aqa = 0x00070007;
}
