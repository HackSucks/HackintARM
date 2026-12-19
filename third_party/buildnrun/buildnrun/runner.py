# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Turns selected plugins plus answers into steps and runs them."""
import codecs
import os
import pkgutil
import queue
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

from .project import current_os, env_name, expand
from .state import ensure_state_dir

ANSI = re.compile(r"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07\x1b]*(?:\x07|\x1b\\)|[@-_])")
CONTROL = re.compile(r"[\x00-\x08\x0b-\x1f\x7f]")
POSIX = os.name == "posix"


def clean(text):
    return CONTROL.sub("", ANSI.sub("", text)).expandtabs(8)


class Job:
    def __init__(self, plugin, step, env):
        self.plugin, self.step, self.env = plugin, step, env
        self.status, self.seconds = "pending", 0.0

    @property
    def title(self):
        return "%s: %s" % (self.plugin.title, self.step.title)


class UI:
    """Frontends override these."""
    def job_start(self, index, job): pass
    def job_end(self, index, job): pass
    def line(self, text): pass
    def partial(self, text): pass
    def tick(self): return False              # True means abort
    def confirm(self, message): return False
    def terminal(self, fn): return fn()       # give fn the real terminal


class Plan:
    def __init__(self, project, plugins, values):
        self.project, self.plugins, self.values = project, plugins, values
        self.jobs, self.problems, self.warnings, self.log_path = [], [], [], None
        base = project.base_env()
        for p in plugins:
            mine = values[p.id]
            env = dict(base, BNR_PLUGIN=p.id, BNR_PLUGIN_DIR=str(p.path.parent))
            if not p.available():
                self.problems.append("%s only runs on: %s" % (p.title, ", ".join(p.os)))
                continue
            seen = p.effective(mine)
            for o in p.options:
                value = seen[o.name]
                if o.when(seen) and o.required and not value:
                    self.problems.append("%s: '%s' is required" % (p.title, o.label))
                env[env_name(o.name)] = " ".join(value) if isinstance(value, list) else value
            for r in p.requires:
                if (r.os and current_os() not in r.os) or not r.when(seen):
                    continue
                if not r.satisfied(env, project.root):
                    msg = "%s: missing %s%s" % (p.title, r.name,
                                                " (%s)" % r.hint if r.hint else "")
                    (self.warnings if r.optional else self.problems).append(msg)
            for s in p.steps:
                if (not s.os or current_os() in s.os) and s.when(seen):
                    self.jobs.append(Job(p, s, env))

    def run(self, ui, assume_yes=False):
        """Run all jobs in order. Returns True when none failed."""
        ensure_state_dir(self.project)
        logs = self.project.state_dir / "logs"
        logs.mkdir(exist_ok=True)
        for old in sorted(logs.glob("*.log"))[:-19]:
            old.unlink()
        stamp = time.strftime("%Y%m%d-%H%M%S")
        fd, name = tempfile.mkstemp(prefix=stamp + "-", suffix=".log", dir=str(logs))
        self.log_path = Path(name)
        exported = {}
        ok = True
        with os.fdopen(fd, "w", encoding="utf-8") as log, \
                tempfile.TemporaryDirectory(prefix="bnr-") as tmp:
            def emit(text):
                log.write(text + "\n")
                log.flush()
                ui.line(text)

            for i, job in enumerate(self.jobs):
                if not ok:
                    job.status = "not run"
                    continue
                ui.job_start(i, job)
                emit("### %s" % job.title)
                start = time.time()
                try:
                    job.status = self._run_job(job, ui, emit, exported, tmp, assume_yes)
                except KeyboardInterrupt:
                    job.status = "aborted"
                except OSError as e:
                    emit("error: %s" % e)
                    job.status = "failed"
                job.seconds = time.time() - start
                if job.status == "failed" and job.step.allow_fail:
                    job.status = "ignored failure"
                emit("### %s (%.1fs)" % (job.status, job.seconds))
                ui.job_end(i, job)
                ok = job.status not in ("failed", "aborted", "declined")
        from .extras import record_run
        record_run(self.project, self, ok)
        return ok

    def _run_job(self, job, ui, emit, exported, tmp, assume_yes):
        step = job.step
        env = dict(job.env, **exported)
        env_file = Path(tmp) / "env"
        env_file.write_text("")
        env["BNR_ENV"] = str(env_file)
        root = self.project.root
        if step.creates:
            target = Path(expand(step.creates, env)).expanduser()
            if (target if target.is_absolute() else root / target).exists():
                emit("already exists: %s" % target)
                return "skipped"
        if step.confirm and not assume_yes:
            if not ui.confirm(expand(step.confirm, env)):
                return "declined"
        cwd = Path(expand(step.dir, env)).expanduser() if step.dir else root
        cwd = cwd if cwd.is_absolute() else root / cwd
        if not cwd.is_dir():
            emit("error: directory does not exist: %s" % cwd)
            return "failed"
        argv = self._script(step, tmp)
        if step.interactive:
            code = ui.terminal(lambda: self._foreground(argv, cwd, env, step))
            emit("(interactive step, output not logged; exit code %s)" % code)
        else:
            code = self._captured(argv, cwd, env, ui, emit)
        if code is None:
            return "aborted"
        if code != 0:
            emit("exit code %d" % code)
            return "failed"
        for line in env_file.read_text(errors="replace").splitlines():
            key, sep, value = line.partition("=")
            if sep and key.isidentifier():
                exported[key] = value
        return "done"

    def _script(self, step, tmp):
        script = Path(tmp) / "step"
        if step.shell == "python":
            script.write_text(step.run + "\n", encoding="utf-8")
            return [sys.executable, "-u", str(script)]
        shell = shutil.which(step.shell)
        if not shell:
            raise OSError("shell '%s' not found" % step.shell)
        prelude = Path(tmp) / "prelude.sh"
        prelude.write_bytes(pkgutil.get_data("buildnrun", "prelude.sh"))
        strict = "set -euo pipefail" if step.shell == "bash" else "set -eu"
        script.write_text("%s\n. %s\n%s\n" % (strict, shlex.quote(str(prelude)), step.run),
                          encoding="utf-8")
        return [shell, str(script)]

    def _foreground(self, argv, cwd, env, step):
        print("\n--- %s ---\n" % step.title, flush=True)
        # A Python handler (unlike SIG_IGN) is reset in the child, so Ctrl-C reaches it.
        old = signal.signal(signal.SIGINT, lambda *a: None)
        try:
            code = subprocess.call(argv, cwd=str(cwd), env=env)
        finally:
            signal.signal(signal.SIGINT, old)
        if sys.stdin.isatty():
            try:
                input("\n[exit code %d] Press Enter to return..." % code)
            except (EOFError, KeyboardInterrupt):
                pass
        return code

    def _captured(self, argv, cwd, env, ui, emit):
        proc = subprocess.Popen(argv, cwd=str(cwd), env=env, stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                start_new_session=POSIX)
        chunks = queue.Queue(maxsize=256)

        def reader():
            while True:
                data = os.read(proc.stdout.fileno(), 4096)
                chunks.put(data)
                if not data:
                    return

        thread = threading.Thread(target=reader, daemon=True)
        thread.start()
        decoder = codecs.getincrementaldecoder("utf-8")("replace")
        pending, exited_at = "", None
        try:
            while True:
                try:
                    data = chunks.get(timeout=0.05)
                except queue.Empty:
                    data = None
                if data:
                    pending += decoder.decode(data)
                    parts = pending.split("\n")
                    pending = parts.pop()
                    for part in parts:
                        # keep only the final state of \r progress lines
                        emit(clean(part.rstrip("\r").split("\r")[-1]))
                    if "\r" in pending[:-1]:
                        pending = pending[pending.rstrip("\r").rfind("\r") + 1:]
                    if len(pending) > 8192:
                        emit(clean(pending))
                        pending = ""
                    ui.partial(clean(pending.rstrip("\r").split("\r")[-1]))
                if ui.tick():
                    return None
                if data == b"":
                    break
                if proc.poll() is not None:
                    exited_at = exited_at or time.time()
                    if time.time() - exited_at > 1.0:
                        break  # a background child still holds the pipe
            while proc.poll() is None:
                if ui.tick():
                    return None
                time.sleep(0.05)
            return proc.returncode
        finally:
            pending += decoder.decode(b"", True)
            if pending:
                emit(clean(pending.rstrip("\r").split("\r")[-1]))
            ui.partial("")
            if proc.poll() is None:
                kill(proc)
            thread.join(0.2)
            if not thread.is_alive():
                proc.stdout.close()


def kill(proc):
    """Stop the step and everything it started."""
    def send(sig):
        try:
            if POSIX:
                os.killpg(proc.pid, sig)
            else:
                proc.kill()
        except (ProcessLookupError, PermissionError):
            pass

    send(signal.SIGTERM)
    deadline = time.time() + 3
    while proc.poll() is None and time.time() < deadline:
        time.sleep(0.05)
    if POSIX:
        send(signal.SIGKILL)
    proc.wait()
