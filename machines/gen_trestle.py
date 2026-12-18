#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# machines/gen_trestle.py - generate Trestle's machine descriptions from the
# machine files.
#
# The machine data (device windows, identity, memory map) must be compiled into
# Trestle: it is freestanding and has no file system at boot.  So this reads
# machines/*/machine.toml and writes the generated C that
# trestle/src/machines.c includes.  The same files drive
# gatehouse/dt/build_adt.py, so the two ADT builders can no longer drift.
#
# Gatehouse builds for one machine (MACHINE=<id>): `--machine` emits only that
# description plus trestle_machine_selected(), which is what the boot calls.
# `--all` emits every description, which the model tests use to build and
# compare both trees.  Run by trestle/Makefile; `--check` regenerates and fails
# if the output would differ, for CI.

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import machine as machine_desc  # noqa: E402

# The trestle_machine_identity fields, in the order trestle.h declares them.
IDENTITY_FIELDS = [
    "model", "target_type", "target_sub_type", "manufacturer",
    "device_tree_tag", "serial_number", "mlb_serial_number", "region_info",
    "model_number", "config_number", "regulatory_model_number",
    "country_of_origin", "model_config", "secure_root_prefix", "time_stamp",
    "boot_args", "boot_uuid", "product_name", "unique_model",
    "fdr_product_type",
]


def cstr(value):
    """A C string literal for `value` (None becomes "")."""
    if value is None:
        return '""'
    out = ['"']
    for ch in str(value):
        if ch in ('"', '\\'):
            out.append("\\" + ch)
        elif ch == "\n":
            out.append("\\n")
        elif 32 <= ord(ch) < 127:
            out.append(ch)
        else:
            out.append("\\x%02x" % ord(ch))
    out.append('"')
    return "".join(out)


def cstr_or_null(value):
    """A C string literal, or NULL when the value is unset."""
    return "0" if value is None else cstr(value)


def suffix(m):
    return m.id.replace("-", "_")


def emit_clusters(m, out):
    """Emit the cluster table, if the machine has one.  A machine without it
    is homogeneous: the platform lays its CPUs out as one linear cluster and
    the tree is exactly what it was before clusters existed."""
    s = suffix(m)
    if not m.cpu_clusters:
        return
    a = out.write
    for i, c in enumerate(m.cpu_clusters):
        comp = c.compatible
        if comp is None:
            a("static const char *const g_%s_cluster%d_compatible[] = %s;\n"
              % (s, i, "{ \"ARM,v8\" }"))
            continue
        if isinstance(comp, str):
            comp = [comp]
        a("static const char *const g_%s_cluster%d_compatible[] = { %s };\n"
          % (s, i, ", ".join(cstr(x) for x in comp)))
    a("static const trestle_cpu_cluster g_%s_clusters[] = {\n" % s)
    first = 0
    for i, c in enumerate(m.cpu_clusters):
        a("    { .name = %s, .first_cpu = %d, .count = %d, .aff1 = %d,\n"
          "      .cpu_version = %d, .frequency_hz = %d,\n"
          "      .compatible = g_%s_cluster%d_compatible,\n"
          "      .compatible_count = TRESTLE_ARRAY_SIZE(g_%s_cluster%d_compatible),\n"
          "      .type = %s, .state = %s, .die = %d, .l2_cache_size = %#x },\n"
          % (cstr(c.name), first, c.count, c.aff1, c.cpu_version,
             c.frequency_hz, s, i, s, i, cstr_or_null(c.type),
             cstr_or_null(c.state), c.die, c.l2_cache_size))
        first += c.count
    a("};\n\n")


def emit_machine(m, out):
    s = suffix(m)
    a = out.write

    a("// %s: %s\n" % (m.id, m.description or m.id))
    a("static const trestle_machine_window g_%s_windows[] = {\n" % s)
    for win in m.windows:
        # Trestle stores device offsets from the SoC base, not absolute
        # addresses; the machine file stores the absolute address.
        a('    { %-24s %#18xull, %#18xull, %#18xull },\n' % (
            cstr(win.name) + ",", win.phys - m.soc_base, win.size, win.irq))
    a("};\n\n")

    a("static const trestle_machine_identity g_%s_identity = {\n" % s)
    for field in IDENTITY_FIELDS:
        a("    .%s = %s,\n" % (field, cstr(m.identity.get(field))))
    a("};\n\n")

    emit_clusters(m, out)

    a("trestle_machine *trestle_machine_%s(void)\n{\n" % s)
    a("    static trestle_machine m;\n\n")
    a("    machine_seed_once();\n")
    a("    m.ram_base = %#xull;\n" % m.ram_base)
    a("    m.ram_size = %#xull;\n" % m.ram_size)
    a("    m.soc_base = %#xull;\n" % m.soc_base)
    a("    m.soc_size = %#xull;\n" % m.soc_size)
    a("    m.gic_version = %d;\n" % m.gic_version)
    a("    m.gic_dist_offset = %#xull;\n" % (m.gic_dist - m.soc_base))
    a("    m.gic_dist_size = %#xull;\n" % m.gic_dist_size)
    a("    m.gic_redist_offset = %#xull;\n" %
      (m.gic_redist - m.soc_base if m.gic_redist else 0))
    a("    m.gic_redist_size = %#xull;\n" %
      (m.cpus * m.gic_redist_frame if m.gic_version >= 3 else 0))
    a("    m.gic_cpu_offset = %#xull;\n" %
      (m.gic_cpu - m.soc_base if m.gic_cpu else 0))
    a("    m.gic_cpu_size = %#xull;\n" % m.gic_cpu_size)
    a("    m.cpu_count = %d;\n" % m.cpus)
    if m.cpu_clusters:
        a("    m.cpu_clusters = g_%s_clusters;\n" % s)
        a("    m.cpu_cluster_count = TRESTLE_ARRAY_SIZE(g_%s_clusters);\n" % s)
    else:
        a("    m.cpu_clusters = 0;\n")
        a("    m.cpu_cluster_count = 0;\n")
    a("    m.intx_line_count = %d;\n" % m.fold_intx_lines)
    a("    m.pcie_passthrough = %d;\n" % (1 if m.pcie_passthrough else 0))
    a("    m.windows = g_%s_windows;\n" % s)
    a("    m.window_count = TRESTLE_ARRAY_SIZE(g_%s_windows);\n" % s)
    a("    m.timebase_hz = %d;\n" % m.timebase_hz)
    a("    m.panic_phys = %#xull;\n" % m.panic_base)
    a("    m.panic_size = %#xull;\n" % m.panic_size)
    a("    m.random_seed = g_seed;\n")
    a("    m.random_seed_size = sizeof(g_seed);\n")
    a("    m.identity = &g_%s_identity;\n" % s)
    a("    m.log_write = 0;\n")
    a("    return &m;\n")
    a("}\n\n")


def generate(out, machine=None, all_machines=False):
    a = out.write
    a("// Generated by machines/gen_trestle.py from machines/*/machine.toml.\n")
    a("// Do not edit: change the machine file and rebuild.\n\n")
    if all_machines:
        names = machine_desc.list_machines().items()
    else:
        names = [(machine, machine_desc.path_for(machine))]
    for name, _path in names:
        emit_machine(machine_desc.load(name), out)
    if not all_machines:
        a("// The one machine this build is for (MACHINE=%s).\n" % machine)
        a("trestle_machine *trestle_machine_selected(void)\n{\n")
        a("    return trestle_machine_%s();\n" % machine.replace("-", "_"))
        a("}\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--output", default="build/machines_gen.inc")
    ap.add_argument("--machine",
                    default=os.environ.get("MACHINE", "qemu-virt"),
                    help="emit only this machine, and trestle_machine_selected()")
    ap.add_argument("--all", action="store_true",
                    help="emit every machine (the model tests)")
    ap.add_argument("--check", action="store_true",
                    help="fail if --output is not what would be generated")
    args = ap.parse_args()

    def render():
        import io
        buf = io.StringIO()
        generate(buf, args.machine, args.all)
        return buf.getvalue()

    if args.check:
        want = render()
        try:
            have = open(args.output, encoding="utf-8").read()
        except OSError:
            have = None
        if have != want:
            print("machines_gen: %s is stale; rebuild trestle" % args.output,
                  file=sys.stderr)
            return 1
        return 0

    with open(args.output, "w", encoding="utf-8") as f:
        f.write(render())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())