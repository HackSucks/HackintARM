// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * lantern/include/lantern_version.h - Lantern's build-number versioning.
 *
 * The same convention as Gatehouse and Trestle (gatehouse/include/version.h):
 * a six-digit DDMMYY build number with an optional "a"/"b" stage suffix, the
 * date taken from __DATE__ at compile time.  Lantern's wire protocol is
 * versioned separately by LANTERN_ABI_VERSION in transport.h; this is the
 * layer's own release identity, printed by the guest banner and lantern-host.
 *
 * Header-only (static inline) so the bootloader banner can format it without
 * linking the host library.
 */
#ifndef LANTERN_VERSION_H
#define LANTERN_VERSION_H

/* "", "a" (alpha) or "b" (beta).  Empty means a release build. */
#define LANTERN_VERSION_STAGE "a"

#define LANTERN_STR_(x) #x
#define LANTERN_STR(x)  LANTERN_STR_(x)

#if defined(__clang__)
#define LANTERN_COMPILER "clang " LANTERN_STR(__clang_major__) "." \
    LANTERN_STR(__clang_minor__) "." LANTERN_STR(__clang_patchlevel__)
#elif defined(__GNUC__)
#define LANTERN_COMPILER "gcc " LANTERN_STR(__GNUC__) "." \
    LANTERN_STR(__GNUC_MINOR__) "." LANTERN_STR(__GNUC_PATCHLEVEL__)
#else
#define LANTERN_COMPILER "unknown"
#endif

#define LANTERN_BUILD_DATE __DATE__
#define LANTERN_BUILD_TIME __TIME__

/* The host window (and display) title. */
#define LANTERN_WINDOW_TITLE "Lantern powered by reims-vgpu"

/* Format this build's number into buf (>= 8 bytes); mirrors
 * gh_version_string() and trestle_version_string(). */
static inline const char *lantern_version_string(char *buf)
{
	static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
	const char *d = __DATE__;
	const char *p = months;
	int mon = 1, day, year, i = 0;

	for (; p < months + 36; p += 3) {
		if (p[0] == d[0] && p[1] == d[1] && p[2] == d[2]) {
			mon = (int)((p - months) / 3) + 1;
			break;
		}
	}
	day = (d[4] == ' ' ? 0 : d[4] - '0') * 10 + (d[5] - '0');
	year = (d[7] - '0') * 1000 + (d[8] - '0') * 100 +
	    (d[9] - '0') * 10 + (d[10] - '0');

	buf[i++] = (char)('0' + day / 10);
	buf[i++] = (char)('0' + day % 10);
	buf[i++] = (char)('0' + mon / 10);
	buf[i++] = (char)('0' + mon % 10);
	buf[i++] = (char)('0' + (year / 10) % 10);
	buf[i++] = (char)('0' + year % 10);
	for (p = LANTERN_VERSION_STAGE; *p; p++) {
		buf[i++] = *p;
	}
	buf[i] = 0;
	return buf;
}

#endif /* LANTERN_VERSION_H */