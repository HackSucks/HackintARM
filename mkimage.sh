#!/bin/bash
# Build the bring-up disk image: one GPT disk holding the iSC partition plus a
# combined System + Data + Preboot APFS container (see tools/mkcombined).
#
# Environment:
#   SRC        System source image (default /mnt/windows2/combined_lss2.img)
#   ISC        iSC container (default /mnt/windows2/isc-container.img)
#   OUT        output image (default /mnt/windows2/combined_build.img)
#              Never point this at combined_oobe_done.img: that is the preserved
#              OOBE-complete/desktop image.
#   DATA_SRC   existing image whose Data volume tree is carried over, so an
#              already-initialised Data volume (erase-install done) survives the
#              rebuild; empty uses the installer template
#   SIZE       container size in bytes (default 42949672960, 40 GiB)
#   QUIET_OOBE 1 (default) injects tools/quiet-oobe to disable the crash/hang
#              reporter and Spotlight indexing; 0 builds a stock image
#   SYSTEMOS   decrypted Cryptex1,SystemOS image, overlaid on the System volume
#   APPOS      decrypted Cryptex1,AppOS image, overlaid on the System volume
#   DYLD       host directory installed at System/Library/dyld
#   LSS        libLaunchServicesSupport.dylib transplanted from SystemOS
#   PREBOOT_OS / PREBOOT_OS_HASH / PREBOOT_OS_TC
#   PREBOOT_APP / PREBOOT_APP_HASH / PREBOOT_APP_TC
#              Preboot cryptex files (optional; without them libignition skips
#              the graft, which is the bring-up path)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC=${SRC:-/mnt/windows2/combined_lss2.img}
ISC=${ISC:-/mnt/windows2/isc-container.img}
OUT=${OUT:-/mnt/windows2/combined_build.img}
DATA_SRC=${DATA_SRC:-}
SIZE=${SIZE:-42949672960}
QUIET_OOBE=${QUIET_OOBE:-1}
SYSTEMOS=${SYSTEMOS:-}
APPOS=${APPOS:-}
DYLD=${DYLD:-}
LSS=${LSS:-}
PREBOOT_OS=${PREBOOT_OS:-}
PREBOOT_OS_HASH=${PREBOOT_OS_HASH:-}
PREBOOT_OS_TC=${PREBOOT_OS_TC:-}
PREBOOT_APP=${PREBOOT_APP:-}
PREBOOT_APP_HASH=${PREBOOT_APP_HASH:-}
PREBOOT_APP_TC=${PREBOOT_APP_TC:-}

args=(-src "$SRC" -out "$OUT" -size "$SIZE" -isc "$ISC")
[ "${DRY:-0}" = 1 ] && args+=(-dry)
[ -n "$DATA_SRC" ] && args+=(-data-src "$DATA_SRC")

# SystemOS/AppOS are union overlays on the System root.  Their dyld cache is
# decmpfs-compressed, so skip it and install the decompressed -dyld directory
# that prepare.sh extracted instead.
[ -n "$SYSTEMOS" ] && args+=(-cryptex "$SYSTEMOS")
[ -n "$APPOS" ] && args+=(-cryptex "$APPOS")
if [ -n "$SYSTEMOS" ] || [ -n "$APPOS" ]; then
	args+=(-cryptex-skip System/Library/dyld)
fi
[ -n "$DYLD" ] && args+=(-dyld "$DYLD")
[ -n "$LSS" ] && args+=(-inject "$LSS:/usr/lib/libLaunchServicesSupport.dylib")

if [ -n "$PREBOOT_OS" ]; then
	args+=(-preboot-file "$PREBOOT_OS:cryptex1/current/os.dmg")
	[ -n "$PREBOOT_OS_HASH" ] && args+=(-preboot-file "$PREBOOT_OS_HASH:cryptex1/current/os.dmg.root_hash")
	[ -n "$PREBOOT_OS_TC" ] && args+=(-preboot-file "$PREBOOT_OS_TC:cryptex1/current/os.dmg.trustcache")
fi
if [ -n "$PREBOOT_APP" ]; then
	args+=(-preboot-file "$PREBOOT_APP:cryptex1/current/app.dmg")
	[ -n "$PREBOOT_APP_HASH" ] && args+=(-preboot-file "$PREBOOT_APP_HASH:cryptex1/current/app.dmg.root_hash")
	[ -n "$PREBOOT_APP_TC" ] && args+=(-preboot-file "$PREBOOT_APP_TC:cryptex1/current/app.dmg.trustcache")
fi
if [ "$QUIET_OOBE" = 1 ]; then
	qo="$ROOT/tools/quiet-oobe"
	args+=(-data-inject "$qo/quietoobe.sh:private/var/tmp/quietoobe.sh")
	args+=(-data-inject "$qo/com.hackintarm.quietoobe.plist:Library/LaunchDaemons/com.hackintarm.quietoobe.plist")
	args+=(-data-inject "$qo/metadata_never_index:.metadata_never_index")
	# Open the SIP gate that lets quietoobe bootout system services.  launchctl
	# names this exact switch when bootout fails with error 150.
	args+=(-data-inject "$qo/com.apple.security.xpc.plist:Library/Preferences/com.apple.security.xpc.plist")
	# Seed the system-domain override database before launchd reads it.  This
	# is the file launchd actually consults on macOS 27 (there is no
	# disabled.system.plist); it makes the disable state visible from the very
	# first boot instead of only after quietoobe runs.
	args+=(-data-inject "$qo/disabled.plist:private/var/db/com.apple.xpc.launchd/disabled.plist")
	# Finish Setup Assistant.  .AppleSetupDone alone is not enough on macOS 27:
	# loginwindow launches MiniBuddy from the per-user com.apple.SetupAssistant
	# preferences, so an incomplete DidSee*/InitialAccountOnMac state makes the
	# post-login OOBE resume on every login.  Ship a completed state and let
	# quietoobe re-assert it at boot.
	args+=(-data-inject "$qo/com.apple.SetupAssistant.plist:Users/nvme/Library/Preferences/com.apple.SetupAssistant.plist")
	args+=(-data-inject "$qo/.AppleSetupDone:private/var/db/.AppleSetupDone")
fi

echo "mkimage: OUT=$OUT DATA_SRC=${DATA_SRC:-<template>} QUIET_OOBE=$QUIET_OOBE"
exec "$ROOT/tools/mkcombined/mkcombined" "${args[@]}"
