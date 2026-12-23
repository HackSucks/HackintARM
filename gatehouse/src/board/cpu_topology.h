// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/cpu_topology.h - CPUs discovered at boot.
//
// The machine description and the generated ADT are templates.  On a board
// the firmware device tree is the authoritative description of which CPUs
// are actually present and how they are clustered, so Gatehouse reads it at
// boot and rewrites /cpus (and the GIC geometry) from the result.  The same
// small structure is used by the Raspberry Pi detector, the ADT rewriter and
// the Trestle machine bridge, so every consumer agrees on the topology.
#ifndef GH_BOARD_CPU_TOPOLOGY_H
#define GH_BOARD_CPU_TOPOLOGY_H

#include "trestle.h"

// GH_MAX_CPUS in include/gh.h is 16; keep this header independent of gh.h so
// the host board tests can include it directly.  The two limits must agree.
#define GH_CPU_MAX          16

// FDT compatible strings on a CPU node are a NUL-separated list.  ARM CPUs
// normally have one ("arm,cortex-a76"), but preserve the whole list.
#define GH_CPU_COMPAT_MAX   128

typedef struct {
    u32  mpidr;                 // masked MPIDR_EL1 (aff1 << 8 | aff0)
    u32  aff1;                  // MPIDR affinity level 1 (cluster id)
    u32  aff0;                  // MPIDR affinity level 0 (core in cluster)
    u32  clock_hz;              // FDT clock-frequency, 0 if absent
    u32  compatible_len;
    char compatible[GH_CPU_COMPAT_MAX]; // NUL-separated, length known
} gh_cpu_desc;

typedef struct {
    u32  aff1;
    u32  first;                 // linear CPU index of the first member
    u32  count;
} gh_cpu_cluster_desc;

typedef struct gh_cpu_topology {
    u32  count;                 // valid CPU entries (1..GH_CPU_MAX)
    u32  cluster_count;         // valid clusters
    int  explicit_clusters;     // publish die-cluster-id / cluster-core-id
    gh_cpu_desc cpus[GH_CPU_MAX];
    gh_cpu_cluster_desc clusters[GH_CPU_MAX];
} gh_cpu_topology;

// Recompute the cluster table from cpus[0..count).  Clusters are keyed by
// MPIDR affinity level 1; a single cluster with linear aff0 == index is the
// implicit homogeneous layout, otherwise the Apple topology properties are
// published from the cluster table.
static inline void gh_cpu_topology_recluster(gh_cpu_topology *t)
{
    int linear;

    t->cluster_count = 0;
    for (u32 i = 0; i < t->count && i < GH_CPU_MAX; i++) {
        u32 j;

        for (j = 0; j < t->cluster_count; j++)
            if (t->clusters[j].aff1 == t->cpus[i].aff1) {
                t->clusters[j].count++;
                break;
            }
        if (j == t->cluster_count && t->cluster_count < GH_CPU_MAX) {
            t->clusters[j].aff1 = t->cpus[i].aff1;
            t->clusters[j].first = i;
            t->clusters[j].count = 1;
            t->cluster_count++;
        }
    }
    linear = t->cluster_count == 1 && t->clusters[0].aff1 == 0;
    if (linear)
        for (u32 i = 0; i < t->count; i++)
            if (t->cpus[i].aff0 != i) {
                linear = 0;
                break;
            }
    t->explicit_clusters = !linear;
}

#if defined(GH_MAX_CPUS) && GH_MAX_CPUS != GH_CPU_MAX
#error "GH_CPU_MAX must agree with GH_MAX_CPUS"
#endif

#endif // GH_BOARD_CPU_TOPOLOGY_H
