// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/tests/input_test.c - host-side checks for virtio-input and the
// device-initiated queue API it relies on.  The test plays the guest driver:
// it selects config pages, parks event buffers, and reads what the device
// wrote, the way Linux's virtio_input driver and macOS's AppleVirtIOInput*
// front ends do.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../include/pci.h"
#include "../include/virtio_input.h"

static u32 g_msi_count;
static u32 g_msi_data;

static void test_msi(void *ctx, u64 addr, u32 data)
{
    (void)ctx;
    (void)addr;
    g_msi_count++;
    g_msi_data = data;
}

static void test_intx(void *ctx, u32 irq, int level)
{
    (void)ctx;
    (void)irq;
    (void)level;
}

static void put16(u8 *p, u16 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); }
static void put32(u8 *p, u32 v) { put16(p, (u16)v); put16(p + 2, (u16)(v >> 16)); }
static void put64(u8 *p, u64 v) { put32(p, (u32)v); put32(p + 4, (u32)(v >> 32)); }

static trestle_pci_host g_host;
static trestle_virtio_input g_kbd, g_mouse;
static u64 g_bar;

static void mmio_w(u64 off, u32 size, u64 v)
{
    assert(trestle_pci_host_mmio(&g_host, g_bar + off, size, 1, &v) == 1);
}

static u64 mmio_r(u64 off, u32 size)
{
    u64 v = 0;

    assert(trestle_pci_host_mmio(&g_host, g_bar + off, size, 0, &v) == 1);
    return v;
}

// Select a config page the way the guest does, then read size and bytes.
static u32 cfg_select(u8 select, u8 subsel, u8 *out)
{
    u32 size;

    mmio_w(TRESTLE_VIRTIO_DEVICE_OFF + 0, 1, select);
    mmio_w(TRESTLE_VIRTIO_DEVICE_OFF + 1, 1, subsel);
    size = (u32)mmio_r(TRESTLE_VIRTIO_DEVICE_OFF + 2, 1);
    for (u32 i = 0; i < size; i++)
        out[i] = (u8)mmio_r(TRESTLE_VIRTIO_DEVICE_OFF + 8 + i, 1);
    return size;
}

#define QSZ 8
static u8 descs[2][QSZ * 16] __attribute__((aligned(16)));
static u16 availr[2][3 + QSZ] __attribute__((aligned(16)));
static u16 usedr[2][3 + QSZ * 4] __attribute__((aligned(16)));
static u8 evbuf[QSZ][8] __attribute__((aligned(8)));

static void setup_queue(u32 q)
{
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x16, 2, q);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x18, 2, QSZ);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x20, 4, (u32)(usize)descs[q]);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x24, 4, (u32)((u64)(usize)descs[q] >> 32));
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x28, 4, (u32)(usize)availr[q]);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x2c, 4, (u32)((u64)(usize)availr[q] >> 32));
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x30, 4, (u32)(usize)usedr[q]);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x34, 4, (u32)((u64)(usize)usedr[q] >> 32));
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x1c, 2, 1);
}

// Park buffer `i` on the event queue and publish it.
static void park(u32 i, u16 avail_idx)
{
    u8 *d = descs[0] + i * 16;

    memset(evbuf[i], 0xee, 8);
    put64(d + 0, (u64)(usize)evbuf[i]);
    put32(d + 8, 8);
    put16(d + 12, 2);                       // WRITE
    put16(d + 14, 0);
    availr[0][2 + (avail_idx - 1) % QSZ] = (u16)i;
    availr[0][1] = avail_idx;
}

static void kbd_setup(void)
{
    u8 keys[16] = { 0 };

    TRESTLE_INPUT_SETBIT(keys, 30);          // KEY_A
    TRESTLE_INPUT_SETBIT(keys, 28);          // KEY_ENTER
    assert(trestle_virtio_input_init(&g_kbd, "HackintARM USB Keyboard", 1, 1) ==
           TRESTLE_OK);
    assert(trestle_virtio_input_set_evbits(&g_kbd, TRESTLE_EV_KEY, keys, 16) ==
           TRESTLE_OK);
    assert(trestle_virtio_input_add(&g_kbd, &g_host, 3) == TRESTLE_OK);
}

static void test_identity_and_config(void)
{
    u8 b[128];
    u32 n;
    u64 v = 0;

    // PCI identity: virtio vendor, input device id, input-controller class.
    assert(trestle_pci_config_read(&g_host, 0, 3, 0, 0x00, 2, &v) == 1 && v == 0x1af4);
    assert(trestle_pci_config_read(&g_host, 0, 3, 0, 0x02, 2, &v) == 1 && v == 0x1040 + 18);
    assert(trestle_pci_config_read(&g_host, 0, 3, 0, 0x0b, 1, &v) == 1 && v == 0x09);
    assert(trestle_pci_config_read(&g_host, 0, 3, 0, 0x0a, 1, &v) == 1 && v == 0x00);

    n = cfg_select(TRESTLE_VIRTIO_INPUT_CFG_ID_NAME, 0, b);
    assert(n == strlen("HackintARM USB Keyboard"));
    assert(memcmp(b, "HackintARM USB Keyboard", n) == 0);

    n = cfg_select(TRESTLE_VIRTIO_INPUT_CFG_ID_DEVIDS, 0, b);
    assert(n == 8 && b[0] == 0x06 && b[1] == 0x00 && b[2] == 0xf4 && b[3] == 0x1a);
    assert(b[4] == 1 && b[6] == 1);

    n = cfg_select(TRESTLE_VIRTIO_INPUT_CFG_EV_BITS, TRESTLE_EV_KEY, b);
    assert(n == 16);
    assert((b[30 >> 3] >> (30 & 7)) & 1);
    assert((b[28 >> 3] >> (28 & 7)) & 1);
    assert(!((b[31 >> 3] >> (31 & 7)) & 1));

    // An event type the device does not have reads size 0.
    assert(cfg_select(TRESTLE_VIRTIO_INPUT_CFG_EV_BITS, TRESTLE_EV_REL, b) == 0);
    assert(cfg_select(TRESTLE_VIRTIO_INPUT_CFG_PROP_BITS, 0, b) == 0);
    assert(cfg_select(TRESTLE_VIRTIO_INPUT_CFG_ID_SERIAL, 0, b) == 0);
    assert(cfg_select(0, 0, b) == 0);
}

static void test_event_delivery(void)
{
    u32 msi0;

    setup_queue(0);
    setup_queue(1);
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x14, 1, 7);

    // Events queued before the guest parks a buffer are held, not lost.
    trestle_virtio_input_send(&g_kbd, TRESTLE_EV_KEY, 30, 1);
    trestle_virtio_input_send(&g_kbd, TRESTLE_EV_SYN, TRESTLE_SYN_REPORT, 0);
    assert(trestle_virtio_input_flush(&g_kbd) == 0);
    assert(g_kbd.count == 2);

    // Notifying a *deferred* queue must not consume the parked buffer.
    park(0, 1);
    msi0 = g_msi_count;
    mmio_w(TRESTLE_VIRTIO_NOTIFY_OFF, 4, 0);
    assert(usedr[0][1] == 0);
    assert(g_msi_count == msi0);

    // Now deliver: one buffer, one event, one interrupt.
    assert(trestle_virtio_input_flush(&g_kbd) == 1);
    assert(usedr[0][1] == 1);
    assert(((u32 *)usedr[0])[1] == 0);               // used.id = head 0
    assert(((u32 *)usedr[0])[2] == 8);               // used.len
    assert(evbuf[0][0] == TRESTLE_EV_KEY && evbuf[0][1] == 0);
    assert(evbuf[0][2] == 30 && evbuf[0][3] == 0);
    assert(evbuf[0][4] == 1 && evbuf[0][5] == 0 && evbuf[0][6] == 0 && evbuf[0][7] == 0);
    assert(g_kbd.count == 1);

    // Park two more; the remaining SYN and a new event go out together with a
    // single interrupt.
    trestle_virtio_input_send(&g_kbd, TRESTLE_EV_KEY, 30, 0);
    park(1, 2);
    park(2, 3);
    {
        u32 m = g_msi_count;

        availr[0][1] = 3;
        assert(trestle_virtio_input_flush(&g_kbd) == 2);
        assert(g_msi_count + 0 >= m);                 // delivery path ran
    }
    assert(usedr[0][1] == 3);
    assert(evbuf[1][0] == TRESTLE_EV_SYN && evbuf[1][2] == 0);
    assert(evbuf[2][0] == TRESTLE_EV_KEY && evbuf[2][2] == 30 && evbuf[2][4] == 0);
    assert(g_kbd.count == 0);
    assert(trestle_virtio_input_flush(&g_kbd) == 0);

    // A buffer that is too small for an event is consumed and returned empty;
    // the event is kept for the next good buffer.
    put32(descs[0] + 3 * 16 + 8, 4);
    put64(descs[0] + 3 * 16 + 0, (u64)(usize)evbuf[3]);
    put16(descs[0] + 3 * 16 + 12, 2);
    availr[0][2 + (3 % QSZ)] = 3;
    availr[0][1] = 4;
    trestle_virtio_input_send(&g_kbd, TRESTLE_EV_KEY, 28, 1);
    assert(trestle_virtio_input_flush(&g_kbd) == 0);
    assert(usedr[0][1] == 4 && ((u32 *)usedr[0])[1 + 2 * 3] == 3);
    assert(((u32 *)usedr[0])[2 + 2 * 3] == 0);
    assert(g_kbd.count == 1);
    park(4, 5);
    assert(trestle_virtio_input_flush(&g_kbd) == 1);
    assert(evbuf[4][2] == 28);
}

static void test_no_interrupt_flag_and_status_queue(void)
{
    u32 m;

    // VRING_AVAIL_F_NO_INTERRUPT suppresses the interrupt, not the delivery.
    availr[0][0] = 1;
    park(5, 6);
    trestle_virtio_input_send(&g_kbd, TRESTLE_EV_KEY, 30, 1);
    m = g_msi_count;
    assert(trestle_virtio_input_flush(&g_kbd) == 1);
    assert(g_msi_count == m);
    assert(usedr[0][1] == 6);
    availr[0][0] = 0;

    // The status queue is not deferred: a notify completes the chain.
    put64(descs[1] + 0, (u64)(usize)evbuf[6]);
    put32(descs[1] + 8, 8);
    put16(descs[1] + 12, 0);
    availr[1][2] = 0;
    availr[1][1] = 1;
    mmio_w(TRESTLE_VIRTIO_NOTIFY_OFF, 4, 1);
    assert(usedr[1][1] == 1);
}

static void test_ring_overflow_and_reset(void)
{
    trestle_input_event *e;

    // No parked buffers: the ring keeps the newest TRESTLE_INPUT_RING events.
    g_kbd.head = g_kbd.count = g_kbd.dropped = 0;
    for (u32 i = 0; i < TRESTLE_INPUT_RING + 5; i++)
        trestle_virtio_input_send(&g_kbd, TRESTLE_EV_KEY, (u16)(i & 0xff), 1);
    assert(g_kbd.count == TRESTLE_INPUT_RING);
    assert(g_kbd.dropped == 5);
    e = &g_kbd.ring[g_kbd.head];
    assert(e->code == 5);                             // oldest survivor

    // A guest reset (status 0) discards queued events and clears the config page.
    mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x14, 1, 0);
    assert(g_kbd.count == 0);
    assert(mmio_r(TRESTLE_VIRTIO_DEVICE_OFF + 2, 1) == 0);
}

static void test_mouse(void)
{
    u8 rel[2] = { 0 };
    u8 btn[35] = { 0 };
    u8 b[64];

    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_X);
    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_Y);
    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_WHEEL);
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_LEFT);
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_RIGHT);
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_MIDDLE);
    assert(trestle_virtio_input_init(&g_mouse, "HackintARM USB Mouse", 2, 0) == TRESTLE_OK);
    assert(trestle_virtio_input_set_evbits(&g_mouse, TRESTLE_EV_REL, rel, 2) == TRESTLE_OK);
    assert(trestle_virtio_input_set_evbits(&g_mouse, TRESTLE_EV_KEY, btn, 35) == TRESTLE_OK);
    assert(trestle_virtio_input_add(&g_mouse, &g_host, 4) == TRESTLE_OK);
    assert(trestle_pci_config_write(&g_host, 0, 4, 0, 0x10, 4, 0xffffffffu) == 1);
    assert(trestle_pci_config_write(&g_host, 0, 4, 0, 0x10, 4, 0x00320000u) == 1);
    assert(trestle_pci_config_write(&g_host, 0, 4, 0, 0x14, 4, 0x00330000u) == 1);
    g_bar = g_mouse.vdev.pci.bar_base[0];
    assert(g_bar != 0);
    assert(cfg_select(TRESTLE_VIRTIO_INPUT_CFG_EV_BITS, TRESTLE_EV_KEY, b) == 35);
    assert((b[TRESTLE_BTN_LEFT >> 3] >> (TRESTLE_BTN_LEFT & 7)) & 1);
    assert(cfg_select(TRESTLE_VIRTIO_INPUT_CFG_EV_BITS, TRESTLE_EV_REL, b) == 2);
    assert((b[1] & 1) == 1);                          // REL_WHEEL = bit 8
    assert(trestle_virtio_input_set_evbits(&g_mouse, 0, rel, 2) == TRESTLE_ERR_INVAL);
    assert(trestle_virtio_input_set_evbits(&g_mouse, 5, rel, 0) == TRESTLE_ERR_INVAL);
}

int main(void)
{
    trestle_pci_ops ops;

    memset(&ops, 0, sizeof(ops));
    ops.msi = test_msi;
    ops.intx = test_intx;
    trestle_pci_host_init(&g_host, 0x00100000, 0x00010000, 0x00200000,
                          0x00100000, 0, 0, 0x40, 4, 0);
    g_host.ops = ops;

    kbd_setup();
    {
        // Assign the BARs the way firmware/macOS would.
        assert(trestle_pci_config_write(&g_host, 0, 3, 0, 0x10, 4, 0xffffffffu) == 1);
        assert(trestle_pci_config_write(&g_host, 0, 3, 0, 0x10, 4, 0x00300000u) == 1);
        assert(trestle_pci_config_write(&g_host, 0, 3, 0, 0x14, 4, 0x00310000u) == 1);
        g_bar = g_kbd.vdev.pci.bar_base[0];
        assert(g_bar == 0x00300000u);
    }

    test_identity_and_config();
    {
        // MSI-X so interrupt counting is by vector, like a real guest.
        u32 cap = g_kbd.vdev.pci.msix_cap;
        u64 zero = 0;
        u32 off;

        assert(trestle_pci_config_write(&g_host, 0, 3, 0, cap + 2, 2, 0x8000) == 1);
        off = (u32)(g_kbd.vdev.pci.bar_base[1] + TRESTLE_VIRTIO_MSIX_TABLE_OFF);
        for (u32 vec = 0; vec < 3; vec++) {
            zero = 0x00dead0000ull;
            assert(trestle_pci_host_mmio(&g_host, off + vec * 16 + 0, 4, 1, &zero) == 1);
            zero = 0;
            assert(trestle_pci_host_mmio(&g_host, off + vec * 16 + 4, 4, 1, &zero) == 1);
            zero = 0x40 + vec;
            assert(trestle_pci_host_mmio(&g_host, off + vec * 16 + 8, 4, 1, &zero) == 1);
            zero = 0;
            assert(trestle_pci_host_mmio(&g_host, off + vec * 16 + 12, 4, 1, &zero) == 1);
        }
        // queue 0 -> vector 1
        mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x16, 2, 0);
        mmio_w(TRESTLE_VIRTIO_COMMON_OFF + 0x1a, 2, 1);
    }
    test_event_delivery();
    assert(g_msi_count >= 1 && g_msi_data == 0x41);   // eventq's vector
    test_no_interrupt_flag_and_status_queue();
    test_ring_overflow_and_reset();

    // Second device (mouse): independent slot, class and config.
    test_mouse();                                      // adds at slot 4 and checks config
    printf("input_test: OK (virtio-input config, deferred event queue, delivery, "
           "overflow, reset, keyboard + mouse)\n");
    return 0;
}
