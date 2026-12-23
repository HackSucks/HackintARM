// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/usb_msc.h - USB mass storage as a Trestle block backend.
//
// Bulk-Only Transport (BOT) carrying SCSI transparent commands, on top of the
// bulk endpoints xhci_poll.c binds (xhci_msc_bulk()).  One command at a time,
// synchronous, polled, through the controller's bounce area.  Like the SD and
// NVMe backends it presents 512-byte sectors to Trestle whatever the device's
// logical block size (512 or 4096; 4096 uses read-modify-write for partial
// blocks).
//
// What it does not do: UAS (the faster USB 3 protocol: devices fall back to
// BOT), multiple LUNs (LUN 0 only), removable-media tricks, power management,
// or SMART/ATA pass-through.
//
// Life cycle: usb_msc_attach() after xhci reports a bound device (it waits for
// the unit to become ready and reads the capacity); the callbacks fail once
// the device is unplugged (usb_msc_alive() goes false) and work again after a
// replug and a fresh usb_msc_attach().  A controller has several independent
// xhci_msc endpoint slots; `idx` selects the one this object drives.
#ifndef GH_BOARD_USB_MSC_H
#define GH_BOARD_USB_MSC_H

#include "virtio_blk.h"
#include "xhci_poll.h"

typedef struct usb_msc {
    xhci *x;
    xhci_msc *ep;                   // xhci.msc[idx]
    int  present;                   // attached, capacity known
    u32  gen;                       // ep->gen this attach belongs to
    u32  bsz;                       // native logical block size
    u64  blocks;                    // native blocks
    u64  num_blocks;                // 512-byte sectors
    u32  tag;
    char vendor[9], product[17];
} usb_msc;

// Identify the unit, wait until it is ready (up to ~6 s), read its capacity.
// Returns 0 or a negative USB_MSC_E_* code.  Runs control and bulk transfers:
// init-time or hot-plug time, never the I/O fast path.
int usb_msc_attach(usb_msc *m, xhci *x, u32 idx);

// True while the device this object attached to is still there.
int usb_msc_alive(const usb_msc *m);

int usb_msc_read(void *ctx, u64 lba, void *buf, u32 blocks);
int usb_msc_write(void *ctx, u64 lba, const void *buf, u32 blocks);
int usb_msc_flush(void *ctx);
void usb_msc_fill_ops(usb_msc *m, trestle_block_ops *ops);

#define USB_MSC_E_NODEV     (-1)    // no bound device, or it went away
#define USB_MSC_E_TRANSPORT (-2)    // BOT / bulk transfer failed
#define USB_MSC_E_NOTREADY  (-3)    // unit never became ready (no medium?)
#define USB_MSC_E_UNSUPP    (-4)    // not a direct-access device / odd block size

#endif // GH_BOARD_USB_MSC_H
