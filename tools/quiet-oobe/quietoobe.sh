#!/bin/sh
# Quiet-OOBE: stop the crash/hang reporter and Spotlight indexing while the
# bring-up image runs Setup Assistant under TCG.
#
# Installed as a root LaunchDaemon on the Data volume by mkimage.sh
# (QUIET_OOBE=1).  Rebuild with QUIET_OOBE=0 to leave the image stock.
#
# Why: under TCG every OOBE pane blows macOS's ~2 s responsiveness deadline, so
# the OS fires spindump, which samples every thread and starves the very app
# that tripped it; and first-boot Spotlight/intelligence indexing is pure
# CPU + IO.  Both wedge the panes for tens of minutes.  Killing them costs
# nothing during setup.
export PATH=/usr/bin:/bin:/usr/sbin:/sbin

# NOTE: on macOS 27 `launchctl disable` only hides a service's endpoints; the
# job is still loaded and its RunAtLoad still fires.  `bootout` is what stops
# the running job, and for SIP-protected system services it is only permitted
# when /Library/Preferences/com.apple.security.xpc.plist has
# AllowUnloadingSystemServices=true (injected by mkimage.sh).  Keep the
# disable too: it persists in
# /private/var/db/com.apple.xpc.launchd/disabled.plist and hides endpoints.
#
# 1. Crash + hang reporting.  DumpPanic crash-loops on QEMU because there is no
# AppleNVMe "panic log namespace" service in the IORegistry; each crash pulls
# in ReportCrash/spindump.  mobileactivationd aborts in dealwith_activation
# ("Invalid UIK/UCRT") because there is no SEP-backed UIK.
for job in \
	com.apple.ReportCrash com.apple.ReportCrash.Root \
	com.apple.spindump com.apple.spindump_agent \
	com.apple.Stackshot com.apple.stackshot \
	com.apple.osanalytics.osanalyticshelper \
	com.apple.DumpPanic com.apple.mobileactivationd; do
	launchctl disable "system/$job" 2>/dev/null
	launchctl bootout  "system/$job" 2>/dev/null
done

# 2. Spotlight and on-device intelligence indexing.
for job in \
	com.apple.metadata.mds com.apple.metadata.mds.index \
	com.apple.metadata.mds.scan com.apple.metadata.mds.spindump \
	com.apple.metadata.mds.stores com.apple.mds.ctrlcnt \
	com.apple.spotlight.IndexAgent \
	com.apple.intelligenceplatformd com.apple.intelligenced; do
	launchctl disable "system/$job" 2>/dev/null
	launchctl bootout  "system/$job" 2>/dev/null
done
mdutil -a -i off 2>/dev/null

# 3. Persist "do not index" on the volume roots.
touch /.metadata_never_index 2>/dev/null
touch /System/Volumes/Data/.metadata_never_index 2>/dev/null
exit 0
