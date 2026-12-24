// SPDX-License-Identifier: GPL-2.0-or-later
/* Host tests for service/scale.c: aspect fitting, nearest scaling, pitch and
 * physical display size. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "scale.h"

static int failures;
#define CHECK(c) do { \
	if (!(c)) { \
		printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
		failures++; \
	} \
} while (0)

static uint32_t px(const uint8_t *p)
{
	uint32_t v;

	memcpy(&v, p, 4);
	return v;
}

static void put(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, 4);
}

static void test_fit_rect(void)
{
	struct scale_rect r;

	scale_fit_rect(1920, 1080, 1280, 720, &r);
	CHECK(r.x == 0 && r.y == 0 && r.w == 1280 && r.h == 720);

	scale_fit_rect(1280, 720, 1024, 768, &r);	/* 4:3 scanout */
	CHECK(r.w == 1024 && r.h == 576 && r.x == 0 && r.y == 96);

	scale_fit_rect(800, 600, 1280, 720, &r);	/* pillarbox */
	CHECK(r.h == 720 && r.w == 960 && r.x == 160 && r.y == 0);

	scale_fit_rect(0, 720, 1280, 720, &r);
	CHECK(r.w == 0 && r.h == 0);
}

static void test_scale_same_and_stretch(void)
{
	uint8_t src[4 * 3 * 4];
	uint8_t dst[4 * 3 * 4];
	unsigned y, x;

	for (y = 0; y < 3; y++)
		for (x = 0; x < 4; x++)
			put(src + (y * 4 + x) * 4,
			    (uint32_t)(y * 16 + x));
	memset(dst, 0xaa, sizeof(dst));
	CHECK(scale_bgra(src, 4, 3, 16, dst, 4, 3, 16, 1, 0) == 0);
	CHECK(memcmp(src, dst, sizeof(src)) == 0);

	/* Stretch 2x1 to 4x2: each source pixel fills a 2x2 block. */
	{
		uint8_t s[2 * 4], d[4 * 2 * 4];
		put(s + 0, 0x11111111);
		put(s + 4, 0x22222222);
		memset(d, 0, sizeof(d));
		CHECK(scale_bgra(s, 2, 1, 8, d, 4, 2, 16, 0, 0) == 0);
		CHECK(px(d + 0) == 0x11111111 && px(d + 4) == 0x11111111);
		CHECK(px(d + 8) == 0x22222222 && px(d + 12) == 0x22222222);
		CHECK(px(d + 16) == 0x11111111 && px(d + 24) == 0x22222222);
	}
}

static void test_fit_bars_and_pitch(void)
{
	/* 2x2 source into 4x4 destination with fit: active 4x4? 2x2 aspect
	 * 1:1 into 4x4 is still full. Use 4x2 source into 4x4 => 4x2 active
	 * centred with black top/bottom bars. */
	uint8_t src[4 * 2 * 4];
	uint8_t dst[4 * 4 * 4];
	unsigned y, x;

	for (y = 0; y < 2; y++)
		for (x = 0; x < 4; x++)
			put(src + (y * 4 + x) * 4, 0x00ff0000u | (uint32_t)x);
	memset(dst, 0x55, sizeof(dst));
	CHECK(scale_bgra(src, 4, 2, 16, dst, 4, 4, 16, 1, 0) == 0);
	CHECK(px(dst + 0) == 0);		/* top bar */
	CHECK(px(dst + 4 * 4) == 0x00ff0000u);
	CHECK(px(dst + 4 * 4 + 12) == 0x00ff0003u);
	CHECK(px(dst + 3 * 4 * 4) == 0);	/* bottom bar */

	/* Padded source and destination rows. */
	{
		uint8_t s[2 * 12];
		uint8_t d[2 * 20];
		put(s + 0, 0xaa000001u);
		put(s + 4, 0xaa000002u);
		put(s + 12, 0xaa000003u);
		put(s + 16, 0xaa000004u);
		memset(d, 0, sizeof(d));
		CHECK(scale_bgra(s, 2, 2, 12, d, 2, 2, 20, 0, 0) == 0);
		CHECK(px(d + 0) == 0xaa000001u && px(d + 4) == 0xaa000002u);
		CHECK(px(d + 20) == 0xaa000003u && px(d + 24) == 0xaa000004u);
		CHECK(px(d + 8) == 0);		/* padding untouched */
	}
}

static void test_bad_geometry(void)
{
	uint8_t buf[64];

	CHECK(scale_bgra(0, 1, 1, 4, buf, 1, 1, 4, 1, 0) == -1);
	CHECK(scale_bgra(buf, 2, 2, 4, buf, 2, 2, 8, 1, 0) == -1);
	CHECK(scale_bgra(buf, 0, 2, 8, buf, 2, 2, 8, 1, 0) == -1);
	CHECK(scale_bgra(buf, 2, 2, 8, buf, 2, 2, 4, 1, 0) == -1);
	CHECK(scale_bgra(buf, 20000, 2, 20000 * 4, buf, 2, 2, 8, 1, 0) == -1);
}

static void test_display_size(void)
{
	double w, h;

	display_size_for_mode(1280, 720, 0, 0, &w, &h);
	CHECK(w > 338.0 && w < 339.0);	/* 1280 px at 96 dpi */
	CHECK(h > 190.0 && h < 191.0);

	/* Panel 300x200 mm, mode 16:9: preserve diagonal, match aspect. */
	display_size_for_mode(1920, 1080, 300, 200, &w, &h);
	CHECK(w / h > 1.777 && w / h < 1.778);
	CHECK(w > 0 && h > 0);
	CHECK(w < 360.0 && h < 205.0);
}

int main(void)
{
	test_fit_rect();
	test_scale_same_and_stretch();
	test_fit_bars_and_pitch();
	test_bad_geometry();
	test_display_size();
	if (failures) {
		printf("scale tests: %d failure(s)\n", failures);
		return 1;
	}
	printf("scale tests: OK\n");
	return 0;
}
