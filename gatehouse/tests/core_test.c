// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host tests for the freestanding Gatehouse parsers and helpers: config.txt,
// FDT property edits, Mach-O load-command validation, ADT edits and boot_args.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "gh.h"
#include "config.h"

int gh_svc_quantum_ms = 2;

void *gh_memset(void *d, int c, u64 n) { return memset(d, c, (size_t)n); }
void *gh_memcpy(void *d, const void *s, u64 n) { return memcpy(d, s, (size_t)n); }
void *gh_memmove(void *d, const void *s, u64 n) { return memmove(d, s, (size_t)n); }
int gh_memcmp(const void *a, const void *b, u64 n) { return memcmp(a, b, (size_t)n); }
u64 gh_strlen(const char *s) { return strlen(s); }
void gh_log(const char *s) { (void)s; }
void gh_loghex(const char *t, u64 v) { (void)t; (void)v; }
void gh_uart_putc(char c) { (void)c; }
void gh_uart_puts(const char *s) { (void)s; }
void gh_uart_puthex(u64 v) { (void)v; }
void gh_uart_putdec(u64 v) { (void)v; }

static int failures;
#define CHECK(c) do { \
    if (!(c)) { \
        printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        failures++; \
    } \
} while (0)

static void be32(u8 *p, u32 v)
{
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}

static void le32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

// ---- config.txt -----------------------------------------------------------
static void test_config(void)
{
    struct gh_config c;
    const char text[] =
        "# full-line comment\n"
        "boot-log=0 # inline comment\n"
        "boot-logo=yes\r\n"
        "cpus=4\n"
        "bootargs=-v foo#bar\n"
        "picker-timeout=5 # seconds\n"
        "shadow=force\n"
        "unknown-key=1\n"
        "serial=99\n";

    gh_config_defaults(&c);
    CHECK(c.boot_log == 1);
    CHECK(c.picker == 1);
    CHECK(c.boot_chime == 1);
    CHECK(gh_config_parse(&c, text, sizeof(text) - 1) > 0);
    CHECK(c.boot_log == 0);
    CHECK(c.boot_logo == 1);
    CHECK(c.cpus_set && c.cpus == 4);
    CHECK(strcmp(c.bootargs, "-v foo#bar") == 0);
    CHECK(c.picker_timeout == 5);
    CHECK(c.shadow == GH_SHADOW_FORCE);
    CHECK(c.serial == 3);               // out-of-range value ignored
    CHECK(gh_config_parse(0, text, 1) == -1);
}

// ---- FDT ------------------------------------------------------------------
struct fdt_buf {
    u8 b[512];
    size_t n;
};

static void fdt_node_begin(struct fdt_buf *f, const char *name)
{
    size_t len = strlen(name) + 1;
    size_t pad = (len + 3) & ~3u;

    be32(f->b + f->n, 1);               // FDT_BEGIN_NODE
    f->n += 4;
    memset(f->b + f->n, 0, pad);
    memcpy(f->b + f->n, name, len);
    f->n += pad;
}

static void fdt_node_end(struct fdt_buf *f)
{
    be32(f->b + f->n, 2);               // FDT_END_NODE
    f->n += 4;
}

static void fdt_prop(struct fdt_buf *f, u32 nameoff, const void *val, u32 len)
{
    size_t pad = (len + 3) & ~3u;

    be32(f->b + f->n, 3);               // FDT_PROP
    f->n += 4;
    be32(f->b + f->n, len);
    f->n += 4;
    be32(f->b + f->n, nameoff);
    f->n += 4;
    memset(f->b + f->n, 0, pad);
    if (len)
        memcpy(f->b + f->n, val, len);
    f->n += pad;
}

static size_t make_fdt(u8 *out)
{
    struct fdt_buf s;
    const char strings[] = "bootargs\0after\0";
    const u32 off_strings = 40;
    u32 off_struct;
    size_t struct_size;

    memset(&s, 0, sizeof(s));
    fdt_node_begin(&s, "");             // root (depth 1)
    fdt_node_begin(&s, "chosen");       // top-level (depth 2)
    fdt_prop(&s, 0, "abc", 4);          // bootargs before child
    fdt_node_begin(&s, "child");        // depth 3, not patched
    fdt_prop(&s, 0, "xyz", 4);
    fdt_node_end(&s);
    fdt_prop(&s, 9, "1234", 4);         // after property follows a child
    fdt_node_end(&s);
    fdt_node_begin(&s, "other");
    fdt_prop(&s, 0, "zzz", 4);
    fdt_node_end(&s);
    fdt_node_end(&s);
    be32(s.b + s.n, 9);                 // FDT_END
    s.n += 4;
    struct_size = s.n;
    off_struct = off_strings + ((sizeof(strings) + 3u) & ~3u);

    memset(out, 0, 512);
    be32(out + 0, 0xd00dfeedu);
    be32(out + 4, (u32)(off_struct + struct_size));
    be32(out + 8, off_struct);
    be32(out + 12, off_strings);
    be32(out + 16, 40);
    be32(out + 20, 17);
    be32(out + 24, 16);
    be32(out + 28, 0);
    be32(out + 32, (u32)sizeof(strings));
    be32(out + 36, (u32)struct_size);
    memcpy(out + off_strings, strings, sizeof(strings));
    memcpy(out + off_struct, s.b, struct_size);
    return off_struct + struct_size;
}

static void test_fdt(void)
{
    u8 dt[512];
    size_t len = make_fdt(dt);
    u8 bad[512];

    CHECK(gh_fdt_setprop(dt, "chosen", "after", "9999", 4) == 0);
    // The chosen/after value lives in the structure block; locate it.
    {
        int found = 0;
        for (size_t i = 0; i + 4 <= len; i++)
            if (memcmp(dt + i, "9999", 4) == 0) { found = 1; break; }
        CHECK(found);
    }
    // Top-level chosen/bootargs is patched, while the child's own bootargs
    // (same property name at depth 3) is left alone.
    CHECK(gh_fdt_setprop(dt, "chosen", "bootargs", "new!", 4) == 0);
    {
        int top = 0, child = 0;
        for (size_t i = 0; i + 4 <= len; i++) {
            if (memcmp(dt + i, "new!", 4) == 0) top = 1;
            if (memcmp(dt + i, "xyz", 4) == 0) child = 1;
        }
        CHECK(top && child);
    }
    // Wrong length for an existing property is rejected.
    CHECK(gh_fdt_setprop(dt, "chosen", "bootargs", "xy", 3) == -1);
    CHECK(gh_fdt_setprop(dt, "missing", "bootargs", "abc", 4) == -1);
    // A top-level node after another top-level node is still found.
    CHECK(gh_fdt_setprop(dt, "other", "bootargs", "QQQ", 4) == 0);
    // Nested paths patch a child node without touching same-named siblings.
    CHECK(gh_fdt_setprop_path(dt, "chosen/child", "bootargs", "CHLD", 4) == 0);
    {
        int found = 0;
        for (size_t i = 0; i + 4 <= len; i++)
            if (memcmp(dt + i, "CHLD", 4) == 0) { found = 1; break; }
        CHECK(found);
    }
    CHECK(gh_fdt_setprop_path(dt, "chosen/missing", "bootargs", "NOPE", 4) == -1);

    memcpy(bad, dt, len);
    be32(bad + 4, 8);                   // totalsize < header
    CHECK(gh_fdt_setprop(bad, "chosen", "after", "0000", 4) == -1);
    memcpy(bad, dt, len);
    be32(bad + 36, 0xffffffffu);        // struct size outside totalsize
    CHECK(gh_fdt_setprop(bad, "chosen", "after", "0000", 4) == -1);
}

// ---- Mach-O ---------------------------------------------------------------
static void macho_header(u8 *b, u32 ncmds, u32 sizeofcmds)
{
    memset(b, 0, 256);
    le32(b + 0, 0xfeedfacfu);
    le32(b + 4, 0x0100000cu);           // CPU_TYPE_ARM64
    le32(b + 8, 2);
    le32(b + 12, 2);                    // MH_EXECUTE
    le32(b + 16, ncmds);
    le32(b + 20, sizeofcmds);
}

static void macho_segment(u8 *p)
{
    le32(p + 0, 0x19);                  // LC_SEGMENT_64
    le32(p + 4, 72);
    memcpy(p + 8, "__TEXT", 6);
    // vmaddr, vmsize, fileoff, filesize
    p[24] = 0x00; p[25] = 0x10;         // 0x1000
    p[32] = 0x00; p[33] = 0x10;         // vmsize 0x1000
    p[48] = 0x00; p[49] = 0x10;         // filesize 0x1000 (not read by parse)
}

static void test_macho(void)
{
    u8 b[256];
    gh_macho m;

    macho_header(b, 2, 72 + 24);
    macho_segment(b + 32);
    le32(b + 32 + 72 + 0, 0x80000028u); // LC_MAIN
    le32(b + 32 + 72 + 4, 24);
    le32(b + 32 + 72 + 8, 0x100);       // entryoff
    CHECK(gh_macho_parse(&m, b, 128) == 0);
    CHECK(m.link_base == 0x1000);
    CHECK(m.entry == 0x1100);
    CHECK(m.nsegs == 1);

    // Truncated LC_SEGMENT_64 must be rejected before reading its fields.
    macho_header(b, 1, 8);
    le32(b + 32, 0x19);
    le32(b + 36, 8);
    CHECK(gh_macho_parse(&m, b, 40) == -4);

    // Truncated LC_MAIN likewise.
    macho_header(b, 1, 8);
    le32(b + 32, 0x80000028u);
    le32(b + 36, 8);
    CHECK(gh_macho_parse(&m, b, 40) == -4);

    // ncmds larger than the command area must not read past sizeofcmds.
    macho_header(b, 2, 72);
    macho_segment(b + 32);
    CHECK(gh_macho_parse(&m, b, 32 + 72) == -4);
}

// ---- ADT ------------------------------------------------------------------
static size_t adt_prop(u8 *b, size_t off, const char *name, const void *val,
    u32 len)
{
    memset(b + off, 0, 36);
    memcpy(b + off, name, strlen(name));
    le32(b + off + 32, len);
    off += 36;
    memset(b + off, 0, (len + 3) & ~3u);
    memcpy(b + off, val, len);
    return off + ((len + 3) & ~3u);
}

static size_t make_adt(u8 *b)
{
    size_t off = 0;

    memset(b, 0, 512);
    le32(b + 0, 0);                     // root nprops
    le32(b + 4, 1);                     // root nchildren
    off = 8;
    le32(b + off, 1);                   // chosen nprops
    le32(b + off + 4, 0);               // no children
    off += 8;
    off = adt_prop(b, off, "name", "chosen", 7);
    return off;
}

static void test_adt(void)
{
    u8 dt[512];
    u64 size = make_adt(dt);
    const u8 *v = 0;
    u32 vlen = 0;

    CHECK(gh_adt_count_children(dt, size, "") == 1);
    CHECK(gh_adt_count_children(dt, size, "chosen") == 0);
    CHECK(gh_adt_add_property(dt, sizeof(dt), "chosen", "foo", "bar", 4,
        &size) == 0);
    CHECK(gh_adt_get_property(dt, size, "chosen", "foo", &v, &vlen) == 0);
    CHECK(vlen == 4 && memcmp(v, "bar", 4) == 0);
    // Re-adding is a no-op, same-length set edits, different length fails.
    {
        u64 before = size;
        CHECK(gh_adt_add_property(dt, sizeof(dt), "chosen", "foo", "baz", 4,
            &size) == 0);
        CHECK(size == before);
    }
    CHECK(gh_adt_set_property(dt, sizeof(dt), "chosen", "foo", "qux", 4,
        &size) == 0);
    CHECK(gh_adt_get_property(dt, size, "chosen", "foo", &v, &vlen) == 0);
    CHECK(memcmp(v, "qux", 4) == 0);
    CHECK(gh_adt_set_property(dt, sizeof(dt), "chosen", "foo", "longer", 7,
        &size) == -1);
    CHECK(gh_adt_set_property(dt, sizeof(dt), "chosen", "new", "x", 2,
        &size) == 0);
}

// ---- boot_args ------------------------------------------------------------
static void test_bootargs(void)
{
    u8 ba[0x480];
    struct gh_video v;
    char longline[1100];

    memset(&v, 0, sizeof(v));
    v.base = 0x40000000ull;
    v.width = 1920;
    v.height = 1080;
    v.row_bytes = 7680;
    v.depth = 32;
    CHECK(gh_bootargs_build(ba, 0x1000, 0x80000000ull, 0x10000000,
        0x20000000, 0x90000000, 0x80010000, 1234, "a b c", &v) == 0x480);
    CHECK(ba[0] == 2 && ba[1] == 0);    // Revision 2, little-endian
    {
        u64 dtp = 0, flags = 0;
        memcpy(&dtp, ba + 0x60, 8);
        memcpy(&flags, ba + 0x470, 8);
        CHECK(dtp == 0x80010000ull);
        CHECK(flags == 0);
    }
    CHECK(strcmp((char *)ba + 0x6c, "a b c") == 0);

    memset(longline, 'x', sizeof(longline) - 1);
    longline[sizeof(longline) - 1] = 0;
    CHECK(gh_bootargs_build(ba, 0, 0, 0, 0, 0, 0, 0, longline, 0) == 0x480);
    CHECK(((char *)ba)[0x6c + 1023] == 0);

}

int main(void)
{
    test_config();
    test_fdt();
    test_macho();
    test_adt();
    test_bootargs();
    if (failures) {
        printf("core tests: %d failure(s)\n", failures);
        return 1;
    }
    printf("core tests: OK\n");
    return 0;
}
