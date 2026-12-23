// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/rpi_detect.h - which Raspberry Pi is this?
//
// Raspberry Pi's firmware hands the OS a device tree that carries the board's
// revision code (/system/linux,revision) and whose compatible strings name the
// SoC and, for BCM2712 D0, the stepping.  Raspberry Pi's own documentation
// tells software to key off the *type* and *memory* fields of the revision
// code, never off a list of whole codes, so that is what this does.
//
// What the detector reports, and what it deliberately does not:
//   soc       BCM2711 (Pi 4 family) or BCM2712 (Pi 5 family)
//   step      BCM2712 C (C0/C1; the device tree cannot tell them apart) or D0,
//             decided by the "bcm2712d0" compatible strings the firmware
//             selects its device tree with.  It is NOT inferred from RAM size.
//   mem_*     the RAM class from the revision code (2/4/8/16 GB ...); the real
//             RAM map still comes from the firmware memory map at runtime.
#ifndef GH_BOARD_RPI_DETECT_H
#define GH_BOARD_RPI_DETECT_H

#include "trestle.h"
#include "cpu_topology.h"

typedef enum {
    RPI_SOC_UNKNOWN = 0,
    RPI_SOC_BCM2711,
    RPI_SOC_BCM2712,
} rpi_soc;

typedef enum {
    RPI_STEP_UNKNOWN = 0,
    RPI_STEP_C,             // BCM2712 C0 / C1
    RPI_STEP_D0,            // BCM2712 D0
} rpi_stepping;

// Board "type" field of the revision code (bits 4-11), the ones we name.
#define RPI_TYPE_4B   0x11u
#define RPI_TYPE_400  0x13u
#define RPI_TYPE_CM4  0x14u
#define RPI_TYPE_CM4S 0x15u
#define RPI_TYPE_5    0x17u
#define RPI_TYPE_CM5  0x18u
#define RPI_TYPE_CM5L 0x1au

typedef struct {
    rpi_soc      soc;
    rpi_stepping step;
    int          have_revision;   // a new-style revision code was decoded
    u32          revision;
    u32          type;            // revision bits 4..11
    u32          mem_code;        // revision bits 20..22
    u64          mem_bytes;       // 256 MiB << mem_code, 0 if unknown
    int          have_d0_compat;  // saw a "bcm2712d0" compatible string
    // CPUs and clusters found in the firmware FDT's /cpus node.  count == 0
    // when the tree has no usable CPU nodes; Gatehouse then falls back to
    // the ADT template or a config.txt cpus= override.
    gh_cpu_topology cpu_topology;
} rpi_board;

// Decode a new-style revision code.  Returns 0 on success, -1 for an
// old-style code (bit 23 clear) or a processor that is not BCM2711/BCM2712.
int rpi_decode_revision(u32 revision, rpi_board *out);

// Read the firmware device tree: root compatible, /system/linux,revision, and
// any compatible string naming bcm2712d0.  Returns 0 if a SoC was identified.
int rpi_detect_fdt(const void *fdt, u64 max_size, rpi_board *out);

// 1 if HackintARM can host macOS on this board.  Today that is BCM2712 only:
// BCM2711 still needs its own machine map and PCIe/USB backends
// (docs/boards-rpi.md).
int rpi_board_supported(const rpi_board *b);

const char *rpi_soc_name(rpi_soc soc);
const char *rpi_step_name(rpi_stepping step);
const char *rpi_type_name(u32 type);

#endif // GH_BOARD_RPI_DETECT_H
