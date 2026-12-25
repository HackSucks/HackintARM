// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/xhci_poll.h - a minimal, polled xHCI host driver.
//
// Purpose: bring up the root-port USB devices a machine needs before (and
// while) macOS runs, from EL2, with no interrupts and no guest cooperation.
// Today that means HID boot-protocol keyboards and mice, delivered to the
// guest as virtio-input (see board_rpi.c and trestle/include/virtio_input.h).
//
// What it is, and is not:
//   * one xHCI controller per object; devices on root ports or behind USB 2
//     hubs (with transaction translation for low/full speed).  SuperSpeed
//     hubs are ignored.  Hub ports are polled; the hub's interrupt endpoint
//     is not used;
//   * devices present at init are enumerated, and hot-plug is serviced from
//     xhci_poll(): a connect is debounced for 100 ms and then enumerated, a
//     disconnect tears the device down;
//   * control transfers, interrupt-IN endpoints (HID) and bulk endpoint pairs
//     (USB mass storage, Bulk-Only Transport; several devices per controller);
//     no isochronous, no streams, one outstanding TD per endpoint;
//   * 32- and 64-byte contexts (HCCPARAMS1.CSZ), 64-bit addressing required.
//
// Memory is never freed: every per-device page is allocated the first time
// its slot is used and zeroed and reused afterwards, so any number of
// plug/unplug cycles fit in the fixed pool.
//
// DMA: every buffer the controller touches lives inside the object (`pool`),
// and a DMA address is `cpu address + dma_offset`, the same convention
// nvme_poll.c uses.  Like nvme_poll.h, the object must outlive the device.
#ifndef GH_BOARD_XHCI_POLL_H
#define GH_BOARD_XHCI_POLL_H

#include "trestle.h"

#define XHCI_MAX_DEV     8u             // hubs included
#define XHCI_MAX_MSC     4u             // mass-storage devices across all ports
#define XHCI_HUB_PORTS   8u             // ports driven per hub
#define XHCI_HUB_SCAN_US 250000u
#define XHCI_MAX_INTR    6u         // interrupt endpoints across all devices
#define XHCI_MAX_PORTS   32u
#define XHCI_POOL_PAGES  128u
#define XHCI_MSC_BOUNCE  (8u * 4096u)   // bytes moved per Bulk-Only command
#define XHCI_RING_TRBS   64u        // per ring; the last is the Link TRB
#define XHCI_PENDING     16u        // reports waiting for xhci_poll()

#define XHCI_KIND_KEYBOARD 1
#define XHCI_KIND_MOUSE    2

// One interrupt-IN endpoint being polled.
typedef struct {
    int      used;                  // allocated to a device
    int      alive;                 // being polled
    u8       dev;                   // index into xhci.dev[]
    u8       slot, dci, kind;
    u16      mps;
    u8      *buf;                   // report buffer, 64 bytes
    u8      *ring;
    u32      enq, cycle;
    u32      errors;
} xhci_intr;

typedef struct {
    int      used;
    u8       slot, port, speed;
    u8      *out_ctx, *in_ctx, *ep0_ring, *buf;
    u32      ep0_enq, ep0_cycle;
    u16      vid, pid;
    u8       dev_class;
    // Position in the USB tree.  `port` above is always the root port.
    u32      route;                 // xHCI route string, a nibble per tier
    u8       tt_slot, tt_port;      // the HS hub translating for an LS/FS device
    u8       parent, parent_port;   // parent: dev[] index + 1, 0 = root port
    // Hubs only.
    u8       hub_ports;             // 0 = not a hub
    u8       hub_state[XHCI_HUB_PORTS + 1];
    u64      hub_since[XHCI_HUB_PORTS + 1];
} xhci_dev;

// The bulk endpoint pair of one USB mass-storage device.  A controller has
// XHCI_MAX_MSC of these; usb_msc.c drives one through xhci_msc_bulk().
typedef struct {
    int      used;                  // pages and a device are bound
    int      alive;                 // endpoints configured and healthy
    u8       dev, slot, iface;
    u8       in_dci, out_dci;
    u8       in_halted, out_halted;     // the controller halted the endpoint
    u16      in_mps, out_mps;
    u8      *ring_in, *ring_out;
    u8      *buf;                   // CBW at +0, CSW at +64
    u8      *bounce;                // XHCI_MSC_BOUNCE bytes, page-aligned
    u32      enq_in, cyc_in, enq_out, cyc_out;
    u32      gen;                   // bumped each time a device is bound
} xhci_msc;

typedef struct {
    u8  kind, len;
    u8  data[16];
} xhci_report;

// Called for each HID report.  len == 0 means the endpoint went away (the
// device was unplugged): release whatever that device was holding.
typedef void (*xhci_report_cb)(void *ctx, int kind, const u8 *data, u32 len);

#define XHCI_PORT_NONE     0        // nothing connected
#define XHCI_PORT_DEBOUNCE 1        // connected, waiting for the line to settle
#define XHCI_PORT_HANDLED  2        // enumerated (or deliberately ignored)

typedef struct xhci {
    int dwc3;                       // set by the caller before xhci_init():
                                    // 1 = Synopsys DWC3 core (RP1); host mode
                                    // is verified through its GCTL register
    u64 base, op, rt, db;
    u64 dma_offset;
    u32 caplen, max_slots, max_ports, scratch, csz;   // csz = 32 or 64
    u8  port_usb3[XHCI_MAX_PORTS + 1];

    u8 *dcbaa, *cmd_ring, *evt_ring, *erst, *scratch_arr;
    u32 cmd_enq, cmd_cycle, evt_deq, evt_cycle;

    xhci_dev  dev[XHCI_MAX_DEV];
    xhci_intr intr[XHCI_MAX_INTR];
    xhci_msc  msc[XHCI_MAX_MSC];
    u8  port_state[XHCI_MAX_PORTS + 1];
    u64 port_since[XHCI_MAX_PORTS + 1];
    u64 port_dirty;                 // ports with a pending change event
    int running;

    xhci_report pend[XHCI_PENDING];
    u32 pend_head, pend_count;

    u32 last_cc;                    // completion code of the last failed step
    u32 reports, dead_eps;
    u64 hub_scanned;                // last hub port scan

    u8  pool[XHCI_POOL_PAGES * 4096u + 4096u];
    u32 pool_off;
} xhci;

// Reset and start the controller at CPU address `base` (the xHCI capability
// registers).  Returns 0 or a negative XHCI_E_* code.
int xhci_init(xhci *x, u64 base_cpu, u64 dma_offset);

// Enumerate every device connected right now and start polling the boot-HID
// interfaces found (and bind a mass-storage device if there is one).  Returns
// the number of HID endpoints started (>= 0), or a negative code if the
// controller itself is unusable.  Call once after xhci_init(); later
// connects and disconnects are handled by xhci_poll().
int xhci_enumerate(xhci *x);

// Drain the event ring, service hot-plug, and hand each interrupt-IN report to
// `cb`.  Cheap when idle; a connect that has settled runs an enumeration
// (tens of milliseconds) inside this call.  Returns reports delivered
// (including "gone" notifications).
u32 xhci_poll(xhci *x, xhci_report_cb cb, void *cb_ctx);

// ---- mass storage bulk transport ------------------------------------------
// One bulk transfer on mass-storage endpoint slot `m`: `in` selects the IN or
// OUT endpoint, `buf` must be inside the controller's pool (the CBW/CSW page
// or the bounce area) so it is DMA-able.  *actual (optional) is the byte count
// moved (a short IN transfer is success).  Returns 0, XHCI_E_STALL (the
// endpoint halted: call xhci_msc_clear_halt), or another XHCI_E_*.
int xhci_msc_bulk(xhci *x, xhci_msc *m, int in, void *buf, u32 len,
                  u32 *actual);
// ClearFeature(ENDPOINT_HALT) + Reset Endpoint + Set TR Dequeue Pointer.
int xhci_msc_clear_halt(xhci *x, xhci_msc *m, int in);
// Bulk-Only Mass Storage Reset, then clear both halts.
int xhci_msc_reset(xhci *x, xhci_msc *m);

// Parse a configuration descriptor for boot-protocol HID interfaces.
typedef struct {
    u8  config_value;
    u8  iface;
    u8  protocol;                   // 1 keyboard, 2 mouse
    u8  ep_addr;                    // IN endpoint address (0x8N)
    u16 mps;
    u8  interval;                   // bInterval as the device reports it
} xhci_hid_if;

u32 xhci_parse_hid(const u8 *cfg, u32 len, xhci_hid_if *out, u32 max,
                   int *is_hub);

// A Bulk-Only mass-storage interface (class 8, subclass 6, protocol 0x50,
// alternate setting 0) and its bulk endpoints.
typedef struct {
    u8  config_value;
    u8  iface;
    u8  in_ep, out_ep;              // endpoint addresses (0x8N / 0x0N)
    u16 in_mps, out_mps;
} xhci_msc_if;

u32 xhci_parse_msc(const u8 *cfg, u32 len, xhci_msc_if *out);

// The xHCI interval exponent (in 125 us units, 2^n) for an endpoint.
u32 xhci_interval_exp(u32 speed, u32 binterval);

#define XHCI_E_NOTXHCI  (-1)
#define XHCI_E_TIMEOUT  (-2)
#define XHCI_E_NOMEM    (-3)
#define XHCI_E_NO64     (-4)        // controller cannot address > 4 GiB
#define XHCI_E_CMD      (-5)        // a command completed with an error
#define XHCI_E_XFER     (-6)        // a transfer completed with an error
#define XHCI_E_NODEV    (-7)
#define XHCI_E_STALL    (-8)        // endpoint halted; recover and retry

#endif // GH_BOARD_XHCI_POLL_H
