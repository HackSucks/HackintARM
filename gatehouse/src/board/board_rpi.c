// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/board/board_rpi.c - identify the Raspberry Pi and register its
// storage backends.  See docs/boards-rpi.md.
//
// What gets registered:
//   virtual PCI slot 1   virtio-blk   <- NVMe on the external PCIe x1 connector
//   virtual PCI slot 2   virtio-blk   <- the microSD card
//   virtual PCI slot 3   virtio-input <- USB keyboards (RP1 xHCI, boot protocol)
//   virtual PCI slot 4   virtio-input <- USB mice
//   virtual PCI slots 5-8 virtio-blk  <- up to four USB mass-storage drives
// The slots are the same on both SoCs.  On BCM2711 (Pi 4) there is one PCIe
// controller, so slot 1 is only filled on a CM4 with an NVMe in its x1 slot,
// and slots 3-8 are the VL805 xHCI of a Pi 4B/400.
// Every function is optional and independent: a board with only an SD card
// gets slot 2, a board with only an NVMe gets slot 1.  Which one macOS boots
// from is a property of the volume, not of this code.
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
#define RPI_SLOT_USBDISK_FIRST 5
#define RPI_USB_DISK_SLOTS     4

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
static int       g_have_dtb;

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
    g_have_dtb = 0;
    if (!st || !st->ConfigurationTable)
        return;
    for (UINTN i = 0; i < st->NumberOfTableEntries; i++) {
        if (!guid_eq(&st->ConfigurationTable[i].VendorGuid, &k_dtb_guid))
            continue;
        const u8 *fdt = (const u8 *)st->ConfigurationTable[i].VendorTable;
        u64 size;

        g_have_dtb = 1;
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
    if (g_board.cpu_topology.count) {
        gh_loghex("board CPUs      : ", g_board.cpu_topology.count);
        gh_loghex("board clusters  : ",
            g_board.cpu_topology.cluster_count);
        for (u32 i = 0; i < g_board.cpu_topology.cluster_count; i++) {
            gh_log("board cluster   : aff1 ");
            gh_uart_puthex(g_board.cpu_topology.clusters[i].aff1);
            gh_log(", first ");
            gh_uart_putdec(g_board.cpu_topology.clusters[i].first);
            gh_log(", count ");
            gh_uart_putdec(g_board.cpu_topology.clusters[i].count);
            gh_log("\n");
        }
    }
    if (!rpi_board_supported(&g_board))
        gh_log("board: not supported by this build; no storage backends\n");
}

int gh_board_rpi_dtb_present(void)
{
    return g_have_dtb;
}

const gh_cpu_topology *gh_board_rpi_cpu_topology(void)
{
    if (!g_board_known || g_board.cpu_topology.count == 0)
        return 0;
    return &g_board.cpu_topology;
}

static int is_2711(void) { return g_board.soc == RPI_SOC_BCM2711; }

// BCM2711's PCIe bridge cannot reach DRAM above 3 GiB.  Every DMA buffer lives
// inside one of our static objects, so check the objects.
static int dma_reachable(const void *p, u64 len)
{
    if (!is_2711() || (u64)(usize)p + len <= 0xc0000000ull)
        return 1;
    gh_loghex("board: DMA buffer above 3 GiB, PCIe device skipped: ",
              (u64)(usize)p);
    return 0;
}

static int add_nvme(trestle_pci_host *host)
{
    int rc;

    if (!dma_reachable(&g_nvme, sizeof(g_nvme)))
        return 0;
    rc = brcm_pcie_adopt_nvme(&g_pcie, is_2711() ? &brcm_pcie_bcm2711
                                                 : &brcm_pcie_bcm2712_pcie1);
    if (is_2711() && rc == BRCM_E_NOMATCH)
        return 0;                       // a Pi 4B's VL805: see add_usb_input
    if (rc != 0) {
        gh_loghex("board: pcie1/NVMe     : not available, code ", (u64)(i64)rc);
        if (rc == BRCM_E_NOLINK)
            gh_log("board:   PCIe link is down; firmware must train it\n");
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
    int rc = sdhci_brcm_init(&g_sd, is_2711() ? &sdhci_cfg_bcm2711_emmc2
                                              : &sdhci_cfg_bcm2712_sdio1);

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
// Up to four USB mass-storage devices are exposed as independent virtio-blk
// functions (slots 5..8).  A slot created at boot stays registered when its
// drive is unplugged so I/O fails cleanly; a replacement drive reuses the
// first vacant slot and updates its capacity/config generation.  A drive that
// first appears after boot gets a new slot only if one is still free, and the
// guest may need to rescan PCI to notice a brand-new function.
typedef struct {
    int registered;                 // a virtio-blk function was added
    int present;                    // a drive is currently attached
    trestle_virtio_blk blk;
    trestle_block_ops ops;
    usb_msc backend;
    xhci_msc *endpoint;             // xhci.msc slot bound at `gen`
    u32 gen;
} rpi_usb_disk;

static rpi_usb_disk g_usb_disks[RPI_USB_DISK_SLOTS];
static const char *const k_usb_disk_names[RPI_USB_DISK_SLOTS] = {
    "virtio-blk-usb0", "virtio-blk-usb1", "virtio-blk-usb2", "virtio-blk-usb3"
};
static const char *const k_usb_slot_labels[RPI_USB_DISK_SLOTS] = {
    "5", "6", "7", "8"
};
static u32 g_msc_seen_gen[RP1_USB_CTRLS][XHCI_MAX_MSC];
static trestle_pci_host *g_rpi_pci_host;

static void log_disk_slot(const char *prefix, u32 slot, const char *suffix)
{
    gh_log(prefix);
    gh_log(k_usb_slot_labels[slot]);
    gh_log(suffix);
}

static rpi_usb_disk *usb_disk_slot_for_new(void)
{
    rpi_usb_disk *fresh = 0;

    for (u32 i = 0; i < RPI_USB_DISK_SLOTS; i++) {
        rpi_usb_disk *d = &g_usb_disks[i];

        if (d->registered && !d->present)
            return d;               // reuse a slot macOS already enumerated
        if (!d->registered && !fresh)
            fresh = d;
    }
    return fresh;
}

static int usb_disk_bind(rpi_usb_disk *d, u32 slot, xhci *x, u32 idx)
{
    int rc = usb_msc_attach(&d->backend, x, idx);

    if (rc != 0) {
        gh_loghex("board: USB disk attach failed, code ", (u64)(i64)rc);
        d->backend.present = 0;
        return rc;
    }
    usb_msc_fill_ops(&d->backend, &d->ops);
    gh_log("board: USB disk          : ");
    gh_log(d->backend.vendor);
    gh_log(d->backend.product);
    gh_log("\n");
    gh_loghex("board: USB disk sectors  : ", d->backend.num_blocks);

    if (!d->registered) {
        if (trestle_virtio_blk_init(&d->blk, k_usb_disk_names[slot], &d->ops,
                                    &d->backend) != TRESTLE_OK ||
            trestle_virtio_blk_add(&d->blk, g_rpi_pci_host,
                                   RPI_SLOT_USBDISK_FIRST + (int)slot) !=
                TRESTLE_OK) {
            gh_log("board: USB disk: virtio-blk registration failed\n");
            d->backend.present = 0;
            return -1;
        }
        d->registered = 1;
        log_disk_slot("board: virtio-blk slot ", slot, " <- USB disk\n");
    } else {
        trestle_virtio_blk_update(&d->blk, &d->ops, &d->backend);
        log_disk_slot("board: USB disk re-attached (slot ", slot, ")\n");
    }
    d->present = 1;
    d->endpoint = &x->msc[idx];
    d->gen = d->endpoint->gen;
    return 0;
}

static void usb_disk_service(void)
{
    for (u32 i = 0; i < RPI_USB_DISK_SLOTS; i++) {
        rpi_usb_disk *d = &g_usb_disks[i];

        if (d->present && !usb_msc_alive(&d->backend)) {
            d->present = 0;
            d->backend.present = 0;     // I/O now fails cleanly
            log_disk_slot("board: USB disk removed (slot ", i, ")\n");
        }
    }
    for (u32 c = 0; c < RP1_USB_CTRLS; c++) {
        if (!g_xhci_up[c])
            continue;
        for (u32 j = 0; j < XHCI_MAX_MSC; j++) {
            xhci_msc *ep = &g_xhci[c].msc[j];
            rpi_usb_disk *d;
            int owned = 0;

            if (!ep->alive || ep->gen == g_msc_seen_gen[c][j])
                continue;
            g_msc_seen_gen[c][j] = ep->gen;
            for (u32 i = 0; i < RPI_USB_DISK_SLOTS; i++) {
                if (g_usb_disks[i].present &&
                    g_usb_disks[i].endpoint == ep &&
                    g_usb_disks[i].gen == ep->gen) {
                    owned = 1;
                    break;
                }
            }
            if (owned)
                continue;
            d = usb_disk_slot_for_new();
            if (!d) {
                gh_log("board: USB disk slots full; another USB disk ignored\n");
                continue;
            }
            (void)usb_disk_bind(d, (u32)(d - g_usb_disks), &g_xhci[c], j);
        }
    }
}

static int add_usb_disk(trestle_pci_host *host)
{
    int n = 0;

    g_rpi_pci_host = host;
    usb_disk_service();
    for (u32 i = 0; i < RPI_USB_DISK_SLOTS; i++)
        if (g_usb_disks[i].present)
            n++;
    return n;
}

// Find the xHCI controllers and their DMA offset.  Returns how many.
static int find_usb(u64 base[RP1_USB_CTRLS], u64 *dma_off, int *dwc3)
{
    int rc;

    if (is_2711()) {
        if (!dma_reachable(g_xhci, sizeof(g_xhci)))
            return 0;
        // The VL805's firmware is already loaded: UEFI did it, and adopting
        // the link instead of resetting it keeps it that way.
        rc = brcm_pcie_adopt(&g_rp1, &brcm_pcie_bcm2711, brcm_pcie_match_xhci);
        if (rc != 0) {
            gh_loghex("board: VL805 (USB)    : not available, code ",
                      (u64)(i64)rc);
            return 0;
        }
        base[0] = g_rp1.bar_cpu[0];
        *dma_off = brcm_pcie_dma_offset(&g_rp1);
        *dwc3 = 0;
        gh_loghex("board: VL805 BAR0 (cpu): ", base[0]);
        return base[0] ? 1 : 0;
    }
    rc = brcm_pcie_adopt(&g_rp1, &brcm_pcie_bcm2712_pcie2,
                         brcm_pcie_match_rp1);
    if (rc != 0) {
        gh_loghex("board: RP1 (USB)      : not available, code ", (u64)(i64)rc);
        if (rc == BRCM_E_NOLINK)
            gh_log("board:   RP1 PCIe link is down\n");
        return 0;
    }
    if (!g_rp1.bar_cpu[1]) {
        gh_log("board: RP1: no peripheral BAR\n");
        return 0;
    }
    gh_loghex("board: RP1 BAR1 (cpu) : ", g_rp1.bar_cpu[1]);
    for (u32 i = 0; i < RP1_USB_CTRLS; i++)
        base[i] = g_rp1.bar_cpu[1] + RP1_XHCI_OFF(i);
    *dma_off = brcm_pcie_dma_offset(&g_rp1);
    *dwc3 = 1;
    return RP1_USB_CTRLS;
}

static int add_usb_input(trestle_pci_host *host)
{
    u64 base[RP1_USB_CTRLS], dma_off = 0;
    u8 keys[32], rel[2], btn[35];
    int rc, ctrls = 0, n_devices = 0, found, dwc3 = 0;

    found = find_usb(base, &dma_off, &dwc3);
    for (u32 i = 0; i < (u32)found; i++) {
        int n;

        g_xhci[i].dwc3 = dwc3;
        rc = xhci_init(&g_xhci[i], base[i], dma_off);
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

    // Present a keyboard and a mouse whether or not one is plugged in now.
    // The virtio-input devices are stable across USB hot-plug, so a keyboard
    // or mouse attached after boot reports through the same guest devices.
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
