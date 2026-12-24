// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: rpi_detect (revision-code decode + firmware device tree).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rpi_detect.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// ---- a tiny FDT writer ----
typedef struct { uint8_t st[16384]; int sl; char str[4096]; int strl; } fdt_b;

static void put32(uint8_t *p, uint32_t v) { p[0]=v>>24; p[1]=v>>16; p[2]=v>>8; p[3]=v; }
static void st32(fdt_b *b, uint32_t v) { put32(b->st + b->sl, v); b->sl += 4; }
static void begin(fdt_b *b, const char *name)
{
    int n = (int)strlen(name) + 1;
    st32(b, 1);
    memcpy(b->st + b->sl, name, n);
    memset(b->st + b->sl + n, 0, 4);
    b->sl += (n + 3) & ~3;
}
static void end(fdt_b *b) { st32(b, 2); }
static int stroff(fdt_b *b, const char *n)
{
    int o = b->strl;
    strcpy(b->str + o, n);
    b->strl += (int)strlen(n) + 1;
    return o;
}
static void prop(fdt_b *b, const char *name, const void *d, int len)
{
    st32(b, 3);
    st32(b, len);
    st32(b, stroff(b, name));
    memcpy(b->st + b->sl, d, len);
    memset(b->st + b->sl + len, 0, 4);
    b->sl += (len + 3) & ~3;
}
static void prop_u32(fdt_b *b, const char *n, uint32_t v)
{
    uint8_t t[4]; put32(t, v); prop(b, n, t, 4);
}
static uint8_t *finish(fdt_b *b, size_t *size)
{
    size_t hdr = 40, total;
    uint8_t *o;

    st32(b, 9);
    total = hdr + b->sl + b->strl;
    o = calloc(1, total);
    put32(o, 0xd00dfeed); put32(o + 4, (uint32_t)total);
    put32(o + 8, (uint32_t)hdr); put32(o + 12, (uint32_t)(hdr + b->sl));
    put32(o + 20, 17); put32(o + 24, 16);
    put32(o + 32, (uint32_t)b->strl); put32(o + 36, (uint32_t)b->sl);
    memcpy(o + hdr, b->st, b->sl);
    memcpy(o + hdr + b->sl, b->str, b->strl);
    *size = total;
    return o;
}

static uint8_t *make(const char *root_compat, int rev_present, uint32_t rev,
                     const char *extra_compat, size_t *size)
{
    fdt_b *b = calloc(1, sizeof(*b));
    uint8_t *o;

    begin(b, "");
    prop(b, "compatible", root_compat, (int)strlen(root_compat) + 1 +
         (int)strlen(root_compat + strlen(root_compat) + 1) + 1);
    begin(b, "soc");
    if (extra_compat)
        prop(b, "compatible", extra_compat, (int)strlen(extra_compat) + 1);
    end(b);
    begin(b, "system");
    if (rev_present) {
        prop_u32(b, "linux,revision", rev);
    }
    end(b);
    end(b);
    o = finish(b, size);
    free(b);
    return o;
}

// ---- CPU topology fixtures ----
typedef struct { const char *name; uint32_t reg; const char *status; const char *compat; uint32_t clock; int reg64; } tcpu;

static uint8_t *make_topology(const tcpu *cpus, int ncpus, int with_map, size_t *size)
{
    fdt_b *b = calloc(1, sizeof(*b));
    uint8_t *o;
    static const char root_compat[] = "raspberrypi,5-model-b\0brcm,bcm2712";

    begin(b, "");
    prop(b, "compatible", root_compat, (int)sizeof(root_compat));
    begin(b, "soc");
    end(b);
    begin(b, "system");
    prop_u32(b, "linux,revision", 0xc04170);
    end(b);
    begin(b, "cpus");
    prop_u32(b, "#address-cells", 1);
    prop_u32(b, "#size-cells", 0);
    for (int i = 0; i < ncpus; i++) {
        begin(b, cpus[i].name);
        if (cpus[i].compat)
            prop(b, "compatible", cpus[i].compat, (int)strlen(cpus[i].compat) + 1);
        if (cpus[i].reg64) {
            uint8_t r[8];
            put32(r, 0); put32(r + 4, cpus[i].reg);
            prop(b, "reg", r, 8);
        } else {
            prop_u32(b, "reg", cpus[i].reg);
        }
        if (cpus[i].status)
            prop(b, "status", cpus[i].status, (int)strlen(cpus[i].status) + 1);
        if (cpus[i].clock)
            prop_u32(b, "clock-frequency", cpus[i].clock);
        end(b);
    }
    if (with_map) {
        begin(b, "cpu-map");
        begin(b, "cluster0");
        begin(b, "core0");
        end(b);
        end(b);
        end(b);
    }
    end(b);
    end(b);
    o = finish(b, size);
    free(b);
    return o;
}

static void t_revision(void)
{
    rpi_board b;

    printf("revision codes (Raspberry Pi docs table)\n");
    // Pi 5: 2/4/8/16 GB
    CHECK(rpi_decode_revision(0xb04170, &b) == 0 && b.soc == RPI_SOC_BCM2712 && b.type == RPI_TYPE_5 && b.mem_bytes == 2ull << 30);
    CHECK(rpi_decode_revision(0xc04170, &b) == 0 && b.soc == RPI_SOC_BCM2712 && b.mem_bytes == 4ull << 30);
    CHECK(rpi_decode_revision(0xd04170, &b) == 0 && b.mem_bytes == 8ull << 30);
    CHECK(rpi_decode_revision(0xe04171, &b) == 0 && b.mem_bytes == 16ull << 30 && b.type == RPI_TYPE_5);
    CHECK(rpi_decode_revision(0xe04180, &b) == 0 && b.type == RPI_TYPE_CM5);
    // Pi 4B
    CHECK(rpi_decode_revision(0xc03115, &b) == 0 && b.soc == RPI_SOC_BCM2711 && b.type == RPI_TYPE_4B && b.mem_bytes == 4ull << 30);
    CHECK(rpi_decode_revision(0xd03114, &b) == 0 && b.mem_bytes == 8ull << 30);
    // Not new-style / not 2711/2712
    CHECK(rpi_decode_revision(0x000f, &b) != 0);
    CHECK(rpi_decode_revision(0xa02082, &b) != 0);          // Pi 3, BCM2837
    CHECK(rpi_decode_revision(0xd04170, 0) != 0);
    CHECK(!strcmp(rpi_type_name(RPI_TYPE_5), "Pi 5"));
}

static void t_fdt(void)
{
    rpi_board b;
    size_t n;
    uint8_t *f;

    printf("firmware device tree\n");
    // Pi 5, C0/C1 device tree
    f = make("raspberrypi,5-model-b\0brcm,bcm2712", 1, 0xc04170, "brcm,bcm2712-pinctrl", &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.soc == RPI_SOC_BCM2712 && b.step == RPI_STEP_C && !b.have_d0_compat);
    CHECK(b.have_revision && b.type == RPI_TYPE_5 && b.mem_bytes == 4ull << 30);
    CHECK(rpi_board_supported(&b));
    free(f);

    // Pi 5 16GB, D0 device tree (pinctrl/vc6 compatibles name bcm2712d0)
    f = make("raspberrypi,5-model-b\0brcm,bcm2712", 1, 0xe04171, "brcm,bcm2712d0-pinctrl", &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.soc == RPI_SOC_BCM2712 && b.step == RPI_STEP_D0 && b.have_d0_compat);
    CHECK(b.mem_bytes == 16ull << 30);
    CHECK(rpi_board_supported(&b));
    free(f);

    // Stepping must not be inferred from RAM size: an 8 GB board on the D0 tree.
    f = make("raspberrypi,5-model-b\0brcm,bcm2712", 1, 0xd04170, "brcm,bcm2712d0-vc6", &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0 && b.step == RPI_STEP_D0 && b.mem_bytes == 8ull << 30);
    free(f);

    // No revision node at all: SoC from compatible, RAM unknown.
    f = make("raspberrypi,5-model-b\0brcm,bcm2712", 0, 0, NULL, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0 && b.soc == RPI_SOC_BCM2712 && !b.have_revision && b.mem_bytes == 0);
    free(f);

    // Pi 4: recognised, but no BCM2711 backends in this build.
    f = make("raspberrypi,4-model-b\0brcm,bcm2711", 1, 0xc03115, NULL, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0 && b.soc == RPI_SOC_BCM2711 && b.step == RPI_STEP_UNKNOWN);
    CHECK(!rpi_board_supported(&b));
    free(f);

    // Garbage / truncated / unknown SoC.
    CHECK(rpi_detect_fdt(NULL, 0, &b) != 0);
    f = make("raspberrypi,5-model-b\0brcm,bcm2712", 1, 0xc04170, NULL, &n);
    CHECK(rpi_detect_fdt(f, n / 2, &b) != 0);               // claims more than given
    f[0] ^= 0xff;
    CHECK(rpi_detect_fdt(f, n, &b) != 0);                   // bad magic
    free(f);
    f = make("vendor,board\0vendor,soc", 0, 0, NULL, &n);
    CHECK(rpi_detect_fdt(f, n, &b) != 0 && b.soc == RPI_SOC_UNKNOWN);
    free(f);
}

static void t_topology(void)
{
    rpi_board b;
    size_t n;
    uint8_t *f;
    static const tcpu pi5[] = {
        { "cpu@0",   0x000, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@100", 0x100, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@200", 0x200, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@300", 0x300, 0, "arm,cortex-a76", 2400000000u, 0 },
    };
    static const tcpu linear[] = {
        { "cpu@0", 0, 0, "arm,cortex-a55", 0, 0 },
        { "cpu@1", 1, 0, "arm,cortex-a55", 0, 0 },
        { "cpu@2", 2, 0, "arm,cortex-a55", 0, 0 },
        { "cpu@3", 3, 0, "arm,cortex-a55", 0, 0 },
    };
    static const tcpu hetero[] = {
        { "cpu@0",   0x000, 0, "arm,cortex-a55", 1800000000u, 0 },
        { "cpu@1",   0x001, 0, "arm,cortex-a55", 1800000000u, 0 },
        { "cpu@2",   0x002, 0, "arm,cortex-a55", 1800000000u, 0 },
        { "cpu@3",   0x003, 0, "arm,cortex-a55", 1800000000u, 0 },
        { "cpu@100", 0x100, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@101", 0x101, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@102", 0x102, 0, "arm,cortex-a76", 2400000000u, 0 },
        { "cpu@103", 0x103, 0, "arm,cortex-a76", 2400000000u, 0 },
    };
    static const tcpu mixed[] = {
        { "cpu@0",   0x000, 0, "arm,cortex-a55", 0, 0 },
        { "cpu@1",   0x001, "disabled", "arm,cortex-a55", 0, 0 },
        { "cpu@2",   0x002, 0, "arm,cortex-a55", 0, 0 },
        { "cpu@100", 0x100, 0, "arm,cortex-a76", 0, 1 },
        { "cpu-map", 0x200, 0, "arm,cortex-a76", 0, 0 },
    };
    tcpu many[40];

    printf("CPU topology from firmware FDT\n");

    // Pi 5: four cores whose MPIDR aff1 is 0..3 (each core its own cluster).
    f = make_topology(pi5, 4, 1, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.cpu_topology.count == 4 && b.cpu_topology.cluster_count == 4);
    CHECK(b.cpu_topology.explicit_clusters);
    for (int i = 0; i < 4; i++) {
        CHECK(b.cpu_topology.cpus[i].aff1 == (u32)i);
        CHECK(b.cpu_topology.cpus[i].aff0 == 0);
        CHECK(b.cpu_topology.cpus[i].mpidr == (u32)(i << 8));
        CHECK(b.cpu_topology.cpus[i].clock_hz == 2400000000u);
        CHECK(strstr(b.cpu_topology.cpus[i].compatible, "cortex-a76"));
        CHECK(b.cpu_topology.clusters[i].aff1 == (u32)i);
        CHECK(b.cpu_topology.clusters[i].first == (u32)i);
        CHECK(b.cpu_topology.clusters[i].count == 1);
    }
    free(f);

    // Linear affinities: one implicit cluster, no Apple topology properties.
    f = make_topology(linear, 4, 1, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.cpu_topology.count == 4 && b.cpu_topology.cluster_count == 1);
    CHECK(!b.cpu_topology.explicit_clusters);
    CHECK(b.cpu_topology.clusters[0].aff1 == 0 &&
          b.cpu_topology.clusters[0].first == 0 &&
          b.cpu_topology.clusters[0].count == 4);
    free(f);

    // Heterogeneous: 4 E-cores at aff1=0 + 4 P-cores at aff1=1.
    f = make_topology(hetero, 8, 0, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.cpu_topology.count == 8 && b.cpu_topology.cluster_count == 2);
    CHECK(b.cpu_topology.explicit_clusters);
    CHECK(b.cpu_topology.clusters[0].aff1 == 0 &&
          b.cpu_topology.clusters[0].first == 0 &&
          b.cpu_topology.clusters[0].count == 4);
    CHECK(b.cpu_topology.clusters[1].aff1 == 1 &&
          b.cpu_topology.clusters[1].first == 4 &&
          b.cpu_topology.clusters[1].count == 4);
    CHECK(b.cpu_topology.cpus[4].mpidr == 0x100);
    CHECK(b.cpu_topology.cpus[7].mpidr == 0x103);
    CHECK(b.cpu_topology.cpus[4].clock_hz == 2400000000u);
    CHECK(b.cpu_topology.cpus[0].clock_hz == 1800000000u);
    free(f);

    // Disabled nodes and non-CPU children (cpu-map) are skipped; 64-bit reg.
    f = make_topology(mixed, 5, 0, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.cpu_topology.count == 3);
    CHECK(b.cpu_topology.cpus[0].mpidr == 0x000);
    CHECK(b.cpu_topology.cpus[1].mpidr == 0x002);
    CHECK(b.cpu_topology.cpus[2].mpidr == 0x100);
    CHECK(b.cpu_topology.cluster_count == 2); // aff1=0 and aff1=1
    CHECK(b.cpu_topology.clusters[0].count == 2);
    CHECK(b.cpu_topology.clusters[1].first == 2 && b.cpu_topology.clusters[1].count == 1);
    free(f);

    // More than GH_CPU_MAX CPU nodes: capped at 32.
    for (int i = 0; i < 40; i++) {
        char *name = malloc(16);
        snprintf(name, 16, "cpu@%x", i * 0x100);
        many[i] = (tcpu){ name, (uint32_t)(i * 0x100), 0, "arm,cortex-a76", 0, 0 };
    }
    f = make_topology(many, 40, 0, &n);
    CHECK(rpi_detect_fdt(f, n, &b) == 0);
    CHECK(b.cpu_topology.count == 32 && b.cpu_topology.cluster_count == 32);
    free(f);
    for (int i = 0; i < 40; i++)
        free((char *)many[i].name);
}

int main(void)
{
    t_revision();
    t_fdt();
    t_topology();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ok", failures, failures == 1 ? "" : "s");
    return failures != 0;
}
