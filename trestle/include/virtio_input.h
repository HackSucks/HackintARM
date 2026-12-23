// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/virtio_input.h - virtio-input (virtio device id 18).
//
// The same "real hardware as virtio" shape as virtio-blk, for input: a board
// driver (USB HID on the Raspberry Pi, say) decodes its device into Linux
// evdev events and queues them here; this class presents them through the
// standard virtio-input device that macOS's AppleVirtIOInput* front ends
// already understand, so no guest driver and no kext is involved.
//
// One trestle_virtio_input is one input device.  A keyboard and a mouse are
// two of them, as QEMU's virtio-keyboard-pci / virtio-mouse-pci are.
//
// Threading: like every Trestle device model, calls must be serialised with
// the root complex's MMIO path (Gatehouse's PCI lock).
#ifndef TRESTLE_VIRTIO_INPUT_H
#define TRESTLE_VIRTIO_INPUT_H

#include "virtio.h"

#define TRESTLE_INPUT_RING       256u   // queued events before the oldest drop
#define TRESTLE_INPUT_MAX_EVTYPES 4u
#define TRESTLE_INPUT_BITMAP_MAX 64u    // bytes: codes 0..511

// Linux input event types and a few codes (include/uapi/linux/input-event-codes.h).
#define TRESTLE_EV_SYN        0x00
#define TRESTLE_EV_KEY        0x01
#define TRESTLE_EV_REL        0x02
#define TRESTLE_SYN_REPORT    0
#define TRESTLE_REL_X         0x00
#define TRESTLE_REL_Y         0x01
#define TRESTLE_REL_WHEEL     0x08
#define TRESTLE_BTN_LEFT      0x110
#define TRESTLE_BTN_RIGHT     0x111
#define TRESTLE_BTN_MIDDLE    0x112

// virtio-input config selectors (virtio spec, "Input Device").
#define TRESTLE_VIRTIO_INPUT_CFG_ID_NAME   0x01
#define TRESTLE_VIRTIO_INPUT_CFG_ID_SERIAL 0x02
#define TRESTLE_VIRTIO_INPUT_CFG_ID_DEVIDS 0x03
#define TRESTLE_VIRTIO_INPUT_CFG_PROP_BITS 0x10
#define TRESTLE_VIRTIO_INPUT_CFG_EV_BITS   0x11
#define TRESTLE_VIRTIO_INPUT_CFG_ABS_INFO  0x12

#define TRESTLE_INPUT_SETBIT(bm, n) ((bm)[(n) >> 3] |= (u8)(1u << ((n) & 7)))

typedef struct {
    u16 type;
    u16 code;
    u32 value;
} trestle_input_event;

typedef struct {
    u8  type;                           // an EV_* type, 0 = slot unused
    u8  len;                            // bytes of bitmap
    u8  bits[TRESTLE_INPUT_BITMAP_MAX];
} trestle_input_evbits;

typedef struct {
    trestle_virtio_dev vdev;
    const char *name;
    u16 product;
    trestle_input_evbits evbits[TRESTLE_INPUT_MAX_EVTYPES];
    trestle_input_event ring[TRESTLE_INPUT_RING];
    u32 head;                           // next event to deliver
    u32 count;                          // queued events
    u32 dropped;                        // events discarded because the ring filled
} trestle_virtio_input;

// `is_keyboard` only selects the PCI class (0x0900 keyboard / 0x0902 mouse).
trestle_status trestle_virtio_input_init(trestle_virtio_input *in,
                                         const char *name, u16 product,
                                         int is_keyboard);
// Declare an event type and the codes it can carry (call before add).
trestle_status trestle_virtio_input_set_evbits(trestle_virtio_input *in,
                                               u8 ev_type, const u8 *bitmap,
                                               u8 len);
trestle_status trestle_virtio_input_add(trestle_virtio_input *in,
                                        trestle_pci_host *host, int slot);

// Queue one event.  Always succeeds; when the ring is full the oldest event is
// dropped (events queued before the guest is up are stale anyway).
void trestle_virtio_input_send(trestle_virtio_input *in, u16 type, u16 code,
                               u32 value);
// Hand queued events to the guest's parked buffers; raises at most one
// interrupt.  Returns the number delivered.  Cheap when the queue is empty.
u32 trestle_virtio_input_flush(trestle_virtio_input *in);

#endif // TRESTLE_VIRTIO_INPUT_H
