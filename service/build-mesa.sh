#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# build-mesa.sh [TARGET] -- build the target's single Vulkan ICD.
#
# machines/<TARGET>/mesa.json is the contract: it names the one Vulkan driver
# and gives the Meson options for it.  Targets with a null vulkan_driver
# (qemu-virt, whose GPU is virtio-gpu with no Vulkan) do nothing; the QEMU
# development shelf keeps using service/fetch-lavapipe.sh for lavapipe.
#
# The build is a cross build for aarch64-musl from a pinned Mesa release, with
# an Alpine sysroot carrying the headers and runtime libraries Mesa needs.
# Only the target's Vulkan ICD and its runtime closure are staged into
# build/service/mesa-root/<TARGET>/; EGL/GLES are built when mesa.json enables
# them, but the service only dlopens the Vulkan loader and ICD.
#
# Environment:
#   TARGET        target directory under machines/ (default qemu-virt)
#   MESA_VERSION  Mesa release to build (default 24.2.8)
#   MESA_ROOT     staging output (default build/service/mesa-root/<TARGET>)
#   JOBS          parallel build jobs (default nproc)
#
# The source tarball, sysroot, build tree and staging output are cached; a
# completed staging root is reused until mesa.json or the script changes.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TARGET="${1:-${TARGET:-qemu-virt}}"
MESA_JSON="$ROOT/machines/$TARGET/mesa.json"
BUILD_ROOT="${MESA_BUILD_ROOT:-$ROOT/build/service}"
MESA_VERSION="${MESA_VERSION:-24.2.8}"
MESA_SHA256="${MESA_SHA256:-999d0a854f43864fc098266aaf25600ce7961318a1e2e358bff94a7f53580e30}"
MESA_URL="${MESA_URL:-https://archive.mesa3d.org/mesa-$MESA_VERSION.tar.xz}"
OUT="${MESA_ROOT:-$BUILD_ROOT/mesa-root/$TARGET}"
SRC="$BUILD_ROOT/mesa-src-$MESA_VERSION"
BUILD="$BUILD_ROOT/mesa-build-$TARGET"
SYSROOT="$BUILD_ROOT/mesa-sysroot-$TARGET"
CACHE="$BUILD_ROOT/cache"
WRAPPERS="$BUILD_ROOT/mesa-wrappers-$TARGET"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
ALPINE_VER="${ALPINE_VER:-v3.21}"
ALPINE_MIRROR="${ALPINE_MIRROR:-https://dl-cdn.alpinelinux.org/alpine/$ALPINE_VER}"

die() { echo "build-mesa: $*" >&2; exit 1; }
log() { echo "==> $*"; }
need() {
	local cmd=$1 hint=${2:-}
	command -v "$cmd" >/dev/null 2>&1 || \
		die "missing '$cmd'${hint:+ ($hint)}"
}

[ -f "$MESA_JSON" ] || die "no machine description at $MESA_JSON"
for cmd in python3 curl tar xz make patch; do
	need "$cmd"
done

# Read the target's contract and turn it into Meson arguments.  The file is
# also the source of the staged ICD's name and runtime library.
meta=$(python3 - "$MESA_JSON" <<'PY'
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    d = json.load(f)
driver = d.get("vulkan_driver") or ""
disabled = d.get("disabled_drivers") or []
if driver and driver in disabled:
    sys.exit("mesa.json: active vulkan_driver %r is also in disabled_drivers" % driver)
print("DRIVER=%s" % driver)
print("GPU=%s" % (d.get("gpu") or ""))
PY
)
DRIVER=$(printf '%s\n' "$meta" | sed -n 's/^DRIVER=//p')
GPU=$(printf '%s\n' "$meta" | sed -n 's/^GPU=//p')

if [ -z "$DRIVER" ]; then
	echo "build-mesa: $TARGET has no Vulkan driver (${GPU:-no GPU}); nothing to stage"
	exit 0
fi

case "$DRIVER" in
	v3dv)
		MESA_VK_DRIVER=broadcom
		ICD_LIB=libvulkan_broadcom.so
		ICD_JSON=broadcom_icd.aarch64.json
		;;
	panvk)
		MESA_VK_DRIVER=panfrost
		ICD_LIB=libvulkan_panfrost.so
		ICD_JSON=panfrost_icd.aarch64.json
		;;
	turnip)
		MESA_VK_DRIVER=freedreno
		ICD_LIB=libvulkan_freedreno.so
		ICD_JSON=freedreno_icd.aarch64.json
		;;
	radv)
		MESA_VK_DRIVER=radeonsi
		ICD_LIB=libvulkan_radeon.so
		ICD_JSON=radeon_icd.aarch64.json
		;;
	anv)
		MESA_VK_DRIVER=intel
		ICD_LIB=libvulkan_intel.so
		ICD_JSON=intel_icd.aarch64.json
		;;
	*)
		die "unsupported vulkan_driver '$DRIVER' in $MESA_JSON"
		;;
esac

for cmd in meson ninja clang clang++ llvm-ar llvm-strip readelf bison flex pkg-config; do
	need "$cmd" "required to build Mesa for $TARGET"
done
python3 -c 'import mako' >/dev/null 2>&1 || \
	die "missing Python 'mako' module (install python3-mako)"

# A completed staging root is reusable only for the same driver/version and
# after mesa.json/script changes have been seen.  Keep the marker keyed by a
# digest of the contract so a changed mesa.json rebuilds the target.
contract=$( { cat "$MESA_JSON"; cat "$0"; } | sha256sum | awk '{print $1}' )
stamp="$OUT/.complete"
if [ -s "$OUT/usr/lib/$ICD_LIB" ] && \
   [ -s "$OUT/usr/share/vulkan/icd.d/$ICD_JSON" ] && \
   [ -s "$OUT/usr/lib/libvulkan.so.1" ] && \
   [ "$(cat "$stamp" 2>/dev/null || true)" = "$DRIVER $MESA_VERSION $contract" ]; then
	echo "mesa ready (cached): $OUT ($DRIVER, Mesa $MESA_VERSION)"
	exit 0
fi

mkdir -p "$CACHE" "$BUILD_ROOT" "$(dirname "$OUT")"

fetch() { # fetch DEST URL
	local dest=$1 url=$2 part="$1.part" attempt
	[ -s "$dest" ] && return 0
	for attempt in 1 2 3; do
		if [ -s "$part" ]; then
			if curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 \
			    --max-time 900 -C - -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		else
			if curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 \
			    --max-time 900 -o "$part" "$url"; then
				mv "$part" "$dest"
				return 0
			fi
		fi
		rm -f -- "$part"
	done
	die "could not download $url"
}

# ---- pinned Mesa source -----------------------------------------------------
TARBALL="$CACHE/mesa-$MESA_VERSION.tar.xz"
fetch "$TARBALL" "$MESA_URL"
echo "$MESA_SHA256  $TARBALL" | sha256sum -c --status - || \
	die "Mesa tarball checksum mismatch: $TARBALL"
if [ ! -f "$SRC/meson.build" ]; then
	rm -rf -- "$SRC.extract"
	mkdir -p "$SRC.extract"
	tar -xf "$TARBALL" -C "$SRC.extract" --strip-components=1
	rm -rf -- "$SRC"
	mv "$SRC.extract" "$SRC"
fi

# ---- aarch64-musl sysroot with Mesa's small build/runtime closure ------------
APK="$BUILD_ROOT/apk-pkgs/apkst/sbin/apk.static"
if [ ! -x "$APK" ]; then
	log "fetching apk-tools-static for the cross sysroot"
	mkdir -p "$BUILD_ROOT/apk-pkgs"
	(
		cd "$BUILD_ROOT/apk-pkgs"
		fetch x86main.tgz "$ALPINE_MIRROR/main/x86_64/APKINDEX.tar.gz"
		rm -f x86main.idx
		tar xzf x86main.tgz -O APKINDEX > x86main.idx.part
		mv x86main.idx.part x86main.idx
		v=$(awk -F: '/^P:apk-tools-static$/{p=1} p&&/^V:/{print $2; exit}' x86main.idx)
		[ -n "$v" ] || die "could not find apk-tools-static in the Alpine index"
		fetch apk-tools-static.apk "$ALPINE_MIRROR/main/x86_64/apk-tools-static-$v.apk"
		rm -rf apkst.part
		mkdir apkst.part
		if ! tar xzf apk-tools-static.apk -C apkst.part 2>/dev/null; then
			rm -rf apkst.part
			die "could not unpack apk-tools-static"
		fi
		[ -x apkst.part/sbin/apk.static ] || \
			{ rm -rf apkst.part; die "apk.static missing from package"; }
		rm -rf apkst
		mv apkst.part apkst
	)
fi

if [ ! -f "$SYSROOT/.mesa-deps" ]; then
	log "installing Mesa cross-build dependencies into $SYSROOT"
	rm -rf -- "$SYSROOT.staging"
	mkdir -p "$SYSROOT.staging"
	"$APK" --root "$SYSROOT.staging" --arch aarch64 --initdb --no-scripts \
	    --allow-untrusted \
	    --repository "$ALPINE_MIRROR/main" \
	    --repository "$ALPINE_MIRROR/community" \
	    add musl-dev libdrm-dev expat-dev zlib-dev zstd-dev \
	        libstdc++-dev libgcc linux-headers vulkan-loader || true
	[ -f "$SYSROOT.staging/usr/include/libdrm/drm.h" ] || \
		{ rm -rf "$SYSROOT.staging"; die "Mesa sysroot staging incomplete"; }
	[ -n "$(find "$SYSROOT.staging/usr/lib" -maxdepth 1 -name 'libvulkan.so.1*' -print -quit)" ] || \
		{ rm -rf "$SYSROOT.staging"; die "Vulkan loader missing from Mesa sysroot"; }
	# Alpine splits libgcc_s.so out of the -dev package without a linker
	# name; clang -lgcc_s needs the symlink for configure tests and links.
	[ -e "$SYSROOT.staging/usr/lib/libgcc_s.so" ] || \
		ln -sf libgcc_s.so.1 "$SYSROOT.staging/usr/lib/libgcc_s.so"
	touch "$SYSROOT.staging/.mesa-deps"
	rm -rf -- "$SYSROOT"
	mv "$SYSROOT.staging" "$SYSROOT"
fi

# ---- cross compiler wrappers and Meson cross file ---------------------------
GCC_BIN="${CROSS:-aarch64-linux-gnu-}gcc"
command -v "$GCC_BIN" >/dev/null 2>&1 || \
	die "missing '$GCC_BIN' (needed for the aarch64 cross toolchain)"
GCC_LIBDIR=$(dirname "$("$GCC_BIN" -print-libgcc-file-name)")
[ -f "$GCC_LIBDIR/crtbeginS.o" ] || \
	die "cannot find cross crtbeginS.o next to $GCC_LIBDIR"

CXX_INC=$(find "$SYSROOT/usr/include/c++" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | head -1 || true)
[ -n "$CXX_INC" ] || die "C++ headers missing from $SYSROOT"
CXX_TRIPLE_INC=$(find "$CXX_INC" -mindepth 1 -maxdepth 1 -type d -name '*musl*' | head -1 || true)
[ -n "$CXX_TRIPLE_INC" ] || die "musl C++ headers missing from $CXX_INC"

mkdir -p "$WRAPPERS"
cat > "$WRAPPERS/cc" <<WRAP
#!/bin/sh
exec clang --target=aarch64-linux-musl --sysroot=$SYSROOT -B$GCC_LIBDIR -L$GCC_LIBDIR -L$SYSROOT/usr/lib "\$@" -Wno-error=unused-command-line-argument
WRAP
cat > "$WRAPPERS/cxx" <<WRAP
#!/bin/sh
exec clang++ --target=aarch64-linux-musl --sysroot=$SYSROOT -B$GCC_LIBDIR -L$GCC_LIBDIR -L$SYSROOT/usr/lib -isystem $CXX_INC -isystem $CXX_TRIPLE_INC "\$@" -Wno-error=unused-command-line-argument
WRAP
cat > "$WRAPPERS/pkg-config" <<WRAP
#!/bin/sh
export PKG_CONFIG_SYSROOT_DIR=$SYSROOT
export PKG_CONFIG_LIBDIR=$SYSROOT/usr/lib/pkgconfig:$SYSROOT/usr/share/pkgconfig
exec pkg-config "\$@"
WRAP
chmod +x "$WRAPPERS/cc" "$WRAPPERS/cxx" "$WRAPPERS/pkg-config"

cat > "$WRAPPERS/cross.txt" <<CROSS
[binaries]
c = '$WRAPPERS/cc'
cpp = '$WRAPPERS/cxx'
c_ld = 'lld'
cpp_ld = 'lld'
ar = 'llvm-ar'
strip = 'llvm-strip'
pkg-config = '$WRAPPERS/pkg-config'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
[properties]
sys_root = '$SYSROOT'
needs_exe_wrapper = true
c_link_args = ['-fuse-ld=lld', '-Wl,-dynamic-linker,/lib/ld-musl-aarch64.so.1']
cpp_link_args = ['-fuse-ld=lld', '-Wl,-dynamic-linker,/lib/ld-musl-aarch64.so.1']
CROSS

# mesa.json uses the descriptive "lto": "enabled" spelling; Meson's option is
# the boolean b_lto.  "platforms": "drm" means no window system: Mesa 24.2
# adds the DRM/surfaceless platform itself when EGL/GBM are enabled.
ARGS_FILE="$WRAPPERS/meson-args.txt"
python3 - "$MESA_JSON" "$ARGS_FILE" <<'PY'
import json, sys
with open(sys.argv[1], "r", encoding="utf-8") as f:
    d = json.load(f)
args = []
opts = d.get("meson_options") or {}
for key, value in opts.items():
    value = str(value)
    if key == "lto":
        b = value.lower() in ("1", "true", "yes", "on", "enabled")
        args.append("-Db_lto=" + ("true" if b else "false"))
    elif key == "platforms" and value.strip() == "drm":
        args.append("-Dplatforms=")
    else:
        args.append("-D%s=%s" % (key, value))
with open(sys.argv[2], "w", encoding="utf-8") as f:
    for a in args:
        f.write(a + "\n")
PY
mapfile -t MESON_OPTS < "$ARGS_FILE"
[ "${#MESON_OPTS[@]}" -gt 0 ] || die "mesa.json has no meson_options"
printf '%s\n' "${MESON_OPTS[@]}" | grep -q -- "-Dvulkan-drivers=" || \
	die "mesa.json does not select any Vulkan driver"

# Configure once per target/option set; a changed mesa.json or Mesa version
# starts from a clean build tree so Meson cannot mix objects.
args_digest=$(printf '%s\n' "$MESA_VERSION" "${MESON_OPTS[@]}" | sha256sum | awk '{print $1}')
if [ ! -f "$BUILD/build.ninja" ] || \
   [ "$(cat "$BUILD/.mesa-args" 2>/dev/null || true)" != "$args_digest" ]; then
	rm -rf -- "$BUILD"
	log "configuring Mesa $MESA_VERSION for $TARGET ($DRIVER)"
	meson setup "$BUILD" "$SRC" \
	    --cross-file "$WRAPPERS/cross.txt" \
	    --prefix=/usr --libdir=lib --buildtype=release -Db_ndebug=true \
	    "${MESON_OPTS[@]}"
	printf '%s\n' "$args_digest" > "$BUILD/.mesa-args"
fi

log "building Mesa $MESA_VERSION for $TARGET"
ninja -C "$BUILD" -j"$JOBS"

ICD_BUILT=$(find "$BUILD/src" -path '*/vulkan/*' -name "$ICD_LIB" -print -quit 2>/dev/null || true)
[ -n "$ICD_BUILT" ] || die "Mesa build did not produce $ICD_LIB (driver $MESA_VK_DRIVER)"
ICD_SRC_JSON=$(find "$BUILD/src" -path '*/vulkan/*' -name '*icd*.json' -print -quit 2>/dev/null || true)
[ -n "$ICD_SRC_JSON" ] || die "Mesa build did not produce an ICD json"

# ---- stage the target's Vulkan closure --------------------------------------
STAGE="$OUT.staging"
rm -rf -- "$STAGE"
mkdir -p "$STAGE/usr/lib" "$STAGE/usr/share/vulkan/icd.d"
llvm-strip --strip-all -o "$STAGE/usr/lib/$ICD_LIB" "$ICD_BUILT"
python3 - "$ICD_SRC_JSON" "$STAGE/usr/share/vulkan/icd.d/$ICD_JSON" "/usr/lib/$ICD_LIB" <<'PY'
import json, sys
src, dst, lib = sys.argv[1], sys.argv[2], sys.argv[3]
with open(src, "r", encoding="utf-8") as f:
    d = json.load(f)
d.setdefault("ICD", {})["library_path"] = lib
with open(dst, "w", encoding="utf-8") as f:
    json.dump(d, f, indent=4)
    f.write("\n")
PY

# Stage the exact NEEDED closure of the loader and ICD from the sysroot,
# following symlinks and skipping musl (the service Makefile installs its
# loader/soname last).  This picks the driver's real runtime dependencies
# without dragging in build-only C++ runtime libraries V3DV never loads.
queue=("libvulkan.so.1" "$ICD_LIB")
staged=" "
while [ "${#queue[@]}" -gt 0 ]; do
	lib=${queue[0]}
	queue=("${queue[@]:1}")
	case "$lib" in
		libc.musl-aarch64.so.1|ld-musl-aarch64.so.1|libc.so) continue ;;
	esac
	case "$staged" in
		*" $lib "*) continue ;;
	esac
	if [ "$lib" = "$ICD_LIB" ]; then
		real="$STAGE/usr/lib/$ICD_LIB"
		real_lib=$ICD_LIB
		staged="$staged$ICD_LIB "
	else
		src="$SYSROOT/usr/lib/$lib"
		[ -e "$src" ] || die "runtime library $lib missing from Mesa sysroot"
		real=$(readlink -f "$src")
		real_lib=$(basename "$real")
		staged="$staged$lib $real_lib "
		[ -e "$STAGE/usr/lib/$lib" ] || cp -a "$src" "$STAGE/usr/lib/"
		[ -e "$STAGE/usr/lib/$real_lib" ] || cp -a "$real" "$STAGE/usr/lib/"
	fi
	while IFS= read -r dep; do
		[ -n "$dep" ] && queue+=("$dep")
	done < <(readelf -d "$real" | \
		sed -n 's/.*(NEEDED).*Shared library: \[\(.*\)\]/\1/p')
done
[ -s "$STAGE/usr/lib/libvulkan.so.1" ] || \
	die "Vulkan loader libvulkan.so.1 missing from staging"
[ -s "$STAGE/usr/lib/$ICD_LIB" ] || \
	die "Vulkan ICD $ICD_LIB missing from staging"
# musl resolves its own libc by the interpreter; keep the expected SONAME
# symlink alongside the loader the service Makefile installs.
mkdir -p "$STAGE/lib"
ln -sf ld-musl-aarch64.so.1 "$STAGE/lib/libc.musl-aarch64.so.1"

printf '%s %s %s\n' "$DRIVER" "$MESA_VERSION" "$contract" > "$STAGE/.complete"
rm -rf -- "$OUT"
mv "$STAGE" "$OUT"
echo "mesa ready: $OUT"
echo "  driver: $DRIVER ($MESA_VK_DRIVER, Mesa $MESA_VERSION)"
echo "  ICD:    /usr/share/vulkan/icd.d/$ICD_JSON"
echo "  lib:    /usr/lib/$ICD_LIB"
du -sh "$OUT"
