# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Curses wizard: menu -> options -> review -> run."""
import curses
import textwrap
import time

from . import state
from .parser import ConfigError
from .project import Project
from .runner import UI, Plan

ENTER = ("\n", "\r", curses.KEY_ENTER)
BACK = ("\x1b", "q")
UP = (curses.KEY_UP, "k")
DOWN = (curses.KEY_DOWN, "j")


def wrap(text, width):
    out = []
    for line in text.split("\n"):
        indent = line[:len(line) - len(line.lstrip())]
        out += textwrap.wrap(line, max(width, 8), subsequent_indent=indent,
                             replace_whitespace=False) or [""]
    return out


def reflow(text):
    """Join hard-wrapped paragraphs so they re-wrap to the panel; keep indented lines."""
    out, para = [], []

    def flush():
        if para:
            out.append(" ".join(para))
            del para[:]

    for line in text.split("\n"):
        if not line.strip():
            flush()
            out.append("")
        elif line[0] in " \t":
            flush()
            out.append(line)
        else:
            para.append(line.strip())
    flush()
    return "\n".join(out)


THEMES = ("default", "classic")


class Screen:
    def __init__(self, win, project):
        self.win, self.project = win, project
        self.theme = "default"
        self.use_theme(getattr(project, "theme", "default"))
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        win.keypad(True)

    def use_theme(self, name):
        """default: your terminal's colours. classic: blue backdrop in the
        style of whiptail/dialog (white on blue, red selection)."""
        win = self.win
        self.theme = name if name in THEMES else "default"
        B = curses.A_BOLD
        self.attr = dict(head=curses.A_REVERSE | B, sel=curses.A_REVERSE, title=B,
                         dim=curses.A_DIM, ok=B, bad=B, warn=B)
        win.bkgd(" ", 0)
        if not curses.has_colors():
            return
        curses.start_color()
        C = curses
        if self.theme == "classic":
            table = (("base", C.COLOR_WHITE, C.COLOR_BLUE), ("head", C.COLOR_BLACK, C.COLOR_CYAN),
                     ("sel", C.COLOR_WHITE, C.COLOR_RED), ("title", C.COLOR_YELLOW, C.COLOR_BLUE),
                     ("ok", C.COLOR_GREEN, C.COLOR_BLUE), ("bad", C.COLOR_WHITE, C.COLOR_RED),
                     ("warn", C.COLOR_YELLOW, C.COLOR_BLUE), ("dim", C.COLOR_CYAN, C.COLOR_BLUE))
        else:
            try:
                curses.use_default_colors()
                bg = -1
            except curses.error:
                bg = C.COLOR_BLACK
            table = (("title", C.COLOR_CYAN, bg), ("ok", C.COLOR_GREEN, bg),
                     ("bad", C.COLOR_RED, bg), ("warn", C.COLOR_YELLOW, bg))
        for i, (name, fg, bg) in enumerate(table, 1):
            curses.init_pair(i, fg, bg)
            if name == "base":
                win.bkgd(" ", curses.color_pair(i))
            else:
                self.attr[name] = curses.color_pair(i) | B

    def next_theme(self):
        self.use_theme(THEMES[(THEMES.index(self.theme) + 1) % len(THEMES)])

    # -- drawing -------------------------------------------------------------
    def size(self):
        return self.win.getmaxyx()

    def put(self, y, x, text, attr=0, width=None):
        h, w = self.size()
        if not (0 <= y < h and 0 <= x < w):
            return
        n = min(w - x, width if width is not None else w - x)
        if n <= 0:
            return
        try:
            self.win.addnstr(y, x, text, n, attr)
        except (curses.error, ValueError):
            pass  # writing the bottom-right cell raises

    def frame(self, subtitle, keys):
        self.win.erase()
        h, w = self.size()
        self.put(0, 0, (" Build'n Run | %s | %s" % (self.project.name, subtitle)).ljust(w),
                 self.attr["head"])
        self.put(h - 1, 0, (" " + keys).ljust(w), self.attr["head"])

    def key(self):
        try:
            return self.win.get_wch()
        except curses.error:
            return None

    def rows(self, y, x, width, height, items, cursor):
        """items: list of (text, attr, selectable). Scrolls to keep cursor visible."""
        top = max(0, min(cursor - height // 2, len(items) - height))
        for row, (text, attr, _) in enumerate(items[top:top + height]):
            if top + row == cursor:
                attr = self.attr["sel"]
                text = text.ljust(width)
            self.put(y + row, x, text, attr, width)

    # -- widgets -------------------------------------------------------------
    def pager(self, title, text):
        top = 0
        while True:
            h, w = self.size()
            lines = wrap(text, w - 4)
            page = max(h - 3, 1)
            top = max(0, min(top, len(lines) - page))
            self.frame(title, "Up/Down PgUp/PgDn scroll   q back")
            for i, line in enumerate(lines[top:top + page]):
                self.put(2 + i, 2, line)
            k = self.key()
            if k in BACK or k in ENTER:
                return
            top += (k in DOWN) - (k in UP)
            top += page * ((k == curses.KEY_NPAGE or k == " ") - (k == curses.KEY_PPAGE))

    def yesno(self, message):
        while True:
            h, w = self.size()
            self.frame("Confirm", "y yes   n no")
            for i, line in enumerate(wrap(message, w - 4)):
                self.put(2 + i, 2, line, self.attr["warn"])
            k = self.key()
            if k in ("y", "Y"):
                return True
            if k in ("n", "N") or k in BACK:
                return False

    def edit(self, option, value):
        """Single-line text editor. Returns new value, or the old one on Esc."""
        buf, pos, error = list(value), len(value), ""
        try:
            curses.curs_set(1)
        except curses.error:
            pass
        try:
            while True:
                h, w = self.size()
                self.frame(option.label, "Enter save   Esc cancel   Ctrl-U clear")
                help_lines = wrap(option.help, w - 4) if option.help else []
                for i, line in enumerate(help_lines):
                    self.put(2 + i, 2, line, self.attr["dim"])
                y = min(3 + len(help_lines), h - 3)
                shown = "*" * len(buf) if option.type == "secret" else "".join(buf)
                room = max(w - 6, 1)
                left = max(0, pos - room)
                self.put(y + 1, 2, error, self.attr["bad"])
                self.put(y, 2, "> " + shown[left:left + room])
                try:
                    self.win.move(y, min(4 + pos - left, w - 1))
                except curses.error:
                    pass
                k = self.key()
                if k == "\x1b":
                    return value
                if k in ENTER:
                    try:
                        return option.coerce("".join(buf))
                    except ValueError as e:
                        error = str(e)
                elif k in (curses.KEY_BACKSPACE, "\x7f", "\b"):
                    if pos:
                        pos -= 1
                        del buf[pos]
                elif k == curses.KEY_DC:
                    del buf[pos:pos + 1]
                elif k == curses.KEY_LEFT:
                    pos = max(0, pos - 1)
                elif k == curses.KEY_RIGHT:
                    pos = min(len(buf), pos + 1)
                elif k == curses.KEY_HOME or k == "\x01":
                    pos = 0
                elif k == curses.KEY_END or k == "\x05":
                    pos = len(buf)
                elif k == "\x15":
                    buf, pos = [], 0
                elif isinstance(k, str) and k.isprintable():
                    buf.insert(pos, k)
                    pos += 1
        finally:
            try:
                curses.curs_set(0)
            except curses.error:
                pass

    def multi(self, option, value):
        chosen, cursor = set(value), 0
        while True:
            h, w = self.size()
            self.frame(option.label, "Space toggle   a all   Enter save   Esc cancel")
            items = [("[%s] %s" % ("x" if c in chosen else " ", option.label_of(c)), 0, True)
                     for c in option.choices]
            self.rows(2, 2, w - 4, h - 4, items, cursor)
            k = self.key()
            if k == "\x1b":
                return value
            if k in ENTER:
                return option.coerce([c for c in option.choices if c in chosen])
            cursor = (cursor + (k in DOWN) - (k in UP)) % len(items)
            if k == " ":
                chosen ^= {option.choices[cursor]}
            if k == "a":
                chosen = set() if len(chosen) == len(items) else set(option.choices)


def pick(scr, option, value):
    """List picker for a choice option. Returns the chosen value (old one on Esc)."""
    cursor = option.choices.index(value) if value in option.choices else 0
    while True:
        h, w = scr.size()
        scr.frame(option.label, "Up/Down move   Enter select   Esc cancel")
        top = 2
        if option.help:
            lines = wrap(option.help, w - 4)[:3]
            for i, line in enumerate(lines):
                scr.put(2 + i, 2, line, scr.attr["dim"])
            top += len(lines) + 1
        items = [("%s %s" % ("*" if c == value else " ", option.label_of(c)), 0, True)
                 for c in option.choices]
        scr.rows(top, 1, w - 2, max(h - top - 1, 1), items, cursor)
        k = scr.key()
        if k in ("\x1b", "q"):
            return value
        if k in ENTER:
            return option.choices[cursor]
        cursor = (cursor + (k in DOWN) - (k in UP)) % len(items)
        if k == curses.KEY_NPAGE:
            cursor = min(cursor + 8, len(items) - 1)
        if k == curses.KEY_PPAGE:
            cursor = max(cursor - 8, 0)


class _FilterBox:
    """Duck-typed option so the line editor can ask for a menu filter."""
    label, help, type = "Filter plugins", "Type part of a name. Empty shows everything.", "text"

    @staticmethod
    def coerce(raw):
        return raw.strip()


def menu(scr):
    """Pick actions. Returns list of plugin ids, or None to quit."""
    project = scr.project
    plugins = [p for p in project.plugins.values() if not p.hidden]
    groups = []
    for p in plugins:
        if p.group not in groups:
            groups.append(p.group)
    items = []  # (plugin or None, group)
    for g in groups:
        items.append((None, g))
        items += [(p, g) for p in plugins if p.group == g]
    selectable = [i for i, it in enumerate(items) if it[0]]
    if not selectable:
        scr.pager("Menu", "Every plugin is hidden.")
        return None
    at = next((n for n, i in enumerate(selectable) if items[i][0].id == project.default), 0)
    marked = []
    flt = ""
    while True:
        h, w = scr.size()
        if flt:
            hits = [n for n, i in enumerate(selectable)
                    if flt.lower() in (items[i][0].title + " " + items[i][0].id).lower()]
            if hits and at not in hits:
                at = hits[0]
        else:
            hits = list(range(len(selectable)))
        scr.frame("Choose" + ("  /" + flt if flt else ""),
                  "Space mark  Enter go  / filter  t theme  d docs  c check  q quit")
        cursor = selectable[at]
        wide = w >= 70
        left = min(34, w // 2) if wide else w
        height = h - 3 if wide else max((h - 3) * 2 // 3, 1)
        rows, cur_row = [], -1
        shown = {selectable[n] for n in hits}
        for idx, (p, g) in enumerate(items):
            if p is None:
                if not flt:
                    rows.append((" " + g, scr.attr["title"], False))
            elif idx in shown:
                if idx == cursor:
                    cur_row = len(rows)
                mark = "*" if p.id in marked else " "
                rows.append(("  %s %s" % (mark, p.title),
                             0 if p.available() else scr.attr["dim"], True))
        if not rows:
            rows.append(("  (no match)", scr.attr["dim"], False))
        scr.rows(2, 0, left - 1, height, rows, cur_row)
        p = items[cursor][0]
        x, y, pw = (left + 2, 2, w - left - 3) if wide else (2, 3 + height, w - 4)
        info = [(p.title, scr.attr["title"])]
        info += [(s, 0) for s in wrap(p.about or project.about, pw)]
        if p.needs:
            info += [(s, scr.attr["dim"]) for s in wrap("Runs first: " + ", ".join(p.needs), pw)]
        if not p.available():
            info.append(("Not available on this OS", scr.attr["bad"]))
        if p.doc.strip():
            info.append(("", 0))
            info += [(s, 0) for s in wrap(reflow(p.doc.strip()), pw)]
        if wide:
            for row in range(2, h - 1):
                scr.put(row, left, "|", scr.attr["dim"])
        for i, (text, attr) in enumerate(info[:max(h - 1 - y, 0)]):
            scr.put(y + i, x, text, attr)
        k = scr.key()
        if k == "/":
            flt = scr.edit(_FilterBox(), flt)
            continue
        if k in BACK:
            if flt:
                flt = ""
                continue
            return None
        if hits:
            pos = hits.index(at) if at in hits else 0
            at = hits[(pos + (k in DOWN) - (k in UP)) % len(hits)]
        if not hits:
            continue
        if k == " ":
            if p.id in marked:
                marked.remove(p.id)
            else:
                marked.append(p.id)
        elif k == "t":
            scr.next_theme()
        elif k == "d":
            scr.pager(p.title, reflow(p.doc.strip()) or p.about or "No documentation.")
        elif k == "?":
            from .docs import guide
            scr.pager("Guide", guide())
        elif k == "c":
            from .docs import check_report
            scr.pager("System check", check_report(project))
        elif k in ENTER:
            return marked or [p.id]


def options_screen(scr, plugins, values):
    """Edit answers. True to continue, False to go back."""
    cursor = 0
    while True:
        h, w = scr.size()
        entries = []  # (plugin, option) or None for "continue"
        rows = []
        for p in plugins:
            visible = [o for o in p.options if o.when(p.effective(values[p.id]))]
            if not visible:
                continue
            entries.append((p, None))
            rows.append((" " + p.title, scr.attr["title"], False))
            for o in visible:
                v = values[p.id][o.name]
                shown = ("[x]" if v == "yes" else "[ ]") if o.type == "bool" else o.display(v)
                entries.append((p, o))
                rows.append(("   %-24s %s" % (o.label, shown), 0, True))
        if not rows:
            return True
        entries.append(None)
        rows.append((" [ Continue ]", scr.attr["ok"], True))
        pickable = [i for i, r in enumerate(rows) if r[2]]
        cursor = max(0, min(cursor, len(pickable) - 1))
        at = pickable[cursor]
        scr.frame("Configure", "Enter edit/pick  Left/Right change  r reset  g go  q back")
        scr.rows(2, 0, w, max(h - 7, 1), rows, at)
        entry = entries[at]
        if entry and entry[1].help:
            for i, line in enumerate(wrap(entry[1].help, w - 4)[:3]):
                scr.put(h - 4 + i, 2, line, scr.attr["dim"])
        k = scr.key()
        if k in BACK:
            return False
        if k in ("g", curses.KEY_F5):
            return True
        cursor = (cursor + (k in DOWN) - (k in UP)) % len(pickable)
        if entry is None:
            if k in ENTER:
                return True
            continue
        p, o = entry
        v = values[p.id][o.name]
        step = (k == curses.KEY_RIGHT) - (k == curses.KEY_LEFT)
        if k == "r":
            values[p.id][o.name] = state.initial_values(
                scr.project, [p], use_saved=False)[p.id][o.name]
        elif o.type == "bool" and (k in ENTER or k == " " or step):
            values[p.id][o.name] = "no" if v == "yes" else "yes"
        elif o.type == "choice" and k in ENTER:
            values[p.id][o.name] = pick(scr, o, v)
        elif o.type == "choice" and (k == " " or step):
            i = (o.choices.index(v) + (step or 1)) % len(o.choices)
            values[p.id][o.name] = o.choices[i]
        elif o.type == "multi" and k in ENTER:
            values[p.id][o.name] = scr.multi(o, v)
        elif o.type == "int" and step:
            try:
                values[p.id][o.name] = o.coerce(str(int(v) + step))
            except ValueError:
                pass
        elif k in ENTER:
            values[p.id][o.name] = scr.edit(o, v)


def review(scr, plan):
    """Show what will happen. Returns 'run', 'back' or 'recheck'."""
    top = 0
    while True:
        h, w = scr.size()
        lines = [("Steps", scr.attr["title"])]
        for i, job in enumerate(plan.jobs, 1):
            tag = "  [uses terminal]" if job.step.interactive else ""
            lines.append(("  %d. %s%s" % (i, job.title, tag), 0))
        if not plan.jobs:
            lines.append(("  Nothing to do with these answers.", 0))
        elif not plan.problems:
            from .extras import eta_text
            eta = eta_text(plan.project, plan.jobs)
            if eta:
                lines += [("", 0), ("Estimated time: " + eta, scr.attr["dim"])]
        for label, items, attr in (("Warnings", plan.warnings, "warn"),
                                   ("Problems (fix before running)", plan.problems, "bad")):
            if items:
                lines += [("", 0), (label, scr.attr[attr])]
                for item in items:
                    lines += [(s, scr.attr[attr]) for s in wrap("  " + item, w - 4)]
        page = max(h - 3, 1)
        top = max(0, min(top, len(lines) - page))
        run = "" if plan.problems or not plan.jobs else "Enter RUN   "
        scr.frame("Review", run + "s show script   r re-check   q back")
        for i, (text, attr) in enumerate(lines[top:top + page]):
            scr.put(2 + i, 2, text, attr)
        k = scr.key()
        if k in BACK:
            return "back"
        if k in ENTER and run:
            return "run"
        if k == "r":
            return "recheck"
        if k == "s":
            scr.pager("Scripts", "\n\n".join(
                "# %s\n%s" % (j.title, j.step.run) for j in plan.jobs) or "No steps.")
        top += (k in DOWN) - (k in UP)


class RunView(UI):
    def __init__(self, scr, plan):
        self.scr, self.plan = scr, plan
        self.lines, self.tail, self.current = [], "", 0
        self.scroll, self.drawn, self.finished, self.ok = 0, 0.0, False, False
        from .extras import durations
        self.seen = durations(plan.project)

    def draw(self):
        scr = self.scr
        h, w = scr.size()
        total = len(self.plan.jobs)
        done = sum(j.status != "pending" for j in self.plan.jobs)
        if self.finished:
            title = "Success" if self.ok else "Failed"
            keys = "Up/Down PgUp/PgDn scroll   Enter menu   r retry   q quit"
        else:
            title = "Running %d/%d" % (self.current + 1, total)
            from .extras import job_key, human, median
            left = sum(median(self.seen.get(job_key(j), [0]))
                       for j in self.plan.jobs[self.current:] if j.status == "pending")
            if left >= 1:
                title += "  (about %s left)" % human(left)
            keys = "x abort   Up/Down scroll   End follow"
        scr.frame(title, keys)
        bar = max(w - 12, 4)
        filled = bar * done // max(total, 1)
        scr.put(1, 1, "[%s%s] %3d%%" % ("#" * filled, "-" * (bar - filled),
                                        100 * done // max(total, 1)),
                scr.attr["bad" if self.finished and not self.ok else "ok"])
        shown = min(total, max(h // 3, 1))
        first = max(0, min(self.current - shown // 2, total - shown))
        marks = {"done": ("+", "ok"), "skipped": ("-", "dim"), "pending": (" ", "dim"),
                 "not run": (" ", "dim"), "failed": ("X", "bad"), "aborted": ("X", "bad"),
                 "declined": ("X", "bad"), "ignored failure": ("!", "warn")}
        for row, i in enumerate(range(first, first + shown)):
            job = self.plan.jobs[i]
            mark, attr = marks[job.status]
            if i == self.current and job.status == "pending" and not self.finished:
                mark, attr = ">", "title"
            took = " (%.1fs)" % job.seconds if job.seconds >= 0.1 else ""
            scr.put(2 + row, 1, "%s %s%s" % (mark, job.title, took), scr.attr[attr])
        y = 2 + shown
        log = self.plan.log_path.name if self.plan.log_path else ""
        scr.put(y, 0, ("--- output: .bnr/logs/%s " % log).ljust(w, "-"), scr.attr["dim"])
        page = max(h - y - 2, 0)
        lines = self.lines + ([self.tail] if self.tail else [])
        self.scroll = max(0, min(self.scroll, len(lines) - page))
        end = len(lines) - self.scroll
        for i, line in enumerate(lines[max(0, end - page):end]):
            scr.put(y + 1 + i, 0, line)
        scr.win.refresh()

    def scroll_key(self, k):
        page = max(self.scr.size()[0] // 2, 1)
        self.scroll += (k in UP) - (k in DOWN)
        self.scroll += page * ((k == curses.KEY_PPAGE) - (k == curses.KEY_NPAGE))
        if k == curses.KEY_END:
            self.scroll = 0
        if k == curses.KEY_HOME:
            self.scroll = len(self.lines)

    def job_start(self, index, job):
        self.current = index
        self.draw()

    def job_end(self, index, job):
        self.draw()

    def line(self, text):
        self.lines.append(text)
        if self.scroll:
            self.scroll += 1
        if len(self.lines) > 5000:
            del self.lines[:1000]

    def partial(self, text):
        self.tail = text

    def tick(self):
        self.scr.win.timeout(0)
        abort = False
        for _ in range(20):
            k = self.scr.key()
            if k is None:
                break
            if k == "x":
                self.scr.win.timeout(-1)
                abort = self.scr.yesno("Abort the running step?")
                self.scr.win.timeout(0)
                if abort:
                    break
            self.scroll_key(k)
        if time.time() - self.drawn > 0.08:
            self.draw()
            self.drawn = time.time()
        return abort

    def confirm(self, message):
        self.scr.win.timeout(-1)
        return self.scr.yesno(message)

    def terminal(self, fn):
        curses.def_prog_mode()
        curses.endwin()
        try:
            return fn()
        finally:
            curses.reset_prog_mode()
            self.scr.win.clear()
            self.scr.win.refresh()

    def execute(self):
        try:
            self.ok = self.plan.run(self)
        finally:
            self.scr.win.timeout(-1)
        self.finished = True
        self.scroll = 0
        while True:
            self.draw()
            k = self.scr.key()
            if k == "q":
                return "quit"
            if k in ENTER or k == "\x1b":
                return "menu"
            if k == "r":
                return "retry"
            self.scroll_key(k)


def wizard(win, project, preselected):
    scr = Screen(win, project)
    exit_code = 0
    ids = preselected
    while True:
        if not ids:
            ids = menu(scr)
            if ids is None:
                return exit_code
        plugins = project.chain(ids)
        values = state.initial_values(project, plugins)
        while options_screen(scr, plugins, values):
            plan = Plan(project, plugins, values)
            action = review(scr, plan)
            while action == "recheck":
                plan = Plan(project, plugins, values)
                action = review(scr, plan)
            if action == "run":
                state.save(project, plugins, values)
                action = "retry"
                while action == "retry":
                    view = RunView(scr, Plan(project, plugins, values))
                    action = view.execute()
                    exit_code = 0 if view.ok else 1
                if action == "quit":
                    return exit_code
                try:
                    scr.project = project = Project(project.config)
                except ConfigError:
                    pass  # keep the plugins we have; 'bnr check' shows the error
                break
            if not any(o.when(p.effective(values[p.id])) for p in plugins for o in p.options):
                break  # no options screen to go back to
        ids = None


def run_tui(project, preselected=None):
    import os
    os.environ.setdefault("ESCDELAY", "25")
    return curses.wrapper(wizard, project, preselected)
