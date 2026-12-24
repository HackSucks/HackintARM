/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * service/scale.h - host-testable geometry and BGRA scaling helpers for the
 * co-located GPU service.  Kept free of DRM/reims headers so the exact same
 * code can be exercised by the host tests in service/tests/.
 */
#ifndef SERVICE_SCALE_H
#define SERVICE_SCALE_H

#include <stddef.h>
#include <stdint.h>

/* Where a source rectangle lands in the destination, preserving aspect. */
struct scale_rect {
	unsigned x, y, w, h;
};

/* fit: preserve aspect ratio and centre (letterbox/pillarbox). */
void scale_fit_rect(unsigned sw, unsigned sh, unsigned dw, unsigned dh,
    struct scale_rect *out);

/*
 * Copy/scale a tightly packed or padded 32-bit BGRA/XRGB source into a KMS
 * destination.  With preserve_aspect != 0 the image is fitted and centred,
 * and the unused bars are filled with `bg` (0x00RRGGBB).  With
 * preserve_aspect == 0 it stretches to fill the destination.
 *
 * Returns 0 on success, -1 for an invalid/overflowing geometry.
 */
int scale_bgra(const uint8_t *src, unsigned sw, unsigned sh, size_t src_pitch,
    uint8_t *dst, unsigned dw, unsigned dh, size_t dst_pitch,
    int preserve_aspect, uint32_t bg);

/*
 * Physical display size to report for a mode.  When the panel reports its own
 * width/height in millimetres, preserve its diagonal and match the chosen
 * mode's aspect ratio so macOS derives the right pixel density/scale.  With
 * no panel size, assume square pixels at 96 dpi.
 */
void display_size_for_mode(unsigned pw, unsigned ph, unsigned mm_w,
    unsigned mm_h, double *w, double *h);

#endif
