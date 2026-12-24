// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/config.c - parse `/gatehouse/config.txt`.
 *
 * A freestanding `key=value` reader for the bootloader's optional settings
 * file.  It has no libc, no allocation and no NUL-termination requirement:
 * every value is a (pointer, length) into the caller's buffer, copied into
 * the fixed-size fields of struct gh_config.  See include/config.h.
 */
#include "gh.h"
#include "config.h"

static int cfg_isspace(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

static char cfg_lower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static int cfg_key_is(const char *key, u64 len, const char *want)
{
	u64 i;

	if (gh_strlen(want) != len) {
		return 0;
	}
	for (i = 0; i < len; i++) {
		if (cfg_lower(key[i]) != cfg_lower(want[i])) {
			return 0;
		}
	}
	return 1;
}

static int cfg_parse_bool(const char *v, u64 len, int *out)
{
	if (len == 1 && (v[0] == '1' || cfg_lower(v[0]) == 'y')) {
		*out = 1;
		return 1;
	}
	if (len == 1 && v[0] == '0') {
		*out = 0;
		return 1;
	}
	if (cfg_key_is(v, len, "true") || cfg_key_is(v, len, "yes") ||
	    cfg_key_is(v, len, "on")) {
		*out = 1;
		return 1;
	}
	if (cfg_key_is(v, len, "false") || cfg_key_is(v, len, "no") ||
	    cfg_key_is(v, len, "off")) {
		*out = 0;
		return 1;
	}
	return 0;
}

static int cfg_parse_udec(const char *v, u64 len, u32 *out)
{
	u32 n = 0;
	u64 i;

	if (len == 0) {
		return 0;
	}
	for (i = 0; i < len; i++) {
		if (v[i] < '0' || v[i] > '9') {
			return 0;
		}
		if (n > 1000000u) {
			return 0;
		}
		n = n * 10u + (u32)(v[i] - '0');
	}
	*out = n;
	return 1;
}

static int cfg_parse_hex(const char *v, u64 len, u32 *out)
{
	u32 n = 0;
	u64 i = 0;

	if (len >= 2 && v[0] == '0' && cfg_lower(v[1]) == 'x') {
		i = 2;
	}
	if (i >= len) {
		return 0;
	}
	for (; i < len; i++) {
		char c = cfg_lower(v[i]);
		u32 d;

		if (c >= '0' && c <= '9') {
			d = (u32)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (u32)(c - 'a' + 10);
		} else {
			return 0;
		}
		if (n > 0x0fffffffu) {
			return 0;
		}
		n = (n << 4) | d;
	}
	*out = n;
	return 1;
}

void gh_config_defaults(struct gh_config *c)
{
	u64 i;

	gh_memset(c, 0, sizeof(*c));
	for (i = 0; i < sizeof(c->bootargs); i++) {
		c->bootargs[i] = 0;
	}
	c->boot_log = 1;
	c->boot_logo = 0;
	c->serial = 3;
	c->debug_set = 0;
	c->debug = GH_CONFIG_DEFAULT_DEBUG;
	c->picker = 1;
	c->picker_timeout = 10;
	c->picker_icon_version = 0;
	c->boot_chime = 1;
	c->audio = GH_AUDIO_AUTO;
	c->chime_max = 30;
}

/* Copy at most cap-1 bytes of `v`, stopping at any newline. */
static void cfg_copy(char *dst, u64 cap, const char *v, u64 len)
{
	u64 i;

	if (cap == 0) {
		return;
	}
	for (i = 0; i < len && i + 1 < cap; i++) {
		if (v[i] == '\n' || v[i] == '\r') {
			break;
		}
		dst[i] = v[i];
	}
	dst[i] = 0;
}

int gh_config_parse(struct gh_config *c, const char *buf, u64 len)
{
	u64 pos = 0;
	int applied = 0;

	if (!c || !buf) {
		return -1;
	}
	while (pos < len) {
		u64 start = pos;
		u64 end;
		u64 eq;
		u64 klen;
		u64 vlen;
		const char *key;
		const char *val;

		while (pos < len && buf[pos] != '\n') {
			pos++;
		}
		end = pos;
		if (pos < len) {
			pos++;	/* step over the newline */
		}
		while (start < end && cfg_isspace(buf[start])) {
			start++;
		}
		/* A '#' at the start of the line or after whitespace begins a
		 * comment; keep a '#' inside a token (e.g. bootargs=foo#bar). */
		for (eq = start; eq < end; eq++) {
			if (buf[eq] == '#' &&
			    (eq == start || cfg_isspace(buf[eq - 1]))) {
				end = eq;
				break;
			}
		}
		while (end > start && cfg_isspace(buf[end - 1])) {
			end--;
		}
		if (start == end) {
			continue;
		}
		for (eq = start; eq < end && buf[eq] != '='; eq++) {
			;
		}
		if (eq == end) {
			continue;	/* a bare word, not a setting */
		}
		key = buf + start;
		klen = eq - start;
		while (klen > 0 && cfg_isspace(key[klen - 1])) {
			klen--;
		}
		val = buf + eq + 1;
		vlen = end - (eq + 1);
		while (vlen > 0 && cfg_isspace(val[0])) {
			val++;
			vlen--;
		}
		while (vlen > 0 && cfg_isspace(val[vlen - 1])) {
			vlen--;
		}

		if (cfg_key_is(key, klen, "bootargs")) {
			cfg_copy(c->bootargs, sizeof(c->bootargs), val, vlen);
			applied++;
		} else if (cfg_key_is(key, klen, "boot-log") ||
			   cfg_key_is(key, klen, "boot_log") ||
			   cfg_key_is(key, klen, "verbose")) {
			applied += cfg_parse_bool(val, vlen, &c->boot_log);
		} else if (cfg_key_is(key, klen, "boot-logo") ||
			   cfg_key_is(key, klen, "boot_logo") ||
			   cfg_key_is(key, klen, "logo")) {
			applied += cfg_parse_bool(val, vlen, &c->boot_logo);
		} else if (cfg_key_is(key, klen, "serial")) {
			u32 n;

			if (cfg_parse_udec(val, vlen, &n) && n <= 3) {
				c->serial = (int)n;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "debug")) {
			u32 n;

			if (cfg_parse_hex(val, vlen, &n)) {
				c->debug = n;
				c->debug_set = 1;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "cpus")) {
			u32 n;

			if (cfg_parse_udec(val, vlen, &n) && n >= 1 && n <= 256) {
				c->cpus = n;
				c->cpus_set = 1;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "service")) {
			applied += cfg_parse_bool(val, vlen, &c->service);
		} else if (cfg_key_is(key, klen, "overcommit")) {
			applied += cfg_parse_bool(val, vlen, &c->overcommit);
		} else if (cfg_key_is(key, klen, "shadow")) {
			int on;

			if (cfg_key_is(val, vlen, "auto")) {
				c->shadow = GH_SHADOW_AUTO;
				applied++;
			} else if (cfg_key_is(val, vlen, "force")) {
				c->shadow = GH_SHADOW_FORCE;
				applied++;
			} else if (cfg_parse_bool(val, vlen, &on)) {
				c->shadow = on ? GH_SHADOW_FORCE :
				    GH_SHADOW_OFF;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "picker")) {
			applied += cfg_parse_bool(val, vlen, &c->picker);
		} else if (cfg_key_is(key, klen, "picker-timeout") ||
			   cfg_key_is(key, klen, "picker_timeout")) {
			u32 n;

			if (cfg_parse_udec(val, vlen, &n) && n <= 600) {
				c->picker_timeout = n;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "picker-icon") ||
			   cfg_key_is(key, klen, "picker_icon")) {
			int on;

			if (cfg_key_is(val, vlen, "version") ||
			    cfg_key_is(val, vlen, "macos") ||
			    cfg_key_is(val, vlen, "auto")) {
				c->picker_icon_version = 1;
				applied++;
			} else if (cfg_key_is(val, vlen, "generic") ||
			    cfg_key_is(val, vlen, "drive")) {
				c->picker_icon_version = 0;
				applied++;
			} else if (cfg_parse_bool(val, vlen, &on)) {
				c->picker_icon_version = on;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "boot-chime") ||
			   cfg_key_is(key, klen, "boot_chime") ||
			   cfg_key_is(key, klen, "chime")) {
			applied += cfg_parse_bool(val, vlen, &c->boot_chime);
		} else if (cfg_key_is(key, klen, "chime-max") ||
			   cfg_key_is(key, klen, "chime_max")) {
			u32 n;

			if (cfg_parse_udec(val, vlen, &n) && n <= 600) {
				c->chime_max = n;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "audio")) {
			if (cfg_key_is(val, vlen, "auto")) {
				c->audio = GH_AUDIO_AUTO;
				applied++;
			} else if (cfg_key_is(val, vlen, "hda")) {
				c->audio = GH_AUDIO_HDA;
				applied++;
			} else if (cfg_key_is(val, vlen, "i2s")) {
				c->audio = GH_AUDIO_I2S;
				applied++;
			} else if (cfg_key_is(val, vlen, "tdm")) {
				c->audio = GH_AUDIO_TDM;
				applied++;
			} else if (cfg_key_is(val, vlen, "none") ||
			    cfg_key_is(val, vlen, "off")) {
				c->audio = GH_AUDIO_NONE;
				applied++;
			}
		} else if (cfg_key_is(key, klen, "svc-quantum") ||
			   cfg_key_is(key, klen, "svc_quantum")) {
			u32 n;

			if (cfg_parse_udec(val, vlen, &n) && n <= 1000) {
				gh_svc_quantum_ms = (int)n;
				applied++;
			}
		}
	}
	return applied;
}

void gh_config_describe(const struct gh_config *c)
{
	gh_uart_puts("config.txt      : boot-log=");
	gh_uart_puts(c->boot_log ? "on" : "off");
	gh_uart_puts(" boot-logo=");
	gh_uart_puts(c->boot_logo ? "on" : "off");
	gh_uart_puts(" serial=");
	gh_uart_putdec((u64)c->serial);
	gh_uart_puts(" debug=");
	if (c->debug_set || c->boot_log) {
		gh_uart_puthex(c->debug);
	} else {
		gh_uart_puts("off");
	}
	if (c->cpus_set) {
		gh_uart_puts(" cpus=");
		gh_uart_putdec((u64)c->cpus);
	}
	if (c->service) {
		gh_uart_puts(" service=on");
	}
	if (c->overcommit) {
		gh_uart_puts(" overcommit=on");
	}
	if (c->shadow == GH_SHADOW_FORCE) {
		gh_uart_puts(" shadow=force");
	} else if (c->shadow == GH_SHADOW_OFF) {
		gh_uart_puts(" shadow=off");
	}
	gh_uart_puts(" picker=");
	gh_uart_puts(c->picker ? "on" : "off");
	if (c->picker) {
		gh_uart_puts(" timeout=");
		gh_uart_putdec((u64)c->picker_timeout);
		gh_uart_puts(" icon=");
		gh_uart_puts(c->picker_icon_version ? "version" : "generic");
	}
	gh_uart_puts(" chime=");
	gh_uart_puts(c->boot_chime ? "on" : "off");
	gh_uart_puts(" audio=");
	if (c->audio == GH_AUDIO_HDA) {
		gh_uart_puts("hda");
	} else if (c->audio == GH_AUDIO_I2S) {
		gh_uart_puts("i2s");
	} else if (c->audio == GH_AUDIO_TDM) {
		gh_uart_puts("tdm");
	} else if (c->audio == GH_AUDIO_NONE) {
		gh_uart_puts("none");
	} else {
		gh_uart_puts("auto");
	}
	gh_uart_putc('\n');
	if (c->bootargs[0]) {
		gh_uart_puts("config bootargs : ");
		gh_uart_puts(c->bootargs);
		gh_uart_putc('\n');
	}
}