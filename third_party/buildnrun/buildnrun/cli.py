# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Command line entry point."""
import argparse
import os
import sys
from pathlib import Path

from . import __version__, state
from .docs import check_report, guide, init_project
from .parser import ConfigError
from .project import Project, find_config
from .runner import Plan

EPILOG = """\
commands:
  (none)            open the wizard
  PLUGIN...         open the wizard on these plugins
  run PLUGIN...     run without the full-screen UI
  list              list plugins and their options
  doc PLUGIN        show a plugin's documentation
  check             validate plugins and look for missing tools
  init              create a starter .configrun and plugins here
  guide             how to write plugins
  graph [FORMAT]    plugin dependencies: ascii (default), dot or mermaid
  history [--stats] past runs, or which steps are slowest
  script PLUGIN...  write a standalone shell script of the plan to stdout
  new NAME          scaffold a plugin
  tip               a random tip
"""


def build_parser():
    ap = argparse.ArgumentParser(prog="bnr", description="Build'n Run", epilog=EPILOG,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("words", nargs="*", metavar="command")
    ap.add_argument("-C", "--dir", default=".", help="project directory or config file")
    ap.add_argument("-s", "--set", action="append", default=[], metavar="[PLUGIN.]OPT=VALUE")
    ap.add_argument("-y", "--yes", action="store_true", help="no questions; accept confirmations")
    ap.add_argument("-n", "--dry-run", action="store_true", help="show the plan only")
    ap.add_argument("--fresh", action="store_true", help="ignore remembered answers")
    ap.add_argument("--plain", action="store_true", help="line-based prompts, no curses")
    ap.add_argument("--theme", choices=("default", "classic"), help="TUI colours")
    ap.add_argument("--no-fun", action="store_true", help="no tips or confetti")
    ap.add_argument("--stats", action="store_true", help="with history: per-step timings")
    ap.add_argument("--version", action="version", version="Build'n Run " + __version__)
    return ap


def apply_sets(project, plugins, targets, values, sets):
    for item in sets:
        key, sep, raw = item.partition("=")
        if not sep:
            raise ConfigError("--set needs OPT=VALUE, got '%s'" % item)
        pid, dot, name = key.rpartition(".")
        if dot:
            matches = [p for p in plugins if p.id == pid and p.option(name)]
        else:  # prefer the requested plugins over their dependencies
            matches = [p for p in plugins if p.id in targets and p.option(name)] \
                or [p for p in plugins if p.option(name)]
        if len(matches) != 1:
            raise ConfigError("--set %s: %s" % (key, "ambiguous, use PLUGIN.OPT"
                                                if matches else "no such option"))
        try:
            values[matches[0].id][name] = matches[0].option(name).coerce(raw)
        except ValueError as e:
            raise ConfigError(str(e))


def run_plain(project, ids, args):
    from . import plain
    plugins = project.chain(ids)
    values = state.initial_values(project, plugins, use_saved=not args.fresh)
    apply_sets(project, plugins, ids, values, args.set)
    interactive = sys.stdin.isatty() and not args.yes and not args.dry_run
    if interactive:
        plain.prompt_options(plugins, values)
    plan = Plan(project, plugins, values)
    plain.show_review(plan)
    if plan.problems:
        return 1
    if args.dry_run:
        for job in plan.jobs:
            print("\n# %s\n%s" % (job.title, job.step.run))
        return 0
    if not plan.jobs:
        return 0
    if interactive:
        if plain.ask("\nRun? [Y/n] ").strip().lower() not in ("", "y", "yes"):
            return 130
        state.save(project, plugins, values)
    ok = plan.run(plain.PlainUI(len(plan.jobs)), assume_yes=args.yes)
    plain.show_summary(plan, ok, project, args)
    return 0 if ok else 1


def plain_menu(project, args):
    plugins = [p for p in project.plugins.values() if not p.hidden]
    print("%s\n" % project.name)
    for i, p in enumerate(plugins, 1):
        print("  %d) %-20s %s" % (i, p.title, p.about))
    raw = input("\nPick number(s), or Enter to quit: ").replace(",", " ").split()
    if not raw:
        return 0
    if not all(x.isdigit() and 0 < int(x) <= len(plugins) for x in raw):
        raise ConfigError("not a valid choice")
    return run_plain(project, [plugins[int(x) - 1].id for x in raw], args)


def dispatch(args):
    words = args.words
    command = words[0] if words else ""
    if command == "init":
        for path in init_project(Path(args.dir)):
            print("created %s" % path)
        print("Now run: bnr")
        return 0
    if command == "tip":
        from .extras import tip
        print(tip())
        return 0
    if command == "guide":
        print(guide())
        return 0
    project = Project(find_config(args.dir))
    theme = args.theme or os.environ.get("BNR_THEME", "").lower()
    if theme in ("default", "classic"):
        project.theme = theme
    if command == "list":
        for p in project.plugins.values():
            print("%-14s %s - %s" % (p.id, p.title, p.about))
            for o in p.options:
                print("    %s (%s) = %s" % (o.name, o.type, o.display(o.default)))
        return 0
    if command == "graph":
        from .extras import graph
        print(graph(project, words[1] if len(words) > 1 else "ascii"))
        return 0
    if command == "history":
        from .extras import history_report
        print(history_report(project, stats=args.stats))
        return 0
    if command == "new":
        from .extras import new_plugin
        if len(words) != 2:
            raise ConfigError("usage: bnr new NAME")
        print("created %s" % new_plugin(project, words[1]))
        return 0
    if command == "script":
        from .extras import make_script
        ids = words[1:] or ([project.default] if project.default else [])
        if not ids:
            raise ConfigError("usage: bnr script PLUGIN...")
        plugins = project.chain(ids)
        values = state.initial_values(project, plugins, use_saved=not args.fresh)
        apply_sets(project, plugins, ids, values, args.set)
        plan = Plan(project, plugins, values)
        for m in plan.problems:
            print("bnr: problem: " + m, file=sys.stderr)
        sys.stdout.write(make_script(project, plan))
        return 1 if plan.problems else 0
    if command == "check":
        report = check_report(project)
        print(report)
        return 1 if "  problem: " in report else 0
    if command == "doc":
        if len(words) != 2:
            raise ConfigError("usage: bnr doc PLUGIN")
        p = project.chain([words[1]])[-1]
        print("%s\n%s\n\n%s" % (p.title, p.about, p.doc.strip()))
        return 0
    if command == "run":
        ids = words[1:] or ([project.default] if project.default else [])
        if not ids:
            raise ConfigError("usage: bnr run PLUGIN...")
        return run_plain(project, ids, args)
    if words:
        project.chain(words)  # fail early on typos
    tty = sys.stdin.isatty() and sys.stdout.isatty()
    if not (args.plain or args.set or args.yes or args.dry_run or args.fresh) and tty:
        try:
            import curses
        except ImportError:
            pass
        else:
            from .tui import run_tui
            try:
                return run_tui(project, words or None)
            except curses.error as e:
                print("full-screen UI unavailable (%s); using plain mode" % e, file=sys.stderr)
    if words:
        return run_plain(project, words, args)
    if not tty:
        raise ConfigError("no terminal; use: bnr run PLUGIN")
    return plain_menu(project, args)


def main(argv=None):
    ap = build_parser()
    args = ap.parse_intermixed_args(argv)
    try:
        return dispatch(args)
    except (ConfigError, OSError, UnicodeError) as e:
        print("bnr: %s" % e, file=sys.stderr)
        return 2
    except (KeyboardInterrupt, EOFError):
        print("\ninterrupted", file=sys.stderr)
        return 130
