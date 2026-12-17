#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# machines/boot.py - print a front-end fact for a machine.
#
# The boot harness (boot_lantern.sh today, a board's own script tomorrow) reads
# the machine file instead of hard-coding QEMU's command line.  A machine whose
# [boot] section has no qemu_* values is not launched by the QEMU front-end;
# this fails with a message rather than inventing a command line.
#
# Usage: machines/boot.py [--machine <id>] FIELD
#   qemu-machine   the -M argument
#   qemu-cpu       the -cpu argument
#   earlycon       the service guest's Linux earlycon
#   cpus           the machine's CPU count
#   timebase       CNTFRQ, in Hz

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import machine as machine_desc  # noqa: E402

FIELDS = ("qemu-machine", "qemu-cpu", "earlycon", "cpus", "timebase")


def value(m, field):
    if field == "qemu-machine":
        return m.qemu_machine
    if field == "qemu-cpu":
        return m.qemu_cpu
    if field == "earlycon":
        return m.earlycon
    if field == "cpus":
        return str(m.cpus)
    if field == "timebase":
        return str(m.timebase_hz)
    raise SystemExit("boot: unknown field %r" % field)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--machine",
                    default=os.environ.get("MACHINE", "qemu-virt"))
    ap.add_argument("field", choices=FIELDS)
    args = ap.parse_args()

    m = machine_desc.load(args.machine)
    v = value(m, args.field)
    if v is None:
        print("boot: %s has no [boot].%s; it is not a QEMU front-end machine"
              % (m.id, args.field.replace("-", "_")), file=sys.stderr)
        return 1
    print(v)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())