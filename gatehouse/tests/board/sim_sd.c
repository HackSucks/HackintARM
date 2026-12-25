// SPDX-License-Identifier: GPL-2.0-or-later
// A register-level model of a Broadcom SDHCI controller (standard SDHCI 3.0
// register file + the brcmstb cfg wrapper) with an SD card behind it.  It
// models enough of the card state machine to catch driver mistakes: command
// sequencing, 1.8 V signalling, response layout, PIO data handshakes, write
// programming busy time, and CSD decoding.
#include "hosttest.h"

#define BASE_CLK 200000000u

enum { ST_IDLE = 0, ST_READY = 1, ST_IDENT = 2, ST_STBY = 3, ST_TRAN = 4,
       ST_DATA = 5, ST_RCV = 6, ST_PRG = 7 };

struct sim_sd {
    mmio_dev host, cfg;
    uint8_t reg[0x100];
    uint32_t cfg_ctrl, cfg_pinsel;
    uint64_t blocks;
    uint8_t *media;
    int sdhc, supports_hs;
    int fail_cmd;
    int natural_cd;
    int strict32;                 // BCM2711 EMMC2: 32-bit accesses only
    int card_1v8;                 // card is latched in 1.8 V signalling
    // card
    int state, app_cmd, rca_set, acmd41_polls, hs_active, bus4;
    uint64_t prg_until, busy_until;
    int stop_cmds;
    // data engine
    int dir;                      // 0 none, 1 read, 2 write
    uint64_t lba;
    uint32_t blks_left, fifo_pos, fifo_len;
    uint8_t fifo[512];
    uint8_t cmd6[64];
    int is_cmd6;
    int count_ok;
    uint32_t hz;
};

static uint32_t get(sim_sd *s, unsigned off, unsigned w)
{
    uint32_t v = 0;

    for (unsigned i = 0; i < w; i++)
        v |= (uint32_t)s->reg[off + i] << (8 * i);
    return v;
}

static void put(sim_sd *s, unsigned off, unsigned w, uint32_t v)
{
    for (unsigned i = 0; i < w; i++)
        s->reg[off + i] = (uint8_t)(v >> (8 * i));
}

#define HC2 0x3e
#define INTST 0x30

static void set_int(sim_sd *s, uint32_t bits)
{
    put(s, INTST, 4, get(s, INTST, 4) | bits);
}

static void err_timeout(sim_sd *s)
{
    set_int(s, 0x10000u | 0x8000u);
}

static void resp48(sim_sd *s, uint32_t r)
{
    put(s, 0x10, 4, r);
}

// SDHCI stores a 136-bit response with its CRC byte removed: the register file
// holds response bits 127:8 in register bits 119:0.  `r` is the 128-bit value
// as the mmc core sees it: r[0] = bits 127:96 ... r[3] = bits 31:0 (whose low
// byte is the CRC position, dropped by hardware).
static void resp136(sim_sd *s, const uint32_t r[4])
{
    uint8_t full[16];

    for (int i = 0; i < 4; i++)
        for (int b = 0; b < 4; b++)
            full[(3 - i) * 4 + b] = (uint8_t)(r[i] >> (8 * b));
    // full[] is little-endian 128-bit; drop the lowest byte.
    for (int i = 0; i < 15; i++)
        s->reg[0x10 + i] = full[i + 1];
    s->reg[0x1f] = 0;
}

static uint32_t card_status(sim_sd *s)
{
    int ready = !(s->state == ST_PRG && ht_now() < s->prg_until);

    if (s->state == ST_PRG && ready)
        s->state = ST_TRAN;
    return ((uint32_t)s->state << 9) | (ready ? (1u << 8) : 0) |
           (s->app_cmd ? (1u << 5) : 0);
}

static void make_csd(sim_sd *s, uint32_t csd[4])
{
    memset(csd, 0, 16);
    if (s->sdhc) {
        uint64_t c_size = s->blocks / 1024 - 1;

        csd[0] = 1u << 30;
        csd[1] = (uint32_t)((c_size >> 16) & 0x3f) | (9u << 16);
        csd[2] = (uint32_t)((c_size & 0xffff) << 16);
    } else {
        // v1: capacity = (C_SIZE+1) << (C_SIZE_MULT+2) blocks of 2^READ_BL_LEN
        uint32_t mult = 7, bl_len = 9;
        uint64_t n = s->blocks >> (mult + 2);        // (C_SIZE+1)
        uint32_t c_size = (uint32_t)(n - 1);

        csd[0] = 0;
        csd[1] = ((c_size >> 2) & 0x3ff) | (bl_len << 16);
        csd[2] = ((c_size & 3) << 30) | (mult << 15);
    }
}

static void start_data(sim_sd *s, int dir, uint64_t lba, uint32_t blks)
{
    s->dir = dir;
    s->lba = lba;
    s->blks_left = blks;
    s->fifo_pos = 0;
    s->fifo_len = 512;
    s->is_cmd6 = 0;
}

static void load_read_block(sim_sd *s)
{
    if (s->is_cmd6) {
        memcpy(s->fifo, s->cmd6, 64);
        s->fifo_len = 64;
    } else {
        memcpy(s->fifo, s->media + s->lba * 512, 512);
        s->fifo_len = 512;
    }
    s->fifo_pos = 0;
    set_int(s, 0x20);                       // BUF_READ_READY
}

static void run_cmd(sim_sd *s, unsigned idx, uint32_t arg, uint32_t flags)
{
    if (getenv("SIMTRACE")) printf("  [sd] cmd%u arg=%x app=%d pwr=%x clk=%x\n", idx, arg, s->app_cmd, s->reg[0x29], get(s,0x2c,2));
    uint32_t hc2 = get(s, HC2, 2);
    int host_1v8 = !!(hc2 & 0x8);
    int was_app = s->app_cmd;

    s->app_cmd = 0;
    if (s->fail_cmd == (int)(was_app ? 100 + idx : idx)) {
        err_timeout(s);
        return;
    }
    // A card latched at 1.8 V does not answer a host still at 3.3 V.
    if (s->card_1v8 && !host_1v8) {
        err_timeout(s);
        return;
    }
    if (!(s->reg[0x29] & 1)) {              // bus power off
        err_timeout(s);
        return;
    }

    if (was_app) {
        switch (idx) {
        case 41:
            if (++s->acmd41_polls < 3) {
                resp48(s, 0x00ff8000u);
            } else {
                s->state = ST_READY;
                resp48(s, 0x80000000u | (s->sdhc ? 0x40000000u : 0) |
                          0x00ff8000u);
            }
            set_int(s, 1);
            return;
        case 6:
            s->bus4 = (arg & 3) == 2;
            resp48(s, card_status(s));
            set_int(s, 1);
            return;
        default:
            err_timeout(s);
            return;
        }
    }

    switch (idx) {
    case 0:
        s->state = ST_IDLE;
        s->acmd41_polls = 0;
        s->hs_active = 0;
        s->rca_set = 0;
        set_int(s, 1);
        return;
    case 8:
        if (!s->sdhc) {                     // v1 card: no CMD8
            err_timeout(s);
            return;
        }
        resp48(s, arg & 0xfff);
        set_int(s, 1);
        return;
    case 55:
        s->app_cmd = 1;
        resp48(s, card_status(s));
        set_int(s, 1);
        return;
    case 2: {
        uint32_t cid[4] = { 0x1d534453u, 0x41424344u, 0x00000001u, 0x12345600u };

        s->state = ST_IDENT;
        resp136(s, cid);
        set_int(s, 1);
        return;
    }
    case 3:
        s->state = ST_STBY;
        s->rca_set = 1;
        resp48(s, 0x12340000u | (s->state << 9));
        set_int(s, 1);
        return;
    case 9: {
        uint32_t csd[4];

        if ((arg >> 16) != 0x1234) {
            err_timeout(s);
            return;
        }
        make_csd(s, csd);
        resp136(s, csd);
        set_int(s, 1);
        return;
    }
    case 7:
        if ((arg >> 16) != 0x1234) {
            err_timeout(s);
            return;
        }
        s->state = ST_TRAN;
        s->busy_until = ht_now() + 100;
        resp48(s, card_status(s));
        set_int(s, 1);
        return;
    case 13:
        if ((arg >> 16) != 0x1234) {
            err_timeout(s);
            return;
        }
        resp48(s, card_status(s));
        set_int(s, 1);
        return;
    case 16:
        resp48(s, card_status(s));
        set_int(s, 1);
        return;
    case 12:
        s->stop_cmds++;
        s->dir = 0;
        s->state = ST_TRAN;
        s->busy_until = ht_now() + 50;
        resp48(s, card_status(s));
        set_int(s, 1);
        return;
    case 6: {
        int hs_req = (arg & 0xf) == 1;

        if (s->state != ST_TRAN) {
            err_timeout(s);
            return;
        }
        memset(s->cmd6, 0, 64);
        if (s->supports_hs)
            s->cmd6[13] = 0x02;
        if (arg & 0x80000000u) {
            if (hs_req && s->supports_hs) {
                s->cmd6[16] = 0x01;
                s->hs_active = 1;
            } else {
                s->cmd6[16] = 0x0f;
            }
        }
        resp48(s, card_status(s));
        set_int(s, 1);
        start_data(s, 1, 0, 1);
        s->is_cmd6 = 1;
        load_read_block(s);
        return;
    }
    case 17:
    case 18: {
        uint64_t lba = s->sdhc ? arg : arg / 512;

        if (s->state != ST_TRAN || lba >= s->blocks) {
            set_int(s, 0x8000u | 0x100000u);
            return;
        }
        resp48(s, card_status(s));
        set_int(s, 1);
        start_data(s, 1, lba, idx == 18 ? get(s, 0x06, 2) : 1);
        load_read_block(s);
        return;
    }
    case 24:
    case 25: {
        uint64_t lba = s->sdhc ? arg : arg / 512;

        if (s->state != ST_TRAN || lba >= s->blocks) {
            set_int(s, 0x8000u | 0x100000u);
            return;
        }
        resp48(s, card_status(s));
        set_int(s, 1);
        start_data(s, 2, lba, idx == 25 ? get(s, 0x06, 2) : 1);
        set_int(s, 0x10);                   // BUF_WRITE_READY
        return;
    }
    default:
        err_timeout(s);
        return;
    }
}

static uint32_t present_state(sim_sd *s)
{
    uint32_t v = 0;

    if (s->dir || ht_now() < s->busy_until ||
        (s->state == ST_PRG && ht_now() < s->prg_until))
        v |= 2;                             // DATA_INHIBIT
    if (s->natural_cd || (s->cfg_ctrl & 0x80000000u))
        v |= 0x10000u | 0x20000u | 0x40000u;
    return v;
}

static uint32_t fifo_pop(sim_sd *s)
{
    uint32_t w = 0;

    if (s->dir != 1) {
        printf("  FAIL: BUFFER read with no read transfer active\n");
        ht_failures++;
        return 0;
    }
    for (int i = 0; i < 4; i++)
        w |= (uint32_t)s->fifo[s->fifo_pos + i] << (8 * i);
    s->fifo_pos += 4;
    if (s->fifo_pos >= s->fifo_len) {
        s->blks_left--;
        if (s->blks_left == 0) {
            s->dir = 0;
            set_int(s, 0x2);                // XFER_COMPLETE
            if (!s->is_cmd6)
                s->state = ST_TRAN;
        } else {
            s->lba++;
            load_read_block(s);
        }
    }
    return w;
}

static void fifo_push(sim_sd *s, uint32_t w)
{
    if (s->dir != 2) {
        printf("  FAIL: BUFFER write with no write transfer active\n");
        ht_failures++;
        return;
    }
    for (int i = 0; i < 4; i++)
        s->fifo[s->fifo_pos + i] = (uint8_t)(w >> (8 * i));
    s->fifo_pos += 4;
    if (s->fifo_pos >= 512) {
        memcpy(s->media + s->lba * 512, s->fifo, 512);
        s->fifo_pos = 0;
        s->blks_left--;
        if (s->blks_left == 0) {
            s->dir = 0;
            set_int(s, 0x2);
            s->state = ST_PRG;
            s->prg_until = ht_now() + 400;
        } else {
            s->lba++;
            set_int(s, 0x10);
        }
    }
}

static uint32_t host_rd(void *self, uint64_t off, unsigned w)
{
    sim_sd *s = self;

    if (s->strict32 && (w != 4 || (off & 3))) {
        printf("  FAIL: %u-byte read at %#x of a 32-bit-only host\n", w, (unsigned)off);
        ht_failures++;
    }
    if (off == 0x20 && w == 4)
        return fifo_pop(s);
    if (off == 0x24) {
        put(s, 0x24, 4, present_state(s));
    }
    if (off + w > 0x100)
        return 0;
    return get(s, (unsigned)off, w);
}

static void soft_reset(sim_sd *s, uint8_t mask)
{
    if (mask & 1) {
        uint32_t caps0 = get(s, 0x40, 4), caps1 = get(s, 0x44, 4);

        memset(s->reg, 0, sizeof(s->reg));
        put(s, 0x40, 4, caps0);
        put(s, 0x44, 4, caps1);
        put(s, 0xfe, 2, 0x0003);
        s->dir = 0;
        s->hz = 0;
    }
    if (mask & 6) {
        s->dir = 0;
        set_int(s, 0);
    }
}

static void host_wr_narrow(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_sd *s = self;

    if (off == 0x20 && w == 4) {
        fifo_push(s, v);
        return;
    }
    if (off == 0x2f && w == 1) {            // SOFTWARE_RESET: self-clearing
        soft_reset(s, (uint8_t)v);
        s->reg[0x2f] = 0;
        return;
    }
    if (off >= INTST && off < INTST + 4) {  // INT_STATUS: write-1-to-clear
        for (unsigned i = 0; i < w; i++)
            s->reg[off + i] &= (uint8_t)~(v >> (8 * i));
        if (!(get(s, INTST, 4) & 0x00ff0000u))
            s->reg[INTST + 1] &= 0x7f;      // summary bit follows the errors
        return;
    }
    if (off == 0x2c && w == 2) {            // CLOCK_CONTROL
        uint32_t n = ((v >> 8) & 0xff) | (((v >> 6) & 3) << 8);

        if (v & 1)
            v |= 2;                         // internal clock stable
        else
            v &= ~2u;
        put(s, 0x2c, 2, v);
        s->hz = (v & 4) ? (n ? BASE_CLK / (2 * n) : BASE_CLK) : 0;
        return;
    }
    if (off + w <= 0x100)
        put(s, (unsigned)off, w, v);

    if (off == 0x0e && w == 2) {            // COMMAND: go
        uint32_t flags = v & 0xff;
        unsigned idx = (v >> 8) & 0x3f;

        if (get(s, 0x24, 4) & 1) {
            printf("  FAIL: command issued while CMD inhibit\n");
            ht_failures++;
        }
        if (!(s->reg[0x2c] & 4)) {
            printf("  FAIL: command issued with SD clock off\n");
            ht_failures++;
        }
        if (s->hz > 25000000 && s->hs_active && !(s->reg[0x28] & 4)) {
            printf("  FAIL: >25 MHz without HISPD set\n");
            ht_failures++;
        }
        if (s->hz > 25000000 && !s->hs_active) {
            printf("  FAIL: >25 MHz but card not in High Speed\n");
            ht_failures++;
        }
        run_cmd(s, idx, get(s, 0x08, 4), flags);
        if (get(s, INTST, 4) & 0x00ff0000u)
            s->reg[INTST + 1] |= 0x80;      // ERR_INT summary
    }
}

static void host_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_sd *s = self;

    if (!s->strict32) {
        host_wr_narrow(self, off, w, v);
        return;
    }
    if (w != 4 || (off & 3)) {
        printf("  FAIL: %u-byte write at %#x of a 32-bit-only host\n", w, (unsigned)off);
        ht_failures++;
    }
    if (off == 0x04 || off == 0x0c) {       // the second half of 0x0c issues
        host_wr_narrow(self, off, 2, v & 0xffff);
        host_wr_narrow(self, off + 2, 2, v >> 16);
    } else if (off == 0x2c) {
        host_wr_narrow(self, 0x2c, 2, v & 0xffff);
        host_wr_narrow(self, 0x2e, 1, (v >> 16) & 0xff);
        if (v >> 24)
            host_wr_narrow(self, 0x2f, 1, v >> 24);
    } else {
        host_wr_narrow(self, off, w, v);
    }
}

static uint32_t cfg_rd(void *self, uint64_t off, unsigned w)
{
    sim_sd *s = self;

    (void)w;
    if (off == 0x00) return s->cfg_ctrl;
    if (off == 0x44) return s->cfg_pinsel;
    return 0;
}

static void cfg_wr(void *self, uint64_t off, unsigned w, uint32_t v)
{
    sim_sd *s = self;

    (void)w;
    if (off == 0x00) s->cfg_ctrl = v;
    if (off == 0x44) s->cfg_pinsel = v;
}

sim_sd *sim_sd_new(uint64_t host_base, uint64_t cfg_base, uint64_t blocks,
                   int sdhc, int supports_hs)
{
    sim_sd *s = calloc(1, sizeof(*s));

    s->fail_cmd = -1;
    s->blocks = blocks;
    s->media = calloc(blocks, 512);
    s->sdhc = sdhc;
    s->supports_hs = supports_hs;
    s->host = (mmio_dev){ host_base, 0x100, host_rd, host_wr, s };
    ht_register(&s->host);
    if (cfg_base) {
        s->cfg = (mmio_dev){ cfg_base, 0x200, cfg_rd, cfg_wr, s };
        ht_register(&s->cfg);
    }
    // Caps: base clock 200 MHz in [15:8]; 3.3 V supported (bit 24).
    put(s, 0x40, 4, (200u << 8) | (1u << 24) | (1u << 21));
    put(s, 0xfe, 2, 0x0003);
    return s;
}

void sim_sd_set_strict32(sim_sd *s) { s->strict32 = 1; s->natural_cd = 1; }
void sim_sd_set_fail_cmd(sim_sd *s, int cmd) { s->fail_cmd = cmd; }
uint8_t *sim_sd_media(sim_sd *s) { return s->media; }
int sim_sd_highspeed(sim_sd *s) { return s->hs_active && (s->reg[0x28] & 4); }
int sim_sd_bus_width(sim_sd *s) { return s->bus4 && (s->reg[0x28] & 2) ? 4 : 1; }
uint32_t sim_sd_clock_hz(sim_sd *s) { return s->hz; }
uint32_t sim_sd_cfg_pin_sel(sim_sd *s) { return s->cfg_pinsel; }
int sim_sd_forced_present(sim_sd *s) { return !!(s->cfg_ctrl & 0x80000000u); }
int sim_sd_stop_cmds(sim_sd *s) { return s->stop_cmds; }
void sim_sd_set_1v8(sim_sd *s, int on)
{
    // Model a firmware that switched the card to UHS signalling: the card is
    // latched at 1.8 V, and the host registers say so.
    s->card_1v8 = on;
    if (on) {
        s->reg[0x29] = 0x0b;
        put(s, HC2, 2, 0x0008);
    }
}
