# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Parser for the .bnr / .configrun block format.

    [kind optional-name]
    key = value
    key:
        indented
        multi-line block

[doc] sections are free text up to the next section header.
"""
import re
import textwrap

HEADER = re.compile(r"^\[([a-z]+)(?:\s+([^\]\s]+))?\]\s*$")
ASSIGN = re.compile(r"^([A-Za-z_][\w.\-]*)\s*=(.*)$")
BLOCK = re.compile(r"^([A-Za-z_][\w.\-]*)\s*:\s*$")


class ConfigError(Exception):
    def __init__(self, message, path=None, line=None):
        where = ""
        if path:
            where = "%s:%s: " % (path, line) if line else "%s: " % path
        super().__init__(where + message)


class Section:
    def __init__(self, kind, name, path, line):
        self.kind, self.name, self.path, self.line = kind, name, path, line
        self.values = {}
        self.text = ""

    def get(self, key, default=""):
        return self.values.get(key, default)

    def flag(self, key, default=False):
        if key not in self.values:
            return default
        v = self.values[key].strip().lower()
        if v in ("yes", "true", "1", "on"):
            return True
        if v in ("no", "false", "0", "off"):
            return False
        self.fail("'%s' must be yes or no, not '%s'" % (key, v))

    def list(self, key):
        return [x.strip() for x in re.split(r"[,\n]", self.get(key)) if x.strip()]

    def allow(self, *keys):
        for k in self.values:
            if k not in keys:
                self.fail("unknown key '%s' in [%s] (allowed: %s)"
                          % (k, self.kind, ", ".join(keys)))

    def fail(self, message):
        raise ConfigError(message, self.path, self.line)


def parse(text, path="<string>"):
    lines = text.lstrip("\ufeff").splitlines()
    sections, cur, i = [], None, 0
    while i < len(lines):
        line = lines[i]
        head = HEADER.match(line)
        if head:
            cur = Section(head.group(1), head.group(2), path, i + 1)
            sections.append(cur)
            i += 1
            continue
        if cur is not None and cur.kind == "doc":
            cur.text += line + "\n"
            i += 1
            continue
        if not line.strip() or line.lstrip().startswith("#"):
            i += 1
            continue
        if cur is None:
            raise ConfigError("expected a [section] header first", path, i + 1)
        block, assign = BLOCK.match(line), ASSIGN.match(line)
        if block:
            body, j = [], i + 1
            while j < len(lines) and (not lines[j].strip() or lines[j][0] in " \t"):
                body.append(lines[j])
                j += 1
            key = block.group(1)
            value = textwrap.dedent("\n".join(body)).strip("\n")
            nxt = j
        elif assign:
            key, value, nxt = assign.group(1), assign.group(2).strip(), i + 1
        else:
            raise ConfigError("cannot parse line: %r (use 'key = value' or 'key:' "
                              "followed by an indented block)" % line, path, i + 1)
        if key in cur.values:
            raise ConfigError("duplicate key '%s'" % key, path, i + 1)
        cur.values[key] = value
        i = nxt
    for s in sections:
        if s.kind == "doc":
            s.text = textwrap.dedent(s.text).strip("\n")
    return sections
