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


class CpuCluster:
    """One cluster of CPUs: a homogeneous group that shares a level-2 cache.

    A machine with a single cluster (every machine described so far, and the
    Apple virtual platform itself) does not need a [[cpu-cluster]] table: the
    CPUs are then laid out as one implicit cluster running 0..count-1.  A
    heterogeneous SoC lists its clusters here, and each CPU node gets the MPIDR
    affinity and the Apple topology properties (die-cluster-id, cluster-core-id)
    that XNU's ml_parse_cpu_topology() reads.
    """

    __slots__ = ("name", "count", "aff1", "type", "die", "l2_cache_size",
                 "compatible", "frequency_hz", "cpu_version", "state")

    def __init__(self, name, count, aff1=0, type=None, die=0,
                 l2_cache_size=0, compatible=None, frequency_hz=0,
                 cpu_version=0, state=None):
        self.name = name
        self.count = count
        # MPIDR_EL1 affinity level 1: the cluster id the CPU reports, and so
        # the value XNU keys cluster membership on.  Little clusters are 0.
        self.aff1 = aff1
        # "cluster-type" ("E"/"P" on an Apple-class SoC); None omits it.
        self.type = type
        # "die-cluster-id": which die/slice the cluster is on (0 on a
        # single-die SoC).
        self.die = die
        # "l2-cache-size" in bytes; 0 omits it.
        self.l2_cache_size = l2_cache_size
        # The CPU nodes' "compatible"; None means the machine's default.
        self.compatible = compatible
        # The cluster's clock, in Hz; 0 means the machine's timebase.
        self.frequency_hz = frequency_hz
        self.cpu_version = cpu_version
        # "running"/"waiting": None means "the boot CPU is running, the rest
        # wait" (see build_cpus), which is what iBoot describes.
        self.state = state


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
        # Which interrupt controller the SoC has.  GICv3 adds a redistributor
        # frame per CPU (and is what the Apple virtual platform uses); GICv2
        # has a banked CPU interface instead and no redistributor.  XNU ships
        # both drivers (AppleARMGICv3 and AppleARMGICv2), so the machine file
        # picks the one the tree describes.
        self.gic_version = int(gic.get("version", 3))
        self.gic_dist = int(gic["dist"])
        self.gic_dist_size = int(gic["dist_size"])
        if self.gic_version >= 3:
            self.gic_redist = int(gic["redist"])
            self.gic_redist_frame = int(gic.get("redist_frame", 0x20000))
            self.gic_cpu = 0
            self.gic_cpu_size = 0
        else:
            self.gic_redist = 0
            self.gic_redist_frame = 0
            self.gic_cpu = int(gic["cpu"])
            self.gic_cpu_size = int(gic.get("cpu_size", 0x1000))

        # CPU topology.  Without a [[cpu-cluster]] table this is one implicit
        # cluster of gic.cpus CPUs; with one, the clusters define the count.
        self.cpu_clusters = []
        for c in data.get("cpu-cluster", []):
            self.cpu_clusters.append(CpuCluster(
                c.get("name", "cpu"),
                int(c["count"]),
                int(c.get("aff1", 0)),
                c.get("type"),
                int(c.get("die", 0)),
                int(c.get("l2_cache_size", 0)),
                c.get("compatible"),
                int(c.get("frequency_hz", 0)),
                int(c.get("cpu_version", 0)),
                c.get("state")))
        if self.cpu_clusters:
            self.cpus = sum(c.count for c in self.cpu_clusters)
            declared = int(gic["cpus"]) if "cpus" in gic else None
            if declared is not None and declared != self.cpus:
                raise MachineError(
                    "%s: cpu-cluster counts total %d, gic.cpus says %d"
                    % (self.id, self.cpus, declared))
        else:
            self.cpus = int(gic.get("cpus", 1))

        panic = data.get("panic", {})
        self.panic_base = int(panic.get("base", 0))
        self.panic_size = int(panic.get("size", 0))
        self.kernel_img_base = int(panic.get("kernel_img_base", 0))

        self.nvram_size = int(data.get("nvram", {}).get("size", 8192))
        # Optional boot-audio controller.  `kind` is hda (discovered over PCI),
        # dw-i2s or dw-tdm (the DesignWare I2S block, PIO mode).  A board that
        # leaves [audio] out has no platform audio controller; Gatehouse then
        # falls back to PCI HDA.
        audio = data.get("audio", {})
        self.audio_kind = audio.get("kind", "none")
        self.audio_base = int(audio.get("base", 0))
        self.audio_size = int(audio.get("size", 0))
        self.audio_slots = int(audio.get("slots", 2))
        self.audio_slot_width = int(audio.get("slot_width", 16))
        self.audio_frame_offset = int(audio.get("frame_offset", 0))
        self.audio_fifo_th = int(audio.get("fifo_th", 8))
        self.audio_clock_hz = int(audio.get("clock_hz", 0))
        self.pcie = data.get("pcie", {})
        pcie = self.pcie
        self.fold_intx_lines = int(pcie.get("fold_intx_lines", 0))
        # Bring-up only: forward config accesses for slots the Trestle root
        # complex does not own to the physical ECAM at the same address (what
        # QEMU's GPEX supplies).  Real boards leave this false and present
        # their hardware as virtual functions backed by Trestle drivers.
        self.pcie_passthrough = bool(pcie.get("passthrough", False))

        # Front-end facts: how the boot harness launches this machine.  These
        # are not device-tree data, and a board's own front-end ignores them.
        boot = data.get("boot", {})
        self.qemu_machine = boot.get("qemu_machine")
        self.qemu_cpu = boot.get("qemu_cpu")
        self.earlycon = boot.get("earlycon")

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
        if self.gic_version not in (2, 3):
            raise MachineError(
                "%s: gic.version is %d; only GICv2 and GICv3 are supported"
                % (self.id, self.gic_version))
        if self.gic_version >= 3:
            if self.gic_redist_frame == 0 or self.gic_redist_frame % 0x20000:
                raise MachineError(
                    "%s: gic.redist_frame must be a non-zero multiple of 128 KiB"
                    % self.id)
        elif self.gic_cpu == 0:
            raise MachineError(
                "%s: a GICv2 machine needs gic.cpu (the banked CPU interface)"
                % self.id)
        # The tree makes every GIC region SoC-relative, so it has to be inside
        # the SoC window (the redistributor run is sized by the CPU count).
        regions = [("gic.dist", self.gic_dist, self.gic_dist_size)]
        if self.gic_version >= 3:
            regions.append(("gic.redist", self.gic_redist,
                            self.cpus * self.gic_redist_frame))
        else:
            regions.append(("gic.cpu", self.gic_cpu, self.gic_cpu_size))
        for name, addr, size in regions:
            if addr < self.soc_base or addr + size > self.soc_base + self.soc_size:
                raise MachineError(
                    "%s: %s at %#x..%#x is outside the SoC window "
                    "(%#x..%#x)" % (self.id, name, addr, addr + size,
                                    self.soc_base, self.soc_base + self.soc_size))
        if self.cpus < 1:
            raise MachineError("%s: the machine has no CPUs" % self.id)
        if self.cpus > 32:
            raise MachineError(
                "%s: %d CPUs exceeds Gatehouse's GH_MAX_CPUS table (32)"
                % (self.id, self.cpus))
        if self.audio_kind not in ("none", "hda", "dw-i2s", "dw-tdm"):
            raise MachineError(
                "%s: audio.kind %r (expected none, hda, dw-i2s or dw-tdm)"
                % (self.id, self.audio_kind))
        if self.audio_kind in ("dw-i2s", "dw-tdm"):
            if self.audio_base == 0 or self.audio_size == 0:
                raise MachineError(
                    "%s: %s audio needs base and size"
                    % (self.id, self.audio_kind))
            if self.audio_slots < 1 or self.audio_slots > 16:
                raise MachineError(
                    "%s: audio.slots must be 1..16" % self.id)
            if self.audio_kind == "dw-tdm" and self.audio_slots < 2:
                raise MachineError(
                    "%s: stereo TDM audio needs at least 2 slots" % self.id)
            if self.audio_slot_width not in (16, 24, 32):
                raise MachineError(
                    "%s: audio.slot_width must be 16, 24 or 32" % self.id)
        if self.cpu_clusters:
            for c in self.cpu_clusters:
                if c.count < 1:
                    raise MachineError(
                        "%s: cluster %r has %d CPUs" % (self.id, c.name, c.count))
                # A cluster id that repeats would give two clusters the same
                # MPIDR affinity level 1, so XNU could not tell them apart.
                for other in self.cpu_clusters:
                    if other is not c and other.aff1 == c.aff1:
                        raise MachineError(
                            "%s: clusters %r and %r share aff1=%#x"
                            % (self.id, c.name, other.name, c.aff1))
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
