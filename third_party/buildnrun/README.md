# Build'n Run

One build-and-install wizard for all your projects. A project carries a
`.configrun` file and a few `.bnr` plugins; `bnr` provides the TUI, option
handling, dependency checks, logs, installs and uninstalls.

Python 3.8+, standard library only. Full-screen UI on Linux and macOS
(curses); plain line prompts everywhere else.

## Install

    ./install.sh                       # to ~/.local/bin/bnr
    PREFIX=/usr/local sudo -E ./install.sh

`bnr` is a single zipapp file. You can also commit `dist/bnr` into a project,
or run from the source tree with `python3 -m buildnrun`.

## Try it

    cd examples/hello-c
    bnr

## Add it to a project

    cd ~/code/myproject
    bnr init
    bnr

A complete plugin:

    [plugin]
    title = Build

    [option mode]
    type = choice
    choices = debug, release

    [require make]
    hint = install your distro's base build tools

    [step compile]
    title = Compile
    run:
        make -j"$BNR_JOBS" MODE="$OPT_MODE"

## Keys

| Screen    | Keys |
|-----------|------|
| Menu      | arrows or j/k, Space mark several, Enter go, d docs, c check, ? guide, q quit |
| Configure | Enter edit or pick from a list, Left/Right change, r reset, g or F5 continue |
| Review    | Enter run, s show scripts, r re-check |
| Running   | x abort, arrows/PgUp/PgDn scroll, End follow |

## Reference

The plugin format is documented in [buildnrun/guide.md](buildnrun/guide.md),
also available as `bnr guide` or `?` in the menu.

## Tests

    python3 -m unittest discover -s tests

## Extras (0.1.5)

- `bnr graph [ascii|dot|mermaid]` draws how plugins depend on each other.
- Every run is logged to `.bnr/history.jsonl`. `bnr history` lists runs,
  `bnr history --stats` ranks steps by time, and the plan review shows an
  estimated time once a step has been seen before.
- `bnr script PLUGIN... > build.sh` writes a standalone bash script of the
  plan with your remembered answers (secrets are left out, supply `OPT_<NAME>`).
- `bnr new NAME` scaffolds a plugin next to your others.
- Menu: press `/` to filter plugins by name (Esc clears it).
- Themes: `default` uses your terminal colours; `classic` is a blue whiptail/dialog look. Set `theme = classic` in `[project]`, `BNR_THEME=classic`, or `--theme classic`; press `t` in the menu to flip live.
- The TUI review shows the estimated time and the run screen shows time left.
- A bell rings after runs longer than 30 s. Successful plain-mode runs end with
  a little confetti and a tip (`bnr tip`). Turn this off with `--no-fun`,
  `BNR_FUN=0` or `fun = no` in `[project]`.

## Limits (0.1)

- Steps run one after another (use your build tool's `-j` for parallelism).
- Conditions cannot read other plugins' options.
- Windows has no full-screen UI unless a curses package is installed, and
  aborting does not kill grandchild processes there.
- `bnr_uninstall` removes recorded files, not directories.

## License

Build'n Run is part of HackintARM and is licensed under the GNU General
Public License, version 2, or (at your option) any later version
(`GPL-2.0-or-later`). See [`LICENSE`](LICENSE) and the repository's
[`LICENSING.md`](../../LICENSING.md) for the full tree. It was previously
distributed without an explicit licence; the copyright holder has now granted
one under these terms.
