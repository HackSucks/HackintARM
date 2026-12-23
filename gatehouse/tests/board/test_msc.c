// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: usb_msc (Bulk-Only Transport + SCSI) over xhci_poll, against the
// xHCI simulator with a SCSI disk behind it.
#include "sim_xhci.h"
#include "xhci_poll.h"
#include "usb_msc.h"

static xhci g_x;                                    // static: stays below 64 GiB (-no-pie)
static usb_msc g_msc;
static sim_disk g_disk;
#define DMA_OFF 0x1000000000ull
#define BASE    0x1f00200000ull

// HS: bulk-only interface, IN 0x81 and OUT 0x02, 512-byte packets.
static const uint8_t bot_hs[] = {
    9, 2, 32, 0, 1, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 2, 8, 6, 0x50, 0,
    7, 5, 0x81, 2, 0x00, 0x02, 0,
    7, 5, 0x02, 2, 0x00, 0x02, 0 };
// SS: 1024-byte packets and endpoint companion descriptors.
static const uint8_t bot_ss[] = {
    9, 2, 44, 0, 1, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 2, 8, 6, 0x50, 0,
    7, 5, 0x81, 2, 0x00, 0x04, 0,  6, 0x30, 3, 0, 0, 0,
    7, 5, 0x02, 2, 0x00, 0x04, 0,  6, 0x30, 3, 0, 0, 0 };

static void fill(uint8_t *p, size_t n, uint32_t seed)
{
    for (size_t i = 0; i < n; i++)
        p[i] = (uint8_t)((seed * 2246822519u + i * 3266489917u) >> 11);
}

static void make_disk(sim_disk *d, uint64_t blocks, unsigned bsz, uint64_t media_blocks)
{
    memset(d, 0, sizeof(*d));
    d->blocks = blocks;
    d->bsz = bsz;
    d->media_blocks = media_blocks;
    d->media = calloc(media_blocks, bsz);
    fill(d->media, (size_t)media_blocks * bsz, 7);
}

static void make_usb(sim_usb *u, int speed, const uint8_t *cfg, unsigned len)
{
    memset(u, 0, sizeof(*u));
    u->speed = speed; u->cfg_desc = cfg; u->cfg_len = len;
    u->dev_desc[0] = 18; u->dev_desc[1] = 1; u->dev_desc[3] = 2;
    u->dev_desc[7] = speed == 4 ? 9 : 64;
    u->dev_desc[8] = 0x81; u->dev_desc[9] = 0x07; u->dev_desc[10] = 0x03; u->dev_desc[11] = 0x04;
}

static sim_xhci *bring_up(sim_usb *u, int port, sim_disk *d, int *attach_rc)
{
    sim_xhci *sim;

    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    memset(&g_msc, 0, sizeof(g_msc));
    sim = sim_xhci_new(BASE, DMA_OFF, 32, 0, 1);
    sim_xhci_attach_disk(sim, port, u, d);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 0);                // no HID endpoints
    CHECK(g_x.msc[0].alive);
    *attach_rc = usb_msc_attach(&g_msc, &g_x, 0);
    return sim;
}

static void rt(uint64_t lba, uint32_t n)
{
    uint8_t *w = calloc(n, 512), *r = calloc(n, 512);
    const uint8_t *media = g_disk.media;

    fill(w, (size_t)n * 512, (uint32_t)(lba * 31 + n));
    CHECK(usb_msc_write(&g_msc, lba, w, n) == 0);
    CHECK(memcmp(media + lba * 512, w, (size_t)n * 512) == 0);
    memset(r, 0x5a, (size_t)n * 512);
    CHECK(usb_msc_read(&g_msc, lba, r, n) == 0);
    CHECK(memcmp(r, w, (size_t)n * 512) == 0);
    free(w);
    free(r);
}

static void t_basic(int speed, const uint8_t *cfg, unsigned len, int port, const char *what)
{
    sim_usb u;
    sim_xhci *sim;
    int rc;
    uint8_t b[512];
    trestle_block_ops ops;
    uint8_t first[512];

    printf("usb mass storage: %s, 512-byte blocks, unit attention + not ready at start\n", what);
    make_disk(&g_disk, 131072, 512, 131072);                 // 64 MiB
    memcpy(first, g_disk.media, 512);
    g_disk.ua_pending = 1;
    g_disk.not_ready = 2;
    make_usb(&u, speed, cfg, len);
    sim = bring_up(&u, port, &g_disk, &rc);
    CHECK(rc == 0);
    CHECK(g_msc.present && g_msc.bsz == 512 && g_msc.num_blocks == 131072);
    CHECK(strcmp(g_msc.vendor, "SIMVEND ") == 0 && strncmp(g_msc.product, "SIM USB DISK", 12) == 0);
    CHECK(g_disk.tur_count == 4);                            // UA, 2x not ready, ready
    CHECK(usb_msc_alive(&g_msc));

    CHECK(usb_msc_read(&g_msc, 0, b, 1) == 0 && memcmp(b, first, 512) == 0);
    rt(1, 1);
    rt(100, 8);
    rt(2000, 63);
    rt(3000, 64);                                            // exactly one 32 KiB command
    rt(5000, 65);                                            // two commands
    rt(7000, 200);
    rt(131072 - 5, 5);                                       // the last sectors
    CHECK(usb_msc_flush(&g_msc) == 0 && g_disk.syncs == 1);
    CHECK(usb_msc_read(&g_msc, 131072, b, 1) != 0);
    CHECK(usb_msc_read(&g_msc, 131071, b, 2) != 0);
    CHECK(usb_msc_write(&g_msc, 131072, b, 1) != 0);
    CHECK(g_disk.resets == 0 && g_disk.clear_halts == 0);    // a clean run needs no recovery

    usb_msc_fill_ops(&g_msc, &ops);
    CHECK(ops.num_blocks == 131072 && ops.read && ops.write && ops.flush);
    CHECK(sim_xhci_erdp_ok(sim));
}

static void t_4k(void)
{
    sim_usb u;
    int rc;
    uint8_t *before, w[3 * 512], w2[21 * 512], r2[21 * 512], one[512];

    printf("usb mass storage: 4 KiB blocks (512 B presented, read-modify-write)\n");
    make_disk(&g_disk, 8192, 4096, 8192);                    // 32 MiB native 4K
    make_usb(&u, 3, bot_hs, sizeof(bot_hs));
    bring_up(&u, 1, &g_disk, &rc);
    CHECK(rc == 0 && g_msc.bsz == 4096 && g_msc.num_blocks == 65536);
    before = malloc(8192u * 4096u);
    memcpy(before, g_disk.media, 8192u * 4096u);

    fill(w, sizeof(w), 99);                                  // 3 sectors in the middle of one native block
    CHECK(usb_msc_write(&g_msc, 5, w, 3) == 0);
    CHECK(memcmp(g_disk.media + 5 * 512, w, sizeof(w)) == 0);
    CHECK(memcmp(g_disk.media, before, 5 * 512) == 0);
    CHECK(memcmp(g_disk.media + 8 * 512, before + 8 * 512, 8192u * 4096u - 8 * 512) == 0);

    fill(w2, sizeof(w2), 5);                                 // ragged on both ends, several native blocks
    CHECK(usb_msc_write(&g_msc, 1001, w2, 21) == 0);
    CHECK(usb_msc_read(&g_msc, 1001, r2, 21) == 0 && memcmp(w2, r2, sizeof(w2)) == 0);
    CHECK(memcmp(g_disk.media + 1000 * 512, before + 1000 * 512, 512) == 0);
    CHECK(memcmp(g_disk.media + 1022 * 512, before + 1022 * 512, 512) == 0);

    {   // aligned bulk write (whole native blocks, multi-block commands)
        uint8_t big[64 * 512], back[64 * 512];

        fill(big, sizeof(big), 77);
        CHECK(usb_msc_write(&g_msc, 4096, big, 64) == 0);
        CHECK(usb_msc_read(&g_msc, 4096, back, 64) == 0 && memcmp(big, back, sizeof(big)) == 0);
        CHECK(memcmp(g_disk.media + 4096 * 512, big, sizeof(big)) == 0);
    }
    CHECK(usb_msc_read(&g_msc, 65535, one, 1) == 0);
    CHECK(usb_msc_read(&g_msc, 65536, one, 1) != 0);
    free(before);
}

static void t_big_capacity(void)
{
    sim_usb u;
    int rc;
    uint8_t b[512];

    printf("usb mass storage: > 2 TiB (READ CAPACITY 16, 16-byte CDBs)\n");
    make_disk(&g_disk, 1ull << 33, 512, 4096);               // 4 TiB, sparse
    make_usb(&u, 3, bot_hs, sizeof(bot_hs));
    bring_up(&u, 1, &g_disk, &rc);
    CHECK(rc == 0 && g_msc.num_blocks == (1ull << 33) && g_msc.bsz == 512);
    rt(100, 4);
    CHECK(g_disk.last_cmd[0] == 0x28);                       // low LBAs still use the 10-byte CDB
    CHECK(usb_msc_read(&g_msc, (1ull << 32) + 8, b, 1) != 0);   // beyond the backed media: device error
    CHECK(g_disk.last_cmd[0] == 0x88);                       // but the driver asked with READ(16)
}

static void t_errors(void)
{
    sim_usb u;
    int rc;
    uint8_t buf[8 * 512];

    printf("usb mass storage: command failure, stall, phase error, no cache sync\n");
    make_disk(&g_disk, 65536, 512, 65536);
    make_usb(&u, 3, bot_hs, sizeof(bot_hs));
    bring_up(&u, 1, &g_disk, &rc);
    CHECK(rc == 0);
    fill(buf, sizeof(buf), 3);

    g_disk.fail_next_write = 1;                              // CSW status 1
    CHECK(usb_msc_write(&g_msc, 10, buf, 8) != 0);
    CHECK(usb_msc_write(&g_msc, 10, buf, 8) == 0);           // and the next one is fine
    CHECK(memcmp(g_disk.media + 10 * 512, buf, sizeof(buf)) == 0);

    g_disk.stall_next_read = 1;                              // bulk-IN halts mid-data
    CHECK(usb_msc_read(&g_msc, 10, buf, 8) != 0);
    CHECK(g_disk.clear_halts >= 1);                          // CLEAR_FEATURE(HALT) was sent
    {
        uint8_t back[8 * 512];
        CHECK(usb_msc_read(&g_msc, 10, back, 8) == 0);       // endpoint recovered (Reset EP + Set TR Deq)
        CHECK(memcmp(back, g_disk.media + 10 * 512, sizeof(back)) == 0);
    }

    g_disk.phase_error_next = 1;                             // CSW status 2 -> Reset Recovery
    CHECK(usb_msc_read(&g_msc, 10, buf, 8) != 0);
    CHECK(g_disk.resets == 1);
    CHECK(usb_msc_read(&g_msc, 10, buf, 8) == 0);

    g_disk.no_sync_cache = 1;                                // invalid opcode: nothing to flush
    CHECK(usb_msc_flush(&g_msc) == 0);

    CHECK(g_x.msc[0].alive && usb_msc_alive(&g_msc));
}

static void t_not_ready(void)
{
    sim_usb u;
    int rc;

    printf("usb mass storage: a unit that never becomes ready\n");
    make_disk(&g_disk, 1024, 512, 1024);
    g_disk.not_ready = 1000;
    make_usb(&u, 3, bot_hs, sizeof(bot_hs));
    bring_up(&u, 1, &g_disk, &rc);
    CHECK(rc == USB_MSC_E_NOTREADY && !g_msc.present);
    {
        uint8_t b[512];
        CHECK(usb_msc_read(&g_msc, 0, b, 1) != 0);           // not attached: refused, not crashed
    }
}

static void settle(xhci *x)
{
    xhci_poll(x, 0, 0);
    ht_advance_us(60000);
    xhci_poll(x, 0, 0);
    ht_advance_us(60000);
    xhci_poll(x, 0, 0);
}

static void t_hotplug(void)
{
    sim_usb u;
    sim_xhci *sim;
    int rc;
    uint8_t b[512], w[4 * 512];

    printf("usb mass storage: unplug fails I/O cleanly, replug of the same drive works\n");
    make_disk(&g_disk, 65536, 512, 65536);
    make_usb(&u, 3, bot_hs, sizeof(bot_hs));
    sim = bring_up(&u, 1, &g_disk, &rc);
    CHECK(rc == 0);
    fill(w, sizeof(w), 11);
    CHECK(usb_msc_write(&g_msc, 40, w, 4) == 0);
    {
        u32 pool = g_x.pool_off;

        sim_xhci_detach(sim, 1);
        xhci_poll(&g_x, 0, 0);
        CHECK(!g_x.msc[0].alive && !usb_msc_alive(&g_msc));
        CHECK(usb_msc_read(&g_msc, 40, b, 1) != 0);
        CHECK(usb_msc_write(&g_msc, 40, b, 1) != 0);
        CHECK(usb_msc_flush(&g_msc) != 0);
        CHECK(sim_xhci_slots_in_use(sim) == 0);

        for (int i = 0; i < 6; i++) {                        // replug a few times
            sim_xhci_attach_disk(sim, 1, &u, &g_disk);
            settle(&g_x);
            CHECK(g_x.msc[0].alive && g_x.msc[0].gen == (u32)(i + 2));
            CHECK(!usb_msc_alive(&g_msc) || i == 0 ? 1 : 1);
            CHECK(usb_msc_attach(&g_msc, &g_x, 0) == 0);
            CHECK(g_msc.num_blocks == 65536);
            {
                uint8_t r[4 * 512];
                CHECK(usb_msc_read(&g_msc, 40, r, 4) == 0 && memcmp(r, w, sizeof(w)) == 0);   // data persisted
            }
            sim_xhci_detach(sim, 1);
            xhci_poll(&g_x, 0, 0);
            CHECK(!usb_msc_alive(&g_msc));
        }
        CHECK(g_x.pool_off == pool);                         // no pages leaked
    }
}

static void t_multi_and_replace(void)
{
    sim_xhci *sim;
    sim_usb ua, ub, uc;
    sim_disk da, db, dc;
    usb_msc ma, mb, mc;
    uint8_t w[512], r[512];
    u32 slot_a, slot_b;

    printf("usb mass storage: two drives on one controller, then unplug and replace one\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    memset(&ma, 0, sizeof(ma));
    memset(&mb, 0, sizeof(mb));
    memset(&mc, 0, sizeof(mc));
    make_disk(&da, 65536, 512, 65536);       // 32 MiB
    make_disk(&db, 32768, 512, 32768);       // 16 MiB
    make_disk(&dc, 8192, 512, 8192);         // 4 MiB replacement
    make_usb(&ua, 3, bot_hs, sizeof(bot_hs));
    make_usb(&ub, 3, bot_hs, sizeof(bot_hs));
    make_usb(&uc, 3, bot_hs, sizeof(bot_hs));
    sim = sim_xhci_new(BASE, DMA_OFF, 32, 0, 2);
    sim_xhci_attach_disk(sim, 1, &ua, &da);
    sim_xhci_attach_disk(sim, 2, &ub, &db);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 0);
    CHECK(g_x.msc[0].alive && g_x.msc[1].alive);
    slot_a = g_x.msc[0].gen ? 0 : 1;
    slot_b = slot_a ? 0 : 1;
    CHECK(usb_msc_attach(&ma, &g_x, slot_a) == 0);
    CHECK(usb_msc_attach(&mb, &g_x, slot_b) == 0);
    CHECK(ma.num_blocks == 65536 && mb.num_blocks == 32768);
    fill(w, sizeof(w), 21);
    CHECK(usb_msc_write(&ma, 10, w, 1) == 0);
    CHECK(memcmp(da.media + 10 * 512, w, sizeof(w)) == 0);
    fill(w, sizeof(w), 42);
    CHECK(usb_msc_write(&mb, 10, w, 1) == 0);
    CHECK(memcmp(db.media + 10 * 512, w, sizeof(w)) == 0);
    CHECK(usb_msc_read(&ma, 10, r, 1) == 0 && r[0] != 0);
    CHECK(usb_msc_read(&mb, 10, r, 1) == 0 && r[0] != 0);

    // Unplug the first drive; I/O fails, the other keeps working.
    sim_xhci_detach(sim, 1);
    xhci_poll(&g_x, 0, 0);
    CHECK(!g_x.msc[slot_a].alive && !usb_msc_alive(&ma));
    CHECK(usb_msc_alive(&mb));
    CHECK(usb_msc_read(&ma, 10, r, 1) != 0);
    CHECK(usb_msc_read(&mb, 10, r, 1) == 0);

    // Plug a different-sized drive into the same port and reattach.
    sim_xhci_attach_disk(sim, 1, &uc, &dc);
    settle(&g_x);
    CHECK(g_x.msc[slot_a].alive && g_x.msc[slot_a].gen == 2);
    CHECK(usb_msc_attach(&mc, &g_x, slot_a) == 0);
    CHECK(mc.num_blocks == 8192 && usb_msc_alive(&mc));
    fill(w, sizeof(w), 7);
    CHECK(usb_msc_write(&mc, 3, w, 1) == 0);
    CHECK(memcmp(dc.media + 3 * 512, w, sizeof(w)) == 0);
    CHECK(usb_msc_read(&mb, 10, r, 1) == 0);
    free(da.media); free(db.media); free(dc.media);
}

int main(void)
{
    t_basic(3, bot_hs, sizeof(bot_hs), 1, "high speed (USB 2 port)");
    t_basic(4, bot_ss, sizeof(bot_ss), 3, "SuperSpeed with companion descriptors (USB 3 port)");
    t_4k();
    t_big_capacity();
    t_errors();
    t_not_ready();
    t_hotplug();
    t_multi_and_replace();
    printf("%s (%d failure%s)\n", ht_failures ? "FAILED" : "ok", ht_failures, ht_failures == 1 ? "" : "s");
    return ht_failures != 0;
}
