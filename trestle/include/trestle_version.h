// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * trestle/include/trestle_version.h - Trestle's build-number versioning.
 *
 * The same convention as Gatehouse (gatehouse/include/version.h): a six-digit
 * build number, two each for the day, month and year, optionally suffixed with
 * "a" (alpha), "b" (beta) or nothing (release).  The date half comes from
 * __DATE__ at compile time and the stage is set by hand, here.
 *
 * Kept in its own tiny header, and header-only (static inline), so the
 * bootloader banner can format the version without pulling in the device-model
 * API or linking the library.
 */
#ifndef TRESTLE_VERSION_H
#define TRESTLE_VERSION_H

/* "", "a" (alpha) or "b" (beta).  Empty means a release build. */
#define TRESTLE_VERSION_STAGE "a"

#define TRESTLE_STR_(x) #x
#define TRESTLE_STR(x)  TRESTLE_STR_(x)

#if defined(__clang__)
#define TRESTLE_COMPILER "clang " TRESTLE_STR(__clang_major__) "." \
    TRESTLE_STR(__clang_minor__) "." TRESTLE_STR(__clang_patchlevel__)
#elif defined(__GNUC__)
#define TRESTLE_COMPILER "gcc " TRESTLE_STR(__GNUC__) "." \
    TRESTLE_STR(__GNUC_MINOR__) "." TRESTLE_STR(__GNUC_PATCHLEVEL__)
#else
#define TRESTLE_COMPILER "unknown"
#endif

#define TRESTLE_BUILD_DATE __DATE__
#define TRESTLE_BUILD_TIME __TIME__

/*
 * Format this build's number into buf, which must hold at least 8 bytes
 * ("DDMMYY" + optional stage + NUL).  Returns buf.  Mirrors
 * gh_version_string() so every component logs the same way.
 */
static inline const char *trestle_version_string(char *buf)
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
	for (p = TRESTLE_VERSION_STAGE; *p; p++) {
		buf[i++] = *p;
	}
	buf[i] = 0;
	return buf;
}

#endif /* TRESTLE_VERSION_H */