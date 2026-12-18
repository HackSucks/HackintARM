// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/src/pci.c - the virtual PCIe root complex.
//
// This is the register/transport half of the DesignWare/GPEX-shaped bridge:
// an ECAM access decoder, bus-0 config space for the host bridge and virtual
// functions, BAR sizing and routing, MSI-X tables and INTx folding.  Device
// models implement only their BAR MMIO; see include/pci.h.
#include "pci.h"

// ---------------------------------------------------------------------------
// Small little-endian helpers.  Trestle is freestanding and has no libc.
// ---------------------------------------------------------------------------
static void pci_zero(u8 *p, usize n)
{
    for (usize i = 0; i < n; i++)
        p[i] = 0;
}

static void pci_copy(u8 *d, const u8 *s, usize n)
{
    for (usize i = 0; i < n; i++)
        d[i] = s[i];
}

static u16 pci_rd16(const u8 *p)
{
    return (u16)p[0] | ((u16)p[1] << 8);
}

static void pci_wr16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void pci_wr32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static u64 pci_le_value(const u8 *p, u32 size)
{
    u64 v = 0;

    for (u32 i = 0; i < size && i < 8; i++)
        v |= (u64)p[i] << (8 * i);
    return v;
}

static void pci_le_store(u8 *p, u32 size, u64 v)
{
    for (u32 i = 0; i < size && i < 8; i++)
        p[i] = (u8)(v >> (8 * i));
}

// ---------------------------------------------------------------------------
// Physical ECAM forwarding (bring-up only).
// ---------------------------------------------------------------------------
static u64 pci_phys_rd(trestle_pci_host *h, u64 off, u32 size)
{
    u64 addr = h->ecam_base + off;

    if (!h->passthrough || off + size > h->ecam_size)
        return ~0ull;
    switch (size) {
    case 1:
        return *(volatile u8 *)(usize)addr;
    case 2:
        return *(volatile u16 *)(usize)addr;
    case 4:
        return *(volatile u32 *)(usize)addr;
    default:
        return ~0ull;
    }
}

static void pci_phys_wr(trestle_pci_host *h, u64 off, u32 size, u64 value)
{
    u64 addr = h->ecam_base + off;

    if (!h->passthrough || off + size > h->ecam_size)
        return;
    switch (size) {
    case 1:
        *(volatile u8 *)(usize)addr = (u8)value;
        break;
    case 2:
        *(volatile u16 *)(usize)addr = (u16)value;
        break;
    case 4:
        *(volatile u32 *)(usize)addr = (u32)value;
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Host bridge 0:0.0 config space (QEMU GPEX IDs: 1b36:0008).
// ---------------------------------------------------------------------------
static void pci_host_bridge_cfg(u8 *buf)
{
    pci_zero(buf, TRESTLE_PCI_CFG_SIZE);
    pci_wr16(buf + 0x00, 0x1b36);
    pci_wr16(buf + 0x02, 0x0008);
    // class 0x060000 (host bridge), header type 0.
    buf[0x0b] = 0x06;
    pci_wr16(buf + 0x2c, 0x1af4);
    pci_wr16(buf + 0x2e, 0x1100);
}

// ---------------------------------------------------------------------------
// Helpers.
// ---------------------------------------------------------------------------
static trestle_pci_dev *pci_find_dev(trestle_pci_host *h, u32 dev, u32 fn)
{
    if (dev == 0 && fn == 0)
        return 0; // host bridge, handled separately
    for (u32 i = 0; i < h->dev_count; i++) {
        trestle_pci_dev *d = h->devs[i];
        if (d && (u32)d->slot == dev && (u32)d->fn == fn)
            return d;
    }
    return 0;
}

static int pci_is_host_bridge(u32 dev, u32 fn)
{
    return dev == 0 && fn == 0;
}

static void pci_device_cfg(const trestle_pci_dev *dev, u8 *buf)
{
    pci_copy(buf, dev->config, TRESTLE_PCI_CFG_SIZE);
    for (u32 i = 0; i < TRESTLE_PCI_MAX_BARS; i++) {
        u32 size = dev->bar_size[i];
        u32 flags = dev->bar_flags[i] & 0xfu;
        u64 mask, base;

        if (size == 0) {
            if (i < TRESTLE_PCI_MAX_BARS - 1 && dev->bar_is64[i]) {
                // Should not happen: a 64-bit BAR always has a size.
            }
            continue;
        }
        mask = ~((u64)size - 1) & (dev->bar_is64[i] ? ~0ull : 0xffffffffull);
        base = dev->bar_base[i];
        if (dev->bar_probe[i]) {
            pci_wr32(buf + 0x10 + 4 * i, (u32)mask | flags);
            if (dev->bar_is64[i])
                pci_wr32(buf + 0x10 + 4 * (i + 1), (u32)(mask >> 32));
        } else {
            pci_wr32(buf + 0x10 + 4 * i,
                     (u32)(base & 0xffffffffull) | flags);
            if (dev->bar_is64[i])
                pci_wr32(buf + 0x10 + 4 * (i + 1),
                         (u32)(base >> 32));
        }
        if (dev->bar_is64[i] && i + 1 < TRESTLE_PCI_MAX_BARS)
            i++;
    }
}

static int pci_msix_enabled(const trestle_pci_dev *dev)
{
    if (!dev->msix_cap || dev->msix_cap + 4 > TRESTLE_PCI_CFG_SIZE)
        return 0;
    return (pci_rd16(dev->config + dev->msix_cap + 2) & 0x8000u) != 0;
}

static int pci_msix_global_masked(const trestle_pci_dev *dev)
{
    if (!dev->msix_cap || dev->msix_cap + 4 > TRESTLE_PCI_CFG_SIZE)
        return 0;
    return (pci_rd16(dev->config + dev->msix_cap + 2) & 0x4000u) != 0;
}

static void pci_msix_deliver(trestle_pci_dev *dev, u32 vector)
{
    u32 addr_lo = dev->msix_table[vector][0];
    u32 addr_hi = dev->msix_table[vector][1];
    u32 data = dev->msix_table[vector][2];
    u64 addr = ((u64)addr_hi << 32) | addr_lo;

    if (addr == 0)
        return;
    if (dev->host && dev->host->ops.msi)
        dev->host->ops.msi(dev->host->ops.ctx, addr, data);
}

static void pci_msix_flush(trestle_pci_dev *dev)
{
    if (!pci_msix_enabled(dev) || pci_msix_global_masked(dev))
        return;
    for (u32 v = 0; v < dev->msix_vectors && v < TRESTLE_PCI_MAX_MSIX; v++) {
        if (!(dev->msix_pending & (1u << v)))
            continue;
        if (dev->msix_table[v][3] & 1u)
            continue;
        dev->msix_pending &= ~(1u << v);
        pci_msix_deliver(dev, v);
    }
}

static void pci_intx_raise(trestle_pci_dev *dev)
{
    trestle_pci_host *h = dev->host;
    u32 lines, line, irq;

    if (!h || !dev->intx_pin)
        return;
    lines = h->intx_lines ? h->intx_lines : 1;
    line = ((u32)dev->slot + (u32)dev->intx_pin - 1) % lines;
    irq = h->intx_base + line;
    dev->intx_asserted = 1;
    if (h->ops.intx)
        h->ops.intx(h->ops.ctx, irq, 1);
}

void trestle_pci_raise(trestle_pci_dev *dev, u16 vector)
{
    if (!dev)
        return;
    if (dev->msix_cap && pci_msix_enabled(dev)) {
        if (vector < dev->msix_vectors && vector < TRESTLE_PCI_MAX_MSIX) {
            if (pci_msix_global_masked(dev) ||
                (dev->msix_table[vector][3] & 1u)) {
                dev->msix_pending |= 1u << vector;
                return;
            }
            pci_msix_deliver(dev, vector);
            return;
        }
    }
    pci_intx_raise(dev);
}

void trestle_pci_intx_deassert(trestle_pci_dev *dev)
{
    trestle_pci_host *h;

    if (!dev || !dev->intx_asserted)
        return;
    dev->intx_asserted = 0;
    h = dev->host;
    if (h && h->ops.intx) {
        u32 lines = h->intx_lines ? h->intx_lines : 1;
        u32 line = ((u32)dev->slot + (u32)dev->intx_pin - 1) % lines;
        h->ops.intx(h->ops.ctx, h->intx_base + line, 0);
    }
}

// ---------------------------------------------------------------------------
// BAR sizing and assignment.
// ---------------------------------------------------------------------------
static void pci_bar_changed(trestle_pci_host *h, trestle_pci_dev *dev,
                            u32 i, u64 old_base)
{
    u64 base = dev->bar_base[i];

    if (base == old_base || base == 0)
        return;
    if (h && h->ops.bar_map)
        h->ops.bar_map(h->ops.ctx, base, dev->bar_size[i]);
}

static void pci_bar_write_low(trestle_pci_dev *dev, u32 i, u32 value)
{
    u64 old = dev->bar_base[i];
    u64 align = (u64)dev->bar_size[i] - 1;
    u64 base;

    if (value == 0xffffffffu) {
        dev->bar_probe[i] = 1;
        return;
    }
    dev->bar_probe[i] = 0;
    base = (u32)value;
    if (dev->bar_is64[i]) {
        base |= old & 0xffffffff00000000ull;
        base &= ~(align | 0xfull);
    } else {
        base &= 0xffffffffull;
        base &= ~(align | 0xfull);
    }
    dev->bar_base[i] = base;
    pci_bar_changed(dev->host, dev, i, old);
}

static void pci_bar_write_high(trestle_pci_dev *dev, u32 i, u32 value)
{
    u64 old = dev->bar_base[i];
    u64 align = (u64)dev->bar_size[i] - 1;
    u64 base;

    if (value == 0xffffffffu) {
        dev->bar_probe[i] = 1;
        return;
    }
    dev->bar_probe[i] = 0;
    base = (old & 0xffffffffull) | ((u64)value << 32);
    base &= ~(align | 0xfull);
    dev->bar_base[i] = base;
    pci_bar_changed(dev->host, dev, i, old);
}

static int pci_write_bar(trestle_pci_dev *dev, u32 off, u32 size, u64 value)
{
    for (u32 i = 0; i < TRESTLE_PCI_MAX_BARS; i++) {
        u32 lo = 0x10 + 4 * i;
        if (!dev->bar_size[i])
            continue;
        if (off == lo && size == 4) {
            pci_bar_write_low(dev, i, (u32)value);
            return 1;
        }
        if (dev->bar_is64[i] && i + 1 < TRESTLE_PCI_MAX_BARS) {
            if (off == lo && size == 8) {
                pci_bar_write_low(dev, i, (u32)value);
                pci_bar_write_high(dev, i, (u32)(value >> 32));
                return 1;
            }
            if (off == lo + 4 && size == 4) {
                pci_bar_write_high(dev, i, (u32)value);
                return 1;
            }
            i++; // high half is not a separate BAR
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Config access.
// ---------------------------------------------------------------------------
int trestle_pci_config_read(trestle_pci_host *h, u32 bus, u32 dev, u32 fn,
                            u32 off, u32 size, u64 *value)
{
    u8 buf[TRESTLE_PCI_CFG_SIZE];
    u64 phys_off;
    trestle_pci_dev *d;

    if (!h || !value)
        return 0;
    if (size != 1 && size != 2 && size != 4 && size != 8)
        return 0;
    off &= 0xfffu;
    phys_off = ((u64)bus << 20) | ((u64)dev << 15) |
               ((u64)fn << 12) | (off & 0xfffu);

    if (bus == 0 && pci_is_host_bridge(dev, fn)) {
        if (off + size > TRESTLE_PCI_CFG_SIZE) {
            *value = 0;
            return 1;
        }
        pci_host_bridge_cfg(buf);
        *value = pci_le_value(buf + off, size);
        return 1;
    }
    if (bus == 0) {
        d = pci_find_dev(h, dev, fn);
        if (d) {
            if (off + size > TRESTLE_PCI_CFG_SIZE) {
                *value = 0;
                return 1;
            }
            pci_device_cfg(d, buf);
            *value = pci_le_value(buf + off, size);
            return 1;
        }
    }
    if (h->passthrough && phys_off + size <= h->ecam_size) {
        *value = pci_phys_rd(h, phys_off, size);
        return 1;
    }
    // No function: PCI returns all ones for every byte.
    *value = (size == 8) ? ~0ull : ((1ull << (size * 8)) - 1);
    return 1;
}

int trestle_pci_config_write(trestle_pci_host *h, u32 bus, u32 dev, u32 fn,
                             u32 off, u32 size, u64 value)
{
    u64 phys_off;
    trestle_pci_dev *d;

    if (!h)
        return 0;
    if (size != 1 && size != 2 && size != 4 && size != 8)
        return 0;
    off &= 0xfffu;
    phys_off = ((u64)bus << 20) | ((u64)dev << 15) |
               ((u64)fn << 12) | (off & 0xfffu);

    if (bus == 0 && pci_is_host_bridge(dev, fn)) {
        // The virtual host bridge is read-only; command/status are unused.
        return 1;
    }
    if (bus == 0) {
        d = pci_find_dev(h, dev, fn);
        if (d) {
            if (off < TRESTLE_PCI_CFG_SIZE && pci_write_bar(d, off, size,
                                                             value))
                return 1;
            if (off < TRESTLE_PCI_CFG_SIZE) {
                u32 n = size;
                if (off + n > TRESTLE_PCI_CFG_SIZE)
                    n = TRESTLE_PCI_CFG_SIZE - off;
                pci_le_store(d->config + off, n, value);
                if (d->msix_cap)
                    pci_msix_flush(d);
            }
            return 1;
        }
    }
    if (h->passthrough && phys_off + size <= h->ecam_size) {
        pci_phys_wr(h, phys_off, size, value);
        return 1;
    }
    return 1; // write to an absent function is ignored
}

// ---------------------------------------------------------------------------
// BAR MMIO.
// ---------------------------------------------------------------------------
static int pci_msix_table_access(trestle_pci_dev *dev, u8 bar, u64 off,
                                 u32 size, int is_write, u64 *value)
{
    u8 *tbl = (u8 *)dev->msix_table;
    u32 tbl_len = (u32)dev->msix_vectors * 16u;

    if (!dev->msix_cap || bar != dev->msix_bar)
        return 0;
    if (off >= dev->msix_table_off && off < dev->msix_table_off + tbl_len) {
        u32 rel = (u32)(off - dev->msix_table_off);
        if (is_write) {
            if (rel + size <= tbl_len)
                pci_le_store(tbl + rel, size, *value);
            pci_msix_flush(dev);
        } else {
            *value = (rel + size <= tbl_len) ? pci_le_value(tbl + rel, size)
                                             : ~0ull;
        }
        return 1;
    }
    if (off >= dev->msix_pba_off && off < dev->msix_pba_off + 8u) {
        u32 rel = (u32)(off - dev->msix_pba_off);
        u8 pba[8];

        for (u32 i = 0; i < 8; i++)
            pba[i] = (u8)(dev->msix_pending >> (8 * i));
        if (is_write) {
            // PBA is read-only from the guest.
        } else {
            *value = (rel + size <= 8) ? pci_le_value(pba + rel, size)
                                       : 0;
        }
        return 1;
    }
    return 0;
}

int trestle_pci_host_mmio(trestle_pci_host *h, u64 addr, u32 size,
                          int is_write, u64 *value)
{
    if (!h || !value)
        return 0;
    if (size != 1 && size != 2 && size != 4 && size != 8)
        return 0;
    for (u32 n = 0; n < h->dev_count; n++) {
        trestle_pci_dev *d = h->devs[n];

        if (!d)
            continue;
        for (u32 i = 0; i < TRESTLE_PCI_MAX_BARS; i++) {
            u64 base = d->bar_base[i];
            u32 bsz = d->bar_size[i];
            u64 off;

            if (!base || !bsz)
                continue;
            if (addr < base || addr + size > base + bsz)
                continue;
            off = addr - base;
            if (pci_msix_table_access(d, (u8)i, off, size, is_write, value))
                return 1;
            if (is_write) {
                if (d->bar_write &&
                    d->bar_write(d, (u8)i, off, size, *value) == TRESTLE_OK)
                    return 1;
            } else {
                if (d->bar_read &&
                    d->bar_read(d, (u8)i, off, size, value) == TRESTLE_OK)
                    return 1;
            }
            return 0;
        }
    }
    return 0;
}

int trestle_pci_host_owns(const trestle_pci_host *h, u64 addr)
{
    if (!h)
        return 0;
    if (addr >= h->ecam_base && addr < h->ecam_base + h->ecam_size)
        return 1;
    for (u32 n = 0; n < h->dev_count; n++) {
        const trestle_pci_dev *d = h->devs[n];
        if (!d)
            continue;
        for (u32 i = 0; i < TRESTLE_PCI_MAX_BARS; i++) {
            if (d->bar_base[i] && d->bar_size[i] &&
                addr >= d->bar_base[i] &&
                addr < d->bar_base[i] + d->bar_size[i])
                return 1;
        }
    }
    return 0;
}

// ---------------------------------------------------------------------------
// Setup.
// ---------------------------------------------------------------------------
void trestle_pci_make_endpoint(trestle_pci_dev *dev,
                               u16 vendor, u16 device,
                               u8 class_code, u8 subclass, u8 prog_if,
                               u8 revision, u16 subsys_vendor, u16 subsys)
{
    if (!dev)
        return;
    pci_zero(dev->config, TRESTLE_PCI_CFG_SIZE);
    pci_wr16(dev->config + 0x00, vendor);
    pci_wr16(dev->config + 0x02, device);
    dev->config[0x06] = 0x10; // status: capabilities list
    dev->config[0x08] = revision;
    dev->config[0x09] = prog_if;
    dev->config[0x0a] = subclass;
    dev->config[0x0b] = class_code;
    pci_wr16(dev->config + 0x2c, subsys_vendor);
    pci_wr16(dev->config + 0x2e, subsys);
}

trestle_status trestle_pci_host_add(trestle_pci_host *h, trestle_pci_dev *dev,
                                    int slot, int fn)
{
    if (!h || !dev || slot < 0 || slot > 31 || fn < 0 || fn > 7)
        return TRESTLE_ERR_INVAL;
    if (h->dev_count >= TRESTLE_PCI_MAX_DEVS)
        return TRESTLE_ERR_NOMEM;
    for (u32 i = 0; i < h->dev_count; i++) {
        if (h->devs[i] && h->devs[i]->slot == slot &&
            h->devs[i]->fn == fn)
            return TRESTLE_ERR_INVAL;
    }
    if (dev->intx_pin == 0) {
        dev->intx_pin = 1;
        dev->config[0x3d] = 1;
    }
    dev->slot = slot;
    dev->fn = fn;
    dev->host = h;
    h->devs[h->dev_count++] = dev;
    return TRESTLE_OK;
}

void trestle_pci_host_init(trestle_pci_host *h,
                           u64 ecam_base, u64 ecam_size,
                           u64 mmio_base, u64 mmio_size,
                           u64 mmio64_base, u64 mmio64_size,
                           u32 intx_base, u32 intx_lines,
                           int passthrough)
{
    if (!h)
        return;
    pci_zero((u8 *)h, sizeof(*h));
    h->ecam_base = ecam_base;
    h->ecam_size = ecam_size;
    h->mmio_base = mmio_base;
    h->mmio_size = mmio_size;
    h->mmio64_base = mmio64_base;
    h->mmio64_size = mmio64_size;
    h->intx_base = intx_base;
    h->intx_lines = intx_lines;
    h->passthrough = passthrough;
}
