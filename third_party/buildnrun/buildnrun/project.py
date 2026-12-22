# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

"""Project discovery, plugin model and option handling."""
import os
import platform
import shutil
from pathlib import Path

from .cond import compile_condition
from .parser import ConfigError, parse

CONFIG_NAME = ".configrun"
OPTION_TYPES = ("bool", "choice", "multi", "text", "int", "path", "secret")
SHELLS = ("bash", "sh", "python")


def current_os():
    return {"Darwin": "macos", "Linux": "linux", "Windows": "windows"}.get(
        platform.system(), platform.system().lower())


def env_name(name):
    return "OPT_" + name.upper().replace("-", "_")


class Option:
    def __init__(self, s):
        s.allow("type", "label", "default", "choices", "choices_file", "help", "required",
                "when", "min", "max")
        if not s.name:
            s.fail("[option] needs a name, e.g. [option mode]")
        self.name, self.section = s.name, s
        self.type = s.get("type", "text")
        if self.type not in OPTION_TYPES:
            s.fail("unknown option type '%s' (use %s)" % (self.type, ", ".join(OPTION_TYPES)))
        self.label = s.get("label") or self.name
        self.help = s.get("help")
        self.choices, self.labels = [], {}
        entries = s.list("choices")
        if s.get("choices_file"):
            entries += self._read_choices(s)
        for entry in entries:
            value, bar, label = (x.strip() for x in entry.partition("|"))
            if not value:
                s.fail("empty choice in '%s'" % self.name)
            if value in self.labels:
                s.fail("duplicate choice '%s' in '%s'" % (value, self.name))
            self.choices.append(value)
            self.labels[value] = label if bar and label else value
        self.required = s.flag("required")
        self.when_text = s.get("when")
        self.when = None
        try:
            self.min = int(s.get("min")) if s.get("min") else None
            self.max = int(s.get("max")) if s.get("max") else None
        except ValueError:
            s.fail("min and max must be integers")
        if self.type in ("choice", "multi") and not self.choices:
            s.fail("option '%s' needs 'choices'" % self.name)
        raw = s.get("default")
        if not raw:
            raw = {"bool": "no", "int": str(self.min or 0),
                   "choice": self.choices[0] if self.choices else ""}.get(self.type, "")
        self.default = self.coerce_or_fail(raw)

    @staticmethod
    def _read_choices(s):
        path = Path(s.path).parent / s.get("choices_file")
        try:
            lines = path.read_text(encoding="utf-8").splitlines()
        except (OSError, UnicodeError) as e:
            s.fail("cannot read choices_file: %s" % e)
        return [x.strip() for x in lines if x.strip() and not x.lstrip().startswith("#")]

    def label_of(self, value):
        return self.labels.get(value, value)

    def coerce_or_fail(self, raw):
        try:
            return self.coerce(raw)
        except ValueError as e:
            self.section.fail(str(e))

    def coerce(self, raw):
        """Turn user input into a stored value (str, or list for multi)."""
        if self.type == "multi":
            items = raw if isinstance(raw, list) else [
                x for x in str(raw).replace(",", " ").split() if x]
            bad = [x for x in items if x not in self.choices]
            if bad:
                raise ValueError("%s: not a choice: %s" % (self.name, ", ".join(bad)))
            return [c for c in self.choices if c in items]
        raw = str(raw)
        if self.type == "bool":
            low = raw.strip().lower()
            if low in ("yes", "y", "true", "1", "on"):
                return "yes"
            if low in ("no", "n", "false", "0", "off", ""):
                return "no"
            raise ValueError("%s: expected yes or no" % self.name)
        if self.type == "choice" and raw not in self.choices:
            raise ValueError("%s: choose one of %s" % (self.name, ", ".join(self.choices)))
        if self.type == "int":
            try:
                n = int(raw.strip())
            except ValueError:
                raise ValueError("%s: expected a whole number" % self.name)
            if self.min is not None and n < self.min:
                raise ValueError("%s: minimum is %d" % (self.name, self.min))
            if self.max is not None and n > self.max:
                raise ValueError("%s: maximum is %d" % (self.name, self.max))
            return str(n)
        if "\0" in raw or "\n" in raw:
            raise ValueError("%s: must be a single line" % self.name)
        return raw

    def display(self, value):
        if self.type == "secret":
            return "*" * 8 if value else "(empty)"
        if self.type == "multi":
            return ", ".join(self.label_of(v) for v in value) or "(none)"
        if self.type == "choice":
            return self.label_of(value)
        return value or "(empty)"


class Requirement:
    def __init__(self, s):
        s.allow("any", "file", "hint", "optional", "os", "when")
        if not s.name:
            s.fail("[require] needs a name, e.g. [require gcc]")
        self.name = s.name
        self.any = s.list("any") or [s.name]
        self.file = s.get("file")
        self.hint = s.get("hint")
        self.optional = s.flag("optional")
        self.os = s.list("os")
        self.when_text = s.get("when")
        self.when = None
        self.section = s

    def satisfied(self, env, root):
        if self.file:
            p = Path(expand(self.file, env)).expanduser()
            return (p if p.is_absolute() else root / p).exists()
        return any(shutil.which(expand(c, env), path=env.get("PATH"))
                   for c in self.any)


class Step:
    def __init__(self, s):
        s.allow("title", "run", "when", "os", "shell", "dir", "creates", "confirm",
                "interactive", "sudo", "allow_fail")
        self.name = s.name or "step"
        self.title = s.get("title") or self.name
        self.run = s.get("run")
        if not self.run:
            s.fail("step '%s' has no 'run'" % self.name)
        self.shell = s.get("shell", "bash")
        if self.shell not in SHELLS:
            s.fail("shell must be one of %s" % ", ".join(SHELLS))
        self.os = s.list("os")
        self.dir = s.get("dir")
        self.creates = s.get("creates")
        self.confirm = s.get("confirm")
        # sudo needs the real terminal for its password prompt
        self.interactive = s.flag("interactive") or s.flag("sudo")
        self.allow_fail = s.flag("allow_fail")
        self.when_text = s.get("when")
        self.when = None
        self.section = s


class Plugin:
    def __init__(self, path):
        self.path = path
        self.id = path.stem
        try:
            sections = parse(path.read_text(encoding="utf-8"), str(path))
        except (OSError, UnicodeError) as e:
            raise ConfigError(str(e), str(path))
        self.title, self.about, self.group = self.id, "", "Tasks"
        self.order, self.needs, self.os, self.hidden = 50, [], [], False
        self.doc, self.options, self.requires, self.steps = "", [], [], []
        seen = set()
        for s in sections:
            if s.kind == "plugin":
                s.allow("title", "about", "group", "order", "needs", "os", "hidden")
                self.title = s.get("title", self.id)
                self.about = s.get("about")
                self.group = s.get("group", "Tasks")
                try:
                    self.order = int(s.get("order", "50"))
                except ValueError:
                    s.fail("order must be an integer")
                self.needs = s.list("needs")
                self.os = s.list("os")
                self.hidden = s.flag("hidden")
            elif s.kind == "doc":
                self.doc += s.text + "\n"
            elif s.kind == "option":
                o = Option(s)
                if env_name(o.name) in seen:
                    s.fail("duplicate option '%s'" % o.name)
                seen.add(env_name(o.name))
                self.options.append(o)
            elif s.kind == "require":
                self.requires.append(Requirement(s))
            elif s.kind == "step":
                self.steps.append(Step(s))
            else:
                s.fail("unknown section [%s]" % s.kind)
        names = {o.name for o in self.options}
        for item in self.options + self.requires + self.steps:
            try:
                item.when = compile_condition(item.when_text, names)
            except ValueError as e:
                item.section.fail(str(e))

    def available(self):
        return not self.os or current_os() in self.os

    def effective(self, values):
        """Values as steps see them: options that are not asked read as empty."""
        out = dict(values)
        # repeat so that chains of 'when' settle whatever the declaration order
        for _ in self.options:
            out = {o.name: values[o.name] if o.when(out) else
                   ("no" if o.type == "bool" else [] if o.type == "multi" else "")
                   for o in self.options}
        return out

    def option(self, name):
        for o in self.options:
            if o.name == name:
                return o
        return None


def expand(text, env):
    """Expand $VAR and ${VAR} from env, leaving unknown ones alone."""
    from string import Template
    return Template(text).safe_substitute(env)


def find_config(start):
    start = Path(start).resolve()
    if start.is_file():
        return start
    for d in [start] + list(start.parents):
        if (d / CONFIG_NAME).is_file():
            return d / CONFIG_NAME
    raise ConfigError("no %s found in %s or any parent directory (try 'bnr init')"
                      % (CONFIG_NAME, start))


class Project:
    def __init__(self, config):
        self.config = Path(config).resolve()
        self.root = self.config.parent
        sections = parse(self.config.read_text(encoding="utf-8"), str(self.config))
        self.name, self.about, self.default = self.root.name, "", ""
        self.env, self.defaults, self.fun, self.theme = {}, {}, True, "default"
        paths, build_dir = [], "build"
        for s in sections:
            if s.kind == "project":
                s.allow("name", "about", "plugins", "default", "build_dir", "fun", "theme")
                self.name = s.get("name", self.name)
                self.about = s.get("about")
                self.default = s.get("default")
                build_dir = s.get("build_dir", build_dir)
                self.theme = s.get("theme", "default").lower()
                if self.theme not in ("default", "classic"):
                    s.fail("theme must be default or classic")
                self.fun = s.get("fun", "yes").lower() not in ("no", "false", "0", "off")
                paths = s.list("plugins")
            elif s.kind == "env":
                self.env.update(s.values)
            elif s.kind == "defaults":
                self.defaults.update(s.values)
            else:
                s.fail("unknown section [%s] in %s" % (s.kind, CONFIG_NAME))
        if not paths:
            raise ConfigError("[project] needs 'plugins = <dir or file>, ...'", str(self.config))
        self.build_dir = self.root / build_dir
        self.state_dir = self.root / ".bnr"
        resolved = self.build_dir.resolve()
        if resolved == self.root or resolved in self.root.parents:
            raise ConfigError("build_dir must not be the project root or above it",
                              str(self.config))
        self.plugins = self._load(paths)
        self._check()

    def _load(self, paths):
        files = []
        for entry in paths:
            p = Path(os.path.expandvars(entry)).expanduser()
            p = p if p.is_absolute() else self.root / p
            if p.is_dir():
                files += sorted(p.glob("*.bnr"))
            elif p.is_file():
                files.append(p)
            else:
                raise ConfigError("plugin path does not exist: %s" % entry, str(self.config))
        plugins = {}
        for f in files:
            plugin = Plugin(f.resolve())
            old = plugins.get(plugin.id)
            if old and old.path != plugin.path:
                raise ConfigError("two plugins are called '%s': %s and %s"
                                  % (plugin.id, old.path, plugin.path))
            plugins[plugin.id] = plugin
        if not plugins:
            raise ConfigError("no .bnr plugins found", str(self.config))
        return dict(sorted(plugins.items(), key=lambda kv: (kv[1].order, kv[0])))

    def _check(self):
        for p in self.plugins.values():
            for n in p.needs:
                if n not in self.plugins:
                    raise ConfigError("needs unknown plugin '%s'" % n, str(p.path))
        for pid in self.plugins:
            self.chain([pid])
        if self.default and self.default not in self.plugins:
            raise ConfigError("default plugin '%s' not found" % self.default, str(self.config))
        for key, raw in self.defaults.items():
            pid, _, name = key.partition(".")
            plugin = self.plugins.get(pid)
            option = plugin.option(name) if plugin else None
            if not option:
                raise ConfigError("[defaults] has unknown option '%s'" % key, str(self.config))
            try:
                option.coerce(raw)
            except ValueError as e:
                raise ConfigError("[defaults] %s" % e, str(self.config))

    def chain(self, ids):
        """Plugins to run for ids, dependencies first, each once."""
        done, active, out = set(), [], []

        def visit(pid):
            if pid in done:
                return
            if pid in active:
                raise ConfigError("dependency cycle: %s" % " -> ".join(active + [pid]))
            if pid not in self.plugins:
                raise ConfigError("unknown plugin '%s' (have: %s)"
                                  % (pid, ", ".join(self.plugins)))
            active.append(pid)
            for n in self.plugins[pid].needs:
                visit(n)
            active.pop()
            done.add(pid)
            out.append(self.plugins[pid])

        for pid in ids:
            visit(pid)
        return out

    def base_env(self):
        env = dict(os.environ)
        env.update(BNR_ROOT=str(self.root), BNR_PROJECT=self.name,
                   BNR_BUILD=str(self.build_dir), BNR_STATE=str(self.state_dir),
                   BNR_OS=current_os(), BNR_JOBS=env.get("BNR_JOBS", str(os.cpu_count() or 1)))
        for k, v in self.env.items():
            env[k] = expand(v, env)
        return env
