# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

import contextlib
import io
import os
import shutil
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))

from buildnrun import state                      # noqa: E402
from buildnrun.cli import main                   # noqa: E402
from buildnrun.cond import compile_condition     # noqa: E402
from buildnrun.parser import ConfigError, parse  # noqa: E402
from buildnrun.project import Project            # noqa: E402
from buildnrun.runner import UI, Plan            # noqa: E402


class Capture(UI):
    def __init__(self):
        self.out = []

    def line(self, text):
        self.out.append(text)


class Base(unittest.TestCase):
    def setUp(self):
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, str(self.dir))
        (self.dir / "p").mkdir()
        self.config("")

    def config(self, extra):
        (self.dir / ".configrun").write_text("[project]\nplugins = p\n" + extra)

    def plugin(self, name, text):
        (self.dir / "p" / (name + ".bnr")).write_text(text)

    def go(self, ids, **changes):
        project = Project(self.dir / ".configrun")
        plugins = project.chain(ids)
        values = state.initial_values(project, plugins)
        for key, v in changes.items():
            values[ids[-1]][key] = v
        plan, ui = Plan(project, plugins, values), Capture()
        return plan.run(ui), plan, ui.out


class TuiHelperTests(unittest.TestCase):
    def test_reflow(self):
        from buildnrun.tui import reflow
        self.assertEqual(reflow("one\ntwo\n\n  a\n  b\nthree\nfour"),
                         "one two\n\n  a\n  b\nthree four")


class ParserTests(unittest.TestCase):
    def test_blocks_comments_doc(self):
        s = parse("# c\n[step a]\nrun:\n    # kept\n\n    echo a=b\ntitle = T\n"
                  "[doc]\n# Heading\nx = y\n")
        self.assertEqual(s[0].values, {"run": "# kept\n\necho a=b", "title": "T"})
        self.assertEqual(s[1].text, "# Heading\nx = y")

    def test_errors_have_line_numbers(self):
        with self.assertRaisesRegex(ConfigError, "f:2:"):
            parse("[a]\nnonsense\n", "f")
        with self.assertRaises(ConfigError):
            parse("[a]\nk=1\nk=2\n")

    def test_conditions(self):
        f = compile_condition("a && m == x || n in l", {"a", "m", "n", "l"})
        self.assertTrue(f({"a": "yes", "m": "x", "l": []}))
        self.assertFalse(f({"a": "no", "m": "x", "l": []}))
        self.assertTrue(f({"l": ["n"]}))
        for bad in ("zz", "a ===", "__import__('os')"):
            with self.assertRaises(ValueError):
                compile_condition(bad, {"a"})


class RunTests(Base):
    def test_dependencies_exports_and_injection(self):
        self.plugin("a", "[step s]\nrun:\n    bnr_export GREETING 'hi there'\n")
        self.plugin("b", "[plugin]\nneeds = a\n[option t]\n[step s]\nrun:\n"
                         "    printf '%s|%s\\n' \"$GREETING\" \"$OPT_T\"\n")
        ok, plan, out = self.go(["b"], t="$(echo pwned); `id`")
        self.assertTrue(ok)
        self.assertIn("hi there|$(echo pwned); `id`", out)
        self.assertEqual([j.plugin.id for j in plan.jobs], ["a", "b"])

    def test_failure_stops_run(self):
        self.plugin("a", "[step x]\nrun:\n    false\n    echo no\n"
                         "[step y]\nrun = echo later\n")
        ok, plan, out = self.go(["a"])
        self.assertFalse(ok)
        self.assertEqual([j.status for j in plan.jobs], ["failed", "not run"])
        self.assertNotIn("no", out)

    def test_allow_fail_creates_confirm_python(self):
        self.plugin("a", "[step x]\nallow_fail = yes\nrun = false\n"
                         "[step y]\ncreates = p\nrun = false\n"
                         "[step z]\nshell = python\nrun = print(6*7)\n"
                         "[step w]\nconfirm = sure?\nrun = echo bad\n")
        ok, plan, out = self.go(["a"])
        self.assertFalse(ok)
        self.assertEqual([j.status for j in plan.jobs],
                         ["ignored failure", "skipped", "done", "declined"])
        self.assertIn("42", out)

    def test_background_child_does_not_hang(self):
        self.plugin("a", "[step x]\nrun = sleep 20 & echo started\n")
        ok, plan, _ = self.go(["a"])
        self.assertTrue(ok)
        self.assertLess(plan.jobs[0].seconds, 10)

    def test_abort(self):
        self.plugin("a", "[step x]\nrun = sleep 20\n")
        project = Project(self.dir / ".configrun")
        plugins = project.chain(["a"])
        ui = Capture()
        ui.tick = lambda: True
        plan = Plan(project, plugins, state.initial_values(project, plugins))
        self.assertFalse(plan.run(ui))
        self.assertEqual(plan.jobs[0].status, "aborted")
        self.assertLess(plan.jobs[0].seconds, 10)

    def test_install_and_uninstall(self):
        (self.dir / "src file").write_text("data")
        self.plugin("a", "[step i]\nrun:\n    bnr_install 'src file' 'out dir/x'\n"
                         "    bnr_install 'src file' 'out dir/x'\n")
        self.plugin("u", "[step u]\nrun = bnr_uninstall a\n")
        self.assertTrue(self.go(["a"])[0])
        manifest = self.dir / ".bnr" / "manifests" / "a.txt"
        self.assertEqual(len(manifest.read_text().splitlines()), 1)
        self.assertTrue(self.go(["u"])[0])
        self.assertFalse((self.dir / "out dir" / "x").exists())

    def test_requirements_and_required(self):
        self.plugin("a", "[option n]\nrequired = yes\n[require nope-xyz]\n"
                         "[require nope-opt]\noptional = yes\n[step s]\nrun = true\n")
        project = Project(self.dir / ".configrun")
        plugins = project.chain(["a"])
        plan = Plan(project, plugins, state.initial_values(project, plugins))
        self.assertEqual((len(plan.problems), len(plan.warnings)), (2, 1))

    def test_requirement_any_expands_vars(self):
        tool = self.dir / "bin" / "mytool"
        tool.parent.mkdir()
        tool.write_text("#!/bin/sh\nexit 0\n")
        tool.chmod(0o755)
        self.plugin("a", "[require mine]\nany = definitely-not-on-path, $BNR_ROOT/bin/mytool\n"
                         "[step s]\nrun = true\n")
        project = Project(self.dir / ".configrun")
        plugins = project.chain(["a"])
        plan = Plan(project, plugins, state.initial_values(project, plugins))
        self.assertEqual(plan.problems, [])

    def test_hidden_option_is_off(self):
        self.plugin("a", "[option m]\ntype = choice\nchoices = d, r\n"
                         "[option s]\ntype = bool\ndefault = yes\nwhen = m == r\n"
                         "[step x]\nwhen = s\nrun = echo stripped\n")
        self.assertEqual(self.go(["a"])[1].jobs, [])
        self.assertEqual(len(self.go(["a"], m="r")[1].jobs), 1)

    def test_labelled_choices_and_file(self):
        (self.dir / "p" / "list.txt").write_text("# c\nz | Zed, the last\n\ny\n")
        self.plugin("a", "[option m]\ntype = choice\nchoices = x | Ex\nchoices_file = list.txt\n"
                         "[step s]\nrun = echo $OPT_M\n")
        project = Project(self.dir / ".configrun")
        o = project.plugins["a"].option("m")
        self.assertEqual(o.choices, ["x", "z", "y"])
        self.assertEqual((o.display("z"), o.display("y"), o.default), ("Zed, the last", "y", "x"))
        self.assertEqual(o.coerce("z"), "z")
        with self.assertRaises(ValueError):
            o.coerce("Zed, the last")
        ok, plan, out = self.go(["a"], m="z")
        self.assertIn("z", out)
        self.plugin("a", "[option m]\ntype = choice\nchoices_file = nope.txt\n")
        with self.assertRaises(ConfigError):
            Project(self.dir / ".configrun")

    def test_secrets_not_saved_and_precedence(self):
        self.config("[defaults]\na.m = y\n")
        self.plugin("a", "[option m]\ntype = choice\nchoices = x, y, z\n"
                         "[option k]\ntype = secret\n")
        project = Project(self.dir / ".configrun")
        plugins = project.chain(["a"])
        values = state.initial_values(project, plugins)
        self.assertEqual(values["a"]["m"], "y")
        values["a"].update(m="z", k="hunter2")
        state.save(project, plugins, values)
        self.assertNotIn("hunter2", (project.state_dir / "state.json").read_text())
        self.assertEqual(state.initial_values(project, plugins)["a"]["m"], "z")

    def test_bad_projects(self):
        for text in ("[plugin]\nneeds = a\n", "[plugin]\nneeds = zz\n",
                     "[option o]\ntype = what\n", "[step s]\nrun = x\nwhen = zz\n",
                     "[step s]\nrun = x\ntypo = 1\n"):
            self.plugin("a", text)
            with self.assertRaises(ConfigError, msg=text):
                Project(self.dir / ".configrun")


class CliTests(Base):
    def cli(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = main(["-C", str(self.dir)] + list(args))
        return code, out.getvalue()

    def test_run_set_and_exit_codes(self):
        self.plugin("a", "[option n]\ntype = int\nmax = 5\n[step s]\nrun = echo n=$OPT_N\n")
        code, out = self.cli("run", "a", "-y", "-s", "n=3")
        self.assertEqual(code, 0, out)
        self.assertIn("n=3", out)
        self.assertEqual(self.cli("run", "a", "-y", "-s", "n=9")[0], 2)
        self.assertEqual(self.cli("run", "nothing")[0], 2)

    def test_init_then_check(self):
        (self.dir / ".configrun").unlink()
        self.assertEqual(self.cli("init")[0], 0)
        self.assertEqual(self.cli("check")[0], 0)
        self.assertEqual(self.cli("run", "build", "-y")[0], 0)
        self.assertEqual(self.cli("init")[0], 2)


class Extras(Base):
    def cli(self, *args):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            code = main(["-C", str(self.dir)] + list(args))
        return code, out.getvalue()

    def two(self):
        self.plugin("base", "[plugin]\ntitle = Base\n[step s]\nrun = echo base\n")
        self.plugin("top", "[plugin]\nneeds = base\n[option who]\ntype = text\ndefault = a b\n"
                           "[step s]\nrun = echo hi $OPT_WHO\nshell = sh\n")

    def test_graph_formats(self):
        self.two()
        code, out = self.cli("graph")
        self.assertEqual(code, 0)
        self.assertIn("top", out)
        self.assertIn("base", out)
        self.assertIn('"base" -> "top"', self.cli("graph", "dot")[1])
        self.assertIn("base --> top", self.cli("graph", "mermaid")[1])
        self.assertEqual(self.cli("graph", "pdf")[0], 2)

    def test_history_and_eta(self):
        from buildnrun import extras
        self.two()
        self.assertIn("No runs", self.cli("history")[1])
        self.assertEqual(self.cli("run", "top", "-y", "--no-fun")[0], 0)
        recs = extras.load_history(Project(self.dir / ".configrun"))
        self.assertEqual(len(recs), 1)
        self.assertEqual([s["key"] for s in recs[0]["steps"]], ["base.s", "top.s"])
        self.assertIn("top", self.cli("history")[1])
        self.assertIn("top.s", self.cli("history", "--stats")[1])
        out = self.cli("run", "top", "-n")[1]
        self.assertIn("estimated", out)
        self.assertEqual(extras.median([3, 1, 2]), 2)
        self.assertEqual(extras.human(75), "1m15s")

    def test_eta_shown_in_review(self):
        from buildnrun import extras
        self.two()
        self.cli("run", "top", "-y", "--no-fun")
        proj = Project(self.dir / ".configrun")
        plan = Plan(proj, proj.chain(["top"]), state.initial_values(proj, proj.chain(["top"])))
        self.assertIn("under 1s", extras.eta_text(proj, plan.jobs))

    def test_script_runs_standalone(self):
        import subprocess
        self.two()
        self.plugin("ex", "[step a]\nrun = bnr_export GREETING yo\n"
                          "[step b]\nrun = echo got-$GREETING\n"
                          "[step c]\nrun = echo nope\ncreates = $BNR_ROOT/.configrun\n")
        code, text = self.cli("script", "top", "ex", "-s", "who=x'y z")
        self.assertEqual(code, 0, text)
        path = self.dir / "out.sh"
        path.write_text(text)
        r = subprocess.run(["bash", str(path)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("hi x'y z", r.stdout)
        self.assertIn("got-yo", r.stdout)
        self.assertNotIn("nope", r.stdout)
        self.assertIn("All done", r.stdout)

    def test_script_failure_stops(self):
        import subprocess
        self.plugin("bad", "[step a]\nrun = exit 3\n[step b]\nrun = echo after\n")
        code, text = self.cli("script", "bad")
        path = self.dir / "o.sh"
        path.write_text(text)
        r = subprocess.run(["bash", str(path)], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn("after", r.stdout)

    def test_script_includes_prelude_helpers(self):
        import subprocess
        self.plugin("ex", "[step a]\nrun:\n    bnr_log hello\n"
                          "    bnr_warn careful\n"
                          "[step b]\nrun = bnr_die boom\n"
                          "[step c]\nrun = echo after\n")
        code, text = self.cli("script", "ex")
        self.assertEqual(code, 0, text)
        path = self.dir / "helpers.sh"
        path.write_text(text)
        r = subprocess.run(["bash", str(path)], capture_output=True, text=True)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("==> hello", r.stdout)
        self.assertIn("warning: careful", r.stderr)
        self.assertIn("error: boom", r.stderr)
        self.assertNotIn("after", r.stdout)

    def test_new_plugin(self):
        self.two()
        code, out = self.cli("new", "my-tool")
        self.assertEqual(code, 0, out)
        self.assertEqual(self.cli("check")[0], 0)
        self.assertEqual(self.cli("run", "my-tool", "-y", "--no-fun")[0], 0)
        self.assertEqual(self.cli("new", "my-tool")[0], 2)
        self.assertEqual(self.cli("new", "bad name")[0], 2)

    def test_theme_setting(self):
        self.two()
        self.assertEqual(Project(self.dir / ".configrun").theme, "default")
        self.config("theme = classic\n")
        self.assertEqual(Project(self.dir / ".configrun").theme, "classic")
        self.config("theme = neon\n")
        self.assertEqual(self.cli("list")[0], 2)
        self.config("")
        self.assertEqual(self.cli("--theme", "classic", "list")[0], 0)

    def test_fun_switches(self):
        from buildnrun import extras
        self.two()
        self.assertIn("tip:", self.cli("run", "top", "-y")[1])
        self.assertNotIn("tip:", self.cli("run", "top", "-y", "--no-fun")[1])
        self.config("fun = no\n")
        self.assertNotIn("tip:", self.cli("run", "top", "-y")[1])
        self.assertIn(self.cli("tip")[1].strip(), extras.TIPS)

    def test_fun_env_and_no_confetti_on_failure(self):
        self.plugin("bad", "[step a]\nrun = exit 1\n")
        self.assertNotIn("tip:", self.cli("run", "bad", "-y")[1])
        os.environ["BNR_FUN"] = "0"
        self.addCleanup(os.environ.pop, "BNR_FUN", None)
        self.plugin("ok", "[step a]\nrun = true\n")
        self.assertNotIn("tip:", self.cli("run", "ok", "-y")[1])


if __name__ == "__main__":
    unittest.main()
