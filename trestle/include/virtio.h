// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// trestle/include/virtio.h - modern virtio-pci transport and virtqueue core.
//
// A virtio device is a normal trestle_pci_dev with two BARs: BAR0 carries the
// modern virtio PCI capabilities (common config, ISR, device config, notify),
// and BAR1 carries the MSI-X table/PBA.  The device class implements
// trestle_virtio_ops: reset, optional config access, and handle() for one
// descriptor chain.  The transport owns the PCI capability list, feature
// negotiation, queue state, descriptor walking and used-ring completion, so
// adding a new virtio device (block, net, input, ...) is a small device class
// on top of this interface.
#ifndef TRESTLE_VIRTIO_H
#define TRESTLE_VIRTIO_H

#include "pci.h"

#define TRESTLE_VIRTIO_MAX_QUEUES     4
#define TRESTLE_VIRTIO_MAX_QUEUE_SIZE 256
#define TRESTLE_VIRTIO_MAX_BUFS       64
#define TRESTLE_VIRTIO_CONFIG_MAX     256

// BAR layout inside BAR0 (the modern config region).
#define TRESTLE_VIRTIO_COMMON_OFF     0x0000u
#define TRESTLE_VIRTIO_COMMON_LEN     0x1000u
#define TRESTLE_VIRTIO_ISR_OFF        0x1000u
#define TRESTLE_VIRTIO_ISR_LEN        0x1000u
#define TRESTLE_VIRTIO_DEVICE_OFF     0x2000u
#define TRESTLE_VIRTIO_DEVICE_LEN     0x1000u
#define TRESTLE_VIRTIO_NOTIFY_OFF     0x3000u
#define TRESTLE_VIRTIO_NOTIFY_LEN     0x1000u
// The modern config lives in BAR0; the MSI-X table/PBA get their own small
// BAR1, exactly the layout QEMU's modern virtio-pci publishes.
#define TRESTLE_VIRTIO_MSIX_TABLE_OFF 0x0000u
#define TRESTLE_VIRTIO_MSIX_PBA_OFF   0x0800u
#define TRESTLE_VIRTIO_BAR_SIZE       0x4000u
#define TRESTLE_VIRTIO_MSIX_BAR_SIZE  0x1000u

// Feature bits.
#define TRESTLE_VIRTIO_F_RING_INDIRECT_DESC (1ull << 28)
#define TRESTLE_VIRTIO_F_VERSION_1          (1ull << 32)

struct trestle_virtio_dev;

typedef struct trestle_virtio_buf {
    u64 addr;
    u32 len;
    u8  write;
} trestle_virtio_buf;

typedef struct {
    // One descriptor chain.  `bufs` is the walked chain with the write bit
    // from each descriptor; the backend returns the used-ring byte count.
    u32 (*handle)(void *ctx, struct trestle_virtio_dev *vdev, u32 qidx,
                  u16 head, const trestle_virtio_buf *bufs, u32 nbufs);
    void (*reset)(void *ctx, struct trestle_virtio_dev *vdev);
    void (*config_write)(void *ctx, struct trestle_virtio_dev *vdev,
                         u32 off, const u8 *buf, u32 len);
} trestle_virtio_ops;

typedef struct {
    u16 size;
    u16 enable;
    u16 msix_vector;
    u16 notify_off;
    u16 last_avail;
    u16 last_used;
    u64 desc;
    u64 avail;
    u64 used;
} trestle_virtio_queue;

typedef struct trestle_virtio_dev {
    trestle_pci_dev pci;
    const trestle_virtio_ops *ops;
    void *ctx;

    u16 virtio_id;
    u8  class_code;
    u8  class_subclass;
    u8  class_prog_if;
    u64 device_features;

    u32 config_size;
    u8  config[TRESTLE_VIRTIO_CONFIG_MAX];

    u8  status;
    u8  config_generation;
    u32 device_feature_select;
    u32 driver_feature_select;
    u64 driver_features;
    u16 msix_config;
    u16 queue_select;
    u32 max_queues;
    u32 max_queue_size;
    trestle_virtio_queue queues[TRESTLE_VIRTIO_MAX_QUEUES];
    u8  isr;
    u32 deferred_mask;      // queues the class drives itself, see below
} trestle_virtio_dev;

// Initialise a virtio device (fills the PCI config template and caps) and
// attach it to `host` at bus 0 slot `slot`.  `vdev` must stay alive.
trestle_status trestle_virtio_init(trestle_virtio_dev *vdev,
                                   const char *name, u16 virtio_id,
                                   const trestle_virtio_ops *ops, void *ctx);
trestle_status trestle_virtio_add(trestle_pci_host *host,
                                  trestle_virtio_dev *vdev, int slot);

void trestle_virtio_set_features(trestle_virtio_dev *vdev, u64 features);
void trestle_virtio_set_config(trestle_virtio_dev *vdev,
                               const void *data, u32 len);
// Tell the guest the device configuration changed: bump config_generation,
// set the ISR config-change bit and raise the config vector (or INTx when
// MSI-X config vectoring is not enabled).
void trestle_virtio_notify_config(trestle_virtio_dev *vdev);
// Class-specific setup, called between init and add.  A class that needs
// more queues (virtio-net control/rx/tx, virtio-input event/status, ...)
// gets one MSI-X vector per queue plus one for config.
void trestle_virtio_set_class(trestle_virtio_dev *vdev, u8 class_code,
                              u8 subclass, u8 prog_if);
void trestle_virtio_set_queues(trestle_virtio_dev *vdev, u32 queues);

// Device-initiated queues.  Most classes answer a descriptor chain when the
// driver notifies (handle()).  A device->driver queue, such as virtio-input's
// event queue, is the other way round: the driver parks empty buffers and the
// device fills one whenever it has something to say.  The transport ignores
// notifications on the queues in `queue_mask`; the class takes parked chains
// with trestle_virtio_queue_take(), completes them, and raises one interrupt
// with trestle_virtio_queue_kick().  Call between init and add.
void trestle_virtio_set_deferred(trestle_virtio_dev *vdev, u32 queue_mask);
// 0 and *head/bufs/*nbufs filled; -1 if no chain is parked (or the queue is not
// running); -2 if a chain was malformed (it is consumed and completed empty).
int trestle_virtio_queue_take(trestle_virtio_dev *vdev, u32 qidx, u16 *head,
                              trestle_virtio_buf *bufs, u32 *nbufs);
void trestle_virtio_queue_complete(trestle_virtio_dev *vdev, u32 qidx,
                                   u16 head, u32 used_len);
// Raise the queue's interrupt (MSI-X vector, else INTx) unless the driver set
// VRING_AVAIL_F_NO_INTERRUPT.  Call once after a batch of completions.
void trestle_virtio_queue_kick(trestle_virtio_dev *vdev, u32 qidx);

// Guest-DMA helpers.  Guest physical addresses are identity-mapped under
// Trestle; on aarch64 EL2 runs with its MMU off, so each access does the
// cache maintenance the guest would otherwise expect from a coherent device.
void trestle_dma_read(u64 pa, void *dst, u32 len);
void trestle_dma_write(u64 pa, const void *src, u32 len);

#endif // TRESTLE_VIRTIO_H
