#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
"""Build the service guest's device tree from QEMU's own machine tree.

XNU reads Apple's ADT; the co-located service guest boots Linux, which reads
a real flattened device tree (FDT).  QEMU already generates a complete,
correct tree for the machine it is emulating -- GICv3, the arch timer, the
PL011, the PCIe host bridge with both the low and the high MMIO windows, the
virtio transports.  Rather than write a second machine description by hand,
this takes QEMU's dump and narrows it to the service's view:

  * keep exactly one CPU node -- the physical core the service runs on -- and
    drop /cpus/cpu-map, so the (SMP=n) service kernel matches the core it was
    started on;
  * put zero placeholders in /memory/reg and /chosen/linux,initrd-start/end.
    Gatehouse rewrites those at boot (it alone knows where the window landed
    and where the initramfs was copied), and the widths here are the final
    widths so the in-place patch never moves the blob.  /memory/reg has room
    for two banks: the service window and Gatehouse's optional low-DMA bank;
  * set /chosen/bootargs for the serial console and the service as PID 1.

Everything else (addresses, interrupt maps, the MSI frame) stays exactly as
QEMU describes the machine, which is the same tree the rest of the loader and
the ADT already agree on.

Usage:
    build_service_dtb.py --in machine.dtb --out service.dtb --cpu 6 \
        [--bootargs "..."]
"""
import argparse
import struct
import sys

import libfdt

# Return the negative error code instead of raising when a node has no more
# children; these walkers run off the end of every group of siblings.
_NF = (libfdt.FDT_ERR_NOTFOUND,)


def top_child(fdt, prefix):
    """Offset of a top-level node named prefix or prefix@..., or -1."""
    off = fdt.first_subnode(0, quiet=_NF)
    while off >= 0:
        name = fdt.get_name(off)
        if name == prefix or name.startswith(prefix + "@"):
            return off
        off = fdt.next_subnode(off, quiet=_NF)
    return -1


def subnode_named(fdt, parent, name):
    off = fdt.first_subnode(parent, quiet=_NF)
    while off >= 0:
        if fdt.get_name(off) == name:
            return off
        off = fdt.next_subnode(off, quiet=_NF)
    return -1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--in", dest="src", required=True)
    ap.add_argument("--out", dest="dst", required=True)
    ap.add_argument("--cpu", type=int, required=True,
                    help="physical core index the service runs on (MPIDR aff0)")
    ap.add_argument("--bootargs", default="console=ttyAMA0,115200 "
                    "earlycon=pl011,0x09000000 rdinit=/init loglevel=7")
    args = ap.parse_args()

    with open(args.src, "rb") as f:
        fdt = libfdt.Fdt(bytearray(f.read()))

    # /cpus: keep only the service's core, drop the topology map (it names the
    # CPUs we are about to delete).
    cpus = top_child(fdt, "cpus")
    if cpus < 0:
        sys.exit("service dtb: no /cpus node")
    cpu_map = subnode_named(fdt, cpus, "cpu-map")
    if cpu_map >= 0:
        fdt.del_node(cpu_map)

    # del_node compacts the struct block, so offsets after the deleted node move;
    # look a fresh node up by name each time rather than holding stale offsets.
    keep = "cpu@%d" % args.cpu
    while True:
        victim = -1
        off = fdt.first_subnode(cpus, quiet=_NF)
        while off >= 0:
            name = fdt.get_name(off)
            if name.startswith("cpu@") and name != keep:
                victim = off
                break
            off = fdt.next_subnode(off, quiet=_NF)
        if victim < 0:
            break
        fdt.del_node(victim)
    if subnode_named(fdt, cpus, keep) < 0:
        sys.exit("service dtb: /cpus/%s not in the machine tree" % keep)

    # /memory: rename to the unit-address-free form and zero the placeholder
    # that Gatehouse overwrites with the real window.
    mem = top_child(fdt, "memory")
    if mem < 0:
        sys.exit("service dtb: no /memory node")
    fdt.set_name(mem, "memory")
    # Two 64-bit (address, size) banks: the service window and Gatehouse's
    # optional low (<4 GiB) DMA bank.  Linux skips a zero-sized bank, so trees
    # on machines without a low DMA window can fill both slots with zeros.
    fdt.setprop(mem, "reg", bytes(32))

    # QEMU's machine tree advertises a PL061 GPIO controller at 0x09030000
    # that the machine does not actually instantiate (build_adt.py leaves it
    # out for the same reason).  Linux probes it, reads a register and takes a
    # synchronous external abort, which kills PID 1.  Drop it and its
    # gpio-keys consumer.
    #
    # Drop the PCIe host bridge too.  The service's display path is QEMU's
    # virtio-gpu over virtio-mmio (below), so it needs no PCI -- and the PCIe
    # bus is XNU's: its devices live in the 64-bit MMIO window at 512 GiB,
    # which is outside the 39-bit stage-2 the guests share, and a host that
    # enumerated it would also reassign the BARs of XNU's virtio devices.
    # With no host bridge, the service's Linux never touches that bus.
    for name in ("gpio-keys", "pl061", "pcie"):
        # Delete every instance, not just the first: secure=on QEMU trees
        # carry both a disabled secure-world PL061 and the normal one, and
        # deleting only one leaves the uninstantiated node for Linux to probe.
        while True:
            off = top_child(fdt, name)
            if off < 0:
                break
            fdt.del_node(off)

    # Replace the physical GIC with the Lantern paravirtual interrupt
    # controller.  Gatehouse owns the real GIC (XNU's) and never lets the
    # service program it; instead it takes the service's own interrupts at
    # EL2, records them in a shared pending bitmap, and raises HCR_EL2.VI.
    # The service's irqchip driver (drivers/irqchip/irq-lantern.c) reads that
    # bitmap.  So the GIC node goes away and the interrupt controller becomes
    # a small MMIO node gatehouse traps, at the (now unused) distributor
    # address.
    gic = top_child(fdt, "intc")
    if gic < 0:
        sys.exit("service dtb: no GIC node to replace")
    gic_ph = fdt.get_phandle(gic)
    fdt.del_node(gic)

    # A fresh phandle: the highest in the tree plus one.
    max_ph = 0
    off = fdt.first_subnode(0, quiet=_NF)
    while off >= 0:
        try:
            max_ph = max(max_ph, fdt.get_phandle(off))
        except libfdt.FdtException:
            pass
        off = fdt.next_subnode(off, quiet=_NF)
    irq_ph = max_ph + 1

    irq = fdt.add_subnode(0, "lantern-irq@8000000")
    fdt.setprop(irq, "compatible", b"lantern,irqchip\0")
    fdt.setprop(irq, "reg", struct.pack(">IIII", 0, 0x08000000, 0, 0x1000))
    fdt.setprop(irq, "interrupt-controller", b"")
    fdt.setprop(irq, "#interrupt-cells", struct.pack(">I", 3))
    fdt.setprop(irq, "phandle", struct.pack(">I", irq_ph))

    # Repoint every interrupt-parent that named the GIC; nodes that inherit
    # the root's interrupt-parent come along for free.  Collect the offsets
    # first: setprop() may move the struct block out from under the walk.
    def walk(off):
        yield off
        child = fdt.first_subnode(off, quiet=_NF)
        while child >= 0:
            yield from walk(child)
            child = fdt.next_subnode(child, quiet=_NF)

    reparent = []
    for off in walk(0):
        po = fdt.first_property_offset(off, quiet=_NF)
        while po >= 0:
            prop = fdt.get_property_by_offset(po)
            if (prop.name == "interrupt-parent" and
                    len(prop) == 4 and
                    prop.as_uint32() == gic_ph):
                reparent.append(off)
                break
            po = fdt.next_property_offset(po, quiet=_NF)
    for off in reparent:
        fdt.setprop(off, "interrupt-parent", struct.pack(">I", irq_ph))

    # /chosen: the service's command line, and the initrd placeholders.
    chosen = top_child(fdt, "chosen")
    if chosen < 0:
        chosen = fdt.add_subnode(0, "chosen")
    fdt.setprop(chosen, "bootargs", args.bootargs.encode() + b"\0")
    fdt.setprop(chosen, "linux,initrd-start", bytes(8))
    fdt.setprop(chosen, "linux,initrd-end", bytes(8))
    # Placeholders for the Lantern window Gatehouse publishes: the mailbox's
    # physical address and the DRAM base/size the service maps to drive the
    # PVG itself (Slice B).  gh_fdt_setprop only overwrites existing
    # properties, so they must exist in the template with the final 8-byte
    # width or the loader cannot fill them and the service finds no mailbox.
    fdt.setprop(chosen, "lantern,mailbox", bytes(8))
    fdt.setprop(chosen, "lantern,ram-base", bytes(8))
    fdt.setprop(chosen, "lantern,ram-size", bytes(8))
    # The firmware's single virtio-gpu scanout: Gatehouse fills in the
    # physical address, width, height and stride once it has located the
    # Blt-only GOP's backing store.  The service maps it through /dev/mem
    # and blits reims frames there, so UEFI, XNU boot graphics and the
    # service all share one display.
    fdt.setprop(chosen, "hackintarm,boot-fb", bytes(20))
    # A deterministic service: no KASLR seed, so the Image's placement is the
    # one Gatehouse chose.
    for prop in ("kaslr-seed", "rng-seed"):
        try:
            fdt.delprop(chosen, prop)
        except libfdt.FdtException:
            pass

    with open(args.dst, "wb") as f:
        f.write(fdt.as_bytearray())
    print("service dtb: %s (cpu@%d) -> %s" % (args.src, args.cpu, args.dst))


if __name__ == "__main__":
    main()