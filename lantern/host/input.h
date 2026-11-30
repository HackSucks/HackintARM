/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef LANTERN_HOST_INPUT_H
#define LANTERN_HOST_INPUT_H

#include <stdint.h>

/*
 * Forward the paravirtual window's input to a QEMU USB tablet/keyboard over
 * QMP.  The reims-vgpu window captures the host's pointer and keys and calls
 * the host's RvgWindowCallbacks; this turns those into QMP input-send-event
 * commands, which QEMU injects into the guest's HID devices.  macOS's Setup
 * Assistant only accepts a real IOHID pointer, not the paravirtual display's
 * drawn cursor, so this is what makes the OOBE clickable.
 */

/* qmp_path may be NULL, which disables injection. */
void lantern_input_init(const char *qmp_path);

/* Guest-pixel pointer position in a width x height mode, with buttons held. */
void lantern_input_pointer(uint16_t x, uint16_t y, uint16_t width,
			   uint16_t height, uint32_t buttons);

/* USB HID keyboard usage (page 0x07), pressed or released. */
void lantern_input_key(uint16_t usage, int down);

#endif /* LANTERN_HOST_INPUT_H */