#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
"""Build the Raspberry Pi 5 service guest's device tree from the board DTB.

The co-located service is a tiny Linux guest running beside XNU under
Gatehouse.  XNU owns the real PCIe controllers and RP1, so the service tree
must not carry them; it keeps only the blocks the service itself needs:

  * one CPU (cpu@0) and its cache nodes;
  * the ARM arch timer and the fixed UART clocks;
  * the BCM2712 PM block, firmware mailbox and firmware clocks/reset;
  * the PL011 debug UART and the V3D GPU node (status = "okay");
  * /memory and /chosen placeholders Gatehouse rewrites at boot.

The physical GIC is replaced with Gatehouse's Lantern paravirtual irqchip at
the Pi 5 distributor address (0x107fff9000), and every interrupt-parent that
named the GIC is repointed at it.  A simple-framebuffer child under /chosen is
added as a placeholder: Gatehouse fills in the UEFI GOP framebuffer address,
width, height, stride and format before the service boots, and Linux's
simpledrm binds to it.

Usage:
    build_board_service_dtb.py --in bcm2712d0-rpi-5-b.dtb --out service.dtb
"""
import argparse
import struct
import sys

import libfdt

_NF = (libfdt.FDT_ERR_NOTFOUND,)

GIC_PHYS = 0x107FFF9000
GIC_NODE = "lantern-irq@107fff9000"
FRAMEBUFFER_NODE = "framebuffer@0"
DEFAULT_BOOTARGS = ("console=ttyAMA0,115200 earlycon=pl011,0x107d001000 "
                    "rdinit=/init loglevel=7 lantern_mailbox=1 "
                    "swiotlb=1024")


def children(fdt, off):
    ch = fdt.first_subnode(off, quiet=_NF)
    while ch >= 0:
        yield ch
        ch = fdt.next_subnode(ch, quiet=_NF)


def top_child(fdt, prefix):
    for ch in children(fdt, 0):
        name = fdt.get_name(ch)
        if name == prefix or name.startswith(prefix + "@"):
            return ch
    return -1


def child_named(fdt, parent, name):
    for ch in children(fdt, parent):
        if fdt.get_name(ch) == name:
            return ch
    return -1


def find_compatible(fdt, compatible, start=0):
    """First node (depth-first) whose compatible list contains `compatible`."""
    if isinstance(compatible, str):
        compatible = compatible.encode("ascii")
    if start != 0:
        try:
            if compatible in bytes(fdt.getprop(start, "compatible")).split(b"\0"):
                return start
        except libfdt.FdtException:
            pass
    for ch in children(fdt, start):
        hit = find_compatible(fdt, compatible, ch)
        if hit >= 0:
            return hit
    return -1


def all_phandles(fdt):
    out = []
    def walk(off):
        for name in ("phandle", "linux,phandle"):
            try:
                out.append(struct.unpack(">I", bytes(fdt.getprop(off, name)))[0])
                break
            except libfdt.FdtException:
                pass
        for ch in children(fdt, off):
            walk(ch)
    walk(0)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--in", dest="src", required=True)
    ap.add_argument("--out", dest="dst", required=True)
    ap.add_argument("--bootargs", default=DEFAULT_BOOTARGS)
    ap.add_argument("--machine", default="pi5")
    args = ap.parse_args()

    with open(args.src, "rb") as f:
        fdt = libfdt.Fdt(bytearray(f.read()))

    root_compat = bytes(fdt.getprop(0, "compatible"))
    if b"brcm,bcm2712" not in root_compat:
        sys.exit("service dtb: %s is not a BCM2712 board tree" % args.src)

    # Locate the nodes we need before pruning.  The D0/C1 firmware trees use
    # slightly different node names (soc@107c000000 vs soc, gpu@... vs v3d@...),
    # so match on compatible strings and keep the existing node names.
    soc = top_child(fdt, "soc")
    axi = top_child(fdt, "axi")
    gic = find_compatible(fdt, "arm,gic-400")
    gpu = find_compatible(fdt, "brcm,2712-v3d")
    pm = find_compatible(fdt, "brcm,bcm2712-pm")
    uart = find_compatible(fdt, "arm,pl011-axi")
    if uart < 0:
        uart = find_compatible(fdt, "arm,pl011")
    mailbox = find_compatible(fdt, "brcm,bcm2835-mbox")
    firmware = find_compatible(fdt, "raspberrypi,bcm2835-firmware")
    if min(soc, axi, gic, gpu, pm, uart, mailbox, firmware) < 0:
        sys.exit("service dtb: missing required Pi 5 node "
                 "(soc=%d axi=%d gic=%d gpu=%d pm=%d uart=%d mbox=%d fw=%d)"
                 % (soc, axi, gic, gpu, pm, uart, mailbox, firmware))

    gic_ph = fdt.get_phandle(gic)

    # ---- /cpus: keep only cpu@0 and the cache nodes it references ----
    cpus = top_child(fdt, "cpus")
    if cpus < 0:
        sys.exit("service dtb: no /cpus node")
    cpu_map = child_named(fdt, cpus, "cpu-map")
    if cpu_map >= 0:
        fdt.del_node(cpu_map)
    while True:
        victim = -1
        for ch in children(fdt, cpus):
            name = fdt.get_name(ch)
            if name.startswith("cpu@") and name != "cpu@0":
                victim = ch
                break
        if victim < 0:
            break
        fdt.del_node(victim)
    if child_named(fdt, cpus, "cpu@0") < 0:
        sys.exit("service dtb: /cpus/cpu@0 not in the board tree")

    # ---- prune top-level nodes ----
    # libfdt compacts the struct block on every del_node, so collect names and
    # re-find each node before deleting it instead of holding stale offsets.
    keep_top = {"chosen", "cpus", "psci", "clocks", "timer", "memory",
                "axi", "soc"}
    top_names = [fdt.get_name(ch) for ch in children(fdt, 0)
                 if fdt.get_name(ch).split("@", 1)[0] not in keep_top]
    for name in top_names:
        ch = child_named(fdt, 0, name)
        if ch >= 0:
            fdt.del_node(ch)

    # ---- prune /soc to the service's hardware ----
    keep_soc_compat = {
        b"brcm,bcm2835-mbox",
        b"arm,pl011",
        b"arm,pl011-axi",
        b"brcm,bcm2712-pm",
        b"raspberrypi,bcm2835-firmware",
    }
    soc = top_child(fdt, "soc")
    if soc < 0:
        sys.exit("service dtb: /soc vanished during prune")
    soc_names = []
    for ch in children(fdt, soc):
        comp = bytes(fdt.getprop(ch, "compatible")) if fdt.hasprop(ch, "compatible") else b""
        if not any(c in comp.split(b"\0") for c in keep_soc_compat):
            soc_names.append(fdt.get_name(ch))
    for name in soc_names:
        soc = top_child(fdt, "soc")
        ch = child_named(fdt, soc, name)
        if ch >= 0:
            fdt.del_node(ch)

    # Only the fixed clocks the PL011 references are needed; dropping the
    # fixed-factor clocks also removes references to the deleted VPU clock
    # manager.
    clocks = top_child(fdt, "clocks")
    if clocks >= 0:
        clk_del = []
        for ch in children(fdt, clocks):
            comp = bytes(fdt.getprop(ch, "compatible")) if fdt.hasprop(ch, "compatible") else b""
            if comp != b"fixed-clock\0":
                clk_del.append(fdt.get_name(ch))
        for name in clk_del:
            clocks = top_child(fdt, "clocks")
            ch = child_named(fdt, clocks, name)
            if ch >= 0:
                fdt.del_node(ch)
        # These are clock providers, not a simple-bus: dropping the bus
        # compatible keeps dtc from asking for reg/ranges on every clk node.
        clocks = top_child(fdt, "clocks")
        if clocks >= 0:
            if fdt.hasprop(clocks, "compatible"):
                fdt.delprop(clocks, "compatible")
            for prop in ("#address-cells", "#size-cells"):
                if fdt.hasprop(clocks, prop):
                    fdt.delprop(clocks, prop)

    # The firmware node is a simple-mfd; keep its clocks/reset children, drop
    # anything else that would pull in unrelated drivers.
    firmware = find_compatible(fdt, "raspberrypi,bcm2835-firmware")
    if firmware >= 0:
        fw_del = []
        for ch in children(fdt, firmware):
            comp = bytes(fdt.getprop(ch, "compatible")) if fdt.hasprop(ch, "compatible") else b""
            if comp not in (b"raspberrypi,firmware-clocks\0",
                            b"raspberrypi,firmware-reset\0"):
                fw_del.append(fdt.get_name(ch))
        for name in fw_del:
            firmware = find_compatible(fdt, "raspberrypi,bcm2835-firmware")
            ch = child_named(fdt, firmware, name)
            if ch >= 0:
                fdt.del_node(ch)

    # ---- prune /axi to just the V3D GPU node ----
    axi = top_child(fdt, "axi")
    if axi < 0:
        sys.exit("service dtb: /axi vanished during prune")
    gpu = find_compatible(fdt, "brcm,2712-v3d")
    if gpu < 0:
        sys.exit("service dtb: V3D node vanished during prune")
    axi_del = []
    for ch in children(fdt, axi):
        if ch != gpu:
            axi_del.append(fdt.get_name(ch))
    for name in axi_del:
        axi = top_child(fdt, "axi")
        ch = child_named(fdt, axi, name)
        if ch >= 0:
            fdt.del_node(ch)
    gpu = find_compatible(fdt, "brcm,2712-v3d")
    fdt.setprop(gpu, "status", b"okay\0")

    # ---- replace the physical GIC with Lantern's paravirtual irqchip ----
    gic = find_compatible(fdt, "arm,gic-400")
    if gic >= 0:
        fdt.del_node(gic)
    max_ph = max(all_phandles(fdt) or [0])
    irq_ph = max_ph + 1
    irq = fdt.add_subnode(0, GIC_NODE)
    fdt.setprop(irq, "compatible", b"lantern,irqchip\0")
    fdt.setprop(irq, "reg", struct.pack(">IIII", GIC_PHYS >> 32,
                                       GIC_PHYS & 0xffffffff, 0, 0x1000))
    fdt.setprop(irq, "interrupt-controller", b"")
    fdt.setprop(irq, "#interrupt-cells", struct.pack(">I", 3))
    fdt.setprop(irq, "phandle", struct.pack(">I", irq_ph))

    # Repoint every node that named the old GIC, including the root's
    # inherited interrupt-parent.  Collect paths first: setprop can move the
    # struct block.
    def walk_paths(off, prefix=""):
        name = fdt.get_name(off)
        path = (prefix + "/" + name) if off != 0 else "/"
        yield off, path
        for ch in children(fdt, off):
            yield from walk_paths(ch, path)

    reparent = []
    for off, path in walk_paths(0):
        try:
            prop = fdt.getprop(off, "interrupt-parent")
        except libfdt.FdtException:
            continue
        if len(prop) == 4 and struct.unpack(">I", bytes(prop))[0] == gic_ph:
            reparent.append(path)
    for path in reparent:
        off = fdt.path_offset(path)
        fdt.setprop(off, "interrupt-parent", struct.pack(">I", irq_ph))

    # ---- /memory and /chosen ----
    mem = top_child(fdt, "memory")
    if mem < 0:
        sys.exit("service dtb: no /memory node")
    fdt.set_name(mem, "memory")
    # Two banks: the service window and an optional low (<4 GiB) DMA bank
    # Gatehouse allocates and fills in before booting the service.
    fdt.setprop(mem, "reg", bytes(32))

    chosen = top_child(fdt, "chosen")
    if chosen < 0:
        chosen = fdt.add_subnode(0, "chosen")
    # Match the root's 2/2 cells so the simplefb child's 16-byte `reg` is
    # decoded as two 64-bit cells by Linux's of_address_to_resource().
    fdt.setprop(chosen, "#address-cells", struct.pack(">I", 2))
    fdt.setprop(chosen, "#size-cells", struct.pack(">I", 2))
    fdt.setprop(chosen, "bootargs", args.bootargs.encode("ascii") + b"\0")
    fdt.setprop(chosen, "linux,initrd-start", bytes(8))
    fdt.setprop(chosen, "linux,initrd-end", bytes(8))
    fdt.setprop(chosen, "lantern,mailbox", bytes(8))
    fdt.setprop(chosen, "lantern,ram-base", bytes(8))
    fdt.setprop(chosen, "lantern,ram-size", bytes(8))
    fdt.setprop(chosen, "hackintarm,boot-fb", bytes(20))
    for prop in ("stdout-path", "kaslr-seed", "rng-seed",
                 "linux,usable-memory-range", "linux,efi"):
        try:
            fdt.delprop(chosen, prop)
        except libfdt.FdtException:
            pass

    # The firmware GOP framebuffer is published to Linux as a simplefb child
    # of /chosen.  Keep all properties at their final widths so Gatehouse can
    # rewrite them in place before the service runs.
    fb = child_named(fdt, chosen, FRAMEBUFFER_NODE)
    if fb < 0:
        fb = fdt.add_subnode(chosen, FRAMEBUFFER_NODE)
    fdt.setprop(fb, "compatible", b"simple-framebuffer\0")
    fdt.setprop(fb, "reg", bytes(16))
    fdt.setprop(fb, "width", bytes(4))
    fdt.setprop(fb, "height", bytes(4))
    fdt.setprop(fb, "stride", bytes(4))
    fdt.setprop(fb, "format", b"x8r8g8b8\0")

    with open(args.dst, "wb") as f:
        f.write(fdt.as_bytearray())
    print("service dtb: %s -> %s (%d bytes)" %
          (args.src, args.dst, len(fdt.as_bytearray())))


if __name__ == "__main__":
    main()
