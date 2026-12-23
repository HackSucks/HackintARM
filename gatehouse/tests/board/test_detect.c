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
typedef struct { uint8_t st[4096]; int sl; char str[1024]; int strl; } fdt_b;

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

int main(void)
{
    t_revision();
    t_fdt();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ok", failures, failures == 1 ? "" : "s");
    return failures != 0;
}
