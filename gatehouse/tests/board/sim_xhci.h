// SPDX-License-Identifier: GPL-2.0-or-later
// Register-level xHCI controller model + USB device model for the host tests.
#ifndef SIM_XHCI_H
#define SIM_XHCI_H

#include "hosttest.h"

typedef struct sim_xhci sim_xhci;

// A USB mass-storage device behind Bulk-Only Transport (SCSI transparent).
typedef struct {
    uint64_t blocks;               // native logical blocks
    unsigned bsz;                  // 512 or 4096
    uint8_t *media;                // backs the first `media_blocks` blocks
    uint64_t media_blocks;
    int ua_pending;                // first TEST UNIT READY: UNIT ATTENTION
    int not_ready;                 // this many TURs fail NOT READY first
    int fail_next_write;           // next WRITE: CSW status 1, MEDIUM ERROR
    int stall_next_read;           // next READ: bulk-IN stalls in the data phase
    int phase_error_next;          // next command: CSW status 2
    int no_sync_cache;             // SYNCHRONIZE CACHE is an invalid opcode
    // statistics
    int reads, writes, syncs, resets, clear_halts, tur_count;
    // private BOT state
    int phase;                     // 0 CBW, 1 data-in, 2 data-out, 3 CSW
    uint8_t in_data[65536];
    unsigned in_len, in_pos;
    uint32_t tag, dlen, residue, csw_status;
    uint64_t out_lba; unsigned out_blocks;
    int stall_in;
    uint8_t sense[3];
    uint8_t last_cmd[16];
} sim_disk;

typedef struct {
    int speed;                     // 1 FS, 2 LS, 3 HS, 4 SS
    uint8_t dev_desc[18];
    const uint8_t *cfg_desc;
    unsigned cfg_len;
    int stall_set_idle;            // STALL the first SET_IDLE (and halt EP0)
    int needs_wpr;                 // SS port stays disabled until warm reset
    int fail_config;               // never complete SET_CONFIGURATION
    int hub_ports;                 // > 0: a working USB 2 hub with this many
} sim_usb;

sim_xhci *sim_xhci_new(uint64_t base, uint64_t dma_offset, unsigned csz,
                       int dwc3, int scratchpads);
// Attach a device (port 1,2 = USB2; 3,4 = USB3).  Before the driver starts it is
// found by enumeration; afterwards it is a hot-plug (a Port Status Change event).
void sim_xhci_attach(sim_xhci *s, int port, sim_usb *dev);
void sim_xhci_attach_disk(sim_xhci *s, int port, sim_usb *dev, sim_disk *disk);
void sim_xhci_detach(sim_xhci *s, int port);
// Plug into / unplug from port `n` of the (single) hub.  Every accessor that
// takes a port also takes SIM_HUB_PORT(n).
#define SIM_HUB_PORT(n) (4 + (n))
void sim_xhci_hub_attach(sim_xhci *s, int n, sim_usb *dev);
void sim_xhci_hub_detach(sim_xhci *s, int n);
// Queue a report on a device's interrupt-IN endpoint (ep address e.g. 0x81);
// delivered as soon as the driver has a TRB armed.
void sim_xhci_report(sim_xhci *s, int port, int ep_addr, const uint8_t *data, unsigned len);
// Make the next transfer on the endpoint fail with this completion code.
void sim_xhci_ep_error(sim_xhci *s, int port, int ep_addr, int cc);

int sim_xhci_running(sim_xhci *s);
int sim_xhci_slots_in_use(sim_xhci *s);
int sim_xhci_cmd_count(sim_xhci *s, int type);
int sim_xhci_configured(sim_xhci *s, int port);
int sim_xhci_boot_protocol(sim_xhci *s, int port, int iface);
int sim_xhci_set_idle_seen(sim_xhci *s, int port, int iface);
int sim_xhci_ep_interval(sim_xhci *s, int port, int ep_addr);
int sim_xhci_ep0_mps(sim_xhci *s, int port);
int sim_xhci_erdp_ok(sim_xhci *s);        // driver's ERDP tracks the event ring
uint64_t sim_xhci_events(sim_xhci *s);
int sim_xhci_slot_for_port(sim_xhci *s, int port);   // 0 if none

#endif
