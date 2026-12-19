// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/include/picker.h - Gatehouse's graphical boot picker.
 *
 * The picker is shown before XNU is loaded.  It discovers the macOS
 * installations and EFI executables UEFI exposes through SimpleFileSystem,
 * presents an OpenCanopy/macOS-style chooser, edits boot arguments on the fly
 * and chainloads EFI files through LoadImage/StartImage.  It never calls
 * ExitBootServices, so returning from a chainloaded image comes back here.
 */
#ifndef GATEHOUSE_PICKER_H
#define GATEHOUSE_PICKER_H

#include "efi.h"
#include "config.h"

#define GH_PICKER_MAX_ENTRIES   12
#define GH_PICKER_MAX_BOOTARGS  256
#define GH_PICKER_SETTINGS_FILE L"\\gatehouse\\picker.txt"

enum gh_picker_entry_kind {
	GH_PICKER_MACOS = 1,
	GH_PICKER_EFI = 2,
};

enum gh_picker_action {
	GH_PICKER_BOOT_MACOS = 1,
	GH_PICKER_CHAINLOAD = 2,
	GH_PICKER_SHUTDOWN = 3,
	GH_PICKER_RESTART = 4,
};

struct gh_picker_entry {
	int kind;
	int removable;
	int has_version;
	EFI_HANDLE volume;
	CHAR16 path[192];
	char label[64];
	char detail[64];
	char version[32];
};

struct gh_picker_result {
	int action;
	int index;
	EFI_HANDLE volume;
	CHAR16 path[192];
	char bootargs[GH_PICKER_MAX_BOOTARGS];
	int bootargs_set;
};

/* Read \gatehouse\picker.txt (saved settings) over cfg, if present. */
void gh_picker_load_settings(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    struct gh_config *cfg);

/* Show the picker.  Returns 0 when `out` contains a selection (macOS boot,
 * chainload, or reset handled here and looped back for chainload only). */
int gh_picker_show(EFI_SYSTEM_TABLE *st, EFI_BOOT_SERVICES *bs,
    EFI_HANDLE image_handle, EFI_HANDLE boot_volume,
    const struct gh_video *video, struct gh_config *cfg,
    EFI_FILE_PROTOCOL *settings_root, struct gh_picker_result *out);

/* Load and run an EFI executable from a SimpleFileSystem volume. */
int gh_picker_chainload(EFI_SYSTEM_TABLE *st, EFI_BOOT_SERVICES *bs,
    EFI_HANDLE image_handle, EFI_HANDLE volume, const CHAR16 *path);

/* Reset or power off via UEFI Runtime Services. */
void gh_picker_reset(EFI_SYSTEM_TABLE *st, int shutdown);

/* Open a SimpleFileSystem volume by handle; returns its root or NULL. */
EFI_FILE_PROTOCOL *gh_picker_open_volume(EFI_BOOT_SERVICES *bs,
    EFI_HANDLE handle);

#endif /* GATEHOUSE_PICKER_H */
