#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 HackintARM contributors
#
# grab_vmapple_rootfs.sh -- pull VirtualMac2,1 (vma2macosap) root-volume
# images out of a macOS restore image.
#
# The root volume ("OS" in the BuildManifest) is shipped as an Apple Encrypted
# Archive.  It is not device-bound: the key is delivered HPKE-wrapped via
# Apple's public FCS key service and named in the archive's auth data, so
# tools/aea_decrypt.py decrypts it while Range-fetching from Apple's CDN -- the
# encrypted copy is never stored.  The plaintext is a raw APFS container.
#
# Usage:
#   [IPSW_URL=...] grab_vmapple_rootfs.sh [DEST]
#
# With no IPSW_URL this resolves the newest VirtualMac2,1 firmware on ipsw.me.
# The BNR prepare step is the full boot-image pipeline; this is a standalone
# helper for grabbing the images by hand.
#
# Decryption needs a Python with `cryptography` and `lzfse` (or the lzfse
# command):
#     python3 -m venv .venv && .venv/bin/pip install cryptography lzfse
#     PYTHON=.venv/bin/python grab_vmapple_rootfs.sh DEST
set -uo pipefail

DEST="${1:-/mnt/windows2/vmapple-rootfs}"
PYTHON="${PYTHON:-python3}"
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"

if [ -z "${IPSW_URL:-}" ]; then
    IPSW_URL="$("$PYTHON" "$HERE/bnr/ipsw_resolve.py" --device VirtualMac2,1)"
fi
echo "### IPSW $IPSW_URL"

mkdir -p "$DEST"
TMP="$DEST/.members"
mkdir -p "$TMP"
if [ -z "${OS_MEMBER:-}" ]; then
    "$PYTHON" "$HERE/ipsw_extract.py" --url "$IPSW_URL" \
        --extract BuildManifest.plist --out "$TMP/BuildManifest.plist" >/dev/null
    "$PYTHON" "$HERE/bnr/members.py" "$TMP/BuildManifest.plist" >"$TMP/members.env"
    # shellcheck disable=SC1091
    . "$TMP/members.env"
    echo "### build ${BUILD:-?} ${VERSION:-?}"
fi
OS_MEMBER=${OS_MEMBER:-${OS:-}}
APPOS_MEMBER=${APPOS_MEMBER:-${APPOS:-}}
SYSTEMOS_MEMBER=${SYSTEMOS_MEMBER:-${SYSTEMOS:-}}
[ -n "$OS_MEMBER" ] || { echo "grab: no OS member in BuildManifest" >&2; exit 1; }

echo "### root volume (decrypt $OS_MEMBER -> root.dmg)"
"$PYTHON" "$HERE/aea_decrypt.py" --url "$IPSW_URL" --member "$OS_MEMBER" --fcs \
    --out "$DEST/root.dmg"

if [ -n "$APPOS_MEMBER" ]; then
    echo "### AppOS $APPOS_MEMBER"
    "$PYTHON" "$HERE/ipsw_extract.py" --url "$IPSW_URL" --extract "$APPOS_MEMBER" \
        --out "$DEST/appos.dmg"
fi

if [ "${CRYPTEXES:-0}" = 1 ]; then
    [ -n "$SYSTEMOS_MEMBER" ] || { echo "grab: no SystemOS member" >&2; exit 1; }
    echo "### SystemOS (decrypt $SYSTEMOS_MEMBER -> systemos.dmg)"
    "$PYTHON" "$HERE/aea_decrypt.py" --url "$IPSW_URL" --member "$SYSTEMOS_MEMBER" \
        --fcs --out "$DEST/systemos.dmg"
    if [ -n "${ROSETTAOS:-}" ]; then
        echo "### RosettaOS $ROSETTAOS"
        "$PYTHON" "$HERE/ipsw_extract.py" --url "$IPSW_URL" --extract "$ROSETTAOS" \
            --out "$DEST/rosettaos.dmg"
    fi
fi
echo "### done"
