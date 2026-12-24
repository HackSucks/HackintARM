/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
/*
 * lantern/host/input.c - inject the paravirtual window's input into QEMU.
 *
 * The reims-vgpu window captures the host's pointer and keys and calls the
 * host's RvgWindowCallbacks (pointer, key) from its UI thread.  QEMU holds a
 * USB tablet and keyboard for the guest; this forwards the events to them
 * with QMP's input-send-event over a QMP unix socket in the same process's
 * run.  Everything is non-blocking: a callback may not block the window.
 */
#include "input.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define QMP_PATH_MAX 108

static char qmp_path[QMP_PATH_MAX];
static int qmp_fd = -1;
static int qmp_ready;
static uint32_t last_buttons;

static void qmp_drain(void)
{
	char buf[512];

	if (qmp_fd < 0) {
		return;
	}
	for (;;) {
		ssize_t n = recv(qmp_fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);

		if (n <= 0) {
			break;
		}
		buf[n] = 0;
		/* A rejected command is otherwise invisible: the reply used to be
		 * discarded, so a malformed event silently did nothing. */
		if (strstr(buf, "\"error\"")) {
			fprintf(stderr, "lantern-host: QMP rejected input: %s\n",
				buf);
		}
	}
}

static int qmp_send(const char *json)
{
	size_t len = strlen(json);
	size_t off = 0;

	if (qmp_fd < 0) {
		return -1;
	}
	while (off < len) {
		ssize_t n = send(qmp_fd, json + off, len - off,
				 MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				/* Window can't block; drop this event. */
				return -1;
			}
			close(qmp_fd);
			qmp_fd = -1;
			qmp_ready = 0;
			return -1;
		}
		if (n == 0) {
			return -1;
		}
		off += (size_t)n;
	}
	qmp_drain();
	return 0;
}

static int qmp_open(void)
{
	struct sockaddr_un addr;
	int fd;

	if (qmp_fd >= 0 && qmp_ready) {
		return 0;
	}
	if (qmp_fd < 0) {
		if (!qmp_path[0]) {
			return -1;
		}
		fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0) {
			return -1;
		}
		{
			size_t n = strlen(qmp_path);

			if (n == 0 || n >= sizeof(addr.sun_path)) {
				close(fd);
				return -1;
			}
			memset(&addr, 0, sizeof(addr));
			addr.sun_family = AF_UNIX;
			memcpy(addr.sun_path, qmp_path, n + 1);
		}
		if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
			close(fd);
			return -1;
		}
		if (fcntl(fd, F_GETFL, 0) < 0 ||
		    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK) < 0) {
			close(fd);
			return -1;
		}
		qmp_fd = fd;
		qmp_ready = 0;
	}
	if (!qmp_ready) {
		/* QMP requires qmp_capabilities before any command.  Do not mark the
		 * connection ready unless that command actually went out; a partial
		 * or dropped handshake would reject every later input event. */
		if (qmp_send("{\"execute\":\"qmp_capabilities\"}\n") != 0) {
			if (qmp_fd >= 0) {
				close(qmp_fd);
				qmp_fd = -1;
			}
			qmp_ready = 0;
			return -1;
		}
		qmp_ready = 1;
	}
	return 0;
}

void lantern_input_init(const char *path)
{
	qmp_path[0] = 0;
	if (path && path[0]) {
		strncpy(qmp_path, path, sizeof(qmp_path) - 1);
	}
	qmp_fd = -1;
	qmp_ready = 0;
	last_buttons = 0;
}

static void qmp_event(const char *event)
{
	char buf[256];

	if (qmp_open() != 0) {
		return;
	}
	snprintf(buf, sizeof(buf),
		 "{\"execute\":\"input-send-event\",\"arguments\":"
		 "{\"events\":[%s]}}\n", event);
	qmp_send(buf);
}

static void qmp_abs(const char *axis, unsigned value)
{
	char ev[128];

	snprintf(ev, sizeof(ev),
		 "{\"type\":\"abs\",\"data\":{\"axis\":\"%s\",\"value\":%u}}",
		 axis, value);
	qmp_event(ev);
}

static void qmp_btn(const char *button, int down)
{
	char ev[128];

	snprintf(ev, sizeof(ev),
		 "{\"type\":\"btn\",\"data\":{\"down\":%s,\"button\":\"%s\"}}",
		 down ? "true" : "false", button);
	qmp_event(ev);
}

void lantern_input_pointer(uint16_t x, uint16_t y, uint16_t width,
			   uint16_t height, uint32_t buttons)
{
	static const struct {
		uint32_t bit;
		const char *name;
	} map[] = {
		{ 1u, "left" }, { 2u, "right" }, { 4u, "middle" },
		{ 8u, "side" }, { 16u, "extra" },
	};
	unsigned vx, vy;
	size_t i;

	vx = width > 1 ? (unsigned)x * 0x7fffu / (width - 1) : 0;
	vy = height > 1 ? (unsigned)y * 0x7fffu / (height - 1) : 0;
	if (vx > 0x7fffu) {
		vx = 0x7fffu;
	}
	if (vy > 0x7fffu) {
		vy = 0x7fffu;
	}
	qmp_abs("x", vx);
	qmp_abs("y", vy);
	for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		int was = (last_buttons & map[i].bit) != 0;
		int is = (buttons & map[i].bit) != 0;

		if (was != is) {
			qmp_btn(map[i].name, is);
		}
	}
	last_buttons = buttons;
}

/* USB HID keyboard usage (page 0x07) -> QEMU QKeyCode, or NULL. */
static const char *hid_to_qcode(uint16_t usage)
{
	static const char *const letters[26] = {
		"a", "b", "c", "d", "e", "f", "g", "h", "i", "j",
		"k", "l", "m", "n", "o", "p", "q", "r", "s", "t",
		"u", "v", "w", "x", "y", "z",
	};
	static const char *const digits[10] = {
		"0", "1", "2", "3", "4", "5", "6", "7", "8", "9",
	};
	static const char *const fkeys[12] = {
		"f1", "f2", "f3", "f4", "f5", "f6",
		"f7", "f8", "f9", "f10", "f11", "f12",
	};
	static const struct {
		const char *name;
		uint16_t usage;
	} others[] = {
		{ "ret", 0x28 }, { "esc", 0x29 }, { "backspace", 0x2a },
		{ "tab", 0x2b }, { "spc", 0x2c }, { "minus", 0x2d },
		{ "equal", 0x2e }, { "bracket_left", 0x2f },
		{ "bracket_right", 0x30 }, { "backslash", 0x31 },
		{ "semicolon", 0x33 }, { "apostrophe", 0x34 },
		{ "grave_accent", 0x35 }, { "comma", 0x36 }, { "dot", 0x37 },
		{ "slash", 0x38 }, { "caps_lock", 0x39 },
		{ "print", 0x46 }, { "scroll_lock", 0x47 }, { "pause", 0x48 },
		{ "insert", 0x49 }, { "home", 0x4a }, { "pgup", 0x4b },
		{ "delete", 0x4c }, { "end", 0x4d }, { "pgdn", 0x4e },
		{ "right", 0x4f }, { "left", 0x50 }, { "down", 0x51 },
		{ "up", 0x52 }, { "num_lock", 0x53 }, { "kp_divide", 0x54 },
		{ "kp_multiply", 0x55 }, { "kp_subtract", 0x56 },
		{ "kp_add", 0x57 }, { "kp_enter", 0x58 },
		{ "kp_1", 0x59 }, { "kp_2", 0x5a }, { "kp_3", 0x5b },
		{ "kp_4", 0x5c }, { "kp_5", 0x5d }, { "kp_6", 0x5e },
		{ "kp_7", 0x5f }, { "kp_8", 0x60 }, { "kp_9", 0x61 },
		{ "kp_0", 0x62 }, { "kp_decimal", 0x63 },
		{ "ctrl", 0xe0 }, { "shift", 0xe1 }, { "alt", 0xe2 },
		{ "meta_l", 0xe3 }, { "ctrl_r", 0xe4 }, { "shift_r", 0xe5 },
		{ "alt_r", 0xe6 }, { "meta_r", 0xe7 },
	};
	size_t i;

	if (usage >= 0x04 && usage <= 0x1d) {
		return letters[usage - 0x04];
	}
	if (usage >= 0x1e && usage <= 0x27) {
		return digits[usage - 0x1e < 9 ? usage - 0x1e + 1 : 0];
	}
	if (usage >= 0x3a && usage <= 0x45) {
		return fkeys[usage - 0x3a];
	}
	for (i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		if (usage == others[i].usage) {
			return others[i].name;
		}
	}
	return NULL;
}

void lantern_input_key(uint16_t usage, int down)
{
	const char *qcode = hid_to_qcode(usage);
	char ev[160];

	if (!qcode) {
		return;
	}
	snprintf(ev, sizeof(ev),
		 "{\"type\":\"key\",\"data\":{\"down\":%s,\"key\":"
		 "{\"type\":\"qcode\",\"data\":\"%s\"}}}",
		 down ? "true" : "false", qcode);
	qmp_event(ev);
}