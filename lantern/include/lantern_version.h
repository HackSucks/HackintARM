// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * lantern/include/lantern_version.h - the Lantern GPU layer's version.
 *
 * Lantern's wire protocol is versioned separately by LANTERN_ABI_VERSION in
 * transport.h; this is the layer's own release string, printed by the guest
 * banner and by lantern-host.
 */
#ifndef LANTERN_VERSION_H
#define LANTERN_VERSION_H

#define LANTERN_VERSION "0.1"

/* The host window (and display) title. */
#define LANTERN_WINDOW_TITLE "Lantern powered by reims-vgpu"

#endif /* LANTERN_VERSION_H */