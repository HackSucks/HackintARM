# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Tiny, eval-free conditions:  a == b && !c || x in y   (&& binds tighter than ||)."""
import re

ATOM = re.compile(r"^\s*(?:(!)\s*([\w\-]+)|([\w\-]+)(?:\s*(==|!=)\s*(.*?)|\s+(in|not in)\s+([\w\-]+))?)\s*$")


def compile_condition(expr, names):
    """Return f(values) -> bool. Raises ValueError for bad syntax or unknown options."""
    if not expr.strip():
        return lambda values: True
    groups = []
    for alt in expr.split("||"):
        group = []
        for atom in alt.split("&&"):
            m = ATOM.match(atom)
            if not m:
                raise ValueError("bad condition: %r" % atom.strip())
            neg, negname, name, op, rhs, inop, container = m.groups()
            if op and (rhs.startswith("=") or "&" in rhs or "|" in rhs):
                raise ValueError("bad condition: %r" % atom.strip())
            if neg:
                item = ("not", negname, None)
            elif op:
                item = (op, name, rhs.strip().strip("\"'"))
            elif inop:
                item = (inop, name, container)
            else:
                item = ("true", name, None)
            ref = item[2] if inop else item[1]
            if ref not in names:
                raise ValueError("condition refers to unknown option '%s'" % ref)
            group.append(item)
        groups.append(group)

    def truthy(v):
        return v not in (None, "", "no", False) and v != []

    def text(v):
        return " ".join(v) if isinstance(v, list) else str(v)

    def test(values, item):
        op, a, b = item
        if op == "true":
            return truthy(values.get(a))
        if op == "not":
            return not truthy(values.get(a))
        if op == "==":
            return text(values.get(a, "")) == b
        if op == "!=":
            return text(values.get(a, "")) != b
        found = a in values.get(b, [])
        return found if op == "in" else not found

    return lambda values: any(all(test(values, i) for i in g) for g in groups)
