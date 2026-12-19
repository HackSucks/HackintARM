# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Built-in documentation, system check and project scaffolding."""
import pkgutil

from . import state
from .parser import ConfigError
from .runner import Plan


def guide():
    return pkgutil.get_data("buildnrun", "guide.md").decode("utf-8")


def check_report(project):
    out = ["%s: %d plugin(s) loaded without errors" % (project.name, len(project.plugins))]
    values = state.initial_values(project, list(project.plugins.values()))
    for p in project.plugins.values():
        plan = Plan(project, [p], values)
        out.append("")
        out.append("%s  (%s)" % (p.id, p.title))
        out += ["  problem: " + m for m in plan.problems]
        out += ["  warning: " + m for m in plan.warnings]
        if not plan.problems and not plan.warnings:
            out.append("  ok")
    return "\n".join(out)


CONFIG = """\
[project]
name = {name}
about = Build and run {name}
plugins = bnr
default = run
"""

BUILD = """\
[plugin]
title = Build
about = Compile the project.
group = Build
order = 10

[doc]
Describe what this build does here.

[option mode]
type = choice
label = Build mode
choices = debug, release
default = debug

[step compile]
title = Compile
run:
    mkdir -p "$BNR_BUILD"
    bnr_log "building in $OPT_MODE mode with $BNR_JOBS jobs"
    # make -j"$BNR_JOBS" MODE="$OPT_MODE"
"""

RUN = """\
[plugin]
title = Run
about = Build, then launch.
group = Run
order = 20
needs = build

[option args]
label = Program arguments

[step launch]
title = Launch
interactive = yes
run:
    echo "replace me: ./build/app $OPT_ARGS"
"""


def init_project(directory):
    config = directory / ".configrun"
    if config.exists():
        raise ConfigError("already exists, not overwriting", str(config))
    (directory / "bnr").mkdir(parents=True, exist_ok=True)
    made = []
    name = directory.resolve().name
    for path, text in ((config, CONFIG.format(name=name)),
                       (directory / "bnr" / "build.bnr", BUILD),
                       (directory / "bnr" / "run.bnr", RUN)):
        if not path.exists():
            path.write_text(text, encoding="utf-8")
            made.append(path)
    return made
