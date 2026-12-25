// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/adt_cpu.h - rewrite the ADT's CPU topology.
#ifndef GH_BOARD_ADT_CPU_H
#define GH_BOARD_ADT_CPU_H

#include "cpu_topology.h"

// Rewrite `/cpus`, the GICv3 redistributor size in `/arm-io/gic` and the
// `cpus=N` token in `/chosen/boot-args` from `topo`.
//
// The tree at `dt`/`size` is read-only and `dst`/`cap` receives the rewritten
// tree; the buffers must not overlap (Gatehouse passes a scratch window and
// copies it back before publishing boot_args->deviceTreeP).  `topo->count`
// must be 1..GH_CPU_MAX.  On a GICv3 machine (`gic_version >= 3`) the
// redistributor region becomes `gic_redist_frame * topo->count`; a GICv2
// machine keeps its fixed banked CPU-interface region.
//
// `timebase_hz` is the counter frequency the CPU actually reports
// (CNTFRQ_EL0).  The machine template's value only matches one CPU model, and
// XNU derives all timeout and clock scaling from the ADT's
// `timebase-frequency`; when non-zero it replaces that property (and the other
// timebase-derived CPU frequencies) on every emitted CPU node.
//
// Returns 0 and writes the new tree length to `*out_size`, or -1 if the input
// tree does not parse, the topology is unusable or the result does not fit.
int gh_adt_rewrite_cpus(const u8 *dt, u64 size, u8 *dst, u64 cap,
    u64 *out_size, const gh_cpu_topology *topo, u64 timebase_hz,
    u32 gic_version, u64 gic_redist_frame);

#endif // GH_BOARD_ADT_CPU_H
