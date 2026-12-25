// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: xhci_poll against the xHCI + USB device simulator, with the HID
// decoder and the Trestle virtio-input class wired on the end, as in
// board_rpi.c.
#include "sim_xhci.h"
#include "xhci_poll.h"
#include "usb_hid.h"

static xhci g_x;
static int alive_eps(const xhci *x) { int n = 0; for (unsigned i = 0; i < XHCI_MAX_INTR; i++) n += x->intr[i].alive; return n; }                                        // static: stays below 64 GiB (-no-pie)
#define DMA_OFF 0x1000000000ull
#define BASE    0x1f00200000ull

// Boot keyboard: 1 interface, IN endpoint 0x81, 8 bytes.
static const uint8_t kbd_cfg[] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 1, 1, 0,
    9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0,
    7, 5, 0x81, 3, 8, 0, 10 };
// Boot mouse on endpoint 0x81 too (different device).
static const uint8_t mouse_cfg[] = {
    9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 1, 2, 0,
    9, 0x21, 0x11, 1, 0, 1, 0x22, 52, 0,
    7, 5, 0x81, 3, 4, 0, 10 };
// Composite wireless dongle: keyboard iface 0 (ep 0x81) + mouse iface 1 (ep 0x82).
static const uint8_t combo_cfg[] = {
    9, 2, 59, 0, 2, 1, 0, 0xa0, 50,
    9, 4, 0, 0, 1, 3, 1, 1, 0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0, 7, 5, 0x81, 3, 8, 0, 8,
    9, 4, 1, 0, 1, 3, 1, 2, 0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 52, 0, 7, 5, 0x82, 3, 4, 0, 8 };
static const uint8_t hub_cfg[] = {
    9, 2, 25, 0, 1, 1, 0, 0xe0, 0,
    9, 4, 0, 0, 1, 9, 0, 0, 0, 7, 5, 0x81, 3, 1, 0, 12 };

static void devdesc(uint8_t *d, uint8_t cls, uint8_t mps0, uint16_t vid, uint16_t pid)
{
    memset(d, 0, 18);
    d[0] = 18; d[1] = 1; d[2] = 0x00; d[3] = 0x02; d[4] = cls; d[7] = mps0;
    d[8] = (uint8_t)vid; d[9] = (uint8_t)(vid >> 8); d[10] = (uint8_t)pid; d[11] = (uint8_t)(pid >> 8);
    d[17] = 1;
}

// ---- report capture, plus the HID -> virtio-input path ----------------------
typedef struct { int kind, n; uint8_t data[64][16]; unsigned len[64]; } cap_t;
static cap_t g_cap;
static void cb(void *ctx, int kind, const u8 *data, u32 len)
{
    cap_t *c = ctx;
    if (c->n < 64) { c->kind = kind; if (len) memcpy(c->data[c->n], data, len); c->len[c->n] = len; c->n++; }
}

static int poll_all(xhci *x) { g_cap.n = 0; return (int)xhci_poll(x, cb, &g_cap); }

static sim_usb mk(int speed, const uint8_t *cfg, unsigned len, uint8_t cls, uint8_t mps0, uint16_t pid)
{
    sim_usb u; memset(&u, 0, sizeof(u));
    u.speed = speed; u.cfg_desc = cfg; u.cfg_len = len;
    devdesc(u.dev_desc, cls, mps0, 0x046d, pid);
    return u;
}

static void t_basic(unsigned csz)
{
    sim_xhci *sim;
    sim_usb kbd = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0xc31c);       // LS keyboard
    sim_usb mouse = mk(1, mouse_cfg, sizeof(mouse_cfg), 0, 64, 0xc077);// FS mouse, EP0 = 64
    sim_usb combo = mk(4, combo_cfg, sizeof(combo_cfg), 0, 9, 0xc52b); // SS composite dongle
    sim_usb hub = mk(3, hub_cfg, sizeof(hub_cfg), 9, 64, 0x0101);      // HS hub: no class requests
    int rc;

    printf("xhci: LS keyboard, FS mouse (EP0 resize), SS composite, hub  [%u-byte contexts]\n", csz);
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, csz, 1, 3);                       // DWC3, 3 scratchpads
    kbd.stall_set_idle = 1;                                             // exercises stall recovery
    combo.needs_wpr = 1;                                                // exercises warm reset
    sim_xhci_attach(sim, 1, &kbd);
    sim_xhci_attach(sim, 2, &mouse);
    sim_xhci_attach(sim, 3, &combo);
    sim_xhci_attach(sim, 4, &hub);

    g_x.dwc3 = 1;
    rc = xhci_init(&g_x, BASE, DMA_OFF);
    CHECK(rc == 0);
    CHECK(sim_xhci_running(sim));
    CHECK(g_x.csz == csz && g_x.scratch == 3 && g_x.max_ports == 4);
    CHECK(g_x.port_usb3[1] == 0 && g_x.port_usb3[2] == 0 && g_x.port_usb3[3] == 1 && g_x.port_usb3[4] == 1);

    rc = xhci_enumerate(&g_x);
    CHECK(rc == 4);                                                      // kbd + mouse + 2 on the dongle
    CHECK(alive_eps(&g_x) == 4);
    CHECK(sim_xhci_slots_in_use(sim) == 3);                              // hub's slot was released
    CHECK(sim_xhci_cmd_count(sim, 10) == 1);                             // exactly one Disable Slot (the hub)

    CHECK(sim_xhci_configured(sim, 1) == 1 && sim_xhci_configured(sim, 2) == 1 && sim_xhci_configured(sim, 3) == 1);
    CHECK(sim_xhci_boot_protocol(sim, 1, 0) && sim_xhci_boot_protocol(sim, 2, 0));
    CHECK(sim_xhci_boot_protocol(sim, 3, 0) && sim_xhci_boot_protocol(sim, 3, 1));
    CHECK(sim_xhci_set_idle_seen(sim, 1, 0));
    CHECK(sim_xhci_cmd_count(sim, 14) == 2 && sim_xhci_cmd_count(sim, 16) == 2);   // SET_IDLE + the mute hub
    CHECK(sim_xhci_cmd_count(sim, 13) == 1);                                       // only the FS mouse resized EP0
    CHECK(sim_xhci_ep0_mps(sim, 2) == 64 && sim_xhci_ep0_mps(sim, 1) == 8);
    CHECK(sim_xhci_ep_interval(sim, 1, 0x81) == 6);                                // LS 10 ms -> 2^6
    CHECK(sim_xhci_ep_interval(sim, 3, 0x81) == 7);                                // SS bInterval 8 -> 2^7
    CHECK(sim_xhci_ep_interval(sim, 3, 0x82) == 7);
    CHECK(sim_xhci_cmd_count(sim, 12) == 3);                                       // one Configure Endpoint per HID device
    CHECK(g_x.dev[0].vid == 0x046d);

    // Reports reach the callback with the right kind; the endpoint re-arms.
    {
        uint8_t a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
        uint8_t m[3] = { 1, 5, 0xfb };
        uint8_t dk[8] = { 0x02, 0, 0x05, 0, 0, 0, 0, 0 };

        sim_xhci_report(sim, 1, 0x81, a, 8);
        CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_KEYBOARD && g_cap.len[0] == 8 && g_cap.data[0][2] == 0x04);
        sim_xhci_report(sim, 2, 0x81, m, 3);
        CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_MOUSE && g_cap.len[0] == 3 && g_cap.data[0][1] == 5);
        sim_xhci_report(sim, 3, 0x81, dk, 8);                              // dongle keyboard iface
        CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_KEYBOARD && g_cap.data[0][2] == 0x05);
        sim_xhci_report(sim, 3, 0x82, m, 3);                               // dongle mouse iface
        CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_MOUSE);
        CHECK(poll_all(&g_x) == 0);                                        // idle poll is empty
    }
    // Enough reports to wrap the interrupt ring (63 TRBs) and the event ring (256).
    {
        int got = 0, bad = 0;
        for (int i = 0; i < 700; i++) {
            uint8_t r[8] = { 0, 0, (uint8_t)(0x04 + (i % 20)), 0, 0, 0, 0, 0 };

            sim_xhci_report(sim, 1, 0x81, r, 8);
            got += poll_all(&g_x);
            if (g_cap.n != 1 || g_cap.data[0][2] != (uint8_t)(0x04 + (i % 20))) bad++;
        }
        CHECK(got == 700 && bad == 0);
    }
    CHECK(sim_xhci_erdp_ok(sim));                                          // ERDP tracked every event
    CHECK(g_x.dead_eps == 0);
    // A transfer error kills only that endpoint.
    sim_xhci_ep_error(sim, 2, 0x81, 4);                                    // USB transaction error
    poll_all(&g_x);
    CHECK(g_x.dead_eps == 1);
    {
        uint8_t a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
        sim_xhci_report(sim, 1, 0x81, a, 8);
        CHECK(poll_all(&g_x) == 1);                                        // keyboard unaffected
    }
}

static const uint8_t bot_cfg[] = {
    9, 2, 32, 0, 1, 1, 0, 0xc0, 50,
    9, 4, 0, 0, 2, 8, 6, 0x50, 0,
    7, 5, 0x81, 2, 0, 2, 0,
    7, 5, 0x02, 2, 0, 2, 0 };

static void t_short_packet_and_filtering(void)
{
    sim_xhci *sim;
    sim_usb disk1 = mk(3, bot_cfg, sizeof(bot_cfg), 0, 64, 0x5678);
    sim_usb kbd = mk(3, kbd_cfg, sizeof(kbd_cfg), 0, 64, 0x0001);
    sim_usb disk2 = mk(4, bot_cfg, sizeof(bot_cfg), 0, 9, 0x5679);   // second MSC (SS port)
    sim_usb hub = mk(3, hub_cfg, sizeof(hub_cfg), 9, 64, 0x0101);

    printf("xhci: two mass-storage devices bound, hub ignored, short report\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, 32, 0, 0);                           // no DWC3 regs, no scratchpad
    sim_xhci_attach(sim, 1, &disk1);
    sim_xhci_attach(sim, 2, &kbd);
    sim_xhci_attach(sim, 3, &disk2);
    sim_xhci_attach(sim, 4, &hub);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 1);                                      // one HID endpoint
    CHECK(g_x.msc[0].alive && g_x.msc[0].used && g_x.msc[0].gen == 1);
    CHECK(g_x.msc[0].in_dci == 3 && g_x.msc[0].out_dci == 4);
    CHECK(g_x.msc[0].in_mps == 512 && g_x.msc[0].out_mps == 512);
    CHECK(g_x.msc[1].alive && g_x.msc[1].used && g_x.msc[1].gen == 1);
    CHECK(g_x.msc[1].in_dci == 3 && g_x.msc[1].out_dci == 4);
    CHECK(sim_xhci_slots_in_use(sim) == 3);                                // disk1 + keyboard + disk2; hub released
    CHECK(sim_xhci_cmd_count(sim, 10) == 1);                               // Disable Slot: hub only
    CHECK(sim_xhci_ep_interval(sim, 2, 0x81) == 9);                        // HS: bInterval 10 -> 2^9
    {
        uint8_t r[5] = { 0, 0, 0x04, 0, 0 };                               // a short 5-byte report
        sim_xhci_report(sim, 2, 0x81, r, 5);
        CHECK(poll_all(&g_x) == 1 && g_cap.len[0] == 5);
    }
}

static void t_init_errors(void)
{
    sim_xhci *sim;

    printf("xhci: bad controllers are refused\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, 32, 0, 200);                         // needs more scratchpads than the pool has
    (void)sim;
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == XHCI_E_NOMEM);
    CHECK(xhci_init(0, BASE, DMA_OFF) == XHCI_E_NOTXHCI);
    CHECK(xhci_enumerate(&g_x) == XHCI_E_NODEV);                           // never started
    CHECK(xhci_poll(&g_x, cb, &g_cap) == 0);
}


// Settle time for a connect: the driver debounces for 100 ms.
static void settle(sim_xhci *sim, xhci *x)
{
    (void)sim;
    poll_all(x);
    ht_advance_us(60000);
    poll_all(x);
    ht_advance_us(60000);
    poll_all(x);
}

static void t_hotplug(void)
{
    sim_xhci *sim;
    sim_usb kbd = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0xc31c);
    sim_usb bad = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0x0bad);
    sim_usb hub = mk(3, hub_cfg, sizeof(hub_cfg), 9, 64, 0x0101);
    uint8_t a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
    u32 pool_after_first = 0;
    int gone;

    printf("xhci: hot-plug (debounce, unplug, 12 replug cycles, bounce, failed device, hub)\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, 32, 0, 2);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 0);                                      // empty bus at boot

    // Connect: nothing happens until the line has been stable for 100 ms.
    sim_xhci_attach(sim, 1, &kbd);
    poll_all(&g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) == 0 && g_x.port_state[1] == XHCI_PORT_DEBOUNCE);
    ht_advance_us(50000);
    poll_all(&g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) == 0);
    ht_advance_us(60000);
    poll_all(&g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) != 0 && g_x.port_state[1] == XHCI_PORT_HANDLED);
    CHECK(alive_eps(&g_x) == 1 && sim_xhci_configured(sim, 1) == 1);
    sim_xhci_report(sim, 1, 0x81, a, 8);
    CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_KEYBOARD && g_cap.data[0][2] == 0x04);
    pool_after_first = g_x.pool_off;

    // Unplug: the consumer is told the device is gone, the slot is released.
    sim_xhci_detach(sim, 1);
    poll_all(&g_x);
    CHECK(g_cap.n == 1 && g_cap.len[0] == 0 && g_cap.kind == XHCI_KIND_KEYBOARD);
    CHECK(sim_xhci_slots_in_use(sim) == 0 && alive_eps(&g_x) == 0);
    CHECK(g_x.port_state[1] == XHCI_PORT_NONE);
    CHECK(sim_xhci_cmd_count(sim, 10) == 1);

    // Twelve plug/unplug cycles reuse the same pages and slot ids.
    gone = 0;
    for (int i = 0; i < 12; i++) {
        sim_xhci_attach(sim, 1, &kbd);
        settle(sim, &g_x);
        CHECK(sim_xhci_slot_for_port(sim, 1) != 0);
        {
            uint8_t r[8] = { 0, 0, (uint8_t)(0x05 + i), 0, 0, 0, 0, 0 };
            sim_xhci_report(sim, 1, 0x81, r, 8);
            CHECK(poll_all(&g_x) == 1 && g_cap.data[0][2] == (uint8_t)(0x05 + i));
        }
        sim_xhci_detach(sim, 1);
        poll_all(&g_x);
        gone += (g_cap.n == 1 && g_cap.len[0] == 0);
    }
    CHECK(gone == 12);
    CHECK(g_x.pool_off == pool_after_first);                               // no leak across cycles
    CHECK(sim_xhci_slots_in_use(sim) == 0);

    // Unplugged and replugged between two polls: old device torn down, new one enumerated.
    sim_xhci_attach(sim, 1, &kbd);
    settle(sim, &g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) != 0);
    sim_xhci_detach(sim, 1);
    sim_xhci_attach(sim, 1, &kbd);
    poll_all(&g_x);
    CHECK(g_cap.n == 1 && g_cap.len[0] == 0);                              // old keyboard gone
    CHECK(sim_xhci_slot_for_port(sim, 1) == 0 && g_x.port_state[1] == XHCI_PORT_DEBOUNCE);
    settle(sim, &g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) != 0);
    sim_xhci_report(sim, 1, 0x81, a, 8);
    CHECK(poll_all(&g_x) == 1);
    sim_xhci_detach(sim, 1);
    poll_all(&g_x);

    // A connector that bounces never reaches enumeration.
    {
        int enables = sim_xhci_cmd_count(sim, 9);

        sim_xhci_attach(sim, 2, &kbd);
        poll_all(&g_x);
        ht_advance_us(30000);
        sim_xhci_detach(sim, 2);
        poll_all(&g_x);
        ht_advance_us(300000);
        poll_all(&g_x);
        CHECK(sim_xhci_cmd_count(sim, 9) == enables);
        CHECK(g_x.port_state[2] == XHCI_PORT_NONE);
    }

    // A device that fails to configure: slot released, not retried.
    bad.fail_config = 1;
    sim_xhci_attach(sim, 1, &bad);
    settle(sim, &g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) == 0 && sim_xhci_slots_in_use(sim) == 0);
    {
        int enables = sim_xhci_cmd_count(sim, 9);

        for (int i = 0; i < 20; i++) { ht_advance_us(100000); poll_all(&g_x); }
        CHECK(sim_xhci_cmd_count(sim, 9) == enables);                      // no retry storm
    }
    sim_xhci_detach(sim, 1);
    poll_all(&g_x);
    sim_xhci_attach(sim, 1, &kbd);                                         // a good one afterwards
    settle(sim, &g_x);
    CHECK(sim_xhci_slot_for_port(sim, 1) != 0);
    sim_xhci_detach(sim, 1);
    poll_all(&g_x);

    // A hub is ignored, and unplugging it resets the port.
    sim_xhci_attach(sim, 2, &hub);
    settle(sim, &g_x);
    CHECK(sim_xhci_slots_in_use(sim) == 0 && g_x.port_state[2] == XHCI_PORT_HANDLED);
    sim_xhci_detach(sim, 2);
    poll_all(&g_x);
    CHECK(g_x.port_state[2] == XHCI_PORT_NONE);
    CHECK(sim_xhci_erdp_ok(sim));
}

// The Pi 4B shape: every USB 2 device sits behind one HS hub.
static void t_hub(unsigned csz, int hub_speed)
{
    sim_xhci *sim;
    sim_usb hub = mk(hub_speed, hub_cfg, sizeof(hub_cfg), 9, 64, 0x0101);
    sim_usb kbd = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0xc31c);       // LS
    sim_usb mouse = mk(1, mouse_cfg, sizeof(mouse_cfg), 0, 64, 0xc077);// FS
    sim_usb disk = mk(hub_speed, bot_cfg, sizeof(bot_cfg), 0, 64, 0x5678);
    uint8_t a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };
    u32 pool;

    printf("xhci: hub with keyboard, mouse, disk; hot-plug behind it  [%u, hub speed %d]\n", csz, hub_speed);
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, csz, 0, 31);                     // VL805-like scratchpads
    hub.hub_ports = 4;
    sim_xhci_attach(sim, 1, &hub);
    sim_xhci_hub_attach(sim, 1, &kbd);
    sim_xhci_hub_attach(sim, 3, &mouse);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 2);
    CHECK(sim_xhci_slots_in_use(sim) == 3 && alive_eps(&g_x) == 2);
    sim_xhci_report(sim, SIM_HUB_PORT(1), 0x81, a, 8);
    CHECK(poll_all(&g_x) == 1 && g_cap.kind == XHCI_KIND_KEYBOARD && g_cap.data[0][2] == 0x04);

    // Hot-plug a disk into the hub: scan, debounce, enumerate.
    sim_xhci_hub_attach(sim, 4, &disk);
    for (int i = 0; i < 4; i++) { ht_advance_us(260000); poll_all(&g_x); }
    CHECK(sim_xhci_slot_for_port(sim, SIM_HUB_PORT(4)) != 0 && g_x.msc[0].alive);

    // Unplug and replug the keyboard: no pool growth.
    pool = g_x.pool_off;
    for (int i = 0; i < 6; i++) {
        sim_xhci_hub_detach(sim, 1);
        ht_advance_us(260000);
        poll_all(&g_x);
        CHECK(sim_xhci_slot_for_port(sim, SIM_HUB_PORT(1)) == 0);
        sim_xhci_hub_attach(sim, 1, &kbd);
        for (int k = 0; k < 3; k++) { ht_advance_us(260000); poll_all(&g_x); }
        CHECK(sim_xhci_slot_for_port(sim, SIM_HUB_PORT(1)) != 0);
    }
    CHECK(g_x.pool_off == pool);

    // Pulling the hub takes everything behind it.
    sim_xhci_detach(sim, 1);
    poll_all(&g_x);
    CHECK(sim_xhci_slots_in_use(sim) == 0 && alive_eps(&g_x) == 0 && !g_x.msc[0].alive);
}

// Worst case for the page pool: VL805 scratchpads, a hub, four disks, kbd, mouse.
static void t_hub_full(void)
{
    sim_xhci *sim;
    sim_usb hub = mk(3, hub_cfg, sizeof(hub_cfg), 9, 64, 0x0101);
    sim_usb kbd = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0xc31c);
    sim_usb mouse = mk(1, mouse_cfg, sizeof(mouse_cfg), 0, 64, 0xc077);
    sim_usb d[4];

    printf("xhci: hub + four disks + keyboard + mouse fit the page pool\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, 64, 0, 31);
    hub.hub_ports = 4;
    sim_xhci_attach(sim, 1, &hub);
    sim_xhci_hub_attach(sim, 1, &kbd);
    sim_xhci_hub_attach(sim, 2, &mouse);
    for (int i = 0; i < 4; i++)
        d[i] = mk(3, bot_cfg, sizeof(bot_cfg), 0, 64, (uint16_t)(0x5000 + i));
    sim_xhci_hub_attach(sim, 3, &d[0]);
    sim_xhci_hub_attach(sim, 4, &d[1]);
    sim_xhci_attach(sim, 3, &d[2]);
    sim_xhci_attach(sim, 4, &d[3]);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0);
    CHECK(xhci_enumerate(&g_x) == 2);
    for (int i = 0; i < 4; i++)
        CHECK(g_x.msc[i].alive);
}

#include "virtio_input.h"
static trestle_virtio_input g_kb;
static int g_ev_n; static uint16_t g_ev_type[32], g_ev_code[32];
static void to_virtio(void *c, u16 t, u16 code, u32 v)
{
    (void)c;
    trestle_virtio_input_send(&g_kb, t, code, v);
    if (g_ev_n < 32) { g_ev_type[g_ev_n] = t; g_ev_code[g_ev_n] = code; g_ev_n++; }
    (void)v;
}

static void t_end_to_end_typing(void)
{
    sim_xhci *sim;
    sim_usb kbd = mk(2, kbd_cfg, sizeof(kbd_cfg), 0, 8, 0xc31c);
    hid_kbd_state ks;
    // "hi": h = usage 0x0b, i = 0x0c
    uint8_t seq[][8] = { { 0, 0, 0x0b, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0, 0, 0 },
                         { 0x02, 0, 0x0c, 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0, 0, 0, 0 } };

    printf("xhci -> HID -> virtio-input: typing 'h' then shift+'i'\n");
    ht_reset();
    memset(&g_x, 0, sizeof(g_x));
    sim = sim_xhci_new(BASE, DMA_OFF, 64, 0, 0);
    sim_xhci_attach(sim, 1, &kbd);
    CHECK(xhci_init(&g_x, BASE, DMA_OFF) == 0 && xhci_enumerate(&g_x) == 1);
    CHECK(trestle_virtio_input_init(&g_kb, "HackintARM USB Keyboard", 1, 1) == TRESTLE_OK);
    hid_kbd_init(&ks);
    g_ev_n = 0;
    for (unsigned i = 0; i < 4; i++) {
        sim_xhci_report(sim, 1, 0x81, seq[i], 8);
        poll_all(&g_x);
        for (int k = 0; k < g_cap.n; k++)
            hid_kbd_report(&ks, g_cap.data[k], g_cap.len[k], to_virtio, 0);
    }
    // h down, syn | h up, syn | shift down, i down, syn | i up, shift up, syn  (10 events)
    CHECK(g_ev_n == 10);
    CHECK(g_ev_code[0] == 35 && g_ev_type[0] == 1);                        // KEY_H
    CHECK(g_ev_code[2] == 35 && g_ev_code[3] == 0);                        // H up, SYN
    CHECK(g_ev_code[4] == 42);                                             // LShift
    CHECK(g_ev_code[5] == 23);                                             // KEY_I
    CHECK(g_kb.count == 10);                                               // queued for the guest
}

int main(void)
{
    t_basic(32);
    t_basic(64);
    t_short_packet_and_filtering();
    t_init_errors();
    t_hub(32, 3);
    t_hub(64, 3);
    t_hub(32, 1);
    t_hub_full();
    t_hotplug();
    t_end_to_end_typing();
    printf("%s (%d failure%s)\n", ht_failures ? "FAILED" : "ok", ht_failures, ht_failures == 1 ? "" : "s");
    return ht_failures != 0;
}
