#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# prepare.sh WORK -- fetch the members a bootable VMApple image needs out of an
# IPSW, decrypt the AEA root/SystemOS, and extract the dyld cache and
# libLaunchServicesSupport.  Idempotent: existing outputs are kept.
#
# Inputs (exported by the bnr prepare step, or read from WORK):
#   IPSW_URL   https URL of the IPSW
#   IPSW_FILE  local IPSW (alternate to IPSW_URL)
# WORK/members.env is written by tools/bnr/members.py from BuildManifest.plist.

set -euo pipefail

WORK=${1:?usage: prepare.sh WORK}
PYTHON="${PYTHON:-python3}"
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
cd "$ROOT"
mkdir -p "$WORK/tools"
# Keep Go's build cache and temp files off a small tmpfs.
export GOTMPDIR=${GOTMPDIR:-$WORK/.gotmp}
export GOCACHE=${GOCACHE:-$WORK/.gocache}
mkdir -p "$GOTMPDIR" "$GOCACHE"

if [ ! -f "$WORK/members.env" ]; then
	echo "prepare: $WORK/members.env missing (run the manifest step first)" >&2
	exit 1
fi
# shellcheck disable=SC1090
. "$WORK/members.env"
echo "== build ${BUILD:-?} ${VERSION:-?} =="

IPSW_URL=${IPSW_URL:-}
IPSW_FILE=${IPSW_FILE:-}
if [ -z "$IPSW_URL" ] && [ -z "$IPSW_FILE" ]; then
	[ -f "$WORK/ipsw.url" ] && IPSW_URL=$(cat "$WORK/ipsw.url")
	[ -f "$WORK/ipsw.path" ] && IPSW_FILE=$(cat "$WORK/ipsw.path")
fi
if [ -z "$IPSW_URL" ] && [ -z "$IPSW_FILE" ]; then
	echo "prepare: no IPSW URL or file" >&2
	exit 1
fi

fetch() { # fetch MEMBER OUT
	local name=$1 out=$2
	if [ -s "$out" ]; then
		echo "have $(basename "$out")"
		return
	fi
	mkdir -p "$(dirname "$out")"
	echo "fetch $name"
	if [ -n "$IPSW_FILE" ]; then
		unzip -p "$IPSW_FILE" "$name" >"$out.part"
	else
		"$PYTHON" tools/ipsw_extract.py --url "$IPSW_URL" --extract "$name" --out "$out.part"
	fi
	mv "$out.part" "$out"
}

decrypt() { # decrypt MEMBER OUT
	local name=$1 out=$2
	if [ -s "$out" ]; then
		echo "have $(basename "$out")"
		return
	fi
	mkdir -p "$(dirname "$out")"
	echo "decrypt $name"
	local aea="$WORK/$(basename "$name").aea"
	if [ -n "$IPSW_FILE" ]; then
		unzip -p "$IPSW_FILE" "$name" >"$aea"
		"$PYTHON" tools/aea_decrypt.py --in "$aea" --fcs --out "$out.part"
	else
		"$PYTHON" tools/aea_decrypt.py --url "$IPSW_URL" --member "$name" --fcs --out "$out.part"
	fi
	rm -f "$aea"
	mv "$out.part" "$out"
}

echo "== build helpers =="
(cd tools/mkcombined && go build -o "$WORK/tools/apfscat" ./cmd/apfscat)
(cd tools/mkcombined && go build -o "$WORK/tools/apfsextract" ./cmd/apfsextract)
(cd tools/mkisc && go build -o "$WORK/tools/mkisc" .)

echo "== kernel and trust cache =="
[ -n "${KERNELCACHE:-}" ] || { echo "prepare: members.env has no KERNELCACHE" >&2; exit 1; }
[ -n "${STATIC_TRUSTCACHE:-}" ] || { echo "prepare: members.env has no STATIC_TRUSTCACHE" >&2; exit 1; }
[ -n "${OS:-}" ] || { echo "prepare: members.env has no OS root image" >&2; exit 1; }
[ -n "${SYSTEMOS:-}" ] || { echo "prepare: members.env has no Cryptex1,SystemOS" >&2; exit 1; }
fetch "$KERNELCACHE" "$WORK/kernelcache.release.vma2"
fetch "$STATIC_TRUSTCACHE" "$WORK/trustcache.release.vma2"
if [ ! -s "$WORK/kernel.kc" ] && [ -s "$WORK/kernelcache.release.vma2" ]; then
	"$PYTHON" tools/im4p_extract.py "$WORK/kernelcache.release.vma2" \
		--decompress "$WORK/kernel.kc" ||
		echo "prepare: kernel decompression failed" >&2
fi
[ -s "$WORK/kernel.kc" ] || {
	echo "prepare: $WORK/kernel.kc missing; install the lzfse Python module" >&2
	echo "prepare: (the build service creates build/bnr/venv automatically)" >&2
	exit 1
}

echo "== root volume (AEA) =="
decrypt "$OS" "$WORK/root.dmg"

echo "== SystemOS cryptex (AEA) =="
decrypt "$SYSTEMOS" "$WORK/systemos.dmg"

echo "== plain cryptexes and preboot metadata =="
[ -n "${APPOS:-}" ] && fetch "$APPOS" "$WORK/appos.dmg"
# BaseSystem and Rosetta are not needed for the XNU/GPU bring-up image.  They
# are large (several GiB), so only fetch them when explicitly requested.
if [ "${FETCH_OPTIONAL:-0}" = 1 ]; then
	[ -n "${ROSETTAOS:-}" ] && fetch "$ROSETTAOS" "$WORK/rosettaos.dmg"
	[ -n "${BASESYSTEM:-}" ] && fetch "$BASESYSTEM" "$WORK/basesystem.dmg"
fi
[ -n "${SYSTEMOS_VOLUME:-}" ] && fetch "$SYSTEMOS_VOLUME" "$WORK/systemos.root_hash"
[ -n "${SYSTEMOS_TRUSTCACHE:-}" ] && fetch "$SYSTEMOS_TRUSTCACHE" "$WORK/systemos.trustcache"
[ -n "${APP_VOLUME:-}" ] && fetch "$APP_VOLUME" "$WORK/appos.root_hash"
[ -n "${APP_TRUSTCACHE:-}" ] && fetch "$APP_TRUSTCACHE" "$WORK/appos.trustcache"

echo "== dyld shared cache and libLaunchServicesSupport =="
if [ -s "$WORK/systemos.dmg" ]; then
	if [ ! -d "$WORK/dyld" ] || [ -z "$(ls -A "$WORK/dyld" 2>/dev/null)" ]; then
		"$WORK/tools/apfsextract" "$WORK/systemos.dmg" 0 \
			System/Library/dyld "$WORK/dyld"
	fi
	if [ ! -s "$WORK/lss.dylib" ]; then
		"$WORK/tools/apfscat" "$WORK/systemos.dmg" 0 cat \
			usr/lib/libLaunchServicesSupport.dylib >"$WORK/lss.dylib"
	fi
fi

echo "== trust cache with the transplanted dylib and the cryptexes =="
#
# The System cryptex is overlaid on the System volume and the App cryptex is
# grafted at /System/Cryptexes/App (Preboot); macOS 27 keeps the dyld shared
# cache in SystemOS, so their binaries must be named by the boot trust cache
# this firmware hands XNU.  mkimage grafts the cryptex
# trust caches into Preboot only when PREBOOT_OS/APP are set (the full path);
# on the bring-up path nothing grafts them, so fold their entries into the
# static cache here.  --merge dedupes by cdhash, so this is idempotent.
if [ -s "$WORK/trustcache.release.vma2" ]; then
	merge_args=()
	[ -s "$WORK/systemos.trustcache" ] && merge_args+=(--merge "$WORK/systemos.trustcache")
	[ -s "$WORK/appos.trustcache" ] && merge_args+=(--merge "$WORK/appos.trustcache")
	lss_args=()
	[ -s "$WORK/lss.dylib" ] && lss_args+=("$WORK/lss.dylib")
	if [ "${#merge_args[@]}" -gt 0 ] || [ "${#lss_args[@]}" -gt 0 ]; then
		"$PYTHON" tools/trustcache_add.py --in "$WORK/trustcache.release.vma2" \
			--out "$WORK/trustcache.done" \
			"${merge_args[@]}" "${lss_args[@]}"
	else
		cp "$WORK/trustcache.release.vma2" "$WORK/trustcache.done"
	fi
fi

echo "== iSC container =="
[ -s "$WORK/isc.img" ] || "$WORK/tools/mkisc" -out "$WORK/isc.img" -size 1536 -container

echo "prepare: done ($WORK)"
ls -lh "$WORK"/*.dmg "$WORK"/*.dylib "$WORK"/*.img "$WORK"/trustcache.done 2>/dev/null || true