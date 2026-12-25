// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// Host tests for the runtime ADT CPU-topology rewrite.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "adt_cpu.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// ---- a tiny ADT writer ----
typedef struct { uint8_t b[32768]; size_t n; } adt_b;

static void w32(adt_b *a, uint32_t v)
{
    a->b[a->n++] = (uint8_t)v;
    a->b[a->n++] = (uint8_t)(v >> 8);
    a->b[a->n++] = (uint8_t)(v >> 16);
    a->b[a->n++] = (uint8_t)(v >> 24);
}
static void wb(adt_b *a, const void *p, size_t n)
{
    memcpy(a->b + a->n, p, n);
    a->n += n;
}
static void wpad(adt_b *a)
{
    while (a->n & 3u)
        a->b[a->n++] = 0;
}
static size_t nbegin(adt_b *a)
{
    size_t off = a->n;
    w32(a, 0); w32(a, 0);
    return off;
}
static void npatch(adt_b *a, size_t off, uint32_t np, uint32_t nc)
{
    uint8_t *p = a->b + off;
    p[0] = (uint8_t)np; p[1] = (uint8_t)(np >> 8);
    p[2] = (uint8_t)(np >> 16); p[3] = (uint8_t)(np >> 24);
    p[4] = (uint8_t)nc; p[5] = (uint8_t)(nc >> 8);
    p[6] = (uint8_t)(nc >> 16); p[7] = (uint8_t)(nc >> 24);
}
static void prop(adt_b *a, const char *name, const void *val, uint32_t len)
{
    char nm[32];

    memset(nm, 0, sizeof(nm));
    strncpy(nm, name, 31);
    wb(a, nm, 32);
    w32(a, len);
    wb(a, val, len);
    wpad(a);
}
static void prop_str(adt_b *a, const char *name, const char *s)
{
    prop(a, name, s, (uint32_t)strlen(s) + 1);
}
static void prop_u32(adt_b *a, const char *name, uint32_t v)
{
    prop(a, name, &v, 4);
}
static void prop_u64(adt_b *a, const char *name, uint64_t v)
{
    prop(a, name, &v, 8);
}

// Template with `ncpu` linear CPUs, GICv3 reg and boot-args carrying cpus=.
static size_t make_template(adt_b *a, int ncpu, int gicv2, int gicv2m)
{
    size_t root = nbegin(a), cpus, armio, gic, chosen;
    int cp = 0, gp = 0, chp = 0;

    prop_str(a, "name", "device-tree");

    cpus = nbegin(a);
    prop_str(a, "name", "cpus"); cp++;
    prop_u32(a, "#address-cells", 1); cp++;
    prop_u32(a, "#size-cells", 0); cp++;
    prop_u32(a, "AAPL,phandle", 0x200); cp++;
    for (int i = 0; i < ncpu; i++) {
        char nm[16];
        size_t cpu;
        int p = 0;

        snprintf(nm, sizeof(nm), "cpu%d", i);
        cpu = nbegin(a);
        prop_str(a, "name", nm); p++;
        prop_str(a, "state", i == 0 ? "running" : "waiting"); p++;
        prop_str(a, "compatible", "ARM,v8"); p++;
        prop_u32(a, "cpu-id", (uint32_t)i); p++;
        prop_u32(a, "reg", (uint32_t)i); p++;
        prop_u32(a, "AAPL,phandle", 0x400u + (uint32_t)i); p++;
        prop_u64(a, "timebase-frequency", 24000000); p++;
        prop_u64(a, "clock-frequency", 24000000); p++;
        prop(a, "function-enable_core", "", 0); p++;
        npatch(a, cpu, (uint32_t)p, 0);
    }
    // append a sentinel child of a node under product to prove unrelated
    // subtrees survive; here, just patch cpus.
    npatch(a, cpus, (uint32_t)cp, (uint32_t)ncpu);

    armio = nbegin(a);
    prop_str(a, "name", "arm-io");
    gic = nbegin(a);
    prop_str(a, "name", "gic"); gp++;
    {
        uint64_t reg[6];
        int n = 0;

        reg[n++] = 0x7fff9000u;
        reg[n++] = 0x1000u;
        if (gicv2) {
            reg[n++] = 0x7fffa000u;
            reg[n++] = 0x2000u;
        } else {
            reg[n++] = 0x7ffa0000u;
            reg[n++] = 0x20000u * (uint64_t)ncpu;
        }
        if (gicv2m) {
            reg[n++] = 0x7ffc0000u;
            reg[n++] = 0x10000u;
        }
        prop(a, "reg", reg, (uint32_t)(n * 8)); gp++;
    }
    prop_u32(a, "AAPL,phandle", 0x101); gp++;
    npatch(a, gic, (uint32_t)gp, 0);
    npatch(a, armio, 1, 1);

    chosen = nbegin(a);
    prop_str(a, "name", "chosen"); chp++;
    prop_str(a, "boot-args",
        "debug=0x14e -v -noprogress serial=3 cpus=2 kextlog=0xfff "
        "keepsyms=1"); chp++;
    prop_u32(a, "AAPL,phandle", 0x102); chp++;
    npatch(a, chosen, (uint32_t)chp, 0);

    npatch(a, root, 1, 3);
    return root;
}

// ---- ADT readers ----
static uint32_t r32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t r64(const uint8_t *p)
{
    uint64_t v;

    memcpy(&v, p, sizeof(v));
    return v;
}
static uint32_t plen(const uint8_t *dt, size_t p)
{
    return r32(dt + p + 32) & 0x7fffffffu;
}
static size_t pend(const uint8_t *dt, size_t node)
{
    size_t p = node + 8;
    uint32_t n = r32(dt + node), i;

    for (i = 0; i < n; i++)
        p += 36 + ((plen(dt, p) + 3) & ~3u);
    return p;
}
static size_t nend(const uint8_t *dt, size_t node)
{
    size_t p = pend(dt, node);
    uint32_t n = r32(dt + node + 4), i;

    for (i = 0; i < n; i++)
        p = nend(dt, p);
    return p;
}
static int get(const uint8_t *dt, size_t node, const char *name,
    const uint8_t **val, uint32_t *len)
{
    size_t p = node + 8;
    uint32_t n = r32(dt + node), i;
    size_t nl = strlen(name) + 1;

    for (i = 0; i < n; i++) {
        if (!memcmp(dt + p, name, nl) && dt[p + nl] == 0) {
            if (val) *val = dt + p + 36;
            if (len) *len = plen(dt, p);
            return 0;
        }
        p += 36 + ((plen(dt, p) + 3) & ~3u);
    }
    return -1;
}
static size_t child(const uint8_t *dt, size_t node, const char *name)
{
    size_t p = pend(dt, node);
    uint32_t n = r32(dt + node + 4), i;

    for (i = 0; i < n; i++) {
        const uint8_t *v;
        uint32_t l;

        if (get(dt, p, "name", &v, &l) == 0 && l >= strlen(name) + 1 &&
            !memcmp(v, name, strlen(name) + 1))
            return p;
        p = nend(dt, p);
    }
    return 0;
}
static size_t path(const uint8_t *dt, const char *a, const char *b)
{
    size_t r = 0, n = child(dt, r, a);

    return (n && b) ? child(dt, n, b) : n;
}

static void setup_topo(gh_cpu_topology *t, int n)
{
    memset(t, 0, sizeof(*t));
    t->count = (u32)n;
    for (int i = 0; i < n; i++) {
        t->cpus[i].mpidr = (u32)i;
        t->cpus[i].aff1 = 0;
        t->cpus[i].aff0 = (u32)i;
        t->cpus[i].clock_hz = 2400000000u + (u32)i;
        strcpy(t->cpus[i].compatible, "arm,cortex-a76");
        t->cpus[i].compatible_len = 15; // includes NUL
    }
    gh_cpu_topology_recluster(t);
}

static void t_hetero_grow(void)
{
    adt_b a = {0};
    uint8_t out[32768];
    gh_cpu_topology topo;
    unsigned long long outsz = 0;
    const uint8_t *v;
    uint32_t l;

    printf("ADT rewrite: heterogeneous 8 CPUs grown from a 2-CPU template\n");
    make_template(&a, 2, 0, 1);
    memset(&topo, 0, sizeof(topo));
    topo.count = 8;
    for (int i = 0; i < 8; i++) {
        u32 cl = i < 4 ? 0 : 1;
        u32 core = (u32)(i & 3);
        topo.cpus[i].aff1 = cl;
        topo.cpus[i].aff0 = core;
        topo.cpus[i].mpidr = (cl << 8) | core;
        topo.cpus[i].clock_hz = cl ? 2400000000u : 1800000000u;
        strcpy(topo.cpus[i].compatible,
            cl ? "arm,cortex-a76" : "arm,cortex-a55");
        topo.cpus[i].compatible_len = 15;
    }
    gh_cpu_topology_recluster(&topo);
    CHECK(topo.cluster_count == 2 && topo.explicit_clusters);

    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 3, 0x20000) == 0);
    CHECK(outsz > 0 && outsz < sizeof(out));
    CHECK(nend(out, 0) == outsz);
    CHECK(r32(out + 4) == 3);

    size_t cpus = path(out, "cpus", NULL);
    CHECK(cpus != 0 && r32(out + cpus + 4) == 8);
    for (int i = 0; i < 8; i++) {
        size_t p = pend(out, cpus), c;
        uint32_t cl = i < 4 ? 0 : 1, core = (uint32_t)(i & 3);

        for (int j = 0; j < i; j++)
            p = nend(out, p);
        c = p;
        char nm[16];
        snprintf(nm, sizeof(nm), "cpu%d", i);
        CHECK(get(out, c, "name", &v, &l) == 0 && l >= strlen(nm) + 1 &&
            !memcmp(v, nm, strlen(nm) + 1));
        CHECK(get(out, c, "reg", &v, &l) == 0 && l == 4 &&
            r32(v) == ((cl << 8) | core));
        CHECK(get(out, c, "die-cluster-id", &v, &l) == 0 && l == 4 &&
            r32(v) == cl);
        CHECK(get(out, c, "cluster-core-id", &v, &l) == 0 && l == 4 &&
            r32(v) == core);
        CHECK(get(out, c, "AAPL,phandle", &v, &l) == 0 && l == 4 &&
            r32(v) == 0x400u + (uint32_t)i);
        CHECK(get(out, c, "clock-frequency", &v, &l) == 0 && l == 8 &&
            r64(v) == (cl ? 2400000000ull : 1800000000ull));
        CHECK(get(out, c, "timebase-frequency", &v, &l) == 0 && l == 8 &&
            r64(v) == 62500000);
        CHECK(get(out, c, "state", &v, &l) == 0 &&
            !strcmp((const char *)v, i == 0 ? "running" : "waiting"));
        CHECK(get(out, c, "compatible", &v, &l) == 0 &&
            !strcmp((const char *)v, cl ? "arm,cortex-a76" :
                "arm,cortex-a55"));
        CHECK(get(out, c, "function-enable_core", &v, &l) == 0 && l == 0);
    }

    size_t gic = path(out, "arm-io", "gic");
    CHECK(gic != 0 && get(out, gic, "reg", &v, &l) == 0 && l == 48);
    CHECK(r32(v + 24) == 0x100000u && r32(v + 28) == 0);
    CHECK(r64(v + 0) == 0x7fff9000u);
    CHECK(r64(v + 16) == 0x7ffa0000u);
    CHECK(r64(v + 32) == 0x7ffc0000u);

    size_t chosen = path(out, "chosen", NULL);
    CHECK(chosen != 0 && get(out, chosen, "boot-args", &v, &l) == 0);
    CHECK(!strcmp((const char *)v,
        "debug=0x14e -v -noprogress serial=3 cpus=8 kextlog=0xfff "
        "keepsyms=1"));
    CHECK(l == strlen((const char *)v) + 1);

    // Source template is untouched.
    CHECK(r32(a.b + path(a.b, "cpus", NULL) + 4) == 2);
}

static void t_pi5_explicit(void)
{
    adt_b a = {0};
    uint8_t out[32768];
    gh_cpu_topology topo;
    unsigned long long outsz = 0;
    const uint8_t *v;
    uint32_t l;

    printf("ADT rewrite: Pi 5 firmware clusters, GICv2 fixed geometry\n");
    make_template(&a, 4, 1, 0);
    memset(&topo, 0, sizeof(topo));
    topo.count = 4;
    for (int i = 0; i < 4; i++) {
        topo.cpus[i].aff1 = (u32)i;
        topo.cpus[i].aff0 = 0;
        topo.cpus[i].mpidr = (uint32_t)(i << 8);
        topo.cpus[i].clock_hz = 2400000000u;
        strcpy(topo.cpus[i].compatible, "arm,cortex-a76");
        topo.cpus[i].compatible_len = 15;
    }
    gh_cpu_topology_recluster(&topo);
    CHECK(topo.cluster_count == 4 && topo.explicit_clusters);

    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 2, 0) == 0 && nend(out, 0) == outsz);
    size_t cpus = path(out, "cpus", NULL);
    CHECK(cpus != 0 && r32(out + cpus + 4) == 4);
    // regs are the Pi 5 MPIDR affinities 0x000, 0x100, 0x200, 0x300.
    size_t p = pend(out, cpus);
    for (int i = 0; i < 4; i++) {
        CHECK(get(out, p, "reg", &v, &l) == 0 && l == 4 &&
            r32(v) == (uint32_t)(i << 8));
        CHECK(get(out, p, "die-cluster-id", &v, &l) == 0 &&
            r32(v) == (uint32_t)i);
        CHECK(get(out, p, "cluster-core-id", &v, &l) == 0 && r32(v) == 0);
        p = nend(out, p);
    }
    // GICv2 reg stays exactly the template's banked CPU interface.
    size_t gic = path(out, "arm-io", "gic");
    CHECK(get(out, gic, "reg", &v, &l) == 0 && l == 32);
    CHECK(r64(v + 16) == 0x7fffa000u);
    CHECK(r64(v + 24) == 0x2000u);
    size_t chosen = path(out, "chosen", NULL);
    CHECK(get(out, chosen, "boot-args", &v, &l) == 0 &&
        !strcmp((const char *)v,
            "debug=0x14e -v -noprogress serial=3 cpus=4 kextlog=0xfff "
            "keepsyms=1"));
}

static void t_linear_shrink(void)
{
    adt_b a = {0};
    uint8_t out[32768];
    gh_cpu_topology topo;
    unsigned long long outsz = 0;
    const uint8_t *v;
    uint32_t l;

    printf("ADT rewrite: linear shrink, template properties kept\n");
    make_template(&a, 2, 0, 0);
    setup_topo(&topo, 1);
    topo.cpus[0].clock_hz = 0;
    topo.cpus[0].compatible_len = 0;
    CHECK(!topo.explicit_clusters);
    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 3, 0x20000) == 0 && nend(out, 0) == outsz);
    size_t cpus = path(out, "cpus", NULL);
    CHECK(cpus != 0 && r32(out + cpus + 4) == 1);
    size_t c = pend(out, cpus);
    CHECK(get(out, c, "name", &v, &l) == 0 && !strcmp((const char *)v, "cpu0"));
    CHECK(get(out, c, "compatible", &v, &l) == 0 &&
        !strcmp((const char *)v, "ARM,v8"));
    CHECK(get(out, c, "clock-frequency", &v, &l) == 0 && l == 8 &&
        r64(v) == 24000000);
    CHECK(get(out, c, "die-cluster-id", &v, &l) != 0);
    size_t gic = path(out, "arm-io", "gic");
    CHECK(get(out, gic, "reg", &v, &l) == 0 && l == 32);
    CHECK(r64(v + 24) == 0x20000u);
    size_t chosen = path(out, "chosen", NULL);
    CHECK(get(out, chosen, "boot-args", &v, &l) == 0 &&
        !strcmp((const char *)v,
            "debug=0x14e -v -noprogress serial=3 cpus=1 kextlog=0xfff "
            "keepsyms=1"));
}

static void t_bootargs_append_and_errors(void)
{
    adt_b a = {0};
    uint8_t out[32768];
    gh_cpu_topology topo;
    unsigned long long outsz = 0;

    printf("ADT rewrite: boot-args token insertion and rejection paths\n");
    setup_topo(&topo, 4);

    // Template whose boot-args has no cpus= token gets one appended.
    size_t root = nbegin(&a);
    prop_str(&a, "name", "device-tree");
    size_t cpus = nbegin(&a);
    prop_str(&a, "name", "cpus");
    size_t c = nbegin(&a);
    int p = 0;
    prop_str(&a, "name", "cpu0"); p++;
    prop_str(&a, "state", "running"); p++;
    prop_u32(&a, "reg", 0); p++;
    prop_u32(&a, "cpu-id", 0); p++;
    prop_str(&a, "compatible", "ARM,v8"); p++;
    prop_u64(&a, "clock-frequency", 7); p++;
    npatch(&a, c, (uint32_t)p, 0);
    npatch(&a, cpus, 1, 1);
    size_t chosen = nbegin(&a);
    prop_str(&a, "name", "chosen");
    prop_str(&a, "boot-args", "debug=0x14e -v");
    npatch(&a, chosen, 2, 0);
    npatch(&a, root, 1, 2);

    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 2, 0) == 0 && nend(out, 0) == outsz);
    size_t ch = path(out, "chosen", NULL);
    const uint8_t *v;
    uint32_t l;
    CHECK(ch && get(out, ch, "boot-args", &v, &l) == 0 &&
        !strcmp((const char *)v, "debug=0x14e -v cpus=4"));

    // Rejections: bad topology, tiny destination, corrupt source.
    gh_cpu_topology bad = topo;
    bad.count = 0;
    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &bad,
        62500000, 2, 0) != 0);
    bad.count = GH_CPU_MAX + 1;
    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &bad,
        62500000, 2, 0) != 0);
    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, 64, &outsz, &topo,
        62500000, 2, 0) != 0);
    CHECK(gh_adt_rewrite_cpus(a.b, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 3, 0) != 0);
    uint8_t broken[32768];
    memcpy(broken, a.b, a.n);
    broken[4] = 0xff;
    CHECK(gh_adt_rewrite_cpus(broken, a.n, out, sizeof(out), &outsz, &topo,
        62500000, 2, 0) != 0);
}

int main(void)
{
    t_hetero_grow();
    t_pi5_explicit();
    t_linear_shrink();
    t_bootargs_append_and_errors();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ok", failures,
        failures == 1 ? "" : "s");
    return failures != 0;
}
