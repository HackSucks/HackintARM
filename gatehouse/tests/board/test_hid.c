// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests: usb_hid report decoding and xHCI descriptor/interval helpers.
#include <stdio.h>
#include <string.h>
#include "usb_hid.h"
#include "xhci_poll.h"

static int failures;
#define CHECK(c) do { if (!(c)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

typedef struct { u16 type[32], code[32]; u32 value[32]; int n; } ev_log;
static void emit(void *c, u16 t, u16 code, u32 v)
{
    ev_log *l = c;
    l->type[l->n] = t; l->code[l->n] = code; l->value[l->n] = v; l->n++;
}

static void t_kbd(void)
{
    hid_kbd_state s; ev_log l;
    u8 a[8] = { 0, 0, 0x04, 0, 0, 0, 0, 0 };            // 'a'
    u8 sa[8] = { 0x02, 0, 0x04, 0, 0, 0, 0, 0 };        // LShift + 'a'
    u8 none[8] = { 0 };
    u8 roll[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };

    printf("keyboard reports\n");
    hid_kbd_init(&s);
    memset(&l, 0, sizeof(l));
    hid_kbd_report(&s, a, 8, emit, &l);
    CHECK(l.n == 2 && l.type[0] == 1 && l.code[0] == 30 && l.value[0] == 1);
    CHECK(l.type[1] == 0 && l.code[1] == 0);            // SYN_REPORT

    // Same report again: nothing.
    l.n = 0; hid_kbd_report(&s, a, 8, emit, &l); CHECK(l.n == 0);

    // Add Shift while 'a' is held: only the modifier changes.
    l.n = 0; hid_kbd_report(&s, sa, 8, emit, &l);
    CHECK(l.n == 2 && l.code[0] == 42 && l.value[0] == 1);

    // Release both at once: key up before modifier up.
    l.n = 0; hid_kbd_report(&s, none, 8, emit, &l);
    CHECK(l.n == 3 && l.code[0] == 30 && l.value[0] == 0 && l.code[1] == 42 && l.value[1] == 0);

    // Shift and a pressed in one report: shift first.
    l.n = 0; hid_kbd_report(&s, sa, 8, emit, &l);
    CHECK(l.n == 3 && l.code[0] == 42 && l.code[1] == 30 && l.value[1] == 1);

    // Rollover error keeps the state (no spurious releases).
    l.n = 0; hid_kbd_report(&s, roll, 8, emit, &l); CHECK(l.n == 0);
    l.n = 0; hid_kbd_report(&s, sa, 8, emit, &l); CHECK(l.n == 0);

    // Short report is padded with zeros: releases everything.
    l.n = 0; hid_kbd_report(&s, none, 2, emit, &l); CHECK(l.n == 3);

    // Unmapped usage (0x01..0x03 are status codes, 0xe8 is beyond the table).
    { u8 odd[8] = { 0, 0, 0x03, 0xe8, 0, 0, 0, 0 }; l.n = 0; hid_kbd_report(&s, odd, 8, emit, &l); CHECK(l.n == 0); }

    // Table spot checks (Linux KEY_* values).
    CHECK(hid_usage_to_key(0x04) == 30 && hid_usage_to_key(0x1d) == 44);   // A, Z
    CHECK(hid_usage_to_key(0x1e) == 2 && hid_usage_to_key(0x27) == 11);    // 1, 0
    CHECK(hid_usage_to_key(0x28) == 28 && hid_usage_to_key(0x29) == 1);    // Enter, Esc
    CHECK(hid_usage_to_key(0x3a) == 59 && hid_usage_to_key(0x45) == 88);   // F1, F12
    CHECK(hid_usage_to_key(0x4f) == 106 && hid_usage_to_key(0x52) == 103); // Right, Up
    CHECK(hid_usage_to_key(0x59) == 79 && hid_usage_to_key(0x62) == 82);   // KP1, KP0
    CHECK(hid_usage_to_key(0x68) == 183 && hid_usage_to_key(0x73) == 194); // F13, F24
    CHECK(hid_usage_to_key(0x00) == 0 && hid_usage_to_key(0xff) == 0);

    // Every letter distinct (catches a transposed table row).
    { u8 seen[256] = { 0 }; int ok = 1;
      for (u8 u = 0x04; u <= 0x1d; u++) { u16 k = hid_usage_to_key(u); if (!k || seen[k]) ok = 0; seen[k] = 1; }
      CHECK(ok); }

    { u8 bm[32] = { 0 }; hid_kbd_keybits(bm, sizeof(bm));
      CHECK((bm[30 >> 3] >> (30 & 7)) & 1);            // KEY_A
      CHECK((bm[125 >> 3] >> (125 & 7)) & 1);          // LGUI
      CHECK((bm[194 >> 3] >> (194 & 7)) & 1);          // F24
      CHECK(!((bm[0] >> 0) & 1)); }                    // KEY_RESERVED never set
}

static void t_mouse(void)
{
    hid_mouse_state s; ev_log l;
    u8 r1[4] = { 0x01, 5, 0xfb, 0 };                   // left down, dx=+5, dy=-5
    u8 r2[3] = { 0x01, 0, 0 };                         // idle with button held
    u8 r3[4] = { 0x00, 0, 0, 0xff };                   // release, wheel -1

    printf("mouse reports\n");
    hid_mouse_init(&s);
    memset(&l, 0, sizeof(l));
    hid_mouse_report(&s, r1, 4, emit, &l);
    CHECK(l.n == 4);
    CHECK(l.type[0] == 1 && l.code[0] == 0x110 && l.value[0] == 1);
    CHECK(l.type[1] == 2 && l.code[1] == 0 && (int)l.value[1] == 5);
    CHECK(l.type[2] == 2 && l.code[2] == 1 && (int)l.value[2] == -5);
    CHECK(l.type[3] == 0);
    l.n = 0; hid_mouse_report(&s, r2, 3, emit, &l); CHECK(l.n == 0);
    l.n = 0; hid_mouse_report(&s, r3, 4, emit, &l);
    CHECK(l.n == 3 && l.code[0] == 0x110 && l.value[0] == 0);
    CHECK(l.type[1] == 2 && l.code[1] == 8 && (int)l.value[1] == -1);
    l.n = 0; hid_mouse_report(&s, r3, 2, emit, &l); CHECK(l.n == 0);   // too short
}

static void t_parse(void)
{
    // Config: 1 interface, boot keyboard, one interrupt-IN endpoint 0x81.
    static const u8 kbd[] = {
        9, 2, 34, 0, 1, 1, 0, 0xa0, 50,
        9, 4, 0, 0, 1, 3, 1, 1, 0,
        9, 0x21, 0x11, 1, 0, 1, 0x22, 63, 0,
        7, 5, 0x81, 3, 8, 0, 10 };
    // Composite: boot keyboard (if 0) + boot mouse (if 1) + a non-boot HID.
    static const u8 combo[] = {
        9, 2, 0, 0, 3, 1, 0, 0xa0, 50,
        9, 4, 0, 0, 1, 3, 1, 1, 0, 7, 5, 0x81, 3, 8, 0, 8,
        9, 4, 1, 0, 1, 3, 1, 2, 0, 7, 5, 0x82, 3, 4, 0, 10,
        9, 4, 2, 0, 1, 3, 0, 0, 0, 7, 5, 0x83, 3, 16, 0, 1 };
    static const u8 hub[] = {
        9, 2, 25, 0, 1, 1, 0, 0xe0, 0,
        9, 4, 0, 0, 1, 9, 0, 0, 0, 7, 5, 0x81, 3, 1, 0, 12 };
    xhci_hid_if h[4]; int is_hub;

    printf("configuration descriptor parsing\n");
    CHECK(xhci_parse_hid(kbd, sizeof(kbd), h, 4, &is_hub) == 1);
    CHECK(h[0].protocol == 1 && h[0].ep_addr == 0x81 && h[0].mps == 8 && h[0].interval == 10);
    CHECK(h[0].config_value == 1 && h[0].iface == 0 && !is_hub);
    CHECK(xhci_parse_hid(combo, sizeof(combo), h, 4, &is_hub) == 2);
    CHECK(h[0].protocol == 1 && h[1].protocol == 2 && h[1].iface == 1 && h[1].ep_addr == 0x82);
    CHECK(xhci_parse_hid(hub, sizeof(hub), h, 4, &is_hub) == 0 && is_hub == 1);
    CHECK(xhci_parse_hid(kbd, 5, h, 4, &is_hub) == 0);                 // truncated
    CHECK(xhci_parse_hid(combo, sizeof(combo), h, 1, &is_hub) == 1);   // max honoured
}

static void t_interval(void)
{
    printf("endpoint interval exponents\n");
    CHECK(xhci_interval_exp(3, 1) == 0 && xhci_interval_exp(3, 4) == 3);   // HS: bInterval-1
    CHECK(xhci_interval_exp(4, 8) == 7);                                    // SS
    CHECK(xhci_interval_exp(1, 10) == 6);                                   // FS 10 ms -> 80 -> 2^6
    CHECK(xhci_interval_exp(2, 8) == 6);                                    // LS 8 ms -> 64
    CHECK(xhci_interval_exp(1, 1) == 3);                                    // clamped to 3
    CHECK(xhci_interval_exp(1, 255) == 10);                                 // clamped to 10
    CHECK(xhci_interval_exp(3, 0) == 0);
}

int main(void)
{
    t_kbd(); t_mouse(); t_parse(); t_interval();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "ok", failures, failures == 1 ? "" : "s");
    return failures != 0;
}
