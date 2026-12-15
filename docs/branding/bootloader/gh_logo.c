// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * Draw the HackintARM mark, white on black, centred on a 32-bit framebuffer.
 * Grey pixels are identical in RGBX and BGRX, so the GOP pixel order does not
 * matter.  The mark is scaled by whole factors (1x, 2x, ...) to stay crisp.
 */

#include "gh.h"
#include "gh_logo_data.h"

void gh_logo_draw(const struct gh_video *v)
{
	volatile u32 *fb;
	u64 stride, scale, w, h, x0, y0, x, y;

	if (!v || !v->base || v->depth != 32 ||
	    v->width < GH_LOGO_W || v->height < GH_LOGO_H) {
		return;
	}
	fb = (volatile u32 *)v->base;
	stride = v->row_bytes / 4u;

	scale = v->height / (GH_LOGO_H * 4u);
	if (!scale) {
		scale = 1;
	}
	while (scale > 1 && GH_LOGO_W * scale > v->width) {
		scale--;
	}
	w = GH_LOGO_W * scale;
	h = GH_LOGO_H * scale;
	x0 = (v->width - w) / 2u;
	y0 = (v->height - h) / 2u;

	for (y = 0; y < v->height; y++) {
		for (x = 0; x < v->width; x++) {
			u32 a = 0;

			if (x >= x0 && x < x0 + w && y >= y0 && y < y0 + h) {
				a = gh_logo_alpha[(y - y0) / scale * GH_LOGO_W +
				    (x - x0) / scale];
			}
			fb[y * stride + x] = a * 0x010101u;
		}
	}
}
