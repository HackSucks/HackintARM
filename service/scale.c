// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * service/scale.c - geometry and pixel scaling for the service's KMS scanout.
 *
 * The guest normally uses the same mode the scanout runs at, so the fast path
 * is a row copy.  A guest mode change or a firmware framebuffer with a
 * different geometry must not freeze the display or leave stale pixels around
 * the edges: the fallback fits the image into the scanout (preserving aspect
 * unless stretch was requested), clears the bars, and maps each output pixel
 * back to its source pixel with fixed-point math.
 */
#include "scale.h"

#include <string.h>

static uint64_t mul_div_round(uint64_t a, uint64_t b, uint64_t c)
{
	if (!c)
		return 0;
	return (a * b + c / 2) / c;
}

void scale_fit_rect(unsigned sw, unsigned sh, unsigned dw, unsigned dh,
    struct scale_rect *out)
{
	uint64_t lhs, rhs;
	unsigned w, h;

	if (!out)
		return;
	out->x = out->y = 0;
	out->w = out->h = 0;
	if (!sw || !sh || !dw || !dh)
		return;
	lhs = (uint64_t)sw * dh;
	rhs = (uint64_t)dw * sh;
	if (lhs > rhs) {
		/* Source is wider: fit width. */
		w = dw;
		h = (unsigned)mul_div_round(sh, dw, sw);
	} else {
		/* Source is taller (or same aspect): fit height. */
		h = dh;
		w = (unsigned)mul_div_round(sw, dh, sh);
	}
	if (!w)
		w = 1;
	if (!h)
		h = 1;
	if (w > dw)
		w = dw;
	if (h > dh)
		h = dh;
	out->w = w;
	out->h = h;
	out->x = (dw - w) / 2;
	out->y = (dh - h) / 2;
}

static int copy_rows(const uint8_t *src, size_t src_pitch, uint8_t *dst,
    size_t dst_pitch, unsigned w, unsigned h)
{
	unsigned y;
	size_t row = (size_t)w * 4;

	for (y = 0; y < h; y++)
		memcpy(dst + (size_t)y * dst_pitch,
		    src + (size_t)y * src_pitch, row);
	return 0;
}

static void clear_bars(uint8_t *dst, unsigned dw, unsigned dh, size_t dst_pitch,
    const struct scale_rect *r, uint32_t bg)
{
	unsigned y;
	uint32_t px = bg;

	/* Top and bottom bars. */
	for (y = 0; y < r->y; y++) {
		uint8_t *d = dst + (size_t)y * dst_pitch;
		unsigned x;

		for (x = 0; x < dw; x++)
			memcpy(d + (size_t)x * 4, &px, 4);
	}
	for (y = r->y + r->h; y < dh; y++) {
		uint8_t *d = dst + (size_t)y * dst_pitch;
		unsigned x;

		for (x = 0; x < dw; x++)
			memcpy(d + (size_t)x * 4, &px, 4);
	}
	/* Left and right bars beside the active rectangle. */
	for (y = r->y; y < r->y + r->h; y++) {
		uint8_t *d = dst + (size_t)y * dst_pitch;
		unsigned x;

		for (x = 0; x < r->x; x++)
			memcpy(d + (size_t)x * 4, &px, 4);
		for (x = r->x + r->w; x < dw; x++)
			memcpy(d + (size_t)x * 4, &px, 4);
	}
}

int scale_bgra(const uint8_t *src, unsigned sw, unsigned sh, size_t src_pitch,
    uint8_t *dst, unsigned dw, unsigned dh, size_t dst_pitch,
    int preserve_aspect, uint32_t bg)
{
	struct scale_rect r;
	uint64_t xstep, ystep;
	unsigned dy;

	if (!src || !dst || !sw || !sh || !dw || !dh)
		return -1;
	if (src_pitch < (size_t)sw * 4 || dst_pitch < (size_t)dw * 4)
		return -1;
	if (sw > 16384 || sh > 16384 || dw > 16384 || dh > 16384)
		return -1;

	if (preserve_aspect) {
		scale_fit_rect(sw, sh, dw, dh, &r);
	} else {
		r.x = 0;
		r.y = 0;
		r.w = dw;
		r.h = dh;
	}
	if (!r.w || !r.h)
		return -1;

	if (r.w == sw && r.h == sh && r.x == 0 && r.y == 0)
		return copy_rows(src, src_pitch, dst, dst_pitch, sw, sh);

	if (preserve_aspect)
		clear_bars(dst, dw, dh, dst_pitch, &r, bg);

	/*
	 * 32.32 fixed point: xstep/ystep are source pixels per output pixel.
	 * Centre each sample in its source cell so nearest-neighbour picks the
	 * middle of the covered area instead of drifting to the top-left.
	 */
	xstep = ((uint64_t)sw << 32) / r.w;
	ystep = ((uint64_t)sh << 32) / r.h;
	if (!xstep)
		xstep = 1;
	if (!ystep)
		ystep = 1;

	for (dy = 0; dy < r.h; dy++) {
		uint64_t ypos = ((uint64_t)dy << 32) * sh / r.h +
		    ystep / 2;
		unsigned sy = (unsigned)(ypos >> 32);
		const uint8_t *srow;
		uint8_t *drow;
		uint64_t xpos;
		unsigned dx;

		if (sy >= sh)
			sy = sh - 1;
		srow = src + (size_t)sy * src_pitch;
		drow = dst + (size_t)(r.y + dy) * dst_pitch;
		xpos = xstep / 2;
		for (dx = 0; dx < r.w; dx++) {
			unsigned sx = (unsigned)(xpos >> 32);

			if (sx >= sw)
				sx = sw - 1;
			memcpy(drow + (size_t)(r.x + dx) * 4,
			    srow + (size_t)sx * 4, 4);
			xpos += xstep;
		}
	}
	return 0;
}

static double dsqrt(double x)
{
	double g;
	int i;

	if (x <= 0.0)
		return 0.0;
	g = x;
	for (i = 0; i < 24; i++)
		g = 0.5 * (g + x / g);
	return g;
}

void display_size_for_mode(unsigned pw, unsigned ph, unsigned mm_w,
    unsigned mm_h, double *w, double *h)
{
	double diag_px, diag_mm, scale;

	if (!w || !h)
		return;
	if (!pw)
		pw = 1280;
	if (!ph)
		ph = 720;
	if (mm_w && mm_h) {
		/* Preserve the panel's physical diagonal, but make the
		 * reported width/height match the mode's aspect. */
		diag_px = dsqrt((double)pw * pw + (double)ph * ph);
		diag_mm = dsqrt((double)mm_w * mm_w + (double)mm_h * mm_h);
		scale = diag_mm / diag_px;
		*w = pw * scale;
		*h = ph * scale;
	} else {
		*w = pw * 25.4 / 96.0;
		*h = ph * 25.4 / 96.0;
	}
}
