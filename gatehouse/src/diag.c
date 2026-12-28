// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// gatehouse/src/diag.c - EL2 diagnostic overlay and guest UART capture.
//
// Gatehouse keeps running at EL2 while the service and XNU run at EL1.  This
// file uses that to give a board with no serial header a live window into both
// guests: the PL011 page is trapped in stage 2, its TX bytes are mirrored into
// a small line ring, and the last lines plus EL2/guest counters are drawn on
// the HDMI framebuffer.  No USB or firmware services are touched after the
// jump.
#include "gh.h"
#include "gh_picker_font.h"

#define DIAG_LINES 20
#define DIAG_COLS  110
#define DIAG_PREFIX 3

static u64 g_fb_base;
static u64 g_fb_row_bytes;
static u64 g_fb_width;
static u64 g_fb_height;

static char g_lines[DIAG_LINES][DIAG_COLS + 1];
static u8   g_line_len[DIAG_LINES];
static u8   g_line_src[DIAG_LINES];
static int  g_line_next;
static int  g_line_count;

static char g_cur[DIAG_COLS + 1];
static int  g_cur_len;
static int  g_cur_src;

static u64 g_traps;
static u64 g_irqs;
static u64 g_wfis;
static u64 g_uart_chars;
static u64 g_last_draw;
static int g_dirty;

static u64 diag_counter(void)
{
	u64 v;

	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static u64 diag_freq(void)
{
	u64 v;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v ? v : GH_TIMEBASE_HZ;
}

static int diag_cols(void)
{
	if (!g_fb_width)
		return 0;
	return (int)((g_fb_width - 16u) / GH_PICKER_FONT_W) - DIAG_PREFIX;
}

static void diag_put_pixel(int x, int y, u32 rgb)
{
	volatile u32 *fb;
	u64 stride;

	if (!g_fb_base || x < 0 || y < 0 ||
	    (u64)x >= g_fb_width || (u64)y >= g_fb_height)
		return;
	stride = g_fb_row_bytes / 4u;
	fb = (volatile u32 *)g_fb_base;
	fb[(u64)y * stride + (u64)x] = rgb;
}

static void diag_fill_rect(int x, int y, int w, int h, u32 rgb)
{
	int yy, xx;

	for (yy = y; yy < y + h; yy++)
		for (xx = x; xx < x + w; xx++)
			diag_put_pixel(xx, yy, rgb);
}

static void diag_draw_ch(int x, int y, char c, u32 rgb)
{
	const unsigned char *g;
	int row, col;

	if (c < GH_PICKER_FONT_FIRST || c > GH_PICKER_FONT_LAST)
		c = '?';
	g = &gh_picker_font[((unsigned char)c - GH_PICKER_FONT_FIRST) *
	    GH_PICKER_FONT_H];
	for (row = 0; row < GH_PICKER_FONT_H; row++) {
		unsigned char bits = g[row];

		for (col = 0; col < GH_PICKER_FONT_W; col++)
			if (bits & (0x80u >> col))
				diag_put_pixel(x + col, y + row, rgb);
	}
}

static void diag_draw_str(int x, int y, const char *s, int len, u32 rgb)
{
	int i;

	for (i = 0; i < len; i++)
		diag_draw_ch(x + i * GH_PICKER_FONT_W, y, s[i], rgb);
}

static int diag_append(char *dst, int p, int cap, const char *s)
{
	while (s && *s && p < cap - 1)
		dst[p++] = *s++;
	return p;
}

static int diag_append_dec(char *dst, int p, int cap, u64 v)
{
	char tmp[24];
	int n = 0;

	if (v == 0) {
		if (p < cap - 1)
			dst[p++] = '0';
		return p;
	}
	while (v && n < (int)sizeof(tmp)) {
		tmp[n++] = (char)('0' + (v % 10));
		v /= 10;
	}
	while (n > 0 && p < cap - 1)
		dst[p++] = tmp[--n];
	return p;
}

static void diag_push_line(void)
{
	int i;

	if (g_cur_len <= 0) {
		g_cur_src = -1;
		return;
	}
	g_cur[g_cur_len] = 0;
	for (i = 0; i <= g_cur_len; i++)
		g_lines[g_line_next][i] = g_cur[i];
	g_line_len[g_line_next] = (u8)g_cur_len;
	g_line_src[g_line_next] = (u8)(g_cur_src < 0 ? 0 : g_cur_src);
	g_line_next = (g_line_next + 1) % DIAG_LINES;
	if (g_line_count < DIAG_LINES)
		g_line_count++;
	g_cur_len = 0;
	g_cur_src = -1;
}

static void diag_draw_log_line(int y, int src, const char *s, int len)
{
	const char *pfx = "E: ";
	int x = 16;

	if (src == 1)
		pfx = "X: ";
	else if (src == 2)
		pfx = "S: ";
	diag_draw_str(x, y, pfx, DIAG_PREFIX, 0xffffff);
	x += DIAG_PREFIX * GH_PICKER_FONT_W;
	diag_draw_str(x, y, s, len, 0xcccccc);
}

static volatile int g_frozen;

void gh_diag_redraw(void)
{
	if (g_frozen)
		return;
	char status[128];
	int p = 0, row, y, i, nshow, skip;
	int max_cols = diag_cols();

	if (!g_fb_base || g_fb_width < 640 || g_fb_height < 400)
		return;
	g_last_draw = diag_counter();
	g_dirty = 0;

	/* A compact black panel over the upper-left corner. */
	diag_fill_rect(8, 8, (int)(g_fb_width < 960 ? g_fb_width - 16 : 944),
	    360, 0x000000);

	p = diag_append(status, p, sizeof(status), "XNU ");
	p = diag_append_dec(status, p, sizeof(status),
	    gh_xnu_booted ? 1u : 0u);
	p = diag_append(status, p, sizeof(status), " SVC ");
	p = diag_append_dec(status, p, sizeof(status),
	    gh_svc_ready ? 1u : 0u);
	p = diag_append(status, p, sizeof(status), " g ");
	status[p++] = gh_sched_guest() == GH_VC_SVC ? 'S' : 'X';
	p = diag_append(status, p, sizeof(status), " c ");
	p = diag_append_dec(status, p, sizeof(status), gh_core_index());
	p = diag_append(status, p, sizeof(status), " traps ");
	p = diag_append_dec(status, p, sizeof(status), g_traps);
	p = diag_append(status, p, sizeof(status), " irq ");
	p = diag_append_dec(status, p, sizeof(status), g_irqs);
	p = diag_append(status, p, sizeof(status), " wfi ");
	p = diag_append_dec(status, p, sizeof(status), g_wfis);
	p = diag_append(status, p, sizeof(status), " uart ");
	p = diag_append_dec(status, p, sizeof(status), g_uart_chars);
	if (p > max_cols)
		p = max_cols;
	diag_draw_str(16, 16, status, p, 0xffffff);

	nshow = g_line_count;
	if (g_cur_len > 0 && nshow >= DIAG_LINES)
		nshow = DIAG_LINES - 1;
	skip = g_line_count - nshow;
	row = 0;
	for (i = skip; i < g_line_count && row < DIAG_LINES; i++) {
		int idx = (g_line_next - g_line_count + i) % DIAG_LINES;
		int len;

		if (idx < 0)
			idx += DIAG_LINES;
		len = g_line_len[idx];
		if (len > max_cols)
			len = max_cols;
		y = 40 + row * GH_PICKER_FONT_H;
		diag_draw_log_line(y, g_line_src[idx], g_lines[idx], len);
		row++;
	}
	if (g_cur_len > 0 && row < DIAG_LINES) {
		int len = g_cur_len;

		if (len > max_cols)
			len = max_cols;
		y = 40 + row * GH_PICKER_FONT_H;
		diag_draw_log_line(y, g_cur_src, g_cur, len);
	}
}

static void diag_maybe_redraw(void)
{
	u64 now, freq;

	if (!g_fb_base)
		return;
	freq = diag_freq();
	now = diag_counter();
	if (now - g_last_draw < freq / 5u)
		return;
	if (!g_dirty && !g_traps && !g_irqs && !g_wfis)
		return;
	gh_diag_redraw();
}

void gh_diag_set_video(u64 base, u64 row_bytes, u64 width, u64 height)
{
	g_fb_base = base;
	g_fb_row_bytes = row_bytes;
	g_fb_width = width;
	g_fb_height = height;
	g_last_draw = 0;
}

/* Set after a panic report: keep it on screen instead of scrolling it off.
 * Serial output is unaffected. */
void gh_diag_freeze(void)
{
	g_frozen = 1;
}

void gh_diag_uart_char(int src, char c)
{
	unsigned char uc = (unsigned char)c;

	if (g_frozen || c == '\r')
		return;
	if (c == '\n') {
		diag_push_line();
		g_dirty = 1;
		if (src == 0 && g_fb_base) {
			gh_diag_redraw();
			gh_flush_range(g_fb_base, g_fb_row_bytes * 384);
		}
		return;
	}
	if (c == '\b') {
		if (g_cur_len > 0)
			g_cur_len--;
		g_dirty = 1;
		return;
	}
	if (uc < 0x20 || uc > 0x7e) {
		if (c == '\t')
			c = ' ';
		else
			c = '.';
	}
	if (g_cur_len == 0)
		g_cur_src = src;
	if (g_cur_len >= DIAG_COLS)
		diag_push_line();
	if (g_cur_len == 0)
		g_cur_src = src;
	g_cur[g_cur_len++] = c;
	g_uart_chars++;
	g_dirty = 1;
}

u64 gh_diag_uart_count(void)
{
	return g_uart_chars;
}

/* A square at the bottom left that does not depend on later traps. */
void gh_diag_marker(u32 colour)
{
	int y;

	if (!g_fb_base || g_fb_height < 400)
		return;
	y = (int)g_fb_height - 56;
	diag_fill_rect(8, y, 48, 48, colour);
	gh_flush_range(g_fb_base + (u64)y * g_fb_row_bytes,
	    g_fb_row_bytes * 48u);
}

void gh_diag_trap(void)
{
	g_traps++;
	diag_maybe_redraw();
}

void gh_diag_irq(void)
{
	g_irqs++;
	diag_maybe_redraw();
}

void gh_diag_wfi(void)
{
	g_wfis++;
	diag_maybe_redraw();
}

int gh_diag_owns_uart(u64 ipa)
{
	u64 ub = GH_UART0_BASE & ~0xfffull;

	return ipa >= ub && ipa < ub + 0x1000ull;
}

int gh_diag_uart_read(u64 ipa, u32 size, u64 *val)
{
	volatile u8 *p = (volatile u8 *)ipa;

	if (!val || !gh_diag_owns_uart(ipa))
		return 0;
	switch (size) {
	case 1: *val = *p; break;
	case 2: *val = *(volatile u16 *)ipa; break;
	case 4: *val = *(volatile u32 *)ipa; break;
	case 8: *val = *(volatile u64 *)ipa; break;
	default: return 0;
	}
	return 1;
}

void gh_diag_uart_write(u64 ipa, u32 size, u64 val)
{
	u64 off = ipa - GH_UART0_BASE;

	switch (size) {
	case 1: *(volatile u8 *)ipa = (u8)val; break;
	case 2: *(volatile u16 *)ipa = (u16)val; break;
	case 4: *(volatile u32 *)ipa = (u32)val; break;
	case 8: *(volatile u64 *)ipa = val; break;
	default: break;
	}
	if (off == 0) {
		int src = gh_sched_guest() == GH_VC_SVC ? 2 : 1;

		gh_diag_uart_char(src, (char)(val & 0xffu));
		diag_maybe_redraw();
	}
}
