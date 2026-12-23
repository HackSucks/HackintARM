// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/tests/pcie_test.c - host-side checks for the virtual root complex,
// the virtio-pci transport and a virtio-blk backend.
//
// This is the model test for the "real hardware as virtio" path: config
// enumeration and BAR assignment, the standard virtio capability layout, one
// descriptor chain through a RAM block backend, MSI-X delivery and INTx
// fallback.
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../include/pci.h"
#include "../include/virtio_blk.h"

static u32 g_msi_count;
static u64 g_msi_addr;
static u32 g_msi_data;
static u32 g_intx_count;
static u32 g_intx_irq;
static int g_intx_level;

static void test_msi(void *ctx, u64 addr, u32 data)
{
    (void)ctx;
    g_msi_count++;
    g_msi_addr = addr;
    g_msi_data = data;
}

static void test_intx(void *ctx, u32 irq, int level)
{
    (void)ctx;
    g_intx_count++;
    g_intx_irq = irq;
    g_intx_level = level;
}

static void put16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

static void put64(u8 *p, u64 v)
{
    put32(p, (u32)v);
    put32(p + 4, (u32)(v >> 32));
}

static u64 cfg_read(trestle_pci_host *h, u32 dev, u32 fn, u32 off, u32 size)
{
    u64 v = 0;

    assert(trestle_pci_config_read(h, 0, dev, fn, off, size, &v) == 1);
    return v;
}

static void cfg_write(trestle_pci_host *h, u32 dev, u32 fn, u32 off,
                      u32 size, u64 v)
{
    assert(trestle_pci_config_write(h, 0, dev, fn, off, size, v) == 1);
}

static void test_config_and_bars(trestle_pci_host *h,
                                 trestle_virtio_blk *blk)
{
    u32 cap;
    u64 v;

    // Host bridge 0:0.0, the ID pair QEMU's GPEX publishes.
    assert(cfg_read(h, 0, 0, 0x00, 2) == 0x1b36);
    assert(cfg_read(h, 0, 0, 0x02, 2) == 0x0008);
    assert(cfg_read(h, 0, 0, 0x0b, 1) == 0x06);

    // Virtio-blk endpoint 0:16.0.
    assert(cfg_read(h, 16, 0, 0x00, 2) == 0x1af4);
    assert(cfg_read(h, 16, 0, 0x02, 2) == 0x1042);
    assert(cfg_read(h, 16, 0, 0x0b, 1) == 0x01);
    cap = (u32)cfg_read(h, 16, 0, 0x34, 1);
    assert(cap == 0x40);
    // Common config capability: vendor-specific, type 1, BAR 0, offset 0.
    assert(cfg_read(h, 16, 0, cap + 0, 1) == 0x09);
    assert(cfg_read(h, 16, 0, cap + 3, 1) == 0x01);
    assert(cfg_read(h, 16, 0, cap + 8, 4) == TRESTLE_VIRTIO_COMMON_OFF);

    // BAR0 sizing and assignment.
    cfg_write(h, 16, 0, 0x10, 4, 0xffffffffu);
    v = cfg_read(h, 16, 0, 0x10, 4);
    assert((u32)v == (u32)~(TRESTLE_VIRTIO_BAR_SIZE - 1));
    cfg_write(h, 16, 0, 0x10, 4, 0x00200000u);
    assert(cfg_read(h, 16, 0, 0x10, 4) == 0x00200000u);
    assert(blk->vdev.pci.bar_base[0] == 0x00200000u);
    // BAR1 is the MSI-X table/PBA BAR.
    cfg_write(h, 16, 0, 0x14, 4, 0xffffffffu);
    assert((u32)cfg_read(h, 16, 0, 0x14, 4) ==
           (u32)~(TRESTLE_VIRTIO_MSIX_BAR_SIZE - 1));
    cfg_write(h, 16, 0, 0x14, 4, 0x00210000u);
    assert(blk->vdev.pci.bar_base[1] == 0x00210000u);

    // MSI-X capability is present and its table is inside the same BAR.
    assert(blk->vdev.pci.msix_cap != 0);
    assert(cfg_read(h, 16, 0, blk->vdev.pci.msix_cap + 0, 1) == 0x11);
}

static void test_virtqueue(trestle_pci_host *h, trestle_virtio_blk *blk)
{
    static u8 descs[3 * 16] __attribute__((aligned(16)));
    static u16 avail[8] __attribute__((aligned(16)));
    static u16 used[8] __attribute__((aligned(16)));
    static u8 hdr[16] __attribute__((aligned(16)));
    static u8 data[512] __attribute__((aligned(16)));
    static u8 status;
    u64 bar = blk->vdev.pci.bar_base[0];

    memset(descs, 0, sizeof(descs));
    memset(avail, 0, sizeof(avail));
    memset(used, 0, sizeof(used));
    memset(hdr, 0, sizeof(hdr));
    memset(data, 0, sizeof(data));
    status = 0xff;

    // Queue 0: three descriptors -> header, data, status.
    put64(descs + 0 * 16 + 0, (u64)(usize)hdr);
    put32(descs + 0 * 16 + 8, 16);
    put16(descs + 0 * 16 + 12, 1); // NEXT
    put16(descs + 0 * 16 + 14, 1);
    put64(descs + 1 * 16 + 0, (u64)(usize)data);
    put32(descs + 1 * 16 + 8, 512);
    put16(descs + 1 * 16 + 12, 3); // NEXT | WRITE
    put16(descs + 1 * 16 + 14, 2);
    put64(descs + 2 * 16 + 0, (u64)(usize)&status);
    put32(descs + 2 * 16 + 8, 1);
    put16(descs + 2 * 16 + 12, 2); // WRITE

    avail[1] = 1; // avail->idx
    avail[2] = 0; // ring[0] = descriptor 0

    {
        u64 val;
#define MMIO_W(off, size, v) do { \
        val = (u64)(v); \
        assert(trestle_pci_host_mmio(h, bar + TRESTLE_VIRTIO_COMMON_OFF + (off), \
                                    (size), 1, &val) == 1); \
    } while (0)
        MMIO_W(0x16, 2, 0); // queue_select = 0
        MMIO_W(0x18, 2, 8); // queue_size
        MMIO_W(0x20, 4, (u32)(usize)descs);
        MMIO_W(0x24, 4, (u32)((u64)(usize)descs >> 32));
        MMIO_W(0x28, 4, (u32)(usize)avail);
        MMIO_W(0x2c, 4, (u32)((u64)(usize)avail >> 32));
        MMIO_W(0x30, 4, (u32)(usize)used);
        MMIO_W(0x34, 4, (u32)((u64)(usize)used >> 32));
        MMIO_W(0x1c, 2, 1); // queue_enable
        MMIO_W(0x14, 1, 7); // ACK|DRIVER|DRIVER_OK
#undef MMIO_W
    }

    // Request 0: read sector 1 into `data`.
    put32(hdr + 0, 0); // VIRTIO_BLK_T_IN
    put64(hdr + 8, 1);
    assert(trestle_pci_host_mmio(h, bar + TRESTLE_VIRTIO_NOTIFY_OFF, 4, 1,
                                 &(u64){0}) == 1);
    assert(used[1] == 1); // used->idx
    assert(((u32 *)used)[1] == 0); // used entry id
    assert(((u32 *)used)[2] == 513); // 512 data bytes + status
    assert(status == 0);
    {
        // The backend has a known pattern at sector 1.
        trestle_memblock *m = (trestle_memblock *)blk->ctx;
        assert(memcmp(data, m->data + 512, 512) == 0);
    }

    // Request 1: write sector 2 from `data`.
    memset(data, 0xa5, sizeof(data));
    put32(hdr + 0, 1); // VIRTIO_BLK_T_OUT
    put64(hdr + 8, 2);
    put16(descs + 1 * 16 + 12, 1); // NEXT only: data is device-readable
    avail[2] = 0; // same chain
    avail[1] = 2; // second available entry points at descriptor 0 again
    avail[3] = 0;
    status = 0xff;
    assert(trestle_pci_host_mmio(h, bar + TRESTLE_VIRTIO_NOTIFY_OFF, 4, 1,
                                 &(u64){0}) == 1);
    assert(used[1] == 2);
    assert(status == 0);
    {
        trestle_memblock *m = (trestle_memblock *)blk->ctx;
        for (u32 i = 0; i < 512; i++)
            assert(m->data[1024 + i] == 0xa5);
    }

    // MSI-X: enable the capability, program vector 1, and raise it.
    {
        u32 cap = blk->vdev.pci.msix_cap;
        u32 off;
        u64 zero = 0;

        cfg_write(h, 16, 0, cap + 2, 2, 0x8000); // enable, no global mask
        off = (u32)(blk->vdev.pci.bar_base[1] +
                    TRESTLE_VIRTIO_MSIX_TABLE_OFF + 16);
        zero = 0x00dead0000ull; // addr low
        assert(trestle_pci_host_mmio(h, off + 0, 4, 1, &zero) == 1);
        zero = 0; // addr high
        assert(trestle_pci_host_mmio(h, off + 4, 4, 1, &zero) == 1);
        zero = 0x5a;
        assert(trestle_pci_host_mmio(h, off + 8, 4, 1, &zero) == 1);
        zero = 0;
        assert(trestle_pci_host_mmio(h, off + 12, 4, 1, &zero) == 1);
        trestle_pci_raise(&blk->vdev.pci, 1);
        assert(g_msi_count == 1);
        assert(g_msi_addr == 0xdead0000ull);
        assert(g_msi_data == 0x5a);
    }

    // INTx fallback when MSI-X is off.  The earlier queue notifications
    // already took this path, so reset the counter first.
    cfg_write(h, 16, 0, blk->vdev.pci.msix_cap + 2, 2, 0);
    g_intx_count = 0;
    trestle_pci_raise(&blk->vdev.pci, 0);
    assert(g_intx_count == 1);
    assert(g_intx_level == 1);
    assert(g_intx_irq == 0x40); // slot 16 -> line 0 with four lines
    trestle_pci_intx_deassert(&blk->vdev.pci);
    assert(g_intx_level == 0);
}

static void test_blk_reconfig(trestle_pci_host *h, trestle_virtio_blk *blk)
{
    static trestle_block_ops ops2;
    static trestle_memblock mem2;
    static u8 disk2[8 * TRESTLE_BLOCK_SIZE];

    // A removable-backend replacement updates capacity and raises config.
    for (u32 i = 0; i < sizeof(disk2); i++)
        disk2[i] = (u8)(i * 3u);
    assert(trestle_memblock_init(&mem2, disk2, sizeof(disk2), &ops2) ==
           TRESTLE_OK);
    g_intx_count = 0;
    g_intx_level = 0;
    trestle_virtio_blk_update(blk, &ops2, &mem2);
    assert(blk->vdev.config_generation == 1);
    assert((blk->vdev.isr & 2u) != 0);
    assert(blk->vdev.config[0] == 8 && blk->vdev.config[1] == 0);
    assert(g_intx_level == 1);
    trestle_pci_intx_deassert(&blk->vdev.pci);
    g_intx_level = 0;
    (void)h;
}

int main(void)
{
    static trestle_pci_host host;
    static trestle_virtio_blk blk;
    static trestle_block_ops ops;
    static trestle_memblock mem;
    static u8 disk[16 * TRESTLE_BLOCK_SIZE];
    trestle_pci_ops pci_ops;

    memset(&pci_ops, 0, sizeof(pci_ops));
    pci_ops.msi = test_msi;
    pci_ops.intx = test_intx;
    trestle_pci_host_init(&host, 0x00100000, 0x00010000,
                          0x00200000, 0x00100000, 0, 0, 0x40, 4, 0);
    host.ops = pci_ops;

    for (u32 i = 0; i < sizeof(disk); i++)
        disk[i] = (u8)(i * 7u);

    assert(trestle_memblock_init(&mem, disk, sizeof(disk), &ops) ==
           TRESTLE_OK);
    assert(trestle_virtio_blk_init(&blk, "virtio-blk-test", &ops, &mem) ==
           TRESTLE_OK);
    assert(trestle_virtio_blk_add(&blk, &host, 16) == TRESTLE_OK);

    test_config_and_bars(&host, &blk);
    test_virtqueue(&host, &blk);
    test_blk_reconfig(&host, &blk);

    // Absent function reads all ones; writes are ignored.
    assert(cfg_read(&host, 17, 0, 0, 2) == 0xffff);
    cfg_write(&host, 17, 0, 0, 2, 0);

    printf("pcie_test: OK (root complex, virtio-pci, virtio-blk, MSI-X, INTx)\n");
    return 0;
}