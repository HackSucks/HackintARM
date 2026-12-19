# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Remembered answers (.bnr/state.json). Secrets are never written."""
import json
import os


def ensure_state_dir(project):
    project.state_dir.mkdir(exist_ok=True)
    ignore = project.state_dir / ".gitignore"
    if not ignore.exists():
        ignore.write_text("*\n")


def load(project):
    try:
        data = json.loads((project.state_dir / "state.json").read_text())
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def initial_values(project, plugins, use_saved=True):
    """{plugin_id: {option: value}} from plugin defaults < .configrun < saved."""
    saved = load(project) if use_saved else {}
    values = {}
    for p in plugins:
        mine = values[p.id] = {}
        for o in p.options:
            mine[o.name] = o.default
            for source in (project.defaults.get("%s.%s" % (p.id, o.name)),
                           saved.get(p.id, {}).get(o.name)):
                if source is not None:
                    try:
                        mine[o.name] = o.coerce(source)
                    except ValueError:
                        pass  # stale answer after a plugin changed
    return values


def save(project, plugins, values):
    ensure_state_dir(project)
    data = load(project)
    for p in plugins:
        data[p.id] = {o.name: values[p.id][o.name] for o in p.options if o.type != "secret"}
    tmp = project.state_dir / "state.json.tmp"
    tmp.write_text(json.dumps(data, indent=2))
    os.replace(str(tmp), str(project.state_dir / "state.json"))
