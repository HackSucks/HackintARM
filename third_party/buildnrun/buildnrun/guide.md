BUILD'N RUN: WRITING PLUGINS

1. How it fits together

  myproject/
    .configrun        says where the plugins are
    bnr/build.bnr     one file = one plugin = one menu entry
    bnr/run.bnr
    .bnr/             created at run time: saved answers, logs, install manifests

`bnr` searches upward from the current directory for .configrun.
Start a new project with `bnr init`.

2. The file format

  [kind name]         section header, at column 0
  key = value         one-line value (no inline comments; no quotes needed)
  key:                multi-line value: every following indented line
      like this
  # comment           whole-line comments only

Inside a block, "#" lines belong to the block. A block ends at the first
non-indented, non-empty line.

3. .configrun

  [project]
  name = My Project
  about = One line shown in the menu
  plugins = bnr, extra/flash.bnr     directories and/or files (required)
  default = run                      highlighted in the menu; used by bare `bnr run`
  build_dir = build                  becomes $BNR_BUILD

  [env]                              exported to every step; may use $VARS
  CROSS = x86_64-elf-
  SYSROOT = $BNR_BUILD/sysroot

  [defaults]                         override plugin defaults per project
  build.mode = release

4. Plugin sections

[plugin]
  title, about     shown in the menu
  group            menu heading (default: Tasks)
  order            menu position, low first (default 50)
  needs            plugin ids that run first (id = file name without .bnr)
  os               linux, macos, windows (default: all)
  hidden = yes     not listed, still usable through needs

[doc]
  Free text up to the next line that looks like a section header.
  Shown in the side panel, with the `d` key, and by `bnr doc ID`.

[option NAME]
  type       bool | choice | multi | text | int | path | secret
  label      question shown to the user
  help       longer explanation
  default    initial value (bool: yes/no, multi: comma separated)
  choices    for choice and multi: value, value | Label shown to the user
  choices_file  more choices, one "value | Label" per line, read from a file
             next to the plugin (# comments allowed). Re-read when bnr starts
             and after every run in the wizard, so a step can refresh the list.
  required   yes = must not be empty
  min, max   for int
  when       only ask if this condition holds

  Only the value (left of |) reaches steps and the saved state.
  The value reaches steps as $OPT_NAME (upper case, "-" becomes "_").
  bool is "yes" or "no", multi is space separated, and an option whose
  `when` is false is empty ("no" for bool).
  Answers are remembered in .bnr/state.json. Secrets are never saved.

[require NAME]
  any        commands or $VAR paths, at least one must exist (default: NAME)
  file       check that this path exists instead (may use $VARS)
  hint       how to get it
  optional   yes = warn only
  os, when   only check in these cases

[step NAME]
  title        shown while running
  run          the script (required)
  shell        bash (default, with set -euo pipefail) | sh (set -eu) | python
  when         condition
  os           limit to these systems
  dir          working directory (default: project root)
  creates      skip the step if this path already exists
  confirm      ask this yes/no question first
  interactive  yes = gets the real terminal (menus, QEMU, your app)
  sudo         yes = interactive, so the password prompt works
  allow_fail   yes = a failure does not stop the run

Normal steps get no keyboard input and their output goes to the log.
Anything that asks questions must be marked interactive.

5. Conditions

  flag                 true if the bool is yes, or the value is not empty
  !flag
  mode == release      also !=
  net in features      membership in a multi option (also: not in)
  a && b || c          && binds tighter; no parentheses

Conditions may only refer to options of the same plugin.

6. Variables and helpers

  BNR_ROOT BNR_PROJECT BNR_BUILD BNR_STATE BNR_PLUGIN BNR_PLUGIN_DIR
  BNR_OS BNR_JOBS (set BNR_JOBS yourself to override)

In bash and sh steps:

  bnr_log TEXT           progress message
  bnr_warn TEXT          warning
  bnr_die TEXT           fail the step
  bnr_has CMD            test for a command
  bnr_export NAME VALUE  pass a one-line value to all later steps
  bnr_sudo CMD...        run as root (step needs sudo = yes)
  bnr_install SRC DEST [MODE]   copy a file and remember it (uses sudo
                                only if DEST is not writable)
  bnr_uninstall [PLUGIN]        remove what that plugin installed

If bnr_install may need root, mark the step `sudo = yes` (it can depend
on `when`, so keep a separate step for system-wide installs).

7. Options and safety

Option values are passed as environment variables, never pasted into the
script text. Quote them ("$OPT_PREFIX") and never `eval` them.
Plugins are programs: only run projects you trust. Review mode (key `s`,
or `bnr run ID --dry-run`) shows the scripts before anything runs.

8. Command line

  bnr                          wizard
  bnr build run                wizard for these plugins
  bnr run build -y             no questions, for scripts and CI
  bnr run build -s mode=release -s build.jobs=4
  bnr build --plain            line-based prompts
  bnr run build --dry-run      show plan and scripts
  bnr run build --fresh        ignore remembered answers
  bnr -C path/to/project list
  bnr check                    validate plugins and tools

Any of -y, -s, -n, --fresh or --plain uses line mode instead of the wizard.
Precedence: plugin default < [defaults] < remembered answer < --set.
Answers are remembered only after an interactive run.
-y also accepts every `confirm` question.
Exit codes: 0 ok, 1 step or requirement failed, 2 configuration error,
130 interrupted.


## Handy commands

    bnr graph mermaid     plugin dependency diagram (ascii, dot, mermaid)
    bnr history --stats   past runs and slowest steps (.bnr/history.jsonl)
    bnr script NAME       standalone bash script of the plan, to stdout
    bnr new NAME          scaffold a plugin
    bnr tip               a random tip

In `[project]`, `fun = no` turns off the confetti and tips (so does BNR_FUN=0).
In the menu, `/` filters plugins. Labels in inline `choices` cannot contain commas.

Theme: `theme = default|classic` in `[project]` (or --theme, BNR_THEME); `t` toggles in the menu.
