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

# 4. Finish Setup Assistant once, after the OOBE has actually finished.
# macOS 27 drives the post-login OOBE ("MiniBuddy") from
# com.apple.SetupAssistant: a false DidSee* pane or InitialAccountOnMac=false
# makes the flow resume at every login.  .AppleSetupDone is written by the
# Setup Assistant itself, so do nothing until it exists -- a fresh install must
# be allowed to run the panes.  Once it does, mark the panes seen and record the
# marker, so this is a one-time action rather than a permanent pre-seed.
if [ -f /private/var/db/.AppleSetupDone ] &&
   [ ! -f /private/var/db/.hackintarm-oobe-done ]; then
	for home in /Users/*; do
		[ -d "$home/Library/Preferences" ] || continue
		sa="$home/Library/Preferences/com.apple.SetupAssistant"
		owner=$(stat -f %u "$home" 2>/dev/null) || continue
		group=$(stat -f %g "$home" 2>/dev/null) || group=20
		for key in \
			DidSeeAccessibility DidSeeActivationLock DidSeeAppStore \
			DidSeeAppearanceSetup DidSeeApplePaySetup DidSeeCloudSetup \
			DidSeeLockdownMode DidSeePrivacy DidSeeScreenTime DidSeeSiriSetup \
			DidSeeSyncSetup DidSeeSyncSetup2 DidSeeTermsOfAddress DidSeeTouchIDSetup \
			DidSeeiCloudLoginForStorageServices DidSeeAutoUpdatePrompt; do
			defaults write "$sa" "$key" -bool true 2>/dev/null
		done
		defaults write "$sa" InitialAccountOnMac -bool true 2>/dev/null
		defaults write "$sa" MiniBuddyLaunchReason -int 0 2>/dev/null
		defaults write "$sa" MiniBuddyShouldLaunchToResumeSetup -bool false 2>/dev/null
		defaults write "$sa" SkipExpressSettingsUpdating -bool true 2>/dev/null
		defaults write "$sa" SkipFirstLoginOptimization -bool true 2>/dev/null
		chown "$owner:$group" "$sa.plist" 2>/dev/null
	done
	touch /private/var/db/.hackintarm-oobe-done
fi

# 5. One-time icon-store and Dock reset.  A carried-over Data volume can hold
# an ISStore index whose units reference the old System inode space, or a
# zero-length unit that makes ISStoreUnit mmap fault ("Failed to mmap file.
# The file has zero length."), which leaves the Dock drawing generic icons or
# '?'.  Clear the caches and the Dock layout once; IconServices and the Dock
# rebuild them from the app bundles on the next login.
if [ ! -f /var/db/.hackintarm-icon-store-reset ]; then
	rm -rf /Library/Caches/com.apple.iconservices.store
	rm -rf /private/var/folders/*/*/C/com.apple.iconservices
	rm -f /private/var/folders/*/*/C/com.apple.dock.iconcache
	rm -f /Users/*/Library/Preferences/com.apple.dock.plist
	touch /var/db/.hackintarm-icon-store-reset
fi
exit 0
