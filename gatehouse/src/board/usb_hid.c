// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/usb_hid.c - see usb_hid.h.
#include "usb_hid.h"

#define EV_SYN      0x00
#define EV_KEY      0x01
#define EV_REL      0x02
#define SYN_REPORT  0
#define REL_X       0x00
#define REL_Y       0x01
#define REL_WHEEL   0x08
#define BTN_LEFT    0x110
#define BTN_RIGHT   0x111
#define BTN_MIDDLE  0x112

// Modifier byte, bit 0..7: LCtrl LShift LAlt LGUI RCtrl RShift RAlt RGUI.
static const u16 k_mod_keys[8] = { 29, 42, 56, 125, 97, 54, 100, 126 };

// Usage 0x04.. -> KEY_* (include/uapi/linux/input-event-codes.h), the table
// Linux's hid-input.c uses for the boot keyboard.
static const u8 k_usage_to_key[0x74] = {
    [0x04] = 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,   // a-m
    [0x11] = 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,   // n-z
    [0x1e] = 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,                       // 1-9 0
    [0x28] = 28,                    // Enter
    [0x29] = 1,                     // Esc
    [0x2a] = 14,                    // Backspace
    [0x2b] = 15,                    // Tab
    [0x2c] = 57,                    // Space
    [0x2d] = 12,                    // -
    [0x2e] = 13,                    // =
    [0x2f] = 26,                    // [
    [0x30] = 27,                    // ]
    [0x31] = 43,                    // backslash
    [0x32] = 43,                    // non-US #
    [0x33] = 39,                    // ;
    [0x34] = 40,                    // '
    [0x35] = 41,                    // `
    [0x36] = 51,                    // ,
    [0x37] = 52,                    // .
    [0x38] = 53,                    // /
    [0x39] = 58,                    // Caps Lock
    [0x3a] = 59, 60, 61, 62, 63, 64, 65, 66, 67, 68, 87, 88,       // F1-F12
    [0x46] = 99,                    // PrintScreen (SysRq)
    [0x47] = 70,                    // Scroll Lock
    [0x48] = 119,                   // Pause
    [0x49] = 110,                   // Insert
    [0x4a] = 102,                   // Home
    [0x4b] = 104,                   // Page Up
    [0x4c] = 111,                   // Delete
    [0x4d] = 107,                   // End
    [0x4e] = 109,                   // Page Down
    [0x4f] = 106,                   // Right
    [0x50] = 105,                   // Left
    [0x51] = 108,                   // Down
    [0x52] = 103,                   // Up
    [0x53] = 69,                    // Num Lock
    [0x54] = 98, 55, 74, 78, 96,    // KP / * - + Enter
    [0x59] = 79, 80, 81, 75, 76, 77, 71, 72, 73,                   // KP 1-9
    [0x62] = 82,                    // KP 0
    [0x63] = 83,                    // KP .
    [0x64] = 86,                    // non-US backslash
    [0x65] = 127,                   // Compose
    [0x66] = 116,                   // Power
    [0x67] = 117,                   // KP =
    [0x68] = 183, 184, 185, 186, 187, 188, 189, 190, 191, 192, 193, 194,
};

u16 hid_usage_to_key(u8 usage)
{
    return usage < sizeof(k_usage_to_key) ? k_usage_to_key[usage] : 0;
}

void hid_kbd_keybits(u8 *bitmap, u32 len)
{
    for (u32 u = 0; u < sizeof(k_usage_to_key); u++) {
        u16 k = k_usage_to_key[u];

        if (k && (k >> 3) < len)
            bitmap[k >> 3] |= (u8)(1u << (k & 7));
    }
    for (u32 m = 0; m < 8; m++)
        if ((k_mod_keys[m] >> 3) < len)
            bitmap[k_mod_keys[m] >> 3] |= (u8)(1u << (k_mod_keys[m] & 7));
}

void hid_kbd_init(hid_kbd_state *s)
{
    for (u32 i = 0; i < 8; i++)
        s->prev[i] = 0;
}

void hid_mouse_init(hid_mouse_state *s)
{
    s->buttons = 0;
}

static int has_key(const u8 *r, u8 usage)
{
    for (u32 i = 2; i < 8; i++)
        if (r[i] == usage)
            return 1;
    return 0;
}

void hid_kbd_report(hid_kbd_state *s, const u8 *r, u32 len, hid_emit_fn emit,
                    void *ctx)
{
    u8 cur[8];
    int changed = 0;

    for (u32 i = 0; i < 8; i++)
        cur[i] = i < len ? r[i] : 0;
    // Rollover error: every key slot reads 0x01.  The report carries no
    // information; keep the previous state.
    if (cur[2] == 1 && cur[3] == 1 && cur[4] == 1 && cur[5] == 1 &&
        cur[6] == 1 && cur[7] == 1)
        return;

    // Releases first, then modifier changes, then presses: Shift goes down
    // before the letter it modifies and comes up after it.
    for (u32 i = 2; i < 8; i++) {
        u16 k;

        if (s->prev[i] > 3 && !has_key(cur, s->prev[i]) &&
            (k = hid_usage_to_key(s->prev[i])) != 0) {
            emit(ctx, EV_KEY, k, 0);
            changed = 1;
        }
    }
    for (u32 m = 0; m < 8; m++) {
        u8 was = (s->prev[0] >> m) & 1u, now = (cur[0] >> m) & 1u;

        if (was != now) {
            emit(ctx, EV_KEY, k_mod_keys[m], now);
            changed = 1;
        }
    }
    for (u32 i = 2; i < 8; i++) {
        u16 k;

        if (cur[i] > 3 && !has_key(s->prev, cur[i]) &&
            (k = hid_usage_to_key(cur[i])) != 0) {
            emit(ctx, EV_KEY, k, 1);
            changed = 1;
        }
    }
    if (changed)
        emit(ctx, EV_SYN, SYN_REPORT, 0);
    for (u32 i = 0; i < 8; i++)
        s->prev[i] = cur[i];
}

void hid_mouse_report(hid_mouse_state *s, const u8 *r, u32 len,
                      hid_emit_fn emit, void *ctx)
{
    int changed = 0;
    u8 btn;
    int dx, dy, wheel = 0;

    if (len < 3)
        return;
    btn = r[0] & 7u;
    dx = (int)(signed char)r[1];
    dy = (int)(signed char)r[2];
    if (len >= 4)
        wheel = (int)(signed char)r[3];

    for (u32 b = 0; b < 3; b++) {
        static const u16 k_btn[3] = { BTN_LEFT, BTN_RIGHT, BTN_MIDDLE };
        u8 was = (s->buttons >> b) & 1u, now = (btn >> b) & 1u;

        if (was != now) {
            emit(ctx, EV_KEY, k_btn[b], now);
            changed = 1;
        }
    }
    if (dx) {
        emit(ctx, EV_REL, REL_X, (u32)dx);
        changed = 1;
    }
    if (dy) {
        emit(ctx, EV_REL, REL_Y, (u32)dy);
        changed = 1;
    }
    if (wheel) {
        emit(ctx, EV_REL, REL_WHEEL, (u32)wheel);
        changed = 1;
    }
    if (changed)
        emit(ctx, EV_SYN, SYN_REPORT, 0);
    s->buttons = btn;
}
