#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

# Build a single-file bnr and install it.  Usage: ./install.sh [--uninstall]
set -eu
here=$(cd "$(dirname "$0")" && pwd)
bin=${PREFIX:-$HOME/.local}/bin
if [ "${1:-}" = --uninstall ]; then
    rm -f "$bin/bnr"; echo "removed $bin/bnr"; exit 0
fi
command -v python3 >/dev/null || { echo "python3 is required" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/buildnrun" "$here/dist" "$bin"
cp "$here"/buildnrun/*.py "$here"/buildnrun/*.sh "$here"/buildnrun/*.md "$tmp/buildnrun/"
cat > "$tmp/__main__.py" <<'PY'
import sys

from buildnrun.cli import main

sys.exit(main())
PY
python3 -m zipapp "$tmp" -p "/usr/bin/env python3" -o "$here/dist/bnr"
cp "$here/dist/bnr" "$bin/bnr"
chmod 755 "$bin/bnr"
echo "installed $bin/bnr"
case ":$PATH:" in *":$bin:"*) ;; *) echo "note: add $bin to your PATH" ;; esac
