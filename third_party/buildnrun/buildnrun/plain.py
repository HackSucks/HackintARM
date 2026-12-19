# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Line-based frontend: pipes, CI, dumb terminals."""
import getpass
import sys

from .runner import UI


def color(code, text):
    return "\033[%sm%s\033[0m" % (code, text) if sys.stdout.isatty() else text


def ask(prompt, secret=False):
    return getpass.getpass(prompt) if secret else input(prompt)


class PlainUI(UI):
    def __init__(self, total):
        self.total = total

    def job_start(self, index, job):
        print(color("1;36", "\n[%d/%d] %s" % (index + 1, self.total, job.title)), flush=True)

    def job_end(self, index, job):
        code = "32" if job.status in ("done", "skipped") else "31"
        print(color(code, "      %s (%.1fs)" % (job.status, job.seconds)), flush=True)

    def line(self, text):
        if not text.startswith("### "):
            print("  " + text, flush=True)

    def confirm(self, message):
        if not sys.stdin.isatty():
            print("confirmation needed (pass --yes): " + message)
            return False
        return ask("%s [y/N] " % message).strip().lower() in ("y", "yes")


def prompt_options(plugins, values):
    for p in plugins:
        for o in p.options:
            if not o.when(p.effective(values[p.id])):
                continue
            print("\n%s / %s" % (p.title, color("1", o.label)))
            if o.help:
                print("  " + o.help.replace("\n", "\n  "))
            if o.choices:
                print("  choices:")
                for c in o.choices:
                    print("    %-22s %s" % (c, o.labels[c] if o.labels[c] != c else ""))
            while True:
                raw = ask("  [%s] > " % o.display(values[p.id][o.name]), o.type == "secret")
                if not raw:
                    break
                if o.type == "multi" and raw.strip() == "none":
                    raw = ""
                try:
                    values[p.id][o.name] = o.coerce(raw)
                    break
                except ValueError as e:
                    print("  " + color("31", str(e)))


def show_review(plan):
    print(color("1", "\nPlan"))
    for i, job in enumerate(plan.jobs, 1):
        extra = " [uses terminal]" if job.step.interactive else ""
        print("  %d. %s%s" % (i, job.title, extra))
    if not plan.jobs:
        print("  (nothing to do)")
    else:
        from .extras import eta_text
        eta = eta_text(plan.project, plan.jobs)
        if eta:
            print(color("2", "  estimated time: " + eta))
    for w in plan.warnings:
        print(color("33", "  warning: " + w))
    for p in plan.problems:
        print(color("31", "  problem: " + p))


def show_summary(plan, ok, project=None, args=None):
    print(color("1;32" if ok else "1;31", "\n%s" % ("Success" if ok else "Failed")))
    for job in plan.jobs:
        print("  %-16s %s" % (job.status, job.title))
    print("Log: %s" % plan.log_path)
    if project is not None:
        from .extras import bell, celebrate, fun_enabled, tip
        bell(sum(j.seconds for j in plan.jobs))
        if ok and fun_enabled(project, args):
            print(color("1;33", celebrate()))
            print(color("2", "tip: " + tip()))
