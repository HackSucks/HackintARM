#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# machines/machine.py - load and validate a machine description.
#
# A machine is one directory, machines/<id>/, whose machine.toml is the single
# source of truth for "where this machine's hardware is and what it calls
# itself".  Everything that used to restate that knowledge in C
# (trestle/src/machines.c) or in Python (gatehouse/dt/build_adt.py) reads it
# here instead, so a port is a data file, not a new copy of the code.  See
# machines/README.md.
#
# The one rule: store *absolute physical addresses* (what a board's manual
# gives you), and let each consumer subtract the SoC base where its format
# wants a relative one.  The ADT and Trestle both encode device registers as
# offsets from the SoC base; the machine file does not.

import os
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


class MachineError(Exception):
    """A malformed or incomplete machine description."""


class Window:
    """One device's MMIO window: a name, where it is, how big, its IRQ."""

    __slots__ = ("name", "phys", "size", "irq", "pci")

    def __init__(self, name, phys, size, irq=0, pci=None):
        self.name = name
        self.phys = phys
        self.size = size
        # The raw interrupt id the machine's controller uses (a GIC id, not an
        # SPI number); 0 means the window raises no interrupt of its own.
        self.irq = irq
        # For a bus window (PCIe MMIO), the PCI-side base; None when the window
        # is not a bus window, in which case a "ranges" translation is identity.
        self.pci = pci

    def __repr__(self):
        return "Window(%r, phys=%#x, size=%#x, irq=%#x)" % (
            self.name, self.phys, self.size, self.irq)


class Machine:
    """A loaded machine description."""

    def __init__(self, data, path):
        self.path = path
        self.data = data
        self.id = data["id"]
        self.kind = data.get("kind", "board")
        self.description = " ".join((data.get("description") or "").split())

        self.identity = dict(data.get("identity", {}))

        soc = data["soc"]
        self.soc_base = int(soc["base"])
        self.soc_size = int(soc["size"])
        self.timebase_hz = int(soc.get("timebase_hz", 24000000))

        ram = data["ram"]
        self.ram_base = int(ram["base"])
        self.ram_size = int(ram["size"])

        gic = data["gic"]
        self.gic_dist = int(gic["dist"])
        self.gic_dist_size = int(gic["dist_size"])
        self.gic_redist = int(gic["redist"])
        self.gic_redist_frame = int(gic.get("redist_frame", 0x20000))
        self.cpus = int(gic.get("cpus", 1))

        panic = data.get("panic", {})
        self.panic_base = int(panic.get("base", 0))
        self.panic_size = int(panic.get("size", 0))
        self.kernel_img_base = int(panic.get("kernel_img_base", 0))

        self.nvram_size = int(data.get("nvram", {}).get("size", 8192))
        self.fold_intx_lines = int(data.get("pcie", {}).get("fold_intx_lines", 0))

        self.windows = []
        for w in data.get("window", []):
            self.windows.append(Window(
                w["name"], int(w["phys"]), int(w["size"]),
                int(w.get("irq", 0)),
                int(w["pci"]) if "pci" in w else None))
        self._by_name = {w.name: w for w in self.windows}

        self._validate()

    # -- lookups -----------------------------------------------------------

    def window(self, name):
        """The window called `name`, or None."""
        return self._by_name.get(name)

    def win(self, name):
        """The window called `name`; a missing one is a machine error, because
        every caller of this names a window the contract requires."""
        w = self._by_name.get(name)
        if w is None:
            raise MachineError(
                "%s: the machine has no %r window (has: %s)"
                % (self.id, name, ", ".join(sorted(self._by_name)) or "none"))
        return w

    def offset(self, name):
        """The window's register offset from the SoC base, as the ADT and
        Trestle encode it."""
        return self.win(name).phys - self.soc_base

    # -- validation --------------------------------------------------------

    def _validate(self):
        if self.soc_size == 0:
            raise MachineError("%s: soc.size is zero" % self.id)
        if self.gic_redist_frame != 0 and self.gic_redist_frame % 0x20000:
            raise MachineError(
                "%s: gic.redist_frame must be a multiple of 128 KiB"
                % self.id)
        seen = set()
        for w in self.windows:
            if not w.name:
                raise MachineError("%s: a window has no name" % self.id)
            if w.name in seen:
                raise MachineError("%s: duplicate window %r" % (self.id, w.name))
            seen.add(w.name)
            if w.size == 0:
                raise MachineError(
                    "%s: window %r has zero size" % (self.id, w.name))
            # A device window published as "reg" (no "pci" side) is
            # SoC-relative, and the platform resolves no IODeviceMemory for one
            # outside the SoC window.  A bus window ("pci" set) is a "ranges"
            # translation and may sit outside it, which is the whole point of
            # the 64-bit aperture.
            if w.pci is None and (
                    w.phys < self.soc_base or
                    w.phys >= self.soc_base + self.soc_size):
                raise MachineError(
                    "%s: window %r at %#x is outside the SoC window "
                    "(%#x..%#x)" % (self.id, w.name, w.phys, self.soc_base,
                                    self.soc_base + self.soc_size))

    def __repr__(self):
        return "Machine(%r, %#x windows)" % (self.id, len(self.windows))


# ---------------------------------------------------------------------------
# Loading.
# ---------------------------------------------------------------------------
def path_for(name):
    """machines/<name>/machine.toml, or the path itself if `name` is one."""
    if os.path.isfile(name):
        return os.path.abspath(name)
    return os.path.join(HERE, name, "machine.toml")


def load(name="qemu-virt"):
    """Load a machine by id, or by the path of its machine.toml."""
    path = path_for(name)
    if not os.path.isfile(path):
        raise MachineError("no machine description at %s" % path)
    try:
        with open(path, "rb") as f:
            data = tomllib.load(f)
    except tomllib.TOMLDecodeError as e:
        raise MachineError("%s: %s" % (path, e)) from e
    for key in ("id", "soc", "ram", "gic"):
        if key not in data:
            raise MachineError("%s: missing required key %r" % (path, key))
    return Machine(data, path)


def list_machines():
    """Every machines/<id>/machine.toml, by id."""
    out = {}
    for entry in sorted(os.listdir(HERE)):
        path = os.path.join(HERE, entry, "machine.toml")
        if os.path.isfile(path):
            out[entry] = path
    return out
