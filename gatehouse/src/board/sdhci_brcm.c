// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/sdhci_brcm.c - see sdhci_brcm.h.
#include "sdhci_brcm.h"
#include "rpi_hw.h"

// ---- Standard SDHCI registers (SD Host Controller Simplified Spec) ---------
#define SDHCI_ARGUMENT          0x08
#define SDHCI_BLOCK_SIZE        0x04
#define SDHCI_BLOCK_COUNT       0x06
#define SDHCI_TRANSFER_MODE     0x0c
#define SDHCI_COMMAND           0x0e
#define SDHCI_RESPONSE          0x10
#define SDHCI_BUFFER            0x20
#define SDHCI_PRESENT_STATE     0x24
#define SDHCI_HOST_CONTROL      0x28
#define SDHCI_POWER_CONTROL     0x29
#define SDHCI_CLOCK_CONTROL     0x2c
#define SDHCI_TIMEOUT_CONTROL   0x2e
#define SDHCI_SOFTWARE_RESET    0x2f
#define SDHCI_INT_STATUS        0x30
#define SDHCI_INT_ENABLE        0x34
#define SDHCI_SIGNAL_ENABLE     0x38
#define SDHCI_HOST_CONTROL2     0x3e
#define SDHCI_CAPABILITIES      0x40
#define SDHCI_HOST_VERSION      0xfe

#define ST_CMD_INHIBIT          (1u << 0)
#define ST_DATA_INHIBIT         (1u << 1)
#define ST_CARD_PRESENT         (1u << 16)

#define HC_4BIT                 0x02
#define HC_HISPD                0x04

#define PWR_ON                  0x01
#define PWR_3V3                 0x0e
#define PWR_1V8                 0x0a

#define HC2_1V8_EN              0x0008
#define HC2_UHS_MASK            0x0007
#define HC2_UHS_SDR25           0x0001

#define CLK_INT_EN              0x0001
#define CLK_INT_STABLE          0x0002
#define CLK_SD_EN               0x0004

#define RST_ALL                 0x01
#define RST_CMD                 0x02
#define RST_DAT                 0x04

#define INT_CMD_DONE            0x00000001u
#define INT_XFER_DONE           0x00000002u
#define INT_BUF_WR_READY        0x00000010u
#define INT_BUF_RD_READY        0x00000020u
#define INT_ERROR               0x00008000u
#define INT_CMD_ERR_MASK        0x000f0000u   // timeout, crc, end bit, index
#define INT_DATA_ERR_MASK       0x01f00000u   // data to-/crc/end, limit, acmd12
#define INT_ENABLE_ALL          0x03ff0033u

#define TM_BLK_CNT_EN           0x0002
#define TM_AUTO_CMD12           0x0004
#define TM_READ                 0x0010
#define TM_MULTI                0x0020

#define CMD_RESP_NONE           0x00
#define CMD_RESP_136            0x01
#define CMD_RESP_48             0x02
#define CMD_RESP_48B            0x03
#define CMD_CRC                 0x08
#define CMD_IDX                 0x10
#define CMD_DATA                0x20

#define R1   (CMD_RESP_48  | CMD_CRC | CMD_IDX)
#define R1B  (CMD_RESP_48B | CMD_CRC | CMD_IDX)
#define R2   (CMD_RESP_136 | CMD_CRC)
#define R3   (CMD_RESP_48)
#define R6   R1
#define R7   R1

// ---- brcmstb SDIO_CFG wrapper (sdhci-brcmstb.c) ----------------------------
#define SDIO_CFG_CTRL                   0x00
#define  SDIO_CFG_CTRL_SDCD_N_TEST_EN   (1u << 31)
#define  SDIO_CFG_CTRL_SDCD_N_TEST_LEV  (1u << 30)
#define SDIO_CFG_SD_PIN_SEL             0x44
#define  SDIO_CFG_SD_PIN_SEL_MASK       0x3u
#define  SDIO_CFG_SD_PIN_SEL_SD         (1u << 1)

#define SD_BLOCK 512u
#define MAX_CHUNK 64u               // blocks per CMD17/18/24/25

const sdhci_brcm_cfg sdhci_cfg_bcm2712_sdio1 = {
    .name = "bcm2712-sdio1",
    .host = 0x1000fff000ull,
    .cfg = 0x1000fff400ull,
    .base_clk_hz = 200000000u,
    .flags = 0,
};

// BCM2711 EMMC2 (the Pi 4 microSD slot).  Unverified on hardware.  VERIFY the
// base clock: the firmware sets it, and a faster one than this overclocks the
// card.
const sdhci_brcm_cfg sdhci_cfg_bcm2711_emmc2 = {
    .name = "bcm2711-emmc2",
    .host = 0xfe340000ull,
    .cfg = 0,
    .base_clk_hz = 100000000u,
    .flags = SDHCI_BRCM_F_32BIT_ONLY,
};

// ---- register helpers ------------------------------------------------------
#define H(s) ((s)->cfg.host)
#define NARROW_OK(s) (!((s)->cfg.flags & SDHCI_BRCM_F_32BIT_ONLY))

static u32 r32(sdhci_brcm *s, u32 o) { return rpi_rd32(H(s) + o); }

static void w32(sdhci_brcm *s, u32 o, u32 v)
{
    rpi_wr32(H(s) + o, v);
    // The iproc core can drop back-to-back writes that are closer than a few
    // SD clocks.  It only matters at identification speed.
    if (!NARROW_OK(s) && o != SDHCI_BUFFER && s->clock_hz <= 400000u)
        rpi_udelay(s->clock_hz ? 4000000u / s->clock_hz + 1u : 10u);
}

// The 32-bit word holding offset `o`, as software last wrote it.
static u32 word_of(sdhci_brcm *s, u32 o)
{
    if ((o & ~3u) == SDHCI_BLOCK_SIZE && s->blk_held)
        return s->shadow_blk;
    if ((o & ~3u) == SDHCI_TRANSFER_MODE && s->cmd_held)
        return s->shadow_cmd;
    return r32(s, o & ~3u);
}

static u16 r16(sdhci_brcm *s, u32 o)
{
    if (NARROW_OK(s))
        return rpi_rd16(H(s) + o);
    return (u16)(word_of(s, o) >> ((o & 2u) * 8u));
}

static u8 r8(sdhci_brcm *s, u32 o)
{
    if (NARROW_OK(s))
        return rpi_rd8(H(s) + o);
    return (u8)(r32(s, o & ~3u) >> ((o & 3u) * 8u));
}

static void w16(sdhci_brcm *s, u32 o, u16 v)
{
    u32 shift = (o & 2u) * 8u, word;

    if (NARROW_OK(s)) {
        rpi_wr16(H(s) + o, v);
        return;
    }
    word = (word_of(s, o) & ~(0xffffu << shift)) | ((u32)v << shift);
    if (o == SDHCI_BLOCK_SIZE || o == SDHCI_BLOCK_COUNT) {
        s->shadow_blk = word;
        s->blk_held = 1;
    } else if (o == SDHCI_TRANSFER_MODE) {
        s->shadow_cmd = word;
        s->cmd_held = 1;
    } else {
        if (o == SDHCI_COMMAND) {
            // Writing this word issues the command, so the block registers go
            // first and the transfer mode goes with it.
            if (s->blk_held)
                w32(s, SDHCI_BLOCK_SIZE, s->shadow_blk);
            s->blk_held = s->cmd_held = 0;
        }
        w32(s, o & ~3u, word);
    }
}

static void w8(sdhci_brcm *s, u32 o, u8 v)
{
    u32 shift = (o & 3u) * 8u;

    if (NARROW_OK(s)) {
        rpi_wr8(H(s) + o, v);
        return;
    }
    w32(s, o & ~3u, (r32(s, o & ~3u) & ~(0xffu << shift)) | ((u32)v << shift));
}

static int fail(sdhci_brcm *s, int code)
{
    s->last_err = code;
    return code;
}

static int reset_lines(sdhci_brcm *s, u8 mask)
{
    w8(s, SDHCI_SOFTWARE_RESET, mask);
    return RPI_WAIT((r8(s, SDHCI_SOFTWARE_RESET) & mask) == 0, 100000, 10);
}

// ---- clock -----------------------------------------------------------------
// SDHCI 3.0 divided clock: freq = base / (2 * N), N = 0 meaning base itself.
// Same search Linux's sdhci_calc_clk() does: smallest even divisor that does
// not overshoot the request.
static int set_clock(sdhci_brcm *s, u32 hz)
{
    u32 div, n;
    u16 clk;

    w16(s, SDHCI_CLOCK_CONTROL, 0);
    s->clock_hz = 0;
    if (hz == 0)
        return 0;

    if (s->cfg.cfg) {
        // BCM2712 selects the pad timing by speed class on every clock
        // change; SD speeds always use the SD setting.
        u32 v = rpi_rd32(s->cfg.cfg + SDIO_CFG_SD_PIN_SEL);

        v &= ~SDIO_CFG_SD_PIN_SEL_MASK;
        v |= SDIO_CFG_SD_PIN_SEL_SD;
        rpi_wr32(s->cfg.cfg + SDIO_CFG_SD_PIN_SEL, v);
    }

    if (s->cfg.base_clk_hz <= hz) {
        n = 0;
        s->clock_hz = s->cfg.base_clk_hz;
    } else {
        for (div = 2; div < 2046; div += 2)
            if (s->cfg.base_clk_hz / div <= hz)
                break;
        n = div >> 1;
        s->clock_hz = s->cfg.base_clk_hz / div;
    }
    clk = (u16)(((n & 0xffu) << 8) | (((n >> 8) & 0x3u) << 6)) | CLK_INT_EN;
    w16(s, SDHCI_CLOCK_CONTROL, clk);
    if (RPI_WAIT(r16(s, SDHCI_CLOCK_CONTROL) & CLK_INT_STABLE, 20000, 10) != 0)
        return fail(s, SDHCI_E_TIMEOUT);
    w16(s, SDHCI_CLOCK_CONTROL, clk | CLK_SD_EN);
    return 0;
}

// ---- command engine --------------------------------------------------------
static int wait_idle(sdhci_brcm *s, u32 mask, u32 timeout_us)
{
    return RPI_WAIT((r32(s, SDHCI_PRESENT_STATE) & mask) == 0, timeout_us, 20);
}

static void recover(sdhci_brcm *s)
{
    reset_lines(s, RST_CMD);
    reset_lines(s, RST_DAT);
    w32(s, SDHCI_INT_STATUS, 0xffffffffu);
}

// Issue one command and wait for its response.  `xfer` is TRANSFER_MODE (0 for
// commands without data).  resp[] is Linux/mmc-core ordered: resp[0] is
// response bits 127:96 for R2, the 32-bit status/OCR/RCA word otherwise.
static int send_cmd(sdhci_brcm *s, u32 idx, u32 arg, u32 flags, u16 xfer,
                    u32 *resp)
{
    u32 st;
    u32 need = ST_CMD_INHIBIT;
    int rc;

    if ((flags & 0x3) == CMD_RESP_48B || (flags & CMD_DATA))
        need |= ST_DATA_INHIBIT;
    // CMD12 (stop) is allowed while the data lines are busy.
    if (idx == 12)
        need &= ~ST_DATA_INHIBIT;
    if (wait_idle(s, need, 1000000) != 0) {
        recover(s);
        return fail(s, SDHCI_E_TIMEOUT);
    }

    w32(s, SDHCI_INT_STATUS, 0xffffffffu);
    w32(s, SDHCI_ARGUMENT, arg);
    w16(s, SDHCI_TRANSFER_MODE, xfer);
    w16(s, SDHCI_COMMAND, (u16)((idx << 8) | flags));

    rc = RPI_WAIT(((st = r32(s, SDHCI_INT_STATUS)) &
                   (INT_CMD_DONE | INT_ERROR)) != 0, 200000, 10);
    if (rc != 0) {
        recover(s);
        return fail(s, SDHCI_E_TIMEOUT);
    }
    if (st & (INT_ERROR | INT_CMD_ERR_MASK)) {
        recover(s);
        // A command timeout is how an absent/unresponsive card looks.
        return fail(s, (st & 0x10000u) ? SDHCI_E_TIMEOUT : SDHCI_E_CMD);
    }
    w32(s, SDHCI_INT_STATUS, INT_CMD_DONE);

    if (resp) {
        if ((flags & 0x3) == CMD_RESP_136) {
            for (u32 i = 0; i < 4; i++) {
                u32 off = SDHCI_RESPONSE + (3 - i) * 4;

                resp[i] = r32(s, off) << 8;
                if (i != 3)
                    resp[i] |= r8(s, off - 1);
            }
        } else {
            resp[0] = r32(s, SDHCI_RESPONSE);
        }
    }

    // R1b: the card holds DAT0 low while it is busy.
    if ((flags & 0x3) == CMD_RESP_48B && !(flags & CMD_DATA)) {
        if (wait_idle(s, ST_DATA_INHIBIT, 3000000) != 0) {
            recover(s);
            return fail(s, SDHCI_E_TIMEOUT);
        }
    }
    return 0;
}

static int app_cmd(sdhci_brcm *s, u32 idx, u32 arg, u32 flags, u32 *resp)
{
    u32 r;
    int rc = send_cmd(s, 55, s->rca, R1, 0, &r);

    if (rc != 0)
        return rc;
    return send_cmd(s, idx, arg, flags, 0, resp);
}

// ---- PIO data --------------------------------------------------------------
static void fifo_in(sdhci_brcm *s, u8 *dst, u32 bytes)
{
    for (u32 i = 0; i < bytes; i += 4) {
        u32 w = r32(s, SDHCI_BUFFER);

        dst[i + 0] = (u8)w;
        dst[i + 1] = (u8)(w >> 8);
        dst[i + 2] = (u8)(w >> 16);
        dst[i + 3] = (u8)(w >> 24);
    }
}

static void fifo_out(sdhci_brcm *s, const u8 *src, u32 bytes)
{
    for (u32 i = 0; i < bytes; i += 4) {
        u32 w = (u32)src[i] | ((u32)src[i + 1] << 8) |
                ((u32)src[i + 2] << 16) | ((u32)src[i + 3] << 24);

        w32(s, SDHCI_BUFFER, w);
    }
}

static int wait_data_int(sdhci_brcm *s, u32 want, u32 timeout_us)
{
    u32 st = 0;

    if (RPI_WAIT(((st = r32(s, SDHCI_INT_STATUS)) & (want | INT_ERROR)) != 0,
                 timeout_us, 5) != 0) {
        recover(s);
        return fail(s, SDHCI_E_TIMEOUT);
    }
    if (st & (INT_ERROR | INT_DATA_ERR_MASK)) {
        recover(s);
        return fail(s, SDHCI_E_DATA);
    }
    return 0;
}

// Read or write `blocks` blocks of `bsize` bytes after command `idx`.
static int data_cmd(sdhci_brcm *s, u32 idx, u32 arg, u32 flags, int write,
                    u8 *rbuf, const u8 *wbuf, u32 bsize, u32 blocks)
{
    u16 tm = TM_BLK_CNT_EN;
    u32 want = write ? INT_BUF_WR_READY : INT_BUF_RD_READY;
    u32 resp;
    int rc;

    if (!write)
        tm |= TM_READ;
    if (blocks > 1)
        tm |= TM_MULTI | TM_AUTO_CMD12;

    w8(s, SDHCI_TIMEOUT_CONTROL, 0x0e);         // longest data timeout
    w16(s, SDHCI_BLOCK_SIZE, (u16)((7u << 12) | bsize));
    w16(s, SDHCI_BLOCK_COUNT, (u16)blocks);
    rc = send_cmd(s, idx, arg, flags | CMD_DATA, tm, &resp);
    if (rc != 0)
        return rc;

    for (u32 b = 0; b < blocks; b++) {
        rc = wait_data_int(s, want, write ? 3000000 : 1000000);
        if (rc != 0)
            goto abort;
        w32(s, SDHCI_INT_STATUS, want);
        if (write)
            fifo_out(s, wbuf + (u64)b * bsize, bsize);
        else
            fifo_in(s, rbuf + (u64)b * bsize, bsize);
    }
    rc = wait_data_int(s, INT_XFER_DONE, write ? 3000000 : 1000000);
    if (rc != 0)
        goto abort;
    w32(s, SDHCI_INT_STATUS, INT_XFER_DONE);
    return 0;

abort:
    // Multi-block transfers are ended by Auto-CMD12 only on success.
    if (blocks > 1)
        send_cmd(s, 12, 0, R1B, 0, &resp);
    return rc;
}

// ---- card state ------------------------------------------------------------
// CMD13 until the card is back in Transfer state and ready for data.
static int wait_ready(sdhci_brcm *s, u32 timeout_us)
{
    u64 end = rpi_now_us() + timeout_us;

    for (;;) {
        u32 st;
        int rc = send_cmd(s, 13, s->rca, R1, 0, &st);

        if (rc != 0)
            return rc;
        if ((st & (1u << 8)) && ((st >> 9) & 0xf) == 4)
            return 0;
        if (rpi_now_us() >= end)
            return fail(s, SDHCI_E_TIMEOUT);
        rpi_udelay(100);
    }
}

static u64 csd_blocks(const u32 *csd)
{
    u32 ver = csd[0] >> 30;

    if (ver == 1) {                         // CSD v2: SDHC / SDXC
        u64 c_size = ((u64)(csd[1] & 0x3fu) << 16) | (csd[2] >> 16);

        return (c_size + 1) << 10;
    }
    if (ver == 0) {                         // CSD v1: SDSC
        u32 read_bl_len = (csd[1] >> 16) & 0xf;
        u32 c_size = ((csd[1] & 0x3ffu) << 2) | (csd[2] >> 30);
        u32 mult = (csd[2] >> 15) & 0x7;
        u64 bytes = ((u64)(c_size + 1) << (mult + 2)) << read_bl_len;

        return bytes / SD_BLOCK;
    }
    return 0;
}

// CMD6 "switch function": returns 1 if High Speed was selected.
static int try_high_speed(sdhci_brcm *s)
{
    u8 st[64];
    u32 resp;

    // Check mode (bit 31 clear): is function 1 of group 1 supported?
    if (data_cmd(s, 6, 0x00fffff1u, R1, 0, st, 0, 64, 1) != 0)
        return 0;
    if (!(st[13] & 0x02))
        return 0;
    // Switch mode (bit 31 set).
    if (data_cmd(s, 6, 0x80fffff1u, R1, 0, st, 0, 64, 1) != 0)
        return 0;
    if ((st[16] & 0xf) != 1)
        return 0;
    (void)resp;
    return 1;
}

static void force_card_present(sdhci_brcm *s)
{
    u32 v;

    if (!s->cfg.cfg || (s->cfg.flags & SDHCI_BRCM_F_NO_CARDFORCE))
        return;
    // Same override sdhci-brcmstb applies for a fixed slot: test level 0 means
    // "card inserted" (the pin is active low).
    v = rpi_rd32(s->cfg.cfg + SDIO_CFG_CTRL);
    v &= ~SDIO_CFG_CTRL_SDCD_N_TEST_LEV;
    v |= SDIO_CFG_CTRL_SDCD_N_TEST_EN;
    rpi_wr32(s->cfg.cfg + SDIO_CFG_CTRL, v);
}

int sdhci_brcm_init(sdhci_brcm *s, const sdhci_brcm_cfg *cfg)
{
    u32 resp[4];
    u32 ocr_arg;
    int v2 = 0;
    int rc;
    u16 hc2_before;
    u8 pwr_before;

    if (!s || !cfg || !cfg->host)
        return SDHCI_E_ARG;
    s->cfg = *cfg;
    s->rca = 0;
    s->ocr = 0;
    s->num_blocks = 0;
    s->clock_hz = 0;
    s->ccs = s->bus4 = s->sig_1v8 = s->hispeed = 0;
    s->last_err = 0;
    s->blk_held = s->cmd_held = 0;

    // Did firmware leave the card in 1.8 V signalling?  A card only leaves
    // that state on a power cycle, which we must not perform.
    hc2_before = r16(s, SDHCI_HOST_CONTROL2);
    pwr_before = r8(s, SDHCI_POWER_CONTROL);
    s->sig_1v8 = ((hc2_before & HC2_1V8_EN) && (pwr_before & PWR_ON)) ? 1 : 0;

    if (reset_lines(s, RST_ALL) != 0)
        return fail(s, SDHCI_E_TIMEOUT);

    if (!(r32(s, SDHCI_PRESENT_STATE) & ST_CARD_PRESENT))
        force_card_present(s);

    w32(s, SDHCI_INT_ENABLE, INT_ENABLE_ALL);
    w32(s, SDHCI_SIGNAL_ENABLE, 0);             // polled: no interrupts
    w32(s, SDHCI_INT_STATUS, 0xffffffffu);

    if (s->sig_1v8) {
        w8(s, SDHCI_POWER_CONTROL, PWR_1V8 | PWR_ON);
        w16(s, SDHCI_HOST_CONTROL2, HC2_1V8_EN);
    } else {
        w8(s, SDHCI_POWER_CONTROL, PWR_3V3 | PWR_ON);
    }
    rpi_udelay(10000);

    rc = set_clock(s, 400000);
    if (rc != 0)
        return rc;
    rpi_udelay(5000);                           // >= 74 clocks at 400 kHz

    // --- identification ---
    rc = send_cmd(s, 0, 0, CMD_RESP_NONE, 0, 0);
    if (rc != 0)
        return fail(s, SDHCI_E_NOCARD);
    rpi_udelay(2000);

    rc = send_cmd(s, 8, 0x1aa, R7, 0, resp);
    if (rc == 0) {
        if ((resp[0] & 0xfff) != 0x1aa)
            return fail(s, SDHCI_E_UNSUPP);
        v2 = 1;
    }
    // No CMD8 answer: a v1.x card (or no card; ACMD41 below decides).

    ocr_arg = 0x00ff8000u | (v2 ? (1u << 30) : 0);
    {
        u64 end = rpi_now_us() + 1000000;

        for (;;) {
            rc = app_cmd(s, 41, ocr_arg, R3, resp);
            if (rc != 0)
                return fail(s, SDHCI_E_NOCARD);
            if (resp[0] & (1u << 31))
                break;
            if (rpi_now_us() >= end)
                return fail(s, SDHCI_E_TIMEOUT);
            rpi_udelay(10000);
        }
    }
    s->ocr = resp[0];
    s->ccs = (s->ocr & (1u << 30)) ? 1 : 0;
    if (!(s->ocr & 0x00ff8000u) && !s->sig_1v8)
        return fail(s, SDHCI_E_UNSUPP);

    rc = send_cmd(s, 2, 0, R2, 0, s->cid);
    if (rc != 0)
        return rc;
    rc = send_cmd(s, 3, 0, R6, 0, resp);
    if (rc != 0)
        return rc;
    s->rca = resp[0] & 0xffff0000u;
    if (s->rca == 0)
        return fail(s, SDHCI_E_UNSUPP);

    rc = send_cmd(s, 9, s->rca, R2, 0, resp);   // CSD
    if (rc != 0)
        return rc;
    s->num_blocks = csd_blocks(resp);
    if (s->num_blocks == 0)
        return fail(s, SDHCI_E_UNSUPP);

    rc = send_cmd(s, 7, s->rca, R1B, 0, resp);
    if (rc != 0)
        return rc;
    if (!s->ccs) {
        rc = send_cmd(s, 16, SD_BLOCK, R1, 0, resp);
        if (rc != 0)
            return rc;
    }

    // --- 4-bit bus ---
    rc = app_cmd(s, 6, 2, R1, resp);
    if (rc != 0)
        return rc;
    w8(s, SDHCI_HOST_CONTROL, (u8)(r8(s, SDHCI_HOST_CONTROL) | HC_4BIT));
    s->bus4 = 1;

    // --- speed ---
    rc = set_clock(s, 25000000);
    if (rc != 0)
        return rc;
    if (!(s->cfg.flags & SDHCI_BRCM_F_NO_HISPEED) && try_high_speed(s)) {
        w8(s, SDHCI_HOST_CONTROL, (u8)(r8(s, SDHCI_HOST_CONTROL) | HC_HISPD));
        if (s->sig_1v8) {
            u16 h = r16(s, SDHCI_HOST_CONTROL2);

            h = (u16)((h & ~HC2_UHS_MASK) | HC2_UHS_SDR25);
            w16(s, SDHCI_HOST_CONTROL2, h);
        }
        rc = set_clock(s, 50000000);
        if (rc != 0)
            return rc;
        s->hispeed = 1;
    }

    rc = wait_ready(s, 1000000);
    if (rc != 0)
        return rc;
    return 0;
}

// ---- trestle_block_ops callbacks -------------------------------------------
int sdhci_brcm_read(void *ctx, u64 lba, void *buf, u32 blocks)
{
    sdhci_brcm *s = (sdhci_brcm *)ctx;
    u8 *p = (u8 *)buf;

    if (!s || !buf || lba >= s->num_blocks ||
        blocks > s->num_blocks - lba)
        return -1;
    while (blocks) {
        u32 n = blocks > MAX_CHUNK ? MAX_CHUNK : blocks;
        u32 arg = s->ccs ? (u32)lba : (u32)(lba * SD_BLOCK);
        int rc = data_cmd(s, n > 1 ? 18 : 17, arg, R1, 0, p, 0, SD_BLOCK, n);

        if (rc != 0)
            return -1;
        p += (u64)n * SD_BLOCK;
        lba += n;
        blocks -= n;
    }
    return 0;
}

int sdhci_brcm_write(void *ctx, u64 lba, const void *buf, u32 blocks)
{
    sdhci_brcm *s = (sdhci_brcm *)ctx;
    const u8 *p = (const u8 *)buf;

    if (!s || !buf || lba >= s->num_blocks ||
        blocks > s->num_blocks - lba)
        return -1;
    while (blocks) {
        u32 n = blocks > MAX_CHUNK ? MAX_CHUNK : blocks;
        u32 arg = s->ccs ? (u32)lba : (u32)(lba * SD_BLOCK);
        int rc = data_cmd(s, n > 1 ? 25 : 24, arg, R1, 1, 0, p, SD_BLOCK, n);

        if (rc != 0)
            return -1;
        // The card programs the data internally after the transfer; do not
        // report the write done (or start another) until it is back in
        // Transfer state.
        if (wait_ready(s, 3000000) != 0)
            return -1;
        p += (u64)n * SD_BLOCK;
        lba += n;
        blocks -= n;
    }
    return 0;
}

int sdhci_brcm_flush(void *ctx)
{
    sdhci_brcm *s = (sdhci_brcm *)ctx;

    // SD has no cache-flush command; every write above already waited for
    // the card to finish programming.  Confirm it is idle.
    return s && wait_ready(s, 3000000) == 0 ? 0 : -1;
}

void sdhci_brcm_fill_ops(sdhci_brcm *s, trestle_block_ops *ops)
{
    ops->num_blocks = s->num_blocks;
    ops->read = sdhci_brcm_read;
    ops->write = sdhci_brcm_write;
    ops->flush = sdhci_brcm_flush;
}
