// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/usb_hid.h - USB HID boot-protocol reports -> Linux input
// events.
//
// Pure functions: a report goes in, (type, code, value) events come out through
// a callback, and the caller forwards them to a virtio-input device.  Only the
// boot protocol is decoded (8-byte keyboard report, 3/4-byte mouse report),
// which every keyboard and mouse must provide; that is what keeps this small
// and independent of report descriptors.
#ifndef GH_BOARD_USB_HID_H
#define GH_BOARD_USB_HID_H

#include "trestle.h"

typedef void (*hid_emit_fn)(void *ctx, u16 type, u16 code, u32 value);

typedef struct { u8 prev[8]; } hid_kbd_state;
typedef struct { u8 buttons; } hid_mouse_state;

void hid_kbd_init(hid_kbd_state *s);
void hid_mouse_init(hid_mouse_state *s);

// Decode one report.  Emits EV_KEY press/release events and, if anything
// changed, a closing EV_SYN/SYN_REPORT.
void hid_kbd_report(hid_kbd_state *s, const u8 *r, u32 len, hid_emit_fn emit,
                    void *ctx);
void hid_mouse_report(hid_mouse_state *s, const u8 *r, u32 len,
                      hid_emit_fn emit, void *ctx);

// HID keyboard usage (page 0x07) to a Linux KEY_* code, 0 if none.
u16 hid_usage_to_key(u8 usage);

// Set one bit per key code the keyboard can produce (bitmap of `len` bytes,
// for virtio-input's EV_KEY capability page).
void hid_kbd_keybits(u8 *bitmap, u32 len);

#endif // GH_BOARD_USB_HID_H
