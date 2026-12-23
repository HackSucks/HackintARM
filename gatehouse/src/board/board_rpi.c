// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/board_rpi.c - identify the Raspberry Pi and register its
// storage backends.  See docs/boards-rpi.md.
//
// What gets registered, on a supported (BCM2712) board:
//   virtual PCI slot 1   virtio-blk   <- NVMe on the external PCIe x1 connector
//   virtual PCI slot 2   virtio-blk   <- the microSD card
//   virtual PCI slot 3   virtio-input <- USB keyboards (RP1 xHCI, boot protocol)
//   virtual PCI slot 4   virtio-input <- USB mice
//   virtual PCI slot 5   virtio-blk   <- a USB mass-storage drive (RP1 xHCI)
// Both are optional and independent: a board with only an SD card gets slot 2,
// a board with only an NVMe gets slot 1.  Which one macOS boots from is a
// property of the volume, not of this code.
#include "gh.h"
#include "board_rpi.h"
#include "rpi_detect.h"
#include "rpi_hw.h"
#include "sdhci_brcm.h"
#include "brcm_pcie.h"
#include "nvme_poll.h"
#include "xhci_poll.h"
#include "usb_hid.h"
#include "usb_msc.h"
#include "virtio_input.h"

#define RPI_SLOT_NVME  1
#define RPI_SLOT_SD    2
#define RPI_SLOT_KBD   3
#define RPI_SLOT_MOUSE 4
#define RPI_SLOT_USBDISK 5

// RP1's two DWC3 host controllers sit in its BAR1 at these offsets
// (rp1.dtsi: usb@200000, usb@300000).
#define RP1_XHCI_OFF(n)  (0x200000ull + 0x100000ull * (n))
#define RP1_USB_CTRLS    2

// EFI_DTB_TABLE_GUID b1b621d5-f19c-41a5-830b-d9152c69aae0
static const EFI_GUID k_dtb_guid = {
    0xb1b621d5, 0xf19c, 0x41a5,
    { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 }
};

static rpi_board g_board;
static int       g_board_known;

// The backends and their device models live for the life of the system.
static nvme_poll         g_nvme;
static brcm_pcie         g_pcie;
static trestle_block_ops g_nvme_ops;
static trestle_virtio_blk g_nvme_blk;

static sdhci_brcm        g_sd;
static trestle_block_ops g_sd_ops;
static trestle_virtio_blk g_sd_blk;

void rpi_log(const char *s) { gh_log(s); }
void rpi_loghex(const char *tag, u64 v) { gh_loghex(tag, v); }

static int guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
    return gh_memcmp(a, b, sizeof(*a)) == 0;
}

void gh_board_rpi_early(EFI_SYSTEM_TABLE *st)
{
    g_board_known = 0;
    if (!st || !st->ConfigurationTable)
        return;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
        if (!guid_eq(&st->ConfigurationTable[i].VendorGuid, &k_dtb_guid))
            continue;
        const u8 *fdt = (const u8 *)st->ConfigurationTable[i].VendorTable;
        u64 size;

        if (!fdt)
            return;
        // FDT header: totalsize is big-endian at offset 4.
        size = ((u64)fdt[4] << 24) | ((u64)fdt[5] << 16) |
               ((u64)fdt[6] << 8) | fdt[7];
        if (rpi_detect_fdt(fdt, size, &g_board) == 0)
            g_board_known = 1;
        break;
    }
    if (!g_board_known)
        return;
    gh_log("board: Raspberry Pi, SoC ");
    gh_log(rpi_soc_name(g_board.soc));
    gh_log(", stepping ");
    gh_log(rpi_step_name(g_board.step));
    gh_log(", ");
    gh_log(g_board.have_revision ? rpi_type_name(g_board.type) : "model unknown");
    gh_log("\n");
    if (g_board.have_revision) {
        gh_loghex("board revision  : ", g_board.revision);
        gh_loghex("board RAM class : ", g_board.mem_bytes);
    }
    if (!rpi_board_supported(&g_board))
        gh_log("board: not supported by this build (no BCM2711 backends); "
               "no storage backends\n");
}

static int add_nvme(trestle_pci_host *host)
{
    int rc;

    rc = brcm_pcie_adopt_nvme(&g_pcie, &brcm_pcie_bcm2712_pcie1);
    if (rc != 0) {
        gh_loghex("board: pcie1/NVMe     : not available, code ", (u64)(i64)rc);
        if (rc == BRCM_E_NOLINK)
            gh_log("board:   PCIe link is down; firmware must train it "
                   "(dtparam=pciex1)\n");
        return 0;
    }
    gh_loghex("board: NVMe vendor    : ", g_pcie.vendor);
    gh_loghex("board: NVMe BAR0 (cpu): ", g_pcie.bar0_cpu);
    rc = nvme_poll_init(&g_nvme, g_pcie.bar0_cpu,
                        brcm_pcie_dma_offset(&g_pcie));
    if (rc != 0) {
        gh_loghex("board: NVMe init failed, code ", (u64)(i64)rc);
        return 0;
    }
    gh_log("board: NVMe model       : ");
    gh_log(g_nvme.model);
    gh_log("\n");
    gh_loghex("board: NVMe sectors   : ", g_nvme.num_blocks);

    nvme_poll_fill_ops(&g_nvme, &g_nvme_ops);
    if (trestle_virtio_blk_init(&g_nvme_blk, "virtio-blk-nvme", &g_nvme_ops,
                                &g_nvme) != TRESTLE_OK ||
        trestle_virtio_blk_add(&g_nvme_blk, host, RPI_SLOT_NVME) != TRESTLE_OK) {
        gh_log("board: NVMe: virtio-blk registration failed\n");
        return 0;
    }
    gh_log("board: virtio-blk slot 1 <- NVMe\n");
    return 1;
}

static int add_sd(trestle_pci_host *host)
{
    int rc = sdhci_brcm_init(&g_sd, &sdhci_cfg_bcm2712_sdio1);

    if (rc != 0) {
        gh_loghex("board: microSD        : not available, code ", (u64)(i64)rc);
        return 0;
    }
    gh_loghex("board: SD sectors     : ", g_sd.num_blocks);
    gh_loghex("board: SD clock (Hz)  : ", g_sd.clock_hz);
    sdhci_brcm_fill_ops(&g_sd, &g_sd_ops);
    if (trestle_virtio_blk_init(&g_sd_blk, "virtio-blk-sd", &g_sd_ops,
                                &g_sd) != TRESTLE_OK ||
        trestle_virtio_blk_add(&g_sd_blk, host, RPI_SLOT_SD) != TRESTLE_OK) {
        gh_log("board: SD: virtio-blk registration failed\n");
        return 0;
    }
    gh_log("board: virtio-blk slot 2 <- microSD\n");
    return 1;
}


// ---- USB input (RP1 xHCI) ---------------------------------------------------
typedef struct {
    hid_kbd_state   kbd;
    hid_mouse_state mouse;
} rpi_hid_state;

static brcm_pcie           g_rp1;
static xhci                g_xhci[RP1_USB_CTRLS];
static int                 g_xhci_up[RP1_USB_CTRLS];
static rpi_hid_state       g_hid[RP1_USB_CTRLS];
static trestle_virtio_input g_in_kbd, g_in_mouse;
static int                 g_input_ready;
static u64                 g_last_poll_us;

static void kbd_emit(void *ctx, u16 type, u16 code, u32 value)
{
    (void)ctx;
    trestle_virtio_input_send(&g_in_kbd, type, code, value);
}

static void mouse_emit(void *ctx, u16 type, u16 code, u32 value)
{
    (void)ctx;
    trestle_virtio_input_send(&g_in_mouse, type, code, value);
}

static void on_report(void *ctx, int kind, const u8 *data, u32 len)
{
    rpi_hid_state *h = (rpi_hid_state *)ctx;

    if (len == 0) {
        // The device was unplugged: release anything it was holding down, or
        // a key would stay pressed (and a button held) in the guest forever.
        static const u8 none[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

        if (kind == XHCI_KIND_KEYBOARD)
            hid_kbd_report(&h->kbd, none, 8, kbd_emit, 0);
        else
            hid_mouse_report(&h->mouse, none, 3, mouse_emit, 0);
        return;
    }
    if (kind == XHCI_KIND_KEYBOARD)
        hid_kbd_report(&h->kbd, data, len, kbd_emit, 0);
    else
        hid_mouse_report(&h->mouse, data, len, mouse_emit, 0);
}


// ---- USB mass storage -------------------------------------------------------
// The virtio-blk function is registered at boot if a drive is present then;
// its capacity is fixed from that moment (the guest read it).  A drive that is
// unplugged makes I/O fail; the same-sized drive plugged back in (on either
// controller) is re-bound.  A drive first plugged in after boot cannot be added
// to a running guest and is only logged.
static usb_msc           g_usb_msc;
static trestle_block_ops g_usb_ops;
static trestle_virtio_blk g_usb_blk;
static int               g_usb_blk_registered;
static u64               g_usb_blk_blocks;
static u32               g_msc_seen_gen[RP1_USB_CTRLS];

static int usb_disk_try_attach(u32 i)
{
    int rc = usb_msc_attach(&g_usb_msc, &g_xhci[i]);

    g_msc_seen_gen[i] = g_xhci[i].msc.gen;
    if (rc != 0) {
        gh_loghex("board: USB disk attach failed, code ", (u64)(i64)rc);
        g_usb_msc.present = 0;
        return rc;
    }
    gh_log("board: USB disk          : ");
    gh_log(g_usb_msc.vendor);
    gh_log(g_usb_msc.product);
    gh_log("\n");
    gh_loghex("board: USB disk sectors  : ", g_usb_msc.num_blocks);
    return 0;
}

static int add_usb_disk(trestle_pci_host *host)
{
    for (u32 i = 0; i < RP1_USB_CTRLS; i++) {
        if (!g_xhci_up[i] || !g_xhci[i].msc.alive)
            continue;
        if (usb_disk_try_attach(i) != 0)
            continue;
        usb_msc_fill_ops(&g_usb_msc, &g_usb_ops);
        if (trestle_virtio_blk_init(&g_usb_blk, "virtio-blk-usb", &g_usb_ops,
                                    &g_usb_msc) != TRESTLE_OK ||
            trestle_virtio_blk_add(&g_usb_blk, host, RPI_SLOT_USBDISK) !=
                TRESTLE_OK) {
            gh_log("board: USB disk: virtio-blk registration failed\n");
            g_usb_msc.present = 0;
            return 0;
        }
        g_usb_blk_registered = 1;
        g_usb_blk_blocks = g_usb_msc.num_blocks;
        gh_log("board: virtio-blk slot 5 <- USB disk\n");
        return 1;
    }
    return 0;
}

// Called from the poll path: notice a drive going away or coming (back).
static void usb_disk_service(void)
{
    if (g_usb_msc.present && !usb_msc_alive(&g_usb_msc)) {
        g_usb_msc.present = 0;              // I/O now fails cleanly
        gh_log("board: USB disk removed\n");
    }
    for (u32 i = 0; i < RP1_USB_CTRLS; i++) {
        if (!g_xhci_up[i] || !g_xhci[i].msc.alive ||
            g_xhci[i].msc.gen == g_msc_seen_gen[i] || g_usb_msc.present)
            continue;
        if (usb_disk_try_attach(i) != 0)
            continue;
        if (!g_usb_blk_registered) {
            gh_log("board: USB disk plugged in after boot: not exposed "
                   "(the guest's disk list is fixed at boot)\n");
            g_usb_msc.present = 0;
        } else if (g_usb_msc.num_blocks != g_usb_blk_blocks) {
            gh_log("board: USB disk differs in size from the one registered: "
                   "not exposed\n");
            g_usb_msc.present = 0;
        } else {
            gh_log("board: USB disk re-attached\n");
        }
    }
}

static int add_usb_input(trestle_pci_host *host)
{
    u64 bar, dma_off;
    u8 keys[32], rel[2], btn[35];
    int rc, ctrls = 0, n_devices = 0;

    rc = brcm_pcie_adopt(&g_rp1, &brcm_pcie_bcm2712_pcie2,
                         brcm_pcie_match_rp1);
    if (rc != 0) {
        gh_loghex("board: RP1 (USB)      : not available, code ", (u64)(i64)rc);
        if (rc == BRCM_E_NOLINK)
            gh_log("board:   RP1 PCIe link is down\n");
        return 0;
    }
    bar = g_rp1.bar_cpu[1];
    if (!bar) {
        gh_log("board: RP1: no peripheral BAR\n");
        return 0;
    }
    gh_loghex("board: RP1 BAR1 (cpu) : ", bar);
    dma_off = brcm_pcie_dma_offset(&g_rp1);

    for (u32 i = 0; i < RP1_USB_CTRLS; i++) {
        int n;

        g_xhci[i].dwc3 = 1;
        rc = xhci_init(&g_xhci[i], bar + RP1_XHCI_OFF(i), dma_off);
        if (rc != 0) {
            gh_loghex("board: xHCI init failed, code ", (u64)(i64)rc);
            continue;
        }
        hid_kbd_init(&g_hid[i].kbd);
        hid_mouse_init(&g_hid[i].mouse);
        g_xhci_up[i] = 1;
        ctrls++;
        n = xhci_enumerate(&g_xhci[i]);
        gh_loghex("board: xHCI controller    : ", i);
        gh_loghex("board:   HID endpoints    : ", (u64)(i64)n);
    }
    if (!ctrls)
        return 0;

    n_devices = add_usb_disk(host);

    // Present a keyboard and a mouse whether or not one is plugged in now:
    // there is no hot-plug yet, but the guest sees stable devices.
    for (u32 i = 0; i < sizeof(keys); i++)
        keys[i] = 0;
    hid_kbd_keybits(keys, sizeof(keys));
    rel[0] = rel[1] = 0;
    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_X);
    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_Y);
    TRESTLE_INPUT_SETBIT(rel, TRESTLE_REL_WHEEL);
    for (u32 i = 0; i < sizeof(btn); i++)
        btn[i] = 0;
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_LEFT);
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_RIGHT);
    TRESTLE_INPUT_SETBIT(btn, TRESTLE_BTN_MIDDLE);

    if (trestle_virtio_input_init(&g_in_kbd, "HackintARM USB Keyboard", 1, 1) !=
            TRESTLE_OK ||
        trestle_virtio_input_set_evbits(&g_in_kbd, TRESTLE_EV_KEY, keys,
                                        sizeof(keys)) != TRESTLE_OK ||
        trestle_virtio_input_add(&g_in_kbd, host, RPI_SLOT_KBD) != TRESTLE_OK ||
        trestle_virtio_input_init(&g_in_mouse, "HackintARM USB Mouse", 2, 0) !=
            TRESTLE_OK ||
        trestle_virtio_input_set_evbits(&g_in_mouse, TRESTLE_EV_REL, rel,
                                        sizeof(rel)) != TRESTLE_OK ||
        trestle_virtio_input_set_evbits(&g_in_mouse, TRESTLE_EV_KEY, btn,
                                        sizeof(btn)) != TRESTLE_OK ||
        trestle_virtio_input_add(&g_in_mouse, host, RPI_SLOT_MOUSE) !=
            TRESTLE_OK) {
        gh_log("board: USB input: virtio-input registration failed\n");
        return 0;
    }
    g_input_ready = 1;
    gh_log("board: virtio-input slot 3 <- USB keyboards, slot 4 <- USB mice\n");
    return 2 + n_devices;
}

void gh_board_rpi_poll(void)
{
    u64 now;

    if (!g_input_ready)
        return;
    now = rpi_now_us();
    if (now - g_last_poll_us >= 2000u) {            // 500 Hz at most
        g_last_poll_us = now;
        for (u32 i = 0; i < RP1_USB_CTRLS; i++)
            if (g_xhci_up[i])
                xhci_poll(&g_xhci[i], on_report, &g_hid[i]);
        usb_disk_service();
    }
    // Events may be waiting for the guest to park buffers: try every time.
    trestle_virtio_input_flush(&g_in_kbd);
    trestle_virtio_input_flush(&g_in_mouse);
}

int gh_board_rpi_register_devices(trestle_pci_host *host)
{
    int n = 0;

    if (!host || !g_board_known || !rpi_board_supported(&g_board))
        return 0;
    n += add_nvme(host);
    n += add_sd(host);
    n += add_usb_input(host);
    return n;
}
