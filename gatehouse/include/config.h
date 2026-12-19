// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/include/config.h - the optional `/gatehouse/config.txt` settings.
 *
 * Gatehouse reads one small `key=value` file from the ESP, next to the kernel
 * (`\gatehouse\config.txt`).  It lets a boot be adjusted without rebuilding
 * the loader: the extra kernel boot arguments, whether the boot log is shown,
 * whether the Apple logo/progress bar is requested, and the serial/debug
 * flags.  Missing file, missing keys and blank values all fall back to the
 * shipped defaults, so a machine with no config.txt boots exactly as it did
 * before this file existed.
 *
 * The parser is deliberately tiny (no libc, fixed-size fields): it is the
 * bootloader's only text configuration surface, not a general-purpose one.
 */
#ifndef GATEHOUSE_CONFIG_H
#define GATEHOUSE_CONFIG_H

#include "gh.h"

#define GH_CONFIG_BOOTARGS_MAX 256
#define GH_CONFIG_DEFAULT_DEBUG 0x14eu

struct gh_config {
	/* Extra kernel boot arguments, appended verbatim. */
	char bootargs[GH_CONFIG_BOOTARGS_MAX];

	/* 1 = show the kernel's early and regular boot log (the `-v` /
	 * OpenCore-equivalent): adds `-v kextlog=0xfff` and keeps the early
	 * `debug=` printing. 0 = quiet. */
	int boot_log;

	/* 1 = ask for the Apple logo and progress bar, i.e. do not pass
	 * `-noprogress`. 0 = the bring-up default: no boot graphics. */
	int boot_logo;

	/* XNU `serial=` console mode: bit 0 output, bit 1 input, bit 3 base tty.
	 * 3 is output+input, which is what makes `hw.serialdebugmode` appear. */
	int serial;

	/* `debug=` flags.  `debug_set` says whether the user chose them; when
	 * it is 0 the loader uses GH_CONFIG_DEFAULT_DEBUG (or drops them
	 * entirely if boot_log is off). */
	int debug_set;
	u32 debug;

	/* Number of CPUs the platform publishes.  `cpus_set` says whether the
	 * user chose them; when it is 0 the loader uses the machine
	 * description's own count.  The tree's /cpus, the GIC redistributor
	 * region and cpus= in the command line all follow from it, and it has
	 * to match QEMU's -smp. */
	int cpus_set;
	u32 cpus;

	/* 1 = boot the co-located service beside XNU (docs/two-guest.md).
	 * With overcommit=0 the service needs one physical core above XNU's
	 * own, so QEMU must be launched with an extra vCPU; the default boot
	 * harness uses overcommit=1 instead. */
	int service;

	/* 1 = the service is not a core: Gatehouse time-shares it with XNU on
	 * core 0 (the vCPU scheduler).  QEMU then needs no extra vCPU, and the
	 * service's device tree names cpu@0. */
	int overcommit;

	/*
	 * Shadow page tables.  Automatic on 4K-only processors (TGran16 == 0),
	 * skipped entirely on hardware that walks 16K stage-1 tables itself.
	 * `force` exists only for testing the shadow path on QEMU's 16K-capable
	 * CPU; `off` disables it even on 4K-only hardware.
	 */
	int shadow;		/* GH_SHADOW_* */

	/*
	 * Boot picker.  Enabled by default; `picker=off` keeps the old
	 * direct-to-macOS behaviour.  `picker-timeout` is the auto-boot
	 * countdown in seconds (0 waits for a choice).
	 */
	int picker;
	u32 picker_timeout;

	/* 1 = draw the auto-detected macOS version icon instead of the generic
	 * hard-drive/removable icon for macOS entries. */
	int picker_icon_version;

	/* 1 = play `startup.wav` or `startup.mp3` from the ESP before booting
	 * macOS (or chainloading, if the user has enabled it). */
	int boot_chime;

	/* Audio backend selection: auto prefers the machine's I2S/TDM
	 * controller when configured, otherwise PCI HDA; the others force
	 * one backend. */
	int audio;		/* GH_AUDIO_* */
	u32 chime_max;		/* seconds; 0 = no limit */
};

#define GH_SHADOW_AUTO	0
#define GH_SHADOW_FORCE	1
#define GH_SHADOW_OFF	2

#define GH_AUDIO_AUTO	0
#define GH_AUDIO_HDA	1
#define GH_AUDIO_I2S	2
#define GH_AUDIO_TDM	3
#define GH_AUDIO_NONE	4

void gh_config_defaults(struct gh_config *c);

/*
 * Parse the file contents.  Lines are `key=value`; surrounding whitespace is
 * trimmed; `#` at the start of a line and unknown keys are ignored.  Returns
 * the number of settings applied, or -1 on a NULL argument.  `buf` need not
 * be NUL-terminated.
 */
int gh_config_parse(struct gh_config *c, const char *buf, u64 len);

/* Print the resolved settings, one compact line each, over the UART. */
void gh_config_describe(const struct gh_config *c);

#endif /* GATEHOUSE_CONFIG_H */