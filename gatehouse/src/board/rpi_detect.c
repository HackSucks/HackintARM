// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/rpi_detect.c - see rpi_detect.h.
#include "rpi_detect.h"

#define FDT_MAGIC       0xd00dfeedu
#define FDT_BEGIN_NODE  1u
#define FDT_END_NODE    2u
#define FDT_PROP        3u
#define FDT_NOP         4u
#define FDT_END         9u

static u32 be32(const u8 *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

static u64 be64(const u8 *p)
{
    return ((u64)be32(p) << 32) | be32(p + 4);
}

// A direct child of /cpus that names a CPU, not the cpu-map topology helper.
static int is_cpu_node_name(const char *name)
{
    if (!(name[0] == 'c' && name[1] == 'p' && name[2] == 'u'))
        return 0;
    // cpu-map contains the cluster/core topology; it is not a CPU.
    return name[3] != '-';
}

static int str_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static int str_has(const char *hay, u32 hay_len, const char *needle)
{
    u32 nl = 0;

    while (needle[nl])
        nl++;
    if (!nl || hay_len < nl)
        return 0;
    for (u32 i = 0; i + nl <= hay_len; i++) {
        u32 j = 0;

        while (j < nl && hay[i + j] == needle[j])
            j++;
        if (j == nl)
            return 1;
    }
    return 0;
}

// The "compatible" property is a list of NUL-separated strings.  Does any
// entry equal `want`?
static int compat_has(const char *p, u32 len, const char *want)
{
    u32 off = 0;

    while (off < len) {
        const char *s = p + off;
        u32 n = 0;

        while (off + n < len && s[n])
            n++;
        if (off + n >= len)
            break;                  // unterminated tail
        if (str_eq(s, want))
            return 1;
        off += n + 1;
    }
    return 0;
}

int rpi_decode_revision(u32 rev, rpi_board *out)
{
    u32 proc = (rev >> 12) & 0xfu;

    if (!out)
        return -1;
    if (!(rev & (1u << 23)))
        return -1;                  // old-style code: every one is pre-Pi 4
    if (proc == 3)
        out->soc = RPI_SOC_BCM2711;
    else if (proc == 4)
        out->soc = RPI_SOC_BCM2712;
    else
        return -1;
    out->have_revision = 1;
    out->revision = rev;
    out->type = (rev >> 4) & 0xffu;
    out->mem_code = (rev >> 20) & 0x7u;
    // 0=256MB 1=512MB 2=1GB 3=2GB 4=4GB 5=8GB 6=16GB; 7 is "other".
    out->mem_bytes = out->mem_code == 7 ? 0 : (256ull << 20) << out->mem_code;
    return 0;
}

int rpi_detect_fdt(const void *fdt, u64 max_size, rpi_board *out)
{
    const u8 *base = (const u8 *)fdt;
    const u8 *p, *end, *strs;
    u32 off_struct, off_strings, size_struct, size_strings, total;
    int depth = 0, in_system = 0, in_cpus = 0, in_cpu = 0;
    int cpus_depth = 0, cpu_depth = 0;
    gh_cpu_desc cand;
    int cand_have_reg = 0, cand_disabled = 0;
    int root_2711 = 0, root_2712 = 0;
    u32 revision = 0;
    int have_rev = 0;

    if (!out)
        return -1;
    out->soc = RPI_SOC_UNKNOWN;
    out->step = RPI_STEP_UNKNOWN;
    out->have_revision = 0;
    out->revision = 0;
    out->type = 0;
    out->mem_code = 0;
    out->mem_bytes = 0;
    out->have_d0_compat = 0;
    out->cpu_topology = (gh_cpu_topology){0};

    if (!base || max_size < 40 || be32(base) != FDT_MAGIC)
        return -1;
    total = be32(base + 4);
    off_struct = be32(base + 8);
    off_strings = be32(base + 12);
    size_strings = be32(base + 32);
    size_struct = be32(base + 36);
    if (total > max_size || off_struct > total || off_strings > total ||
        size_struct > total - off_struct ||
        size_strings > total - off_strings)
        return -1;

    p = base + off_struct;
    end = p + size_struct;
    strs = base + off_strings;

    while (p + 4 <= end) {
        u32 tok = be32(p);

        p += 4;
        if (tok == FDT_BEGIN_NODE) {
            const char *name = (const char *)p;
            u32 n = 0;

            while (p + n < end && p[n])
                n++;
            if (p + n >= end)
                return -1;
            if (depth == 1) {
                in_system = str_eq(name, "system");
                if (str_eq(name, "cpus")) {
                    in_cpus = 1;
                    cpus_depth = 2;
                    in_cpu = 0;
                }
            } else if (in_cpus && !in_cpu && depth == cpus_depth &&
                       is_cpu_node_name(name)) {
                in_cpu = 1;
                cpu_depth = cpus_depth + 1;
                cand = (gh_cpu_desc){0};
                cand_have_reg = 0;
                cand_disabled = 0;
            }
            depth++;
            p += (n + 1 + 3) & ~3u;
        } else if (tok == FDT_END_NODE) {
            if (in_cpu && depth == cpu_depth) {
                gh_cpu_topology *t = &out->cpu_topology;

                if (cand_have_reg && !cand_disabled &&
                    t->count < GH_CPU_MAX)
                    t->cpus[t->count++] = cand;
                in_cpu = 0;
                cpu_depth = 0;
            }
            if (in_cpus && depth == cpus_depth) {
                in_cpus = 0;
                cpus_depth = 0;
            }
            if (depth == 2)
                in_system = 0;
            if (--depth < 0)
                return -1;
        } else if (tok == FDT_PROP) {
            u32 len, nameoff;
            const char *pname;
            const u8 *data;

            if (p + 8 > end)
                return -1;
            len = be32(p);
            nameoff = be32(p + 4);
            p += 8;
            if (len > (u32)(end - p) || nameoff >= size_strings)
                return -1;
            data = p;
            pname = (const char *)(strs + nameoff);
            p += (len + 3) & ~3u;

            if (str_eq(pname, "compatible")) {
                if (depth == 1) {
                    if (compat_has((const char *)data, len, "brcm,bcm2712"))
                        root_2712 = 1;
                    if (compat_has((const char *)data, len, "brcm,bcm2711"))
                        root_2711 = 1;
                }
                // Firmware picks the D0 device tree; its nodes say so.
                if (str_has((const char *)data, len, "bcm2712d0"))
                    out->have_d0_compat = 1;
                if (in_cpu && depth == cpu_depth && len > 0) {
                    u32 n = len < GH_CPU_COMPAT_MAX ?
                        len : GH_CPU_COMPAT_MAX - 1;

                    for (u32 i = 0; i < n; i++)
                        cand.compatible[i] = (char)data[i];
                    cand.compatible[n] = 0;
                    cand.compatible_len = n;
                }
            } else if (in_system && depth == 2 &&
                       str_eq(pname, "linux,revision") && len == 4) {
                revision = be32(data);
                have_rev = 1;
            } else if (in_cpu && depth == cpu_depth) {
                if (str_eq(pname, "reg") && len >= 4) {
                    u64 raw = len >= 8 ? be64(data) : be32(data);

                    cand.aff0 = (u32)(raw & 0xffu);
                    cand.aff1 = (u32)((raw >> 8) & 0xffu);
                    cand.mpidr = (cand.aff1 << 8) | cand.aff0;
                    cand_have_reg = 1;
                } else if (str_eq(pname, "status")) {
                    cand_disabled = len >= 8 && data[0] == 'd' &&
                        data[1] == 'i' && data[2] == 's' &&
                        data[3] == 'a' && data[4] == 'b' &&
                        data[5] == 'l' && data[6] == 'e' &&
                        data[7] == 'd';
                } else if (str_eq(pname, "clock-frequency") &&
                           (len == 4 || len == 8)) {
                    cand.clock_hz = len == 8 ? (u32)be64(data) : be32(data);
                }
            }
        } else if (tok == FDT_NOP) {
            continue;
        } else if (tok == FDT_END) {
            break;
        } else {
            return -1;
        }
    }

    // Group CPU nodes into clusters by MPIDR affinity level 1.  This is the
    // same key XNU's ml_parse_cpu_topology() uses for cluster membership.
    gh_cpu_topology_recluster(&out->cpu_topology);

    if (have_rev) {
        rpi_board tmp = *out;

        if (rpi_decode_revision(revision, &tmp) == 0) {
            out->soc = tmp.soc;
            out->have_revision = 1;
            out->revision = tmp.revision;
            out->type = tmp.type;
            out->mem_code = tmp.mem_code;
            out->mem_bytes = tmp.mem_bytes;
        }
    }
    // The compatible string is authoritative for the SoC when the two
    // disagree (a firmware that rewrote the revision).
    if (root_2712)
        out->soc = RPI_SOC_BCM2712;
    else if (root_2711 && out->soc != RPI_SOC_BCM2712)
        out->soc = RPI_SOC_BCM2711;

    if (out->soc == RPI_SOC_BCM2712)
        out->step = out->have_d0_compat ? RPI_STEP_D0 : RPI_STEP_C;
    return out->soc == RPI_SOC_UNKNOWN ? -1 : 0;
}

int rpi_board_supported(const rpi_board *b)
{
    return b && (b->soc == RPI_SOC_BCM2711 || b->soc == RPI_SOC_BCM2712);
}

const char *rpi_soc_name(rpi_soc soc)
{
    switch (soc) {
    case RPI_SOC_BCM2711: return "BCM2711";
    case RPI_SOC_BCM2712: return "BCM2712";
    default:              return "unknown";
    }
}

const char *rpi_step_name(rpi_stepping step)
{
    switch (step) {
    case RPI_STEP_C:  return "C0/C1";
    case RPI_STEP_D0: return "D0";
    default:          return "unknown";
    }
}

const char *rpi_type_name(u32 type)
{
    switch (type) {
    case RPI_TYPE_4B:   return "Pi 4B";
    case RPI_TYPE_400:  return "Pi 400";
    case RPI_TYPE_CM4:  return "CM4";
    case RPI_TYPE_CM4S: return "CM4S";
    case RPI_TYPE_5:    return "Pi 5";
    case RPI_TYPE_CM5:  return "CM5";
    case RPI_TYPE_CM5L: return "CM5 Lite";
    default:            return "unknown";
    }
}
