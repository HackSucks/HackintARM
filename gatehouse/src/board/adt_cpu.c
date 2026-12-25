// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/adt_cpu.c - rewrite an ADT's CPU topology in place of
// the template.  The machine description gives a build-time default, but on a
// board the firmware device tree knows which CPUs are populated and how they
// are clustered, and config.txt may ask for a subset.  The ADT's `/cpus`
// children, the GICv3 redistributor region and `/chosen/boot-args` must agree
// with that runtime count before XNU sees the tree.
//
// The rewrite builds a fresh tree in a caller-provided scratch buffer, so a
// property whose length changes (a longer boot-args cpus=N, a real CPU
// compatible string) can move safely.  Nothing in this file depends on
// Gatehouse's generated machine header or UEFI services, which keeps it
// testable on the host.
#include "adt_cpu.h"

#define AP_HDR        36u
#define AP_MAX_DEPTH  32u
#define CHOSEN_BUF    1024u

static u32 rd32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) |
           ((u32)p[3] << 24);
}

static u32 prop_len(const u8 *dt, u64 p)
{
    return rd32(dt + p + 32) & 0x7fffffffu;
}

static u64 prop_advance(const u8 *dt, u64 p)
{
    return AP_HDR + (((u64)prop_len(dt, p) + 3) & ~3ull);
}

static u64 prop_block_end(const u8 *dt, u64 size, u64 node)
{
    u64 p = node + 8;
    u32 n = rd32(dt + node);
    u32 i;

    for (i = 0; i < n; i++) {
        u64 adv;

        if (p + AP_HDR > size)
            return 0;
        adv = prop_advance(dt, p);
        if (p + adv > size)
            return 0;
        p += adv;
    }
    return p;
}

static u64 node_end(const u8 *dt, u64 size, u64 node, u32 depth)
{
    u64 p;
    u32 nchild, i;

    if (depth > AP_MAX_DEPTH || node + 8 > size)
        return 0;
    p = prop_block_end(dt, size, node);
    if (!p)
        return 0;
    nchild = rd32(dt + node + 4);
    for (i = 0; i < nchild; i++) {
        p = node_end(dt, size, p, depth + 1);
        if (!p)
            return 0;
    }
    return p;
}

static int prop_name_is(const u8 *prop, const char *name)
{
    u32 i = 0;

    while (name[i]) {
        if (i >= 32 || prop[i] != (u8)name[i])
            return 0;
        i++;
    }
    return i < 32 && prop[i] == 0;
}

static int get_prop(const u8 *dt, u64 size, u64 node, const char *name,
    const u8 **val, u32 *len)
{
    u64 p = node + 8;
    u32 n = rd32(dt + node);
    u32 i;

    for (i = 0; i < n; i++) {
        u32 l;

        if (p + AP_HDR > size)
            return -1;
        l = prop_len(dt, p);
        if (prop_name_is(dt + p, name) && p + AP_HDR + l <= size) {
            if (val)
                *val = dt + p + AP_HDR;
            if (len)
                *len = l;
            return 0;
        }
        p += prop_advance(dt, p);
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Output writer: a bounds-checked append-only buffer.  Any overflow latches
// `err` and the caller returns failure without looking at partial output.
// ---------------------------------------------------------------------------
typedef struct {
    u8  *buf;
    u64  cap;
    u64  len;
    int  err;
} adt_out;

static void out_bytes(adt_out *o, const void *src, u64 n)
{
    const u8 *s = (const u8 *)src;
    u64 i;

    if (o->err)
        return;
    if (n > o->cap - o->len) {
        o->err = 1;
        return;
    }
    for (i = 0; i < n; i++)
        o->buf[o->len + i] = s[i];
    o->len += n;
}

static void out_zeros(adt_out *o, u64 n)
{
    u64 i;

    if (o->err)
        return;
    if (n > o->cap - o->len) {
        o->err = 1;
        return;
    }
    for (i = 0; i < n; i++)
        o->buf[o->len + i] = 0;
    o->len += n;
}

static void out_u32(adt_out *o, u32 v)
{
    u8 b[4];

    b[0] = (u8)v;
    b[1] = (u8)(v >> 8);
    b[2] = (u8)(v >> 16);
    b[3] = (u8)(v >> 24);
    out_bytes(o, b, 4);
}

static void out_pad4(adt_out *o)
{
    while (o->len & 3u)
        out_zeros(o, 1);
}

static void out_patch32(adt_out *o, u64 off, u32 v)
{
    if (o->err || off + 4 > o->len)
        return;
    o->buf[off] = (u8)v;
    o->buf[off + 1] = (u8)(v >> 8);
    o->buf[off + 2] = (u8)(v >> 16);
    o->buf[off + 3] = (u8)(v >> 24);
}

// Copy a property header+value with a possibly sanitised length.  `hdr` points
// at the 36-byte source property header.
static void out_prop_copy(adt_out *o, const u8 *hdr)
{
    u32 len = rd32(hdr + 32) & 0x7fffffffu;

    out_bytes(o, hdr, 32);
    out_u32(o, len);
    out_bytes(o, hdr + AP_HDR, len);
    out_pad4(o);
}

static void out_prop_new(adt_out *o, const u8 *name_src, const char *name,
    const void *value, u32 len)
{
    u8 nm[32];
    u32 i;

    for (i = 0; i < 32; i++)
        nm[i] = 0;
    if (name_src) {
        for (i = 0; i < 32; i++)
            nm[i] = name_src[i];
    } else {
        for (i = 0; name[i] && i < 31; i++)
            nm[i] = (u8)name[i];
    }
    out_bytes(o, nm, 32);
    out_u32(o, len);
    out_bytes(o, value, len);
    out_pad4(o);
}

static void out_prop_u32(adt_out *o, const u8 *name_src, const char *name,
    u32 v)
{
    u8 b[4];

    b[0] = (u8)v;
    b[1] = (u8)(v >> 8);
    b[2] = (u8)(v >> 16);
    b[3] = (u8)(v >> 24);
    out_prop_new(o, name_src, name, b, 4);
}

static void out_prop_u64(adt_out *o, const u8 *name_src, const char *name,
    u64 v)
{
    u8 b[8];
    u32 i;

    for (i = 0; i < 8; i++)
        b[i] = (u8)(v >> (8 * i));
    out_prop_new(o, name_src, name, b, 8);
}

static u32 put_dec(char *dst, u32 v)
{
    char tmp[12];
    u32 n = 0, i;

    if (v == 0) {
        dst[0] = '0';
        return 1;
    }
    while (v && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (i = 0; i < n; i++)
        dst[i] = tmp[n - 1 - i];
    return n;
}

// ---------------------------------------------------------------------------
// Rewrites.
// ---------------------------------------------------------------------------
typedef enum {
    K_NORMAL = 0,
    K_ROOT,
    K_CPUS,
    K_ARMIO,
    K_GIC,
    K_CHOSEN,
} node_kind;

typedef struct {
    const u8            *src;
    u64                  src_size;
    adt_out              out;
    const gh_cpu_topology *topo;
    u64                  timebase_hz;
    u32                  gic_version;
    u64                  gic_redist_frame;
    int                  failed;
} rw_ctx;

static void emit_node(rw_ctx *c, u64 src_node, node_kind kind);

static void emit_header(adt_out *o, u64 *hdr_off)
{
    *hdr_off = o->len;
    out_zeros(o, 8);
}

// Rewrite `/chosen/boot-args`'s cpus=N token.  The input is a property value;
// the template stores a NUL-terminated string with the NUL included in len.
static int rewrite_bootargs(const u8 *in, u32 len, char *out, u32 cap,
    u32 count, u32 *out_len)
{
    char num[12];
    u32 nlen = put_dec(num, count);
    u32 logical = len;
    u32 i = 0, o = 0;
    int found = 0;

    while (logical > 0 && in[logical - 1] == 0)
        logical--;
    while (i < logical) {
        int boundary = i == 0 || in[i - 1] == ' ' || in[i - 1] == '\t';

        if (boundary && i + 5 <= logical &&
            in[i] == 'c' && in[i + 1] == 'p' && in[i + 2] == 'u' &&
            in[i + 3] == 's' && in[i + 4] == '=') {
            u32 j;

            if (o + 5 + nlen + 1 > cap)
                return -1;
            out[o++] = 'c';
            out[o++] = 'p';
            out[o++] = 'u';
            out[o++] = 's';
            out[o++] = '=';
            for (j = 0; j < nlen; j++)
                out[o++] = num[j];
            i += 5;
            while (i < logical && in[i] >= '0' && in[i] <= '9')
                i++;
            found = 1;
            continue;
        }
        if (o + 1 > cap)
            return -1;
        out[o++] = (char)in[i++];
    }
    if (!found) {
        u32 j;

        if (o + 6 + nlen + 1 > cap)
            return -1;
        out[o++] = ' ';
        out[o++] = 'c';
        out[o++] = 'p';
        out[o++] = 'u';
        out[o++] = 's';
        out[o++] = '=';
        for (j = 0; j < nlen; j++)
            out[o++] = num[j];
    }
    if (o + 1 > cap)
        return -1;
    out[o++] = 0;
    *out_len = o;
    return 0;
}

static void emit_cpu_props(rw_ctx *c, const u8 *t_hdr, u32 cpu_index,
    u32 phandle, int have_phandle, int *seen_cluster_id,
    int *seen_cluster_core)
{
    adt_out *o = &c->out;
    const gh_cpu_desc *cpu = &c->topo->cpus[cpu_index];
    u8 b[GH_CPU_COMPAT_MAX + 2];

    if (prop_name_is(t_hdr, "name")) {
        char nm[20];
        u32 n = 0;
        nm[n++] = 'c';
        nm[n++] = 'p';
        nm[n++] = 'u';
        n += put_dec(nm + n, cpu_index);
        nm[n++] = 0;
        out_prop_new(o, t_hdr, "name", nm, n);
    } else if (prop_name_is(t_hdr, "state")) {
        const char *st = cpu_index == 0 ? "running" : "waiting";

        out_prop_new(o, t_hdr, "state", st, 8);
    } else if (prop_name_is(t_hdr, "cpu-id")) {
        out_prop_u32(o, t_hdr, "cpu-id", cpu_index);
    } else if (prop_name_is(t_hdr, "reg")) {
        out_prop_u32(o, t_hdr, "reg", cpu->mpidr);
    } else if (prop_name_is(t_hdr, "clock-frequency") && cpu->clock_hz) {
        out_prop_u64(o, t_hdr, "clock-frequency", (u64)cpu->clock_hz);
    } else if (c->timebase_hz && prop_name_is(t_hdr, "timebase-frequency")) {
        out_prop_u64(o, t_hdr, "timebase-frequency", c->timebase_hz);
    } else if (c->timebase_hz && prop_name_is(t_hdr, "memory-frequency")) {
        out_prop_u64(o, t_hdr, "memory-frequency", c->timebase_hz);
    } else if (c->timebase_hz && prop_name_is(t_hdr, "peripheral-frequency")) {
        out_prop_u64(o, t_hdr, "peripheral-frequency", c->timebase_hz);
    } else if (c->timebase_hz && prop_name_is(t_hdr, "fixed-frequency")) {
        out_prop_u64(o, t_hdr, "fixed-frequency", c->timebase_hz);
    } else if (c->timebase_hz && prop_name_is(t_hdr, "bus-frequency")) {
        out_prop_u64(o, t_hdr, "bus-frequency", c->timebase_hz);
    } else if (prop_name_is(t_hdr, "compatible") &&
               cpu->compatible_len > 0) {
        u32 src_len = cpu->compatible_len;
        u32 i;

        if (src_len > sizeof(b) - 1)
            src_len = sizeof(b) - 1;
        for (i = 0; i < src_len; i++)
            b[i] = (u8)cpu->compatible[i];
        if (src_len == 0 || b[src_len - 1] != 0)
            b[src_len++] = 0;
        out_prop_new(o, t_hdr, "compatible", b, src_len);
    } else if (prop_name_is(t_hdr, "die-cluster-id")) {
        *seen_cluster_id = 1;
        out_prop_u32(o, t_hdr, "die-cluster-id", cpu->aff1);
    } else if (prop_name_is(t_hdr, "cluster-core-id")) {
        *seen_cluster_core = 1;
        out_prop_u32(o, t_hdr, "cluster-core-id", cpu->aff0);
    } else if (prop_name_is(t_hdr, "AAPL,phandle") && have_phandle) {
        out_prop_u32(o, t_hdr, "AAPL,phandle", phandle + cpu_index);
    } else {
        out_prop_copy(o, t_hdr);
    }
}

static void emit_cpu_node(rw_ctx *c, u64 tmpl, u32 cpu_index,
    u32 phandle_base, int have_phandle)
{
    const u8 *dt = c->src;
    u64 size = c->src_size;
    u64 hdr_off, p;
    u32 nprop = rd32(dt + tmpl), i;
    u32 nchild = rd32(dt + tmpl + 4);
    u32 nc = 0;
    int seen_cluster_id = 0, seen_cluster_core = 0;
    const gh_cpu_desc *cpu = &c->topo->cpus[cpu_index];

    emit_header(&c->out, &hdr_off);
    p = tmpl + 8;
    for (i = 0; i < nprop; i++) {
        if (p + AP_HDR > size) {
            c->failed = 1;
            return;
        }
        emit_cpu_props(c, dt + p, cpu_index, phandle_base, have_phandle,
            &seen_cluster_id, &seen_cluster_core);
        nc++;
        p += prop_advance(dt, p);
    }
    if (c->topo->explicit_clusters && !seen_cluster_id) {
        out_prop_u32(&c->out, 0, "die-cluster-id", cpu->aff1);
        nc++;
    }
    if (c->topo->explicit_clusters && !seen_cluster_core) {
        out_prop_u32(&c->out, 0, "cluster-core-id", cpu->aff0);
        nc++;
    }
    for (i = 0; i < nchild; i++) {
        emit_node(c, p, K_NORMAL);
        p = node_end(dt, size, p, 0);
        if (!p) {
            c->failed = 1;
            return;
        }
    }
    out_patch32(&c->out, hdr_off, nc);
    out_patch32(&c->out, hdr_off + 4, nchild);
}

static node_kind child_kind(node_kind parent, const char *name)
{
    if (parent == K_ROOT) {
        if (name[0] == 'c' && name[1] == 'p' && name[2] == 'u' &&
            name[3] == 's' && name[4] == 0)
            return K_CPUS;
        if (name[0] == 'c' && name[1] == 'h' && name[2] == 'o' &&
            name[3] == 's' && name[4] == 'e' && name[5] == 'n' &&
            name[6] == 0)
            return K_CHOSEN;
        if (name[0] == 'a' && name[1] == 'r' && name[2] == 'm' &&
            name[3] == '-' && name[4] == 'i' && name[5] == 'o' &&
            name[6] == 0)
            return K_ARMIO;
    } else if (parent == K_ARMIO && name[0] == 'g' && name[1] == 'i' &&
               name[2] == 'c' && name[3] == 0) {
        return K_GIC;
    }
    return K_NORMAL;
}

static void emit_rewritten_gic_reg(rw_ctx *c, const u8 *hdr)
{
    const u8 *val = hdr + AP_HDR;
    u32 len = rd32(hdr + 32) & 0x7fffffffu;
    u8 reg[48];
    u32 i;

    if (c->gic_version >= 3 && c->gic_redist_frame && len >= 32 &&
        len <= sizeof(reg)) {
        u64 size = c->gic_redist_frame * (u64)c->topo->count;

        for (i = 0; i < len; i++)
            reg[i] = val[i];
        for (i = 0; i < 8; i++)
            reg[24 + i] = (u8)(size >> (8 * i));
        out_prop_new(&c->out, hdr, "reg", reg, len);
    } else {
        out_prop_copy(&c->out, hdr);
    }
}

static void emit_node(rw_ctx *c, u64 src_node, node_kind kind)
{
    const u8 *dt = c->src;
    u64 size = c->src_size;
    u64 hdr_off, p, child;
    u32 nprop = rd32(dt + src_node);
    u32 nchild = rd32(dt + src_node + 4);
    u32 i, nc = 0, nch = 0;

    emit_header(&c->out, &hdr_off);
    p = src_node + 8;
    for (i = 0; i < nprop; i++) {
        if (p + AP_HDR > size) {
            c->failed = 1;
            return;
        }
        if (kind == K_GIC && prop_name_is(dt + p, "reg")) {
            emit_rewritten_gic_reg(c, dt + p);
        } else if (kind == K_CHOSEN && prop_name_is(dt + p, "boot-args")) {
            const u8 *val = dt + p + AP_HDR;
            u32 len = prop_len(dt, p);
            char buf[CHOSEN_BUF];
            u32 out_len;

            if (len > size - p - AP_HDR ||
                rewrite_bootargs(val, len, buf, sizeof(buf),
                    c->topo->count, &out_len) != 0) {
                c->failed = 1;
                return;
            }
            out_prop_new(&c->out, dt + p, "boot-args", buf, out_len);
        } else {
            out_prop_copy(&c->out, dt + p);
        }
        nc++;
        p += prop_advance(dt, p);
    }

    if (kind == K_CPUS) {
        u64 first = prop_block_end(dt, size, src_node);
        u32 phandle_base = 0;
        int have_phandle = 0;

        if (!first || nchild == 0) {
            c->failed = 1;
            return;
        }
        {
            const u8 *v = 0;
            u32 vl = 0;

            if (get_prop(dt, size, first, "AAPL,phandle", &v, &vl) == 0 &&
                vl >= 4) {
                phandle_base = rd32(v);
                have_phandle = 1;
            }
        }
        for (i = 0; i < c->topo->count; i++) {
            u64 tmpl = first;
            u32 j;

            if (i < nchild) {
                tmpl = first;
                for (j = 0; j < i; j++) {
                    tmpl = node_end(dt, size, tmpl, 0);
                    if (!tmpl) {
                        c->failed = 1;
                        return;
                    }
                }
            }
            emit_cpu_node(c, tmpl, i, phandle_base, have_phandle);
            if (c->failed)
                return;
            nch++;
        }
    } else {
        child = prop_block_end(dt, size, src_node);
        if (!child) {
            c->failed = 1;
            return;
        }
        for (i = 0; i < nchild; i++) {
            const u8 *nv = 0;
            u32 nl = 0;
            char nm[32];
            u32 j;
            node_kind ck = K_NORMAL;

            if (get_prop(dt, size, child, "name", &nv, &nl) == 0) {
                for (j = 0; j < nl && j + 1 < sizeof(nm); j++)
                    nm[j] = (char)nv[j];
                nm[j] = 0;
                ck = child_kind(kind, nm);
            }
            emit_node(c, child, ck);
            if (c->failed)
                return;
            nch++;
            child = node_end(dt, size, child, 0);
            if (!child) {
                c->failed = 1;
                return;
            }
        }
    }
    out_patch32(&c->out, hdr_off, nc);
    out_patch32(&c->out, hdr_off + 4, nch);
}

int gh_adt_rewrite_cpus(const u8 *dt, u64 size, u8 *dst, u64 cap,
    u64 *out_size, const gh_cpu_topology *topo, u64 timebase_hz,
    u32 gic_version, u64 gic_redist_frame)
{
    rw_ctx c;

    if (!dt || !dst || !out_size || !topo || topo->count == 0 ||
        topo->count > GH_CPU_MAX || size == 0 || cap == 0)
        return -1;
    if (dt == dst)
        return -1;
    if (node_end(dt, size, 0, 0) != size)
        return -1;
    if (gic_version >= 3 &&
        (gic_redist_frame == 0 ||
         gic_redist_frame > ~(u64)0 / topo->count))
        return -1;

    c.src = dt;
    c.src_size = size;
    c.out.buf = dst;
    c.out.cap = cap;
    c.out.len = 0;
    c.out.err = 0;
    c.topo = topo;
    c.timebase_hz = timebase_hz;
    c.gic_version = gic_version;
    c.gic_redist_frame = gic_redist_frame;
    c.failed = 0;

    emit_node(&c, 0, K_ROOT);
    if (c.failed || c.out.err || c.out.len == 0)
        return -1;
    if (node_end(dst, c.out.len, 0, 0) != c.out.len)
        return -1;
    *out_size = c.out.len;
    return 0;
}
