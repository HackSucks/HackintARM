#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# prepare.sh WORK -- fetch the members a bootable VMApple image needs out of an
# IPSW, decrypt the AEA root/SystemOS, and extract the dyld cache and
# libLaunchServicesSupport.  Idempotent and resumable: completed outputs are
# kept, stored members and AEA decryption resume from the last completed chunk
# or cluster, and every output is moved into place only after it is complete.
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

die() { echo "prepare: $*" >&2; exit 1; }

if [ ! -f "$WORK/members.env" ]; then
	die "$WORK/members.env missing (run the manifest step first)"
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
	die "no IPSW URL or file (run the resolve step first)"
fi
if [ -n "$IPSW_URL" ] && [ -n "$IPSW_FILE" ]; then
	die "both IPSW_URL and IPSW_FILE are set; remove the stale ipsw.url/ipsw.path file and re-run"
fi
if [ -n "$IPSW_FILE" ]; then
	[ -f "$IPSW_FILE" ] || die "local IPSW file not found: $IPSW_FILE"
	command -v unzip >/dev/null 2>&1 || die "unzip is required for a local IPSW"
fi

# Switching IPSW build/source must not silently mix outputs from the previous
# image with the new manifest: drop derived files when the source identity
# changes (inputs like ipsw.url/ipsw.path/BuildManifest stay).  Re-running the
# same source keeps everything, so interrupted runs still resume.
source_id="build=${BUILD:-} version=${VERSION:-} url=$IPSW_URL file=$IPSW_FILE"
if [ -n "$IPSW_FILE" ] && [ -e "$IPSW_FILE" ]; then
	source_id="$source_id stat=$(stat -c '%s:%Y' "$IPSW_FILE" 2>/dev/null || echo missing)"
fi
source_id="$source_id manifest=$(sha256sum "$WORK/members.env" | awk '{print $1}')"
prev_id=""
[ -f "$WORK/.prepare-source" ] && prev_id=$(cat "$WORK/.prepare-source" 2>/dev/null || true)
if [ -n "$prev_id" ] && [ "$prev_id" != "$source_id" ]; then
	echo "prepare: IPSW source changed; clearing derived files in $WORK"
	rm -rf -- "$WORK/root.dmg" "$WORK/systemos.dmg" "$WORK/appos.dmg" \
		"$WORK/rosettaos.dmg" "$WORK/basesystem.dmg" \
		"$WORK/kernelcache.release.vma2" "$WORK/trustcache.release.vma2" \
		"$WORK/kernel.kc" "$WORK/trustcache.done" "$WORK/lss.dylib" \
		"$WORK/isc.img" "$WORK/dyld" \
		"$WORK"/systemos.root_hash "$WORK"/appos.root_hash \
		"$WORK"/systemos.trustcache "$WORK"/appos.trustcache \
		"$WORK"/*.aea "$WORK"/*.part "$WORK"/*.part.state "$WORK"/*.part.state.tmp
fi
printf '%s\n' "$source_id" > "$WORK/.prepare-source.part"
mv -f "$WORK/.prepare-source.part" "$WORK/.prepare-source"

fetch() { # fetch MEMBER OUT
	local name=$1 out=$2
	if [ -s "$out" ]; then
		echo "have $(basename "$out")"
		return
	fi
	mkdir -p "$(dirname "$out")"
	echo "fetch $name"
	if [ -n "$IPSW_FILE" ]; then
		rm -f "$out.part"
		unzip -p "$IPSW_FILE" "$name" >"$out.part"
	else
		# ipsw_extract resumes a partial stored member from $out.part.
		"$PYTHON" tools/ipsw_extract.py --url "$IPSW_URL" --extract "$name" --out "$out.part"
	fi
	[ -s "$out.part" ] || die "empty extraction for $name"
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
		if [ ! -s "$aea" ]; then
			echo "extract $(basename "$aea") from local IPSW"
			rm -f "$aea.part"
			unzip -p "$IPSW_FILE" "$name" >"$aea.part"
			mv "$aea.part" "$aea"
		else
			echo "have $(basename "$aea")"
		fi
		"$PYTHON" tools/aea_decrypt.py --in "$aea" --fcs --out "$out.part"
		rm -f "$aea"
	else
		"$PYTHON" tools/aea_decrypt.py --url "$IPSW_URL" --member "$name" --fcs --out "$out.part"
	fi
	[ -s "$out.part" ] || die "decryption produced no output for $name"
	mv "$out.part" "$out"
	rm -f "$out.part.state" "$out.part.state.tmp"
}

build_go() { # build_go DIR OUT PKG
	local dir=$1 out=$2 pkg=$3 tmp="$WORK/tools/$2.part"
	rm -f "$tmp"
	(cd "$dir" && go build -o "$tmp" "$pkg")
	mv "$tmp" "$WORK/tools/$out"
}

echo "== build helpers =="
build_go tools/mkcombined apfscat ./cmd/apfscat
build_go tools/mkcombined apfsextract ./cmd/apfsextract
build_go tools/mkisc mkisc .

echo "== kernel and trust cache =="
[ -n "${KERNELCACHE:-}" ] || die "members.env has no KERNELCACHE"
[ -n "${STATIC_TRUSTCACHE:-}" ] || die "members.env has no STATIC_TRUSTCACHE"
[ -n "${OS:-}" ] || die "members.env has no OS root image"
[ -n "${SYSTEMOS:-}" ] || die "members.env has no Cryptex1,SystemOS"
fetch "$KERNELCACHE" "$WORK/kernelcache.release.vma2"
fetch "$STATIC_TRUSTCACHE" "$WORK/trustcache.release.vma2"
if [ ! -s "$WORK/kernel.kc" ] && [ -s "$WORK/kernelcache.release.vma2" ]; then
	rm -f "$WORK/kernel.kc.part"
	if ! "$PYTHON" tools/im4p_extract.py "$WORK/kernelcache.release.vma2" \
		--decompress "$WORK/kernel.kc.part"; then
		rm -f "$WORK/kernel.kc.part"
		die "kernel decompression failed (install the lzfse Python module)"
	fi
	[ -s "$WORK/kernel.kc.part" ] || die "kernel decompression produced an empty file"
	mv "$WORK/kernel.kc.part" "$WORK/kernel.kc"
fi
[ -s "$WORK/kernel.kc" ] || {
	die "$WORK/kernel.kc missing; install the lzfse Python module (the deps stage creates build/bnr/venv automatically)"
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
		rm -rf "$WORK/dyld.part"
		"$WORK/tools/apfsextract" "$WORK/systemos.dmg" 0 \
			System/Library/dyld "$WORK/dyld.part"
		rm -rf "$WORK/dyld"
		mv "$WORK/dyld.part" "$WORK/dyld"
	fi
	if [ ! -s "$WORK/lss.dylib" ]; then
		rm -f "$WORK/lss.dylib.part"
		"$WORK/tools/apfscat" "$WORK/systemos.dmg" 0 cat \
			usr/lib/libLaunchServicesSupport.dylib >"$WORK/lss.dylib.part"
		[ -s "$WORK/lss.dylib.part" ] || die "could not extract libLaunchServicesSupport.dylib"
		mv "$WORK/lss.dylib.part" "$WORK/lss.dylib"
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
	rm -f "$WORK/trustcache.done.part"
	if [ "${#merge_args[@]}" -gt 0 ] || [ "${#lss_args[@]}" -gt 0 ]; then
		"$PYTHON" tools/trustcache_add.py --in "$WORK/trustcache.release.vma2" \
			--out "$WORK/trustcache.done.part" \
			"${merge_args[@]}" "${lss_args[@]}"
	else
		cp "$WORK/trustcache.release.vma2" "$WORK/trustcache.done.part"
	fi
	[ -s "$WORK/trustcache.done.part" ] || die "trust cache merge produced an empty file"
	mv "$WORK/trustcache.done.part" "$WORK/trustcache.done"
fi

echo "== iSC container =="
if [ ! -s "$WORK/isc.img" ]; then
	rm -f "$WORK/isc.img.part"
	"$WORK/tools/mkisc" -out "$WORK/isc.img.part" -size 1536 -container
	[ -s "$WORK/isc.img.part" ] || die "mkisc produced an empty container"
	mv "$WORK/isc.img.part" "$WORK/isc.img"
fi

for f in root.dmg systemos.dmg kernel.kc trustcache.done isc.img; do
	[ -s "$WORK/$f" ] || die "missing required output $WORK/$f"
done

echo "prepare: done ($WORK)"
ls -lh "$WORK"/*.dmg "$WORK"/*.dylib "$WORK"/*.img "$WORK"/trustcache.done 2>/dev/null || true
