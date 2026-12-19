# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors

# Helpers available in every bash/sh step.
bnr_log()  { printf '==> %s\n' "$*"; }
bnr_warn() { printf 'warning: %s\n' "$*" >&2; }
bnr_die()  { printf 'error: %s\n' "$*" >&2; exit 1; }
bnr_has()  { command -v "$1" >/dev/null 2>&1; }
# Pass a variable to later steps: bnr_export NAME value
bnr_export() { printf '%s=%s\n' "$1" "$2" >> "$BNR_ENV"; }
# Run as root (use in steps marked 'sudo = yes')
bnr_sudo() { if [ "$(id -u)" = 0 ]; then "$@"; else sudo "$@"; fi; }
_bnr_manifest() { printf '%s/manifests/%s.txt' "$BNR_STATE" "$BNR_PLUGIN"; }
_bnr_priv() {  # run directly if the target is writable, else via sudo
    _d=$1; shift
    while [ ! -e "$_d" ]; do _d=$(dirname "$_d"); done
    if [ -w "$_d" ]; then "$@"; else bnr_sudo "$@"; fi
}
# bnr_install SRC DEST [MODE]  -- copy one file and record it for bnr_uninstall
bnr_install() {
    [ -f "$1" ] || bnr_die "bnr_install: no such file: $1"
    case $2 in /*) _dst=$2 ;; *) _dst=$PWD/$2 ;; esac
    [ ! -d "$_dst" ] || _dst=$_dst/$(basename "$1")
    _dir=$(dirname "$_dst")
    _bnr_priv "$_dir" mkdir -p "$_dir" || return 1
    _bnr_priv "$_dir" cp -f "$1" "$_dst" || return 1
    _bnr_priv "$_dir" chmod "${3:-644}" "$_dst" || return 1
    mkdir -p "$BNR_STATE/manifests"
    _m=$(_bnr_manifest)
    grep -qxF -- "$_dst" "$_m" 2>/dev/null || printf '%s\n' "$_dst" >> "$_m"
    bnr_log "installed $_dst"
}
# bnr_uninstall [PLUGIN_ID]  -- remove every file that plugin installed
bnr_uninstall() {
    _m=$BNR_STATE/manifests/${1:-$BNR_PLUGIN}.txt
    [ -f "$_m" ] || { bnr_log "nothing recorded as installed"; return 0; }
    while IFS= read -r _f; do
        [ -n "$_f" ] || continue
        _bnr_priv "$(dirname "$_f")" rm -f -- "$_f" || return 1
        bnr_log "removed $_f"
    done < "$_m"
    rm -f -- "$_m"
}
