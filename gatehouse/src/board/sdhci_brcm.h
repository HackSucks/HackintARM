// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/sdhci_brcm.h - SD card as a Trestle block backend.
//
// Drives the Broadcom/Arasan SDHCI controller that carries the microSD slot:
//   Raspberry Pi 5 (BCM2712)  "sdio1" / mmc0   host 0x10_00FFF000
//                                              cfg  0x10_00FFF400
//   Raspberry Pi 4 (BCM2711)  "emmc2"          host 0xFE340000, no cfg block
// Register offsets are the standard SDHCI ones; the cfg block is the
// brcmstb wrapper Linux's sdhci-brcmstb.c programs (pin select, card-detect
// override).  The base clock is the 200 MHz fixed "emmc2-clock" of
// bcm2712.dtsi.
//
// Design:
//   * polled, PIO through the SDHCI buffer-data port.  No DMA means no
//     cache or bounce-buffer questions on the SD path at all, and no
//     interrupts to route.  (An SDMA/ADMA2 path is the obvious next step
//     once the board boots; the cost today is throughput.)
//   * the card's power rails are the platform's: this never touches the
//     SD_PWR_ON / SD_IOVDD_SEL regulators.  If the firmware left the card
//     signalling at 1.8 V (UHS), that is preserved across our reset, because
//     a card stays in 1.8 V signalling until power-cycled.
//   * 4-bit bus, 25 MHz default speed or 50 MHz High Speed if the card
//     supports CMD6 function 1.  No UHS-I/DDR/tuning.
#ifndef GH_BOARD_SDHCI_BRCM_H
#define GH_BOARD_SDHCI_BRCM_H

#include "virtio_blk.h"

#define SDHCI_BRCM_F_NO_HISPEED  (1u << 0)  // stay at 25 MHz
#define SDHCI_BRCM_F_NO_CARDFORCE (1u << 1) // never override card-detect
// The controller takes 32-bit register accesses only (BCM2711 EMMC2; Linux
// sdhci-iproc.c).  Narrow accesses are synthesised from 32-bit ones.
#define SDHCI_BRCM_F_32BIT_ONLY  (1u << 2)

typedef struct {
    const char *name;
    u64 host;           // SDHCI register window
    u64 cfg;            // brcmstb SDIO_CFG window, 0 when the SoC has none
    u32 base_clk_hz;    // controller base clock
    u32 flags;
} sdhci_brcm_cfg;

typedef struct {
    sdhci_brcm_cfg cfg;
    u32 rca;            // relative card address, already shifted << 16
    u32 ocr;
    u32 cid[4];
    u64 num_blocks;     // 512-byte sectors
    u32 clock_hz;       // clock actually running
    u8  ccs;            // 1 = block addressed (SDHC/SDXC)
    u8  bus4;
    u8  sig_1v8;
    u8  hispeed;
    int last_err;       // most recent failure code, for diagnostics
    // SDHCI_BRCM_F_32BIT_ONLY: registers held back until COMMAND is written.
    u32 shadow_blk, shadow_cmd;
    u8  blk_held, cmd_held;
} sdhci_brcm;

// Identify and initialise the card.  Returns 0 and fills `s`, or a negative
// code (see sdhci_brcm.c) if no usable SD card is present.  Init-time only.
int sdhci_brcm_init(sdhci_brcm *s, const sdhci_brcm_cfg *cfg);

// Fill `ops` so trestle_virtio_blk_init(..., ops, s) serves this card.
void sdhci_brcm_fill_ops(sdhci_brcm *s, trestle_block_ops *ops);

// The raw operations, for tests and for callers that bypass virtio-blk.
int sdhci_brcm_read(void *ctx, u64 lba, void *buf, u32 blocks);
int sdhci_brcm_write(void *ctx, u64 lba, const void *buf, u32 blocks);
int sdhci_brcm_flush(void *ctx);

// Controller tables.
extern const sdhci_brcm_cfg sdhci_cfg_bcm2712_sdio1;
extern const sdhci_brcm_cfg sdhci_cfg_bcm2711_emmc2;

// Failure codes.
#define SDHCI_E_TIMEOUT   (-1)
#define SDHCI_E_CMD       (-2)   // command error (CRC, index, end bit)
#define SDHCI_E_DATA      (-3)   // data error
#define SDHCI_E_NOCARD    (-4)   // no response to CMD0/CMD55: no SD card
#define SDHCI_E_UNSUPP    (-5)   // card not usable (voltage, CSD version)
#define SDHCI_E_ARG       (-6)

#endif // GH_BOARD_SDHCI_BRCM_H
