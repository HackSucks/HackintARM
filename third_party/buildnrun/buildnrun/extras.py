# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Extras: run history and ETA, dependency graph, standalone scripts,
plugin scaffolding, tips and the little celebration."""
import json
import os
import pkgutil
import random
import shlex
import sys
import time

from .parser import ConfigError
from .project import env_name

# ---------------------------------------------------------------- history

HISTORY_KEEP = 500


def job_key(job):
    return "%s.%s" % (job.plugin.id, job.step.name)


def history_path(project):
    return project.state_dir / "history.jsonl"


def load_history(project):
    out = []
    try:
        for line in history_path(project).read_text(encoding="utf-8").splitlines():
            try:
                rec = json.loads(line)
            except ValueError:
                continue
            if isinstance(rec, dict) and isinstance(rec.get("steps"), list):
                out.append(rec)
    except OSError:
        pass
    return out


def record_run(project, plan, ok):
    """Append one line per run. Never raises: history is a nicety."""
    try:
        steps = [{"key": job_key(j), "status": j.status, "seconds": round(j.seconds, 2)}
                 for j in plan.jobs if hasattr(j, "seconds")]
        if not steps:
            return
        rec = {"when": time.strftime("%Y-%m-%d %H:%M:%S"), "ok": bool(ok),
               "seconds": round(sum(s["seconds"] for s in steps), 2), "steps": steps}
        lines = history_path(project).read_text(encoding="utf-8").splitlines() \
            if history_path(project).exists() else []
        lines = (lines + [json.dumps(rec)])[-HISTORY_KEEP:]
        history_path(project).write_text("\n".join(lines) + "\n", encoding="utf-8")
    except (OSError, ValueError):
        pass


def median(xs):
    xs = sorted(xs)
    n = len(xs)
    return 0.0 if not n else xs[n // 2] if n % 2 else (xs[n // 2 - 1] + xs[n // 2]) / 2


def durations(project):
    """{step key: [seconds of recent successful, non-skipped runs]}"""
    out = {}
    for rec in load_history(project):
        for s in rec["steps"]:
            if s.get("status") == "done" and isinstance(s.get("seconds"), (int, float)):
                out.setdefault(s.get("key"), []).append(s["seconds"])
    return {k: v[-5:] for k, v in out.items()}


def estimate(project, jobs):
    """(seconds, known, total): the median of past runs, per step.
    Steps never seen before count as unknown."""
    seen = durations(project)
    secs, known = 0.0, 0
    for j in jobs:
        d = seen.get(job_key(j))
        if d:
            secs += median(d)
            known += 1
    return secs, known, len(jobs)


def human(seconds):
    if seconds < 1:
        return "under 1s"
    s = int(round(seconds))
    if s < 60:
        return "%ds" % s
    if s < 3600:
        return "%dm%02ds" % divmod(s, 60)
    return "%dh%02dm" % divmod(s // 60, 60)


def eta_text(project, jobs):
    secs, known, total = estimate(project, jobs)
    if not known:
        return ""
    text = human(secs) if secs < 1 else "about %s" % human(secs)
    return text if known == total else "%s (%d of %d steps seen before)" % (text, known, total)


def history_report(project, stats=False, limit=15):
    runs = load_history(project)
    if not runs:
        return "No runs recorded yet."
    if stats:
        total = {}
        for rec in runs:
            for s in rec["steps"]:
                if s.get("status") == "done":
                    total.setdefault(s["key"], []).append(s["seconds"])
        rows = sorted(total.items(), key=lambda kv: -sum(kv[1]))
        out = ["%d runs, %d ok, %s in total" % (
            len(runs), sum(1 for r in runs if r.get("ok")),
            human(sum(r.get("seconds", 0) for r in runs))), "",
            "%-34s %5s %8s %8s" % ("step", "runs", "median", "slowest")]
        for key, xs in rows[:limit]:
            out.append("%-34s %5d %8s %8s" % (key[:34], len(xs), human(median(xs)),
                                              human(max(xs))))
        return "\n".join(out)
    out = []
    for rec in runs[-limit:][::-1]:
        names = []
        for s in rec["steps"]:
            if s["key"].split(".")[0] not in names:
                names.append(s["key"].split(".")[0])
        out.append("%s  %-7s %7s  %s" % (rec.get("when", "?"), "ok" if rec.get("ok") else "FAILED",
                                         human(rec.get("seconds", 0)), " ".join(names)))
    return "\n".join(out)

# ------------------------------------------------------------------ graph


def graph(project, fmt="ascii"):
    plugins = list(project.plugins.values())
    if fmt == "dot":
        out = ["digraph %s {" % json.dumps(project.name), "  rankdir=LR;"]
        for p in plugins:
            out.append("  %s [label=%s];" % (json.dumps(p.id), json.dumps(p.title)))
            out += ["  %s -> %s;" % (json.dumps(n), json.dumps(p.id)) for n in p.needs]
        return "\n".join(out + ["}"])
    if fmt == "mermaid":
        out = ["graph LR"]
        for p in plugins:
            out.append('  %s["%s"]' % (p.id.replace("-", "_"), p.title.replace('"', "'")))
            out += ["  %s --> %s" % (n.replace("-", "_"), p.id.replace("-", "_"))
                    for n in p.needs]
        return "\n".join(out)
    if fmt != "ascii":
        raise ConfigError("graph formats: ascii, dot, mermaid")
    used = {n for p in plugins for n in p.needs}
    roots = [p for p in plugins if p.id not in used] or plugins
    out, shown = [], set()

    def walk(p, prefix, last, top):
        again = p.id in shown
        branch = "" if top else ("`-- " if last else "|-- ")
        out.append("%s%s%s%s" % (prefix, branch, p.id, " (see above)" if again and p.needs else ""))
        shown.add(p.id)
        if again:
            return
        kids = [project.plugins[n] for n in p.needs]
        pre = prefix + ("" if top else "    " if last else "|   ")
        for i, k in enumerate(kids):
            walk(k, pre, i == len(kids) - 1, False)

    out.append("(top runs last; its dependencies run first, deepest first)")
    for r in roots:
        walk(r, "", True, True)
    return "\n".join(out)

# ----------------------------------------------------------------- script


def q(text):
    return shlex.quote(str(text))


def dq(text):
    """Double-quote for the shell but keep $VARIABLES live (paths may use them)."""
    return '"%s"' % str(text).replace("\\", "\\\\").replace('"', '\\"').replace("`", "\\`")


def make_script(project, plan):
    """A standalone shell script equivalent to the plan (no Build'n Run needed)."""
    base = project.base_env()
    out = ["#!/usr/bin/env bash",
           "# Generated by Build'n Run for %s on %s." % (project.name, time.strftime("%Y-%m-%d")),
           "# Plan: " + ", ".join(j.title for j in plan.jobs),
           "# Secret options are not written; export OPT_<NAME> before running.",
           "set -u", "export BNR_TMP=$(mktemp -d); trap 'rm -rf \"$BNR_TMP\"' EXIT",
           "export BNR_ENV=\"$BNR_TMP/env\"",
           "export BNR_ROOT=%s BNR_PROJECT=%s BNR_BUILD=%s BNR_STATE=%s BNR_OS=%s" % (
               q(project.root), q(project.name), q(project.build_dir),
               q(project.state_dir), base["BNR_OS"]),
           "export BNR_JOBS=\"${BNR_JOBS:-%s}\"" % (os.cpu_count() or 1)]
    for k in project.env:
        out.append("export %s=%s" % (k, q(base[k])))
    prelude = pkgutil.get_data("buildnrun", "prelude.sh").decode("utf-8")
    out.append("# Step helpers (the same prelude.sh normal runs source).")
    out.append("cat > \"$BNR_TMP/prelude.sh\" <<'BNR_PRELUDE'")
    out.append(prelude.rstrip("\n"))
    out.append("BNR_PRELUDE")
    out.append("load_exports() { [ -s \"$BNR_ENV\" ] && while IFS='=' read -r k v; do "
               "export \"$k=$v\"; done < \"$BNR_ENV\"; : > \"$BNR_ENV\"; true; }")
    out.append(": > \"$BNR_ENV\"")
    for n, job in enumerate(plan.jobs, 1):
        step, p = job.step, job.plugin
        out.append("")
        out.append("# --- %d. %s" % (n, job.title))
        out.append("echo %s" % q("==> %d/%d %s" % (n, len(plan.jobs), job.title)))
        seen = p.effective(plan.values[p.id])
        for o in p.options:
            name = env_name(o.name)
            if o.type == "secret":
                out.append("export %s=\"${%s:-}\"" % (name, name))
            else:
                v = seen[o.name]
                out.append("export %s=%s" % (name, q(" ".join(v) if isinstance(v, list) else v)))
        out.append("export BNR_PLUGIN=%s BNR_PLUGIN_DIR=%s" % (q(p.id), q(p.path.parent)))
        guard = ""
        if step.creates:
            guard = 'if [ -e %s ]; then echo "already exists"; else ' % dq(step.creates)
        cwd = dq(step.dir) if step.dir else '"$BNR_ROOT"'
        tag = "BNR_STEP_%d" % n
        if step.shell == "python":
            cmd = "python3 - <<'%s'\n%s\n%s" % (tag, step.run, tag)
        else:
            body = '. "$BNR_TMP/prelude.sh"\n' + step.run
            cmd = "%s -c %s" % (step.shell, q(body))
        out.append("%s(cd %s && %s)" % (guard, cwd, cmd))
        fail = "true" if step.allow_fail else "exit 1"
        out.append("rc=$?; if [ $rc -ne 0 ]; then echo %s >&2; %s; fi"
                   % (q("step failed: " + job.title), fail))
        if step.creates:
            out.append("fi")
        out.append("load_exports")
    out.append("")
    out.append("echo 'All done.'")
    return "\n".join(out) + "\n"

# -------------------------------------------------------------------- new

PLUGIN = """\
[plugin]
title = {title}
about = Describe what {id} does in one line.
group = Tasks
order = 50
# needs = other-plugin

[doc]
Say what this plugin does and what the user should know before running it.

[option name]
type = text
default = world
label = Who to greet
help = Reaches the steps as $OPT_NAME.

[step hello]
title = Say hello
run:
  echo "Hello, $OPT_NAME!"
"""


def new_plugin(project, name):
    if not name.replace("-", "").replace("_", "").isalnum():
        raise ConfigError("plugin names may use letters, digits, - and _")
    if name in project.plugins:
        raise ConfigError("plugin '%s' already exists" % name)
    dirs = {p.path.parent for p in project.plugins.values()}
    where = sorted(dirs)[0]
    target = where / (name + ".bnr")
    if target.exists():
        raise ConfigError("%s already exists" % target)
    target.write_text(PLUGIN.format(id=name, title=name.replace("-", " ").replace("_", " ").title()),
                      encoding="utf-8")
    return target

# ------------------------------------------------------------ tips / fun

TIPS = [
    "Press d in the menu to read a plugin's documentation.",
    "bnr graph draws how your plugins depend on each other.",
    "bnr script NAME writes a standalone shell script of the plan.",
    "A step with 'creates = path' is skipped when the path already exists.",
    "bnr history --stats shows which steps take the longest.",
    "Use --fresh to ignore remembered answers for one run.",
    "Secrets are never written to .bnr/state.json.",
    "bnr check finds missing tools before a build does.",
    "bnr_export NAME value hands a value to later steps, even in other plugins.",
    "-n shows what would run without running it.",
    "In the menu, press / to filter plugins by name.",
    "bnr new NAME scaffolds a plugin you can edit right away.",
    "Set BNR_FUN=0 or fun = no in [project] to silence tips and confetti.",
]

CONFETTI = "*+.o~^"


def fun_enabled(project, args=None):
    if os.environ.get("BNR_FUN", "1").lower() in ("0", "no", "off", "false"):
        return False
    if args is not None and getattr(args, "no_fun", False):
        return False
    return getattr(project, "fun", True)


def tip(rng=random):
    return rng.choice(TIPS)


def celebrate(width=40, rng=random):
    """A short confetti line plus a tip. Pure text."""
    bits = "".join(rng.choice(CONFETTI) if rng.random() < .45 else " " for _ in range(width))
    return bits.rstrip()


def bell(seconds, stream=None):
    """Ring the terminal bell after a long run."""
    stream = stream or sys.stderr
    if seconds >= 30 and getattr(stream, "isatty", lambda: False)():
        stream.write("\a")
        stream.flush()
