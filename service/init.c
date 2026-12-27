// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// service/init.c - the co-located GPU service.
//
// This is the service as it runs on QEMU `virt`: PID 1, one static musl
// binary, no shell and no init system.  It opens the target's display path
// (virtio-gpu) through KMS and scans out the frames reims-vgpu renders.  It
// maps its RAM window and the Lantern mailbox through /dev/mem, consumes the
// mailbox with the reims-vgpu backend, answers doorbells through the
// paravirtual interrupt controller, and mirrors the guest's xART keystore
// window to durable storage (/dev/vda).
//
// It talks to DRM with raw ioctls: there is no libdrm in the service image,
// only the kernel's uapi headers.  Everything here is the minimum a KMS client
// needs -- get resources, pick a connected connector, create a dumb buffer,
// map it, add an fb, set the CRTC -- and nothing that would grow the image.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <signal.h>
#include <ucontext.h>
#include <pthread.h>

#include "counters.h"
#include "scale.h"
#include <reims_vgpu.h>
#include <stdbool.h>
#include "transport.h"

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

/* Set by service/Makefile from machines/<TARGET>/mesa.json: the target's one
 * Vulkan ICD and driver name (lavapipe for the qemu-virt shelf, v3dv on Pi 5,
 * panvk on RK3588, ...).  The service must not silently fall back to the
 * QEMU-only lavapipe ICD on a board with a real GPU. */
#ifndef SERVICE_VK_ICD
#error "SERVICE_VK_ICD must be defined by service/Makefile"
#endif
#ifndef SERVICE_VK_DRIVER
#error "SERVICE_VK_DRIVER must be defined by service/Makefile"
#endif

static int g_card = -1;

static int dr_ioctl(unsigned long req, void *arg);

/* The KMS scanout the service owns: the mapped framebuffer, kept so the reims
 * sink can blit guest frames into it (step 1: consumer + scanout). */
static struct {
	uint8_t *mem;
	unsigned w, h, pitch;
	struct drm_mode_fb_cmd fbc;
	unsigned mm_w, mm_h;	/* the panel's physical size; 0 if unreported */
	int valid;
} g_kms;

/*
 * On QEMU, Gatehouse publishes the firmware framebuffer it handed XNU in
 * /chosen/hackintarm,boot-fb.  The service's own KMS scanout is the only one
 * QEMU shows, so until reims presents its first frame a small mirror thread
 * copies that boot framebuffer into the KMS buffer.  That keeps the UEFI
 * console, the HackintARM splash and XNU's verbose boot log/progress visible
 * on the same display instead of leaving it black while the GPU starts.
 */
static int g_boot_fb;
static uint64_t g_boot_fb_pa;
static unsigned g_boot_fb_w, g_boot_fb_h, g_boot_fb_pitch;
static const uint8_t *g_boot_fb_mem;
static volatile int g_gpu_presented;

/* The mode the KMS scanout runs at; offered to the guest again once it is
 * live, because a plug before XNU exists has no interrupt to deliver it on. */
static RvgDisplayMode g_mode;

/* Display composition options (kernel command line):
 *   lantern_scale=fit|stretch  preserve aspect (default) or fill the scanout
 *   lantern_bg=RRGGBB          colour of the letterbox/pillarbox bars
 */
static int g_scale_fit = 1;
static uint32_t g_letterbox;
static pthread_mutex_t g_kms_lock = PTHREAD_MUTEX_INITIALIZER;

/* Flush the whole KMS framebuffer.  DIRTYFB takes drm_mode_fb_dirty_cmd,
 * not the drm_mode_fb_cmd that created the fb: passing the latter made
 * num_clips = pitch and clips_ptr the handle, so the flush was rejected and
 * the scanout kept showing the bring-up test pattern.  No clip rects flushes
 * the whole framebuffer. */
static void
kms_dirty(void)
{
	struct drm_mode_fb_dirty_cmd dirty;

	memset(&dirty, 0, sizeof(dirty));
	dirty.fb_id = g_kms.fbc.fb_id;
	dr_ioctl(DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

/* Copy/scale one frame into the scanout; caller holds g_kms_lock. */
static int
kms_blit_locked(const uint8_t *src, unsigned sw, unsigned sh,
    size_t src_pitch)
{
	if (!g_kms.valid || !src || !g_kms.mem)
		return -1;
	if (scale_bgra(src, sw, sh, src_pitch, g_kms.mem, g_kms.w, g_kms.h,
	    g_kms.pitch, g_scale_fit, g_letterbox) != 0)
		return -1;
	kms_dirty();
	return 0;
}

/* Present a guest frame.  The presented flag is set under the same lock the
 * boot mirror uses, so the mirror can never overwrite the first real frame. */
static int
kms_present_guest(const uint8_t *src, unsigned w, unsigned h)
{
	int rc;

	pthread_mutex_lock(&g_kms_lock);
	rc = kms_blit_locked(src, w, h, (size_t)w * 4);
	if (rc == 0)
		__atomic_store_n(&g_gpu_presented, 1, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_kms_lock);
	return rc;
}

/* Present the pre-present boot framebuffer unless the guest already did. */
static int
kms_present_early(const uint8_t *src, unsigned w, unsigned h, size_t pitch)
{
	int rc = 1;

	pthread_mutex_lock(&g_kms_lock);
	if (!__atomic_load_n(&g_gpu_presented, __ATOMIC_ACQUIRE))
		rc = kms_blit_locked(src, w, h, pitch);
	pthread_mutex_unlock(&g_kms_lock);
	return rc;
}

/*
 * Until the guest's own display presents, push the pre-present framebuffer (the one Gatehouse
 * handed XNU) into the KMS scanout.  reims owns the gate: its boundary is monotonic, so once a
 * product present has happened this feed never re-arms, and an idle service stops it for good.
 * The early framebuffer may not have the scanout's geometry (firmware often picks a different
 * resolution), so read it at its own size and let the scaler fit it instead of cropping it and
 * leaving stale pixels around the edges.  It exits at the boundary.
 */
static void *
boot_mirror_thread(void *arg)
{
	RvgDisplay *disp = arg;
	unsigned bw = g_boot_fb_w, bh = g_boot_fb_h;
	size_t len;
	uint8_t *scratch;

	if (!bw || !bh || bw > 16384 || bh > 16384 ||
	    (size_t)bw > (SIZE_MAX / 4) / bh)
		return NULL;
	len = (size_t)bw * bh * 4;
	scratch = malloc(len);
	if (!scratch) {
		fprintf(stderr, "lantern: boot mirror scratch alloc failed\n");
		return NULL;
	}
	while (!__atomic_load_n(&g_gpu_presented, __ATOMIC_ACQUIRE) &&
	    rvg_display_early_console_visible(disp)) {
		if (!g_kms.valid) {
			usleep(50000);
			continue;
		}
		if (rvg_display_read_early_frame(disp, scratch, len,
		    (size_t)bw * 4, bw, bh))
			(void)kms_present_early(scratch, bw, bh,
			    (size_t)bw * 4);
		usleep(50000);
	}
	free(scratch);
	fprintf(stderr, "lantern: boot mirror stopped (presented=%d boundary=%d)\n",
	    __atomic_load_n(&g_gpu_presented, __ATOMIC_ACQUIRE),
	    (int)rvg_display_present_boundary_seen(disp));
	return NULL;
}

static int
dr_ioctl(unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(g_card, req, arg);
	} while (r == -1 && errno == EINTR);
	return r;
}

/* Does this DRM card expose a KMS connector and CRTC?  Pi 5 has both V3D
 * (render-only, no connectors) and simpledrm (the firmware framebuffer), so
 * the first /dev/dri/cardN is not necessarily the display device. */
static int
drm_card_has_display(int fd)
{
	struct drm_mode_card_res res;
	int saved = g_card;
	int rc;

	memset(&res, 0, sizeof(res));
	g_card = fd;
	rc = dr_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res);
	g_card = saved;
	return rc == 0 && res.count_connectors > 0 && res.count_crtcs > 0;
}

static int
open_display_card(void)
{
	int tries;

	for (tries = 0; tries < 50; tries++) {
		DIR *dir = opendir("/dev/dri");
		struct dirent *de;

		if (dir) {
			while ((de = readdir(dir)) != NULL) {
				const char *name = de->d_name;
				const char *p;
				char path[128];
				int fd;

				if (strncmp(name, "card", 4) != 0 || !name[4])
					continue;
				for (p = name + 4; *p; p++)
					if (*p < '0' || *p > '9')
						break;
				if (*p)
					continue;
				snprintf(path, sizeof(path), "/dev/dri/%s", name);
				fd = open(path, O_RDWR | O_CLOEXEC);
				if (fd < 0)
					continue;
				if (drm_card_has_display(fd)) {
					fprintf(stderr, "init: display DRM %s\n",
					    path);
					closedir(dir);
					return fd;
				}
				close(fd);
			}
			closedir(dir);
		}
		usleep(100000);
	}
	return -1;
}

// Paint an identifying pattern: a red/green/blue/white bar row and a black
// diagonal, so a screenshot proves the pixels came from here and not from a
// leftover firmware framebuffer.
static void
paint(uint8_t *fb, unsigned w, unsigned h, unsigned pitch)
{
	static const uint32_t bars[4] = {
		0x00ff0000u, 0x0000ff00u, 0x000000ffu, 0x00ffffffu
	};
	unsigned x, y;
	unsigned bw = w / 4;

	for (y = 0; y < h; y++) {
		uint32_t *row = (uint32_t *)(void *)(fb + (size_t)y * pitch);

		for (x = 0; x < w; x++) {
			uint32_t c;

			if (y < h / 3) {
				c = bars[x / (bw ? bw : 1) & 3];
			} else {
				// A moving-ish checker so a still image is
				// clearly ours: 32x32 cells.
				c = (((x >> 5) ^ (y >> 5)) & 1)
				    ? 0x00101010u : 0x00e0e0e0u;
			}
			row[x] = c;
		}
	}
}

/* Read /proc/cmdline into buf (NUL-terminated); returns 0 on success. */
static int
read_cmdline(char *buf, size_t cap)
{
	int fd, n;

	if (cap < 2)
		return -1;
	fd = open("/proc/cmdline", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return 0;
}

/* Find `name` as a whole command-line token, optionally followed by `=`. */
static char *
cmdline_token(char *buf, const char *name, int want_value)
{
	size_t n = strlen(name);
	char *p = buf;

	while ((p = strstr(p, name)) != NULL) {
		int left = p == buf || p[-1] == ' ' || p[-1] == '\t' ||
		    p[-1] == '\n';
		char c = p[n];
		int right = c == 0 || c == ' ' || c == '\t' || c == '\n' ||
		    (want_value && c == '=');

		if (left && right)
			return p;
		p += n;
	}
	return NULL;
}

/* `lantern_mode=WxH` on the kernel command line: the mode the harness or a
 * board asks for.  Returns 1 and fills w/h when present and well-formed. */
static int
cmdline_mode(unsigned *w, unsigned *h)
{
	char buf[512], *p;
	unsigned a, b;

	if (read_cmdline(buf, sizeof(buf)) != 0)
		return 0;
	p = cmdline_token(buf, "lantern_mode", 1);
	if (!p || p[strlen("lantern_mode")] != '=')
		return 0;
	p += strlen("lantern_mode") + 1;
	if (sscanf(p, "%ux%u", &a, &b) != 2 || !a || !b)
		return 0;
	*w = a;
	*h = b;
	return 1;
}

/*
 * Choose the scanout mode from what the connector reports, with no resolution
 * baked in: an explicit lantern_mode=WxH if the display has it, else the
 * mode the display marks preferred (the panel's native mode on a board, the
 * configured xres/yres on QEMU virtio-gpu), else the largest.  The guest is
 * offered exactly this mode, so it paints at the display's own size.
 */
static unsigned
pick_mode(const struct drm_mode_modeinfo *modes, unsigned n)
{
	unsigned j, best = 0, rw, rh;

	if (cmdline_mode(&rw, &rh))
		for (j = 0; j < n; j++)
			if (modes[j].hdisplay == rw && modes[j].vdisplay == rh)
				return j;
	for (j = 0; j < n; j++)
		if (modes[j].type & DRM_MODE_TYPE_PREFERRED)
			return j;
	for (j = 1; j < n; j++)
		if ((unsigned long)modes[j].hdisplay * modes[j].vdisplay >
		    (unsigned long)modes[best].hdisplay * modes[best].vdisplay)
			best = j;
	return best;
}

static int
modeset_pattern(void)
{
	struct drm_mode_card_res res;
	struct drm_mode_get_connector conn;
	struct drm_mode_modeinfo mode;
	uint32_t *crtcs = 0, *conns = 0, *encs = 0, *fbs = 0;
	struct drm_mode_create_dumb dumb;
	struct drm_mode_map_dumb map;
	struct drm_mode_fb_cmd fbc;
	struct drm_mode_crtc set;
	uint8_t *fb;
	uint32_t conn_id;
	unsigned i;
	int rc = -1;

	memset(&res, 0, sizeof(res));
	if (dr_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("GETRESOURCES");
		return -1;
	}

	crtcs = calloc(res.count_crtcs ? res.count_crtcs : 1,
	    sizeof(uint32_t));
	conns = calloc(res.count_connectors ? res.count_connectors : 1,
	    sizeof(uint32_t));
	encs  = calloc(res.count_encoders ? res.count_encoders : 1,
	    sizeof(uint32_t));
	fbs   = calloc(res.count_fbs ? res.count_fbs : 1, sizeof(uint32_t));
	if (!crtcs || !conns || !encs || !fbs)
		goto out;

	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
	res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;
	if (dr_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
		perror("GETRESOURCES(2)");
		goto out;
	}
	fprintf(stderr, "init: resources crtcs=%u conns=%u encs=%u fbs=%u\n",
	    res.count_crtcs, res.count_connectors, res.count_encoders,
	    res.count_fbs);

	// Two calls, as DRM intends: the first (count_modes 0) forces a probe
	// and reports the counts; the second fills the mode list.  count_props
	// must be zeroed for the fill call or the kernel copies the property
	// list to a NULL pointer and returns EFAULT.
	conn_id = 0;
	for (i = 0; i < res.count_connectors; i++) {
		struct drm_mode_get_encoder enc;
		struct drm_mode_modeinfo modes[128];
		uint32_t ce[8];
		unsigned j, pick = 0;

		memset(&conn, 0, sizeof(conn));
		conn.connector_id = conns[i];
		if (dr_ioctl(DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) {
			perror("GETCONNECTOR(probe)");
			continue;
		}
		fprintf(stderr, "init: conn %u id=%u connection=%u modes=%u "
		    "encoders=%u encoder=%u props=%u\n", i, conn.connector_id,
		    conn.connection, conn.count_modes, conn.count_encoders,
		    conn.encoder_id, conn.count_props);
		if (conn.connection == 2 /* disconnected */ ||
		    conn.count_modes == 0)
			continue;

		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		conn.count_modes = 128;
		conn.encoders_ptr = (uint64_t)(uintptr_t)ce;
		conn.count_encoders = 8;
		conn.props_ptr = 0;
		conn.prop_values_ptr = 0;
		conn.count_props = 0;
		if (dr_ioctl(DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) {
			perror("GETCONNECTOR(fill)");
			continue;
		}
		pick = pick_mode(modes, conn.count_modes < 128 ?
		    conn.count_modes : 128);
		// The sink blits only when the guest's mode matches the KMS
		// scanout, so say what the display offered and what was chosen.
		fprintf(stderr, "init: %u modes:", conn.count_modes);
		for (j = 0; j < conn.count_modes && j < 128; j++)
			fprintf(stderr, " %ux%u%s", modes[j].hdisplay,
			    modes[j].vdisplay, j == pick ? "*" : "");
		fprintf(stderr, " (%umm x %umm)\n", conn.mm_width,
		    conn.mm_height);
		g_kms.mm_w = conn.mm_width;
		g_kms.mm_h = conn.mm_height;

		// The connector names no encoder until one is bound; if it
		// has a list, take the first, else the sole encoder.
		memset(&enc, 0, sizeof(enc));
		if (conn.count_encoders && conn.count_encoders <= 8)
			enc.encoder_id = ce[0];
		else if (res.count_encoders)
			enc.encoder_id = encs[0];
		if (dr_ioctl(DRM_IOCTL_MODE_GETENCODER, &enc) < 0)
			enc.crtc_id = 0;
		mode = modes[pick];
		conn_id = conn.connector_id;
		memset(&set, 0, sizeof(set));
		// Fall back to the first CRTC: virtio-gpu's connector reports
		// encoder_id 0 until a mode has been set once.
		set.crtc_id = enc.crtc_id ? enc.crtc_id
		    : (res.count_crtcs ? crtcs[0] : 0);
		if (set.crtc_id == 0)
			continue;
		fprintf(stderr, "init: connector %u -> crtc %u, %ux%u\n",
		    conn_id, set.crtc_id, mode.hdisplay, mode.vdisplay);

		// Dumb buffer at the mode size.
		memset(&dumb, 0, sizeof(dumb));
		dumb.width = mode.hdisplay;
		dumb.height = mode.vdisplay;
		dumb.bpp = 32;
		if (dr_ioctl(DRM_IOCTL_MODE_CREATE_DUMB, &dumb) < 0) {
			perror("CREATE_DUMB");
			continue;
		}
		if (dumb.pitch < (uint64_t)dumb.width * 4 ||
		    dumb.width > 16384 || dumb.height > 16384) {
			fprintf(stderr, "init: unusable dumb buffer %ux%u pitch %u\n",
			    dumb.width, dumb.height, dumb.pitch);
			continue;
		}
		memset(&fbc, 0, sizeof(fbc));
		fbc.width = dumb.width;
		fbc.height = dumb.height;
		fbc.pitch = dumb.pitch;
		fbc.bpp = 32;
		fbc.depth = 24;
		fbc.handle = dumb.handle;
		if (dr_ioctl(DRM_IOCTL_MODE_ADDFB, &fbc) < 0) {
			perror("ADDFB");
			continue;
		}
		memset(&map, 0, sizeof(map));
		map.handle = dumb.handle;
		if (dr_ioctl(DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) {
			perror("MAP_DUMB");
			continue;
		}
		fb = mmap(0, dumb.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		    g_card, map.offset);
		if (fb == MAP_FAILED) {
			perror("mmap");
			continue;
		}
		if (!g_boot_fb)
			paint(fb, dumb.width, dumb.height, dumb.pitch);

		// Scan it out.
		set.fb_id = fbc.fb_id;
		set.set_connectors_ptr = (uint64_t)(uintptr_t)&conn_id;
		set.count_connectors = 1;
		set.mode = mode;
		set.mode_valid = 1;
		if (dr_ioctl(DRM_IOCTL_MODE_SETCRTC, &set) < 0) {
			perror("SETCRTC");
			continue;
		}
		// Nudge the display after the first scanout.
		{
			struct drm_mode_fb_dirty_cmd dirty;

			memset(&dirty, 0, sizeof(dirty));
			dirty.fb_id = fbc.fb_id;
			dr_ioctl(DRM_IOCTL_MODE_DIRTYFB, &dirty);
		}
		g_kms.mem = fb;
		g_kms.w = dumb.width;
		g_kms.h = dumb.height;
		g_kms.pitch = dumb.pitch;
		g_kms.fbc = fbc;
		g_kms.valid = 1;
		fprintf(stderr, "init: scanout up at %ux%u\n",
		    dumb.width, dumb.height);
		rc = 0;
		break;
	}

out:
	free(crtcs);
	free(conns);
	free(encs);
	free(fbs);
	return rc;
}

/*
 * Runtime-gate counters (docs/lantern-service.md).  Enabled with
 * service_counters=1 on the kernel command line so the fast path never takes a
 * periodic timer by default.  The service parks in pause(); a real wake (a
 * doorbell) would increment `wakeups`, so an idle service reports zero.  The
 * harness reads either the counter page on a target or these serial lines on
 * the QEMU shelf.
 */
static int
cmdline_has(const char *want)
{
	char buf[512];
	char *p;

	if (read_cmdline(buf, sizeof(buf)) != 0)
		return 0;
	p = buf;
	while ((p = strstr(p, want)) != NULL) {
		size_t n = strlen(want);
		int left = p == buf || p[-1] == ' ' || p[-1] == '\t' ||
		    p[-1] == '\n';
		char c = p[n];
		int right = c == 0 || c == ' ' || c == '\t' || c == '\n';

		if (left && right)
			return 1;
		p += n;
	}
	return 0;
}

static int
counters_enabled(void)
{
	return cmdline_has("service_counters=1");
}

/* `<name>=<decimal>` on the kernel command line, or `dflt` when absent. */
static unsigned
cmdline_u32(const char *name, unsigned dflt)
{
	char buf[512], *p;

	if (read_cmdline(buf, sizeof(buf)) != 0)
		return dflt;
	p = cmdline_token(buf, name, 1);
	if (!p)
		return dflt;
	p += strlen(name);
	if (*p != '=')
		return dflt;
	return (unsigned)strtoul(p + 1, NULL, 10);
}

/* Copy a `<name>=value` token's value into out; returns 1 when present. */
static int
cmdline_value(const char *name, char *out, size_t cap)
{
	char buf[512], *p, *end;
	size_t n;

	if (!cap || read_cmdline(buf, sizeof(buf)) != 0)
		return 0;
	p = cmdline_token(buf, name, 1);
	if (!p || p[strlen(name)] != '=')
		return 0;
	p += strlen(name) + 1;
	end = p;
	while (*end && *end != ' ' && *end != '\t' && *end != '\n')
		end++;
	n = (size_t)(end - p);
	if (n >= cap)
		n = cap - 1;
	memcpy(out, p, n);
	out[n] = 0;
	return 1;
}

/* Parse the display composition options once, before the scanout starts. */
static void
parse_display_options(void)
{
	char buf[512], *p, *end;
	unsigned long v;

	if (read_cmdline(buf, sizeof(buf)) != 0)
		return;
	p = cmdline_token(buf, "lantern_scale", 1);
	if (p && p[strlen("lantern_scale")] == '=') {
		p += strlen("lantern_scale") + 1;
		if (strncmp(p, "stretch", 7) == 0 &&
		    (p[7] == 0 || p[7] == ' ' || p[7] == '\t' ||
		    p[7] == '\n'))
			g_scale_fit = 0;
		else if (strncmp(p, "fit", 3) == 0 &&
		    (p[3] == 0 || p[3] == ' ' || p[3] == '\t' ||
		    p[3] == '\n'))
			g_scale_fit = 1;
		else
			fprintf(stderr, "init: unknown lantern_scale; using fit\n");
	}
	p = cmdline_token(buf, "lantern_bg", 1);
	if (p && p[strlen("lantern_bg")] == '=') {
		p += strlen("lantern_bg") + 1;
		if (*p == '#')
			p++;
		errno = 0;
		v = strtoul(p, &end, 16);
		if (!errno && end != p && v <= 0xffffffu &&
		    (*end == 0 || *end == ' ' || *end == '\t' ||
		    *end == '\n'))
			g_letterbox = (uint32_t)v;
	}
}

/*
 * Probe Lantern's reims-vgpu fork on this target: does its Vulkan platform come
 * up (lavapipe on the QEMU shelf)?  The rest of the device bring-up is the
 * guest's own MMIO, which arrives by the Lantern mailbox on a target.
 */
/* The last request the consumer handed reims, for the fault report. */
static volatile unsigned long g_last_req[4];

/*
 * A fault's paper trail.  The report names the object file and offset each of
 * the faulting pc, lr and address falls in, so a fault inside a shared library
 * (the Vulkan loader, lavapipe's llvmpipe, its LLVM JIT) can be symbolized off
 * the boot log without a second run: /proc/self/maps is read once, in the
 * handler, and its lines are matched.  The instruction at pc and the stack's
 * top are read through /proc/self/mem, whose reads cannot fault the process a
 * second time.
 */
static char g_fx_maps[192 * 1024];
static size_t g_fx_maps_len;

static void
fx_snapshot_maps(void)
{
	ssize_t r;
	size_t n = 0;
	int fd;

	fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	while (n < sizeof(g_fx_maps) - 1 &&
	    (r = read(fd, g_fx_maps + n, sizeof(g_fx_maps) - 1 - n)) > 0)
		n += (size_t)r;
	close(fd);
	g_fx_maps[n] = 0;
	g_fx_maps_len = n;
}

/* The hexadecimal number at *pp, advancing it past it. */
static unsigned long
fx_hex(const char **pp, const char *end)
{
	const char *p = *pp;
	unsigned long v = 0;

	for (; p < end; p++) {
		unsigned d;

		if (*p >= '0' && *p <= '9')
			d = (unsigned)(*p - '0');
		else if (*p >= 'a' && *p <= 'f')
			d = (unsigned)(*p - 'a' + 10);
		else
			break;
		v = (v << 4) | d;
	}
	*pp = p;
	return v;
}

static void
fx_spaces(const char **pp, const char *end)
{
	while (*pp < end && **pp == ' ')
		(*pp)++;
}

/*
 * "<object>+<file offset>" for `addr`, or "<none>", into `out`, with
 * `*exec` set when the mapping is executable.  A /proc maps line is
 * "lo-hi perms offset dev inode path", the path empty for an anonymous
 * mapping.
 */
static void
fx_region(unsigned long addr, int *exec, char *out, size_t outlen)
{
	const char *p = g_fx_maps, *end = g_fx_maps + g_fx_maps_len;

	*exec = 0;
	while (p < end) {
		const char *nl = memchr(p, '\n', (size_t)(end - p));
		const char *le = nl ? nl : end;
		const char *q = p;
		const char *perms, *path;
		size_t plen, off;
		unsigned long lo, hi;

		lo = fx_hex(&q, le);
		if (q < le && *q == '-')
			q++;
		hi = fx_hex(&q, le);
		fx_spaces(&q, le);
		perms = q;				/* rwxp */
		while (q < le && *q != ' ')
			q++;
		fx_spaces(&q, le);
		off = (size_t)fx_hex(&q, le);		/* file offset */
		while (q < le && *q != ' ')		/* dev */
			q++;
		fx_spaces(&q, le);
		while (q < le && *q != ' ')		/* inode */
			q++;
		fx_spaces(&q, le);
		path = q;
		plen = (size_t)(le - path);
		if (addr >= lo && addr < hi) {
			int i;

			for (i = 0; i < 4 && perms + i < le &&
			    perms[i] != ' '; i++)
				if (perms[i] == 'x')
					*exec = 1;
			snprintf(out, outlen, "%.*s+0x%zx",
			    (int)plen, plen ? path : "[anon]", addr - lo + off);
			return;
		}
		p = nl ? nl + 1 : end;
	}
	snprintf(out, outlen, "<none>");
}

static void
reims_fault(int sig, siginfo_t *si, void *uc)
{
	ucontext_t *u = (ucontext_t *)uc;
	unsigned long *r = u->uc_mcontext.regs;
	unsigned long pc = u->uc_mcontext.pc;
	char a[192], b[192], c[192], comm[16];
	/* Static, and written with one write(2): the console is shared with
	 * the other guest, and a report split over several writes arrives
	 * interleaved with its lines and unreadable. */
	static char out[8192];
	size_t n = 0;
	int fd, ex = 0;
	unsigned i;

#define FX_ADD(...)						\
	do {							\
		if (n < sizeof(out) - 1) {			\
			int _w = snprintf(out + n, sizeof(out) - n,	\
			    __VA_ARGS__);			\
			if (_w > 0)				\
				n += (size_t)_w;		\
			if (n > sizeof(out) - 1)		\
				n = sizeof(out) - 1;		\
		}						\
	} while (0)

	/*
	 * Async-signal-safe: the normal console path may itself be the thing
	 * that faulted, and this is the last thing the process ever runs.
	 */
	fx_snapshot_maps();
	fx_region(pc, &ex, a, sizeof(a));
	fx_region(r[30], &ex, b, sizeof(b));
	fx_region((unsigned long)si->si_addr, &ex, c, sizeof(c));
	comm[0] = 0;
	snprintf(out, sizeof(out), "/proc/self/task/%ld/comm",
	    (long)syscall(SYS_gettid));
	fd = open(out, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (read(fd, comm, sizeof(comm) - 1) < 0)
			comm[0] = 0;
		close(fd);
		comm[sizeof(comm) - 1] = 0;
	}
	for (i = 0; comm[i]; i++)
		if (comm[i] == '\n')
			comm[i] = 0;

	FX_ADD("reims: FAULT tid=%ld (%s) sig=%d code=%d addr=%p pc=%p sp=%p "
	    "lr=%p fp=%p pstate=%#lx self=%p last(dev,wr,off,val)=(%lu,%lu,%#lx,"
	    "%#lx)\n",
	    (long)syscall(SYS_gettid), comm, sig, si->si_code, si->si_addr,
	    (void *)pc, (void *)u->uc_mcontext.sp, (void *)r[30], (void *)r[29],
	    (unsigned long)u->uc_mcontext.pstate,
	    (void *)(uintptr_t)&reims_fault,
	    g_last_req[0], g_last_req[1], g_last_req[2], g_last_req[3]);
	FX_ADD("  pc=%s\n  lr=%s\n  addr=%s\n", a, b, c);
	FX_ADD("  x0=%p x1=%p x2=%p x3=%p x4=%p x5=%p x6=%p x7=%p x8=%p "
	    "x9=%p\n",
	    (void *)r[0], (void *)r[1], (void *)r[2], (void *)r[3],
	    (void *)r[4], (void *)r[5], (void *)r[6], (void *)r[7],
	    (void *)r[8], (void *)r[9]);

	/*
	 * The pc's instruction and the stack's words, read through
	 * /proc/self/mem: the frame pointer equalled sp, so the chain the
	 * handler above could walk is empty, and the only lead to the caller is
	 * a return address in the stack, named against /proc/self/maps.
	 */
	fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		unsigned int insn[4];
		unsigned long stk[192];

		if (pread(fd, insn, sizeof(insn), (off_t)pc) ==
		    (ssize_t)sizeof(insn))
			FX_ADD("  insn %08x %08x %08x %08x\n",
			    insn[0], insn[1], insn[2], insn[3]);
		if (pread(fd, stk, sizeof(stk), (off_t)u->uc_mcontext.sp) ==
		    (ssize_t)sizeof(stk)) {
			for (i = 0; i < sizeof(stk) / sizeof(stk[0]); i++) {
				char rgn[192];

				if (!stk[i])
					continue;
				fx_region(stk[i], &ex, rgn, sizeof(rgn));
				if (ex)
					FX_ADD("  bt %s\n", rgn);
			}
		}
		close(fd);
	}
	write(2, out, n);
	/* Leave with the fault's own status so the kernel log names it. */
	_exit(128 + sig);
#undef FX_ADD
}

/* Install the fault handlers before any KMS or reims work, so a fault in
 * either is reported rather than leaving a bare init death.  Signals are
 * unblocked too: a synchronous fault whose signal is blocked cannot run a
 * handler at all. */
static void
install_fault_handlers(void)
{
	static const int sigs[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT,
	    SIGTRAP };
	struct sigaction sa;
	sigset_t all;
	size_t i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = reims_fault;
	sa.sa_flags = SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
		sigaction(sigs[i], &sa, NULL);
	sigfillset(&all);
	sigprocmask(SIG_UNBLOCK, &all, NULL);
}

/* reims' warnings and errors, on the same console as everything else. */
static void
reims_log(void *ctx, RvgLogLevel level, const char *target, size_t tl,
    const char *msg, size_t ml)
{
	(void)ctx;
	fprintf(stderr, "reims[%d] %.*s: %.*s\n", (int)level,
	    (int)(tl > 64 ? 64 : tl), target,
	    (int)(ml > 400 ? 400 : ml), msg);
}

/* Point the Vulkan loader at this target's single ICD.  lavapipe-specific
 * workarounds (single rasterizer thread, cold shader cache) must not leak
 * into the real hardware drivers. */
static void
vk_setup_env(void)
{
	setenv("LD_LIBRARY_PATH", "/usr/lib", 1);
	setenv("VK_ICD_FILENAMES", SERVICE_VK_ICD, 1);
	setenv("VK_DRIVER_FILES", SERVICE_VK_ICD, 1);
	if (strcmp(SERVICE_VK_DRIVER, "lavapipe") == 0) {
		/* musl's default thread stack is 128 KiB; llvmpipe's rasterizer
		 * threads overflow it.  Single-threaded proves the stack
		 * hypothesis on the shelf (a hardware ICD needs none of this). */
		setenv("LP_NUM_THREADS", "0", 1);
		/* llvmpipe's on-disk shader cache has produced a bad pipeline
		 * across boots; a cold compile is deterministic enough. */
		setenv("MESA_SHADER_CACHE_DISABLE", "1", 1);
	}
	fprintf(stderr, "init: Vulkan driver %s, ICD %s\n",
	    SERVICE_VK_DRIVER, SERVICE_VK_ICD);
}

/* The physical size reported to the guest.  macOS derives pixel density and
 * desktop scaling from it, so it has to match the mode's aspect.  Keep the
 * panel's physical diagonal when the connector reports one, but reshape the
 * width/height to the chosen mode; otherwise assume square pixels at 96 dpi. */
static void
display_size_mm(double *w, double *h)
{
	unsigned pw = g_kms.valid ? g_kms.w : 1280;
	unsigned ph = g_kms.valid ? g_kms.h : 720;

	display_size_for_mode(pw, ph, g_kms.mm_w, g_kms.mm_h, w, h);
}

/* The reims frame sink: on each guest present, encode the display into a frame
 * target, read it back and blit/scale it to the KMS scanout.  The target
 * tracks the guest's mode so a mode change does not freeze or stretch the
 * output; the service's scaler fits it into the scanout. */
struct rvg_sink {
	RvgDisplay *display;
	RvgDevice *device;
	RvgFrameTarget *target;
	uint32_t w, h;
	unsigned char *pixels;
	int ready;
};

static void
sink_mode_change(void *ctx, uint16_t width, uint16_t height,
    uint32_t pixel_format)
{
	struct rvg_sink *s = ctx;
	RvgFrameTargetConfig tcfg;
	RvgFrameTarget *target = NULL;
	uint8_t *pixels;
	size_t len;
	RvgStatus st;

	(void)pixel_format;
	if (!s->device || !__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) ||
	    !width || !height || width > 16384 || height > 16384)
		return;
	if (s->w == width && s->h == height)
		return;
	if ((size_t)width > (SIZE_MAX / 4) / height)
		return;
	len = (size_t)width * height * 4;
	pixels = malloc(len);
	if (!pixels)
		return;
	memset(&tcfg, 0, sizeof(tcfg));
	tcfg.struct_size = sizeof(tcfg);
	tcfg.width = width;
	tcfg.height = height;
	tcfg.format = RVG_PIXEL_FORMAT_BGRA8_UNORM;
	st = rvg_frame_target_create(s->device, &tcfg, &target);
	if (st != RVG_OK) {
		fprintf(stderr, "lantern: mode %ux%u frame target failed: %d (%s)\n",
		    width, height, (int)st, rvg_status_message(st));
		free(pixels);
		return;
	}
	if (s->target)
		rvg_frame_target_release(s->target);
	free(s->pixels);
	s->target = target;
	s->pixels = pixels;
	s->w = width;
	s->h = height;
	fprintf(stderr, "lantern: guest mode %ux%u -> KMS %ux%u (%s)\n",
	    width, height, g_kms.valid ? g_kms.w : 0,
	    g_kms.valid ? g_kms.h : 0, g_scale_fit ? "fit" : "stretch");
}

static void
sink_new_frame(void *ctx)
{
	struct rvg_sink *s = ctx;
	RvgFrame *frame = NULL;
	RvgStatus st;
	static unsigned long npresent;
	size_t row, len;

	if (!__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) || !s->pixels)
		return;
	if ((size_t)s->w > (SIZE_MAX / 4) / s->h)
		return;
	row = (size_t)s->w * 4;
	len = row * s->h;
	st = rvg_display_encode_frame(s->display, s->target, NULL, &frame);
	if (st != RVG_OK)
		return;
	st = rvg_frame_commit(frame);
	if (st == RVG_OK)
		st = rvg_frame_wait(frame);
	if (st == RVG_OK)
		st = rvg_frame_target_read_pixels(s->target, s->pixels,
		    row, len);
	rvg_frame_release(frame);
	if (st != RVG_OK)
		return;
	if (kms_present_guest(s->pixels, s->w, s->h) != 0)
		return;
	if (npresent++ < 8 || (npresent % 512) == 0)
		fprintf(stderr, "reims: present #%lu %ux%u -> KMS %ux%u\n",
		    npresent, s->w, s->h,
		    g_kms.valid ? g_kms.w : 0, g_kms.valid ? g_kms.h : 0);
}

static void
reims_probe(void)
{
	RvgDeviceConfig cfg;
	RvgDevice *dev = NULL;
	RvgStatus st;

	install_fault_handlers();
	rvg_log_set_handler(reims_log, NULL, RVG_LOG_INFO);
	fprintf(stderr, "reims: probe start\n");
	vk_setup_env();
	setenv("VK_LOADER_DEBUG", "all", 1);
	setenv("METAL2VULKAN_STANDARD_DEADLINE_SECS", "120", 1);
	fprintf(stderr, "reims: env set; rvg_device_create\n");
	memset(&cfg, 0, sizeof(cfg));
	cfg.struct_size = sizeof(cfg);
	cfg.display_port_count = 1;
	cfg.feature_level = 0;
	st = rvg_device_create(&cfg, &dev);
	fprintf(stderr, "reims: rvg_device_create -> %d (%s) dev=%p\n",
	    (int)st, rvg_status_message(st), (void *)dev);
	if (st != RVG_OK || !dev)
		return;
	/* A display whose presents render into a frame target we blit to the KMS
	 * scanout.  The device stays alive for the consumer loop. */
	{
		static struct rvg_sink sink;
		RvgDisplayConfig dcfg = {0};
		RvgDisplayCallbacks dcb = {0};
		RvgDisplay *disp = NULL;
		RvgFrameTargetConfig tcfg = {0};

		dcfg.struct_size = sizeof(dcfg);
		dcfg.serial_number = 1;
		dcfg.port = 0;
		dcfg.name = "lantern-service";
		dcfg.name_length = 15;
		display_size_mm(&dcfg.width_millimeters,
		    &dcfg.height_millimeters);
		dcb.struct_size = sizeof(dcb);
		dcb.ctx = &sink;
		dcb.mode_change = sink_mode_change;
		dcb.new_frame = sink_new_frame;
		dcfg.callbacks = &dcb;
		st = rvg_display_create(dev, &dcfg, &disp);
		fprintf(stderr, "reims: display_create -> %d (%s)\n",
		    (int)st, rvg_status_message(st));
		if (st != RVG_OK)
			return;
		tcfg.struct_size = sizeof(tcfg);
		tcfg.width = g_kms.valid ? g_kms.w : 1280;
		tcfg.height = g_kms.valid ? g_kms.h : 720;
		tcfg.format = RVG_PIXEL_FORMAT_BGRA8_UNORM;
		sink.display = disp;
		sink.device = dev;
		sink.w = tcfg.width;
		sink.h = tcfg.height;
		sink.pixels = malloc((size_t)sink.w * sink.h * 4);
		if (!sink.pixels ||
		    rvg_frame_target_create(dev, &tcfg, &sink.target) != RVG_OK) {
			fprintf(stderr, "reims: frame target failed\n");
			return;
		}
		__atomic_store_n(&sink.ready, 1, __ATOMIC_RELEASE);
		fprintf(stderr,
		    "reims: display + frame target %ux%u, KMS sink ready\n",
		    sink.w, sink.h);
	}
}

/* ---- Lantern mailbox consumer (Slice B) -------------------------------- */
/*
 * The co-located service owns the display path: Gatehouse traps XNU's Lantern
 * MMIO into a request in the shared mailbox, and the service answers it by
 * driving the same reims-vgpu model the host process used to.  The mailbox
 * and the guest RAM reims follows live in XNU's memory, outside the service's
 * own /memory window, so both are mapped through /dev/mem; Gatehouse
 * publishes their physical addresses under /chosen.
 */
static volatile struct lantern_mailbox *g_mailbox;

struct lantern_irq_ctx {
	uint32_t device;
};

static unsigned long g_reqs, g_irqs;
static unsigned long long now_ns(void);

static void
lantern_raise_irq(void *ctx, uint32_t vector)
{
	struct lantern_irq_ctx *irq = ctx;

	(void)vector;
	if (!g_mailbox)
		return;
	g_irqs++;
	if (g_irqs <= 12 || (g_irqs & 0xff) == 0)
		fprintf(stderr, "lantern: raise_irq #%lu dev=%u\n", g_irqs,
		    irq->device);
	__atomic_fetch_or(&g_mailbox->irq_pending,
	    irq->device == LANTERN_DEVICE_IOSFC ? LANTERN_IRQ_IOSFC :
	    LANTERN_IRQ_GFX, __ATOMIC_RELEASE);
	__asm__ volatile("dmb sy" ::: "memory");
}

static int
chosen_u64(const char *name, uint64_t *out)
{
	char path[256];
	uint8_t b[8];
	uint64_t v = 0;
	int fd, n, i;

	snprintf(path, sizeof(path),
	    "/sys/firmware/devicetree/base/chosen/%s", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, b, sizeof(b));
	close(fd);
	if (n != 8)
		return -1;
	for (i = 0; i < 8; i++)
		v = (v << 8) | b[i];	/* device-tree cells are big-endian */
	*out = v;
	return 0;
}

/*
 * Read an N-cell /chosen property.  Device-tree cells are big-endian, so the
 * raw property bytes are decoded here rather than memcpy'd.
 */
static int
chosen_cells(const char *name, uint32_t *cells, unsigned n)
{
	char path[256];
	uint8_t b[64];
	unsigned i;
	int fd, len;

	if (n * 4 > sizeof(b))
		return -1;
	snprintf(path, sizeof(path),
	    "/sys/firmware/devicetree/base/chosen/%s", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	len = read(fd, b, n * 4);
	close(fd);
	if (len != (int)(n * 4))
		return -1;
	for (i = 0; i < n; i++)
		cells[i] = ((uint32_t)b[i * 4] << 24) |
		    ((uint32_t)b[i * 4 + 1] << 16) |
		    ((uint32_t)b[i * 4 + 2] << 8) | b[i * 4 + 3];
	return 0;
}

/*
 * Record the firmware framebuffer published by Gatehouse.  The address is
 * wired to a mapping later, once the consumer has mapped the machine's RAM
 * from physical 0; this function only validates the /chosen property.
 */
static int
boot_fb_init(void)
{
	uint32_t c[5];

	if (chosen_cells("hackintarm,boot-fb", c, 5) != 0)
		return -1;
	g_boot_fb_pa = ((uint64_t)c[0] << 32) | c[1];
	if (!g_boot_fb_pa || !c[2] || !c[3] || !c[4])
		return -1;
	if (c[2] > 16384 || c[3] > 16384 || c[4] < (uint64_t)c[2] * 4 ||
	    (uint64_t)c[3] * c[4] > (uint64_t)1 << 32)
		return -1;
	g_boot_fb_w = c[2];
	g_boot_fb_h = c[3];
	g_boot_fb_pitch = c[4];
	g_boot_fb = 1;
	fprintf(stderr, "init: boot framebuffer 0x%llx %ux%u pitch %u\n",
	    (unsigned long long)g_boot_fb_pa, g_boot_fb_w, g_boot_fb_h,
	    g_boot_fb_pitch);
	return 0;
}

/* ---- xART keystore seed (the co-located host's role, docs/bringup.md) ---- */
/*
 * Gatehouse stamps a reserved window with XART_MAGIC and services the guest's
 * EAN entry points against it; partition 1 ("xrtP") must carry the guest's
 * persisted keystore blob or the root volume cannot unlock.  The host adapter
 * seeds that partition from a sidecar file and writes it back when the guest
 * marks it dirty; the co-located service does the same here, so no host is
 * needed.  The durable medium is a virtio-blk device (raw, no filesystem):
 * a header plus the partition-1 blob.  Writing it to the initramfs' tmpfs
 * would lose the seed on reboot and the volume could not unlock again.
 */
#define LXART_MAGIC     0x3130545354524158ull   /* "XARTST01" */
#define LXART_DIRTY_OFF 0x08u
#define LXART_LEN1_OFF  0x18u
#define LXART_PART_MAX  0x23000u
#define LXART_DATA1_OFF (0x20u + LXART_PART_MAX)
#define LXART_STATE_SIZE 0x48000u
/* On-disk layout of the durable device: magic, length, then the blob. */
#define LXART_DEV_MAGIC_OFF 0u
#define LXART_DEV_LEN_OFF   8u
#define LXART_DEV_DATA_OFF  16u

static volatile uint8_t *g_xart;
static const char *g_xart_seed_path = "/xart.state";   /* baked, read-only */
static const char *g_xart_dev_path = "/dev/vda";       /* durable backing */
static int g_xart_dev = -1;

static volatile uint8_t *xart_find(void *ram, uint64_t base, uint64_t bytes)
{
	uint64_t off;

	/*
	 * Scan the guest's DRAM window only.  Physical addresses below `base`
	 * are device/MMIO space, not RAM: on QEMU `virt` (the service shelf) an
	 * unimplemented hole there faults a /dev/mem mapping with SIGBUS, and
	 * even on the Apple machine nothing but DRAM can hold the window.
	 */
	for (off = base; off + 0x1000u <= bytes; off += 0x1000u) {
		if (*(volatile uint64_t *)((uint8_t *)ram + off) ==
		    LXART_MAGIC)
			return (volatile uint8_t *)((uint8_t *)ram + off);
	}
	return NULL;
}

static void xart_seed(volatile uint8_t *w)
{
	int fd;
	ssize_t n;

	/*
	 * Durable device first.  An empty or foreign image (fresh boot) has no
	 * magic, so it falls through to the blob baked into the initramfs.
	 */
	if (g_xart_dev >= 0) {
		uint64_t hdr[2];

		n = pread(g_xart_dev, hdr, sizeof(hdr), LXART_DEV_MAGIC_OFF);
		if (n == (ssize_t)sizeof(hdr) && hdr[0] == LXART_MAGIC &&
		    hdr[1] > 0 && hdr[1] <= LXART_PART_MAX) {
			n = pread(g_xart_dev, (void *)(w + LXART_DATA1_OFF),
			    (size_t)hdr[1], LXART_DEV_DATA_OFF);
			if (n == (ssize_t)hdr[1]) {
				*(volatile uint64_t *)(w + LXART_LEN1_OFF) = hdr[1];
				*(volatile uint64_t *)(w + LXART_DIRTY_OFF) = 0;
				fprintf(stderr, "lantern: xART seed loaded %llu "
				    "bytes from %s\n",
				    (unsigned long long)hdr[1], g_xart_dev_path);
				return;
			}
			fprintf(stderr, "lantern: xART: short read from %s\n",
			    g_xart_dev_path);
		} else {
			fprintf(stderr, "lantern: xART: no seed on %s (fresh)\n",
			    g_xart_dev_path);
		}
	}
	fd = open(g_xart_seed_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "lantern: xART: no seed (fresh keystore)\n");
		return;
	}
	n = read(fd, (void *)(w + LXART_DATA1_OFF), LXART_PART_MAX);
	close(fd);
	if (n <= 0)
		return;
	*(volatile uint64_t *)(w + LXART_LEN1_OFF) = (uint64_t)n;
	*(volatile uint64_t *)(w + LXART_DIRTY_OFF) = 0;
	fprintf(stderr, "lantern: xART seed loaded %zd bytes\n", n);
}

static void xart_persist(volatile uint8_t *w)
{
	uint64_t len, hdr[2];
	ssize_t wr;

	if (!*(volatile uint64_t *)(w + LXART_DIRTY_OFF))
		return;
	len = *(volatile uint64_t *)(w + LXART_LEN1_OFF);
	if (len > LXART_PART_MAX)
		len = LXART_PART_MAX;
	if (g_xart_dev < 0) {
		/*
		 * No durable medium: leave the window dirty so a save is
		 * retried if one appears, and never pretend tmpfs is durable.
		 */
		static int warned;

		if (!warned) {
			warned = 1;
			fprintf(stderr, "lantern: xART: dirty but no durable "
			    "device; not saved\n");
		}
		return;
	}
	hdr[0] = LXART_MAGIC;
	hdr[1] = len;
	wr = pwrite(g_xart_dev, hdr, sizeof(hdr), LXART_DEV_MAGIC_OFF);
	if (wr != (ssize_t)sizeof(hdr))
		goto fail;
	wr = pwrite(g_xart_dev, (const void *)(w + LXART_DATA1_OFF),
	    (size_t)len, LXART_DEV_DATA_OFF);
	if (wr != (ssize_t)len)
		goto fail;
	if (fsync(g_xart_dev) != 0)
		goto fail;
	*(volatile uint64_t *)(w + LXART_DIRTY_OFF) = 0;
	fprintf(stderr, "lantern: xART seed saved %llu bytes to %s\n",
	    (unsigned long long)len, g_xart_dev_path);
	return;
fail:
	fprintf(stderr, "lantern: xART: save to %s failed (%zd, %s)\n",
	    g_xart_dev_path, wr, strerror(errno));
}

static int
lantern_consumer_run(void)
{
	uint64_t mb_pa = 0, ram_base = 0, ram_size = 0, ram_top = 0;
	RvgIOSurfaceDevice *iosfc = NULL;
	RvgDevice *gfx = NULL;
	RvgDisplay *disp = NULL;
	struct lantern_irq_ctx gfx_irq = { LANTERN_DEVICE_GFX };
	struct lantern_irq_ctx ios_irq = { LANTERN_DEVICE_IOSFC };
	RvgIOSurfaceCallbacks ios_cb = { 0 };
	RvgIOSurfaceDeviceConfig ios_cfg = { 0 };
	RvgHostCallbacks gfx_cb = { 0 };
	RvgDeviceConfig gfx_cfg = { 0 };
	RvgMemoryRange range;
	RvgMemoryMap map;
	RvgMemoryRangeFile rfile;
	RvgStatus st;
	void *ram;
	int memfd;

	if (chosen_u64("lantern,mailbox", &mb_pa) ||
	    chosen_u64("lantern,ram-base", &ram_base) ||
	    chosen_u64("lantern,ram-size", &ram_size) ||
	    !mb_pa || !ram_size) {
		fprintf(stderr, "lantern: no mailbox published\n");
		return -1;
	}
	fprintf(stderr, "lantern: mailbox=0x%llx ram=0x%llx+0x%llx\n",
	    (unsigned long long)mb_pa, (unsigned long long)ram_base,
	    (unsigned long long)ram_size);

	install_fault_handlers();
	rvg_log_set_handler(reims_log, NULL, RVG_LOG_INFO);
	vk_setup_env();
	/* A WindowServer shader needs longer than metal2vulkan's fixed 20 s
	 * deadline to translate under emulation with a share of a core, and the
	 * translator ends the process when the deadline passes, so the service
	 * raises it (the build patches metal2vulkan to read this; see
	 * lantern/build-reims-aarch64.sh and service/patches/). */
	setenv("METAL2VULKAN_STANDARD_DEADLINE_SECS", "120", 1);

	/*
	 * Guest RAM is Normal write-back memory in XNU and in the service's
	 * own kernel, so the /dev/mem view must be too: a write-combined or
	 * Device mapping would not share XNU's caches (and Device memory
	 * forbids the unaligned accesses reims makes in guest structures).
	 * The service kernel classifies the Lantern DRAM window published in
	 * /chosen as Normal memory; MMIO outside it stays Device.
	 */
	memfd = open("/dev/mem", O_RDWR);
	if (memfd < 0) {
		perror("lantern: open /dev/mem");
		return -1;
	}
	/*
	 * Mirror the host's geometry exactly: map the whole machine RAM from
	 * physical 0, and give reims the range with physical_address 0 and
	 * host_address at physical 0.  The host maps its RAM file from offset 0
	 * and reims resolves a guest address g as host_address + g; mapping only
	 * the mailbox's managed window (from offset ram_base, physical_address
	 * ram_base) placed every reims access `ram_base` bytes high, writing its
	 * GPU memory into XNU's RAM and corrupting the root disk's virtio
	 * queues, so the boot device never appeared.
	 */
	if (ram_base + ram_size < ram_base) {
		fprintf(stderr, "lantern: RAM window overflows\n");
		return -1;
	}
	ram_top = ram_base + ram_size;
	/*
	 * reims gives each isolated task its own view of the guest's memory and
	 * requires every range to start and end on an Apple page (16 KiB).
	 * The service kernel uses 4 KiB pages, so a plain mmap() is only 4 KiB
	 * aligned.  Ask for the mapping at a fixed, 16 KiB-aligned address far
	 * above the process's own mappings; the address must be the *start* of
	 * the mapping, because reims resolves a guest address g to
	 * host_address + g (physical 0 is the mapping's first byte).
	 */
	{
		size_t span = (size_t)ram_top;
		uintptr_t hint;
		int tries;

		ram = MAP_FAILED;
		for (hint = 0x1000000000ULL, tries = 0; tries < 16;
		    hint += 0x40000000ULL, tries++) {
			void *m = mmap((void *)hint, span,
			    PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);

			if (m == MAP_FAILED)
				continue;
			if (((uintptr_t)m & 0x3fffu) != 0) {
				munmap(m, span);
				continue;
			}
			ram = m;
			break;
		}
		if (ram == MAP_FAILED) {
			perror("lantern: mmap guest RAM");
			return -1;
		}
	}
	fprintf(stderr, "lantern: ram at %p..%p (16k host=%d len=%d)\n", ram,
	    (void *)((uint8_t *)ram + ram_top),
	    ((uintptr_t)ram & 0x3fffu) == 0, (ram_top & 0x3fffu) == 0);
	if (mb_pa >= ram_top ||
	    (uint64_t)sizeof(struct lantern_mailbox) > ram_top - mb_pa) {
		fprintf(stderr, "lantern: mailbox outside RAM\n");
		return -1;
	}
	/*
	 * Use the Normal write-back guest-RAM view for the mailbox too.
	 * Gatehouse's EL2 stage-1 map makes the same pages Normal WB
	 * inner-shareable, so the atomics both sides perform on the mailbox
	 * are architecturally valid and coherent through the caches.
	 */
	g_mailbox = (volatile struct lantern_mailbox *)
	    ((uint8_t *)ram + mb_pa);
	if (g_mailbox->magic != LANTERN_MAILBOX_MAGIC) {
		fprintf(stderr, "lantern: bad magic 0x%llx\n",
		    (unsigned long long)g_mailbox->magic);
		return -1;
	}

	/*
	 * Map the boot framebuffer as the mirror source.  It is Normal memory
	 * because it lies in the Lantern DRAM window, the same cacheable view
	 * XNU draws through.
	 */
	if (g_boot_fb) {
		uint64_t need = (uint64_t)g_boot_fb_h * g_boot_fb_pitch;

		if (g_boot_fb_pa + need <= ram_top) {
			g_boot_fb_mem = (const uint8_t *)ram + g_boot_fb_pa;
			fprintf(stderr, "lantern: boot framebuffer mapped at "
			    "%p (0x%llx)\n", g_boot_fb_mem,
			    (unsigned long long)g_boot_fb_pa);
			/* The feed itself starts once the display exists:
			 * reims holds the framebuffer and gates it. */
		} else {
			fprintf(stderr, "lantern: boot framebuffer outside "
			    "RAM\n");
			g_boot_fb = 0;
		}
	}

	/* The xART window carries the guest's keystore; seed partition 1 before
	 * the guest reads it (as the host adapter did), then persist on dirty
	 * below.  The durable backing is the virtio-blk device, not tmpfs. */
	g_xart_dev = open(g_xart_dev_path, O_RDWR | O_CLOEXEC);
	if (g_xart_dev < 0)
		fprintf(stderr, "lantern: xART: no durable device %s (%s)\n",
		    g_xart_dev_path, strerror(errno));
	else
		fprintf(stderr, "lantern: xART: durable backing %s\n",
		    g_xart_dev_path);
	g_xart = xart_find(ram, ram_base, ram_top);
	if (g_xart) {
		uint64_t xart_pa = (uint64_t)((uint8_t *)g_xart -
		    (uint8_t *)ram);

		if (xart_pa + LXART_STATE_SIZE > ram_top) {
			fprintf(stderr, "lantern: xART: window at 0x%llx "
			    "extends past RAM\n",
			    (unsigned long long)xart_pa);
			g_xart = NULL;
		} else {
			/* Same Normal WB view as Gatehouse's EL2 map. */
			xart_seed(g_xart);
		}
	} else {
		fprintf(stderr, "lantern: xART: no window found\n");
	}

	range = (RvgMemoryRange){ 0, ram_top, ram };
	map = (RvgMemoryMap){ &range, 1 };
	/*
	 * physical_address 0 and file offset 0: the mapping starts at physical
	 * 0, exactly as the host's RAM-file mapping does, so reims resolves a
	 * guest address to the right host byte.
	 */
	rfile = (RvgMemoryRangeFile){ memfd, 0, 0 };

	ios_cb.struct_size = sizeof(ios_cb);
	ios_cb.ctx = &ios_irq;
	ios_cb.raise_interrupt = lantern_raise_irq;
	ios_cfg.struct_size = sizeof(ios_cfg);
	ios_cfg.memory_map = &map;
	ios_cfg.callbacks = &ios_cb;
	st = rvg_iosurface_device_create(&ios_cfg, &iosfc);
	fprintf(stderr, "lantern: iosfc create -> %d (%s)\n", (int)st,
	    rvg_status_message(st));
	if (st != RVG_OK)
		return -1;

	gfx_cb.struct_size = sizeof(gfx_cb);
	gfx_cb.ctx = &gfx_irq;
	gfx_cb.raise_interrupt = lantern_raise_irq;
	gfx_cfg.struct_size = sizeof(gfx_cfg);
	gfx_cfg.display_port_count = 1;
	gfx_cfg.feature_level = 0;
	gfx_cfg.use_iosurface_mapper = true;
	/*
	 * Isolate guest tasks other than task 0.  The arm64 driver needs the
	 * isolated-task semantics (argument buffers are offered only with
	 * isolation); without it the driver stops after the ABI handshake and
	 * never starts the GPU.  The path is kept and the crash in it is fixed
	 * rather than sidestepped.
	 */
	gfx_cfg.process_isolation = true;
	gfx_cfg.process_isolation_follows_guest = true;
	gfx_cfg.memory_map = &map;
	gfx_cfg.memory_files = &rfile;
	gfx_cfg.callbacks = &gfx_cb;
	/*
	 * The device creates its blit pipelines up front, and llvmpipe's
	 * JIT+translation has refused one (`BlitInRGB_2P_XR10_A8`,
	 * RoleTypeMismatch) on some boots and accepted it on others.  A fresh
	 * attempt is cheap next to losing the GPU (and so the display, and so
	 * WindowServer) for the whole boot, so retry a refusal a few times.
	 */
	for (int attempt = 0; attempt < 6; attempt++) {
		st = rvg_device_create(&gfx_cfg, &gfx);
		fprintf(stderr, "lantern: gfx create -> %d (%s) dev=%p "
		    "(attempt %d)\n", (int)st, rvg_status_message(st),
		    (void *)gfx, attempt + 1);
		if (st == RVG_OK)
			break;
		gfx = NULL;
		usleep(200000);
	}
	if (st != RVG_OK)
		return -1;

	{
		static struct rvg_sink sink;
		RvgDisplayConfig dcfg = { 0 };
		RvgDisplayCallbacks dcb = { 0 };
		RvgFrameTargetConfig tcfg = { 0 };
		RvgDisplayMode mode = { 0 };

		dcfg.struct_size = sizeof(dcfg);
		dcfg.serial_number = 1;
		dcfg.port = 0;
		dcfg.name = "lantern-service";
		dcfg.name_length = 15;
		display_size_mm(&dcfg.width_millimeters,
		    &dcfg.height_millimeters);
		dcb.struct_size = sizeof(dcb);
		dcb.ctx = &sink;
		dcb.mode_change = sink_mode_change;
		dcb.new_frame = sink_new_frame;
		dcfg.callbacks = &dcb;
		st = rvg_display_create(gfx, &dcfg, &disp);
		fprintf(stderr, "lantern: display create -> %d (%s)\n", (int)st,
		    rvg_status_message(st));
		if (st == RVG_OK) {
			/*
			 * Offer the guest the mode the KMS scanout is at.
			 * A guest that picks another size is still handled:
			 * the mode callback retargets the sink and the scaler
			 * fits it into the scanout (lantern_scale=fit) or
			 * stretches it (lantern_scale=stretch).
			 */
			mode.width = (uint16_t)(g_kms.valid ? g_kms.w : 1280);
			mode.height = (uint16_t)(g_kms.valid ? g_kms.h : 720);
			mode.refresh_rate_hz = 60.0;
			g_mode = mode;
			rvg_display_set_modes(disp, &mode, 1);
			fprintf(stderr, "lantern: offered mode %ux%u (%s)\n",
			    mode.width, mode.height,
			    g_scale_fit ? "fit" : "stretch");
			/*
			 * Hand reims the pre-present framebuffer (the one
			 * Gatehouse gave XNU): its early-console gate decides
			 * when the feed stops, monotonically, at the guest's
			 * own first present.  Until then the boot display
			 * stays on the scanout instead of a black frame.
			 */
			if (g_boot_fb_mem && g_boot_fb_pitch &&
			    rvg_display_set_early_fb(disp, g_boot_fb_mem,
			    g_boot_fb_pitch, g_boot_fb_w, g_boot_fb_h))
				fprintf(stderr, "lantern: early console "
				    "registered %ux%u pitch %u\n",
				    g_boot_fb_w, g_boot_fb_h, g_boot_fb_pitch);
			if (g_kms.valid && g_boot_fb_mem) {
				pthread_t t;

				if (pthread_create(&t, NULL,
				    boot_mirror_thread, disp) == 0)
					pthread_detach(t);
				else
					fprintf(stderr, "lantern: boot mirror "
					    "thread failed\n");
			}

			tcfg.struct_size = sizeof(tcfg);
			tcfg.width = mode.width;
			tcfg.height = mode.height;
			tcfg.format = RVG_PIXEL_FORMAT_BGRA8_UNORM;
			sink.display = disp;
			sink.device = gfx;
			sink.w = tcfg.width;
			sink.h = tcfg.height;
			sink.pixels = malloc((size_t)sink.w * sink.h * 4);
			if (!sink.pixels) {
				fprintf(stderr, "lantern: frame pixels alloc "
				    "failed\n");
			} else {
				st = rvg_frame_target_create(gfx, &tcfg,
				    &sink.target);
				if (st == RVG_OK) {
					__atomic_store_n(&sink.ready, 1,
					    __ATOMIC_RELEASE);
					fprintf(stderr, "lantern: frame target "
					    "%ux%u ready; presents will land "
					    "on the KMS scanout\n", sink.w,
					    sink.h);
				} else {
					fprintf(stderr, "lantern: frame target "
					    "failed: %d (%s)\n", (int)st,
					    rvg_status_message(st));
				}
			}
		}
	}

	/*
	 * A stress knob: `service_gfxloop=<n>` makes the consumer's exact
	 * device n more times before the mailbox is announced, so a fault that
	 * only some device configurations or heap layouts reach shows its rate
	 * without a whole guest boot each time.
	 */
	{
		unsigned loops = cmdline_u32("service_gfxloop", 0);
		unsigned k;

		for (k = 0; k < loops; k++) {
			RvgDevice *d2 = NULL;
			RvgStatus s2;

			fprintf(stderr, "lantern: gfx loop %u/%u\n", k + 1,
			    loops);
			s2 = rvg_device_create(&gfx_cfg, &d2);
			fprintf(stderr, "lantern: gfx loop %u -> %d (%s) "
			    "dev=%p\n", k + 1, (int)s2,
			    rvg_status_message(s2), (void *)d2);
		}
	}

	__atomic_store_n(&g_mailbox->host_ready, 1, __ATOMIC_RELEASE);
	fprintf(stderr, "lantern: consumer ready; host_ready=1, mailbox live\n");

	for (;;) {
		if (__atomic_load_n(&g_mailbox->state, __ATOMIC_ACQUIRE) ==
		    LANTERN_REQ_READY) {
			uint64_t value = g_mailbox->value;
			uint64_t off = g_mailbox->offset;
			uint64_t result = 0;
			uint32_t dev = g_mailbox->device;
			static int reoffers;

			/*
			 * The display was plugged in before XNU existed, so its
			 * mode-change interrupt had nowhere to go.  Offer the
			 * mode again once the guest's driver is actually ready
			 * to hear it: it writes FIFO_ENABLE when it is about to
			 * block on the FIFO, and it unmasks the display
			 * interrupt just before that.  Offering on the first
			 * request is too early -- that is the version probe,
			 * before the handler exists, so the notification is
			 * masked or consumed by nobody and the guest never
			 * links.  Repeat while the cursor still reads unlinked,
			 * in case one offer is still missed.
			 */
			if (dev == LANTERN_DEVICE_GFX && disp && reoffers < 8 &&
			    g_mailbox->write &&
			    ((off == 0x1000 && (uint32_t)value == 1u) ||
			     (off == 0x1014 && (uint32_t)value != 0u))) {
				RvgDisplayCoord c =
				    rvg_display_cursor_position(disp);

				if (c.x == 65535 && c.y == 65535) {
					reoffers++;
					rvg_display_set_modes(disp, &g_mode, 1);
					fprintf(stderr, "lantern: re-offered %ux%u "
					    "with the guest live (#%d, off=0x%llx)\n",
					    g_mode.width, g_mode.height, reoffers,
					    (unsigned long long)off);
				}
			}
			unsigned long long t0 = now_ns();

			g_reqs++;
			if (g_reqs <= 40)
				fprintf(stderr,
				    "lantern: req #%lu dev=%u wr=%u off=0x%llx val=0x%llx\n",
				    g_reqs, dev, g_mailbox->write,
				    (unsigned long long)off,
				    (unsigned long long)value);

			g_last_req[0] = dev;
			g_last_req[1] = g_mailbox->write;
			g_last_req[2] = (unsigned long)off;
			g_last_req[3] = (unsigned long)value;
			if (dev == LANTERN_DEVICE_GFX) {
				if (g_mailbox->write)
					rvg_device_mmio_write(gfx, off,
					    (uint32_t)value);
				else
					result = rvg_device_mmio_read(gfx, off);
			} else if (dev == LANTERN_DEVICE_IOSFC) {
				if (g_mailbox->write)
					rvg_iosurface_device_mmio_write(iosfc,
					    off, value);
				else
					result =
					    rvg_iosurface_device_mmio_read(iosfc,
					    off);
			}
			if (g_reqs <= 40)
				fprintf(stderr,
				    "lantern: req #%lu done in %lluns res=0x%llx\n",
				    g_reqs, now_ns() - t0,
				    (unsigned long long)result);
			g_mailbox->result = result;
			__asm__ volatile("dmb sy" ::: "memory");
			__atomic_store_n(&g_mailbox->state, LANTERN_REQ_DONE,
			    __ATOMIC_RELEASE);
		} else {
			struct timespec ts = { 0, 200000 };
			static unsigned long poll_n;

			if (g_xart)
				xart_persist(g_xart);
			if (disp && (poll_n++ % 5000ul) == 0) {
				uint64_t gp = 0, hp = 0;
				RvgDisplayCoord c;

				rvg_display_present_counts(disp, &gp, &hp);
				c = rvg_display_cursor_position(disp);
				fprintf(stderr, "lantern: guest_presents=%llu "
				    "host=%llu linked=%d mode=%ux%u\n",
				    (unsigned long long)gp,
				    (unsigned long long)hp,
				    !(c.x == 65535 && c.y == 65535),
				    g_kms.w, g_kms.h);
			}
			nanosleep(&ts, NULL);
		}
	}
	return 0;
}

static unsigned int
rss_kib(void)
{
	char buf[256];
	unsigned long pages = 0;
	int fd, n;

	fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	if (sscanf(buf, "%lu", &pages) != 1)
		return 0;
	return (unsigned int)(pages * 4);	/* 4 KiB pages on this target */
}

static unsigned long long
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long long)ts.tv_sec * 1000000000ull +
	    (unsigned long long)ts.tv_nsec;
}

static void *
counters_thread(void *arg)
{
	struct service_counters c;

	(void)arg;
	memset(&c, 0, sizeof(c));
	c.magic = SERVICE_COUNTERS_MAGIC;
	c.version = SERVICE_COUNTERS_VERSION;
	c.struct_size = sizeof(c);
	for (;;) {
		c.rss_kib = rss_kib();
		c.uptime_ns = now_ns();
		fprintf(stderr,
		    "service-counters {\"uptime_ns\":%llu,\"wakeups\":%llu,"
		    "\"frames\":%llu,\"submits\":%llu,\"p99_ns\":%llu,"
		    "\"p999_ns\":%llu,\"rss_kib\":%u,\"magic\":\"%llx\"}\n",
		    (unsigned long long)c.uptime_ns,
		    (unsigned long long)c.wakeups,
		    (unsigned long long)c.frames,
		    (unsigned long long)c.submits,
		    (unsigned long long)c.submit_p99_ns,
		    (unsigned long long)c.submit_p999_ns, c.rss_kib,
		    (unsigned long long)c.magic);
		sleep(1);
	}
	return NULL;
}

/* Start the counters reporter in the background so enabling counters does
 * not stop the GPU consumer from running. */
static void
counters_start(void)
{
	pthread_t t;

	if (pthread_create(&t, NULL, counters_thread, NULL) == 0)
		pthread_detach(t);
	else
		fprintf(stderr, "init: counters thread failed\n");
}

/* reims maps guest memory in 4 KiB views; the kernel's default
 * vm.max_map_count (65530) refuses past ~191 MiB of them, which is far below
 * the guest's RAM.  Without /dev/udmabuf (not built here) this is the knob. */
static void
raise_max_map_count(void)
{
	int fd = open("/proc/sys/vm/max_map_count", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		(void)write(fd, "2097152", 7);
		close(fd);
	}
}

int
main(void)
{
	// The console is a serial line; unbuffered so the log arrives live.
	setvbuf(stdout, 0, _IONBF, 0);
	setvbuf(stderr, 0, _IONBF, 0);

	// Catch a fault anywhere (KMS, llvmpipe, reims) before it can take the
	// whole service -- and with it the mailbox consumer -- down silently.
	install_fault_handlers();

	fprintf(stderr, "init: service starting\n");

	// devtmpfs: the kernel mounts it itself when CONFIG_DEVTMPFS_MOUNT=y, but
	// mount it here too so the service does not depend on the initramfs
	// carrying a /dev directory.
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, "");

	// /proc carries the kernel command line and this process's RSS, which the
	// runtime-gate counters read.
	mkdir("/proc", 0755);
	mount("proc", "/proc", "proc", 0, "");
	raise_max_map_count();

	// /sys exposes the device tree at /sys/firmware/devicetree/base, which is
	// where the mailbox Gatehouse publishes lives.  /proc/device-tree is only
	// a symlink into it, so that symlink dangles unless sysfs is mounted --
	// the reason the consumer used to report "no mailbox published".
	mkdir("/sys", 0755);
	mount("sysfs", "/sys", "sysfs", 0, "");
	parse_display_options();

	/*
	 * metal2vulkan's default pipeline wait is bounded: when its deadline
	 * passes, a draw or dispatch whose pipeline the driver is still making
	 * is dropped, and the frame it was part of reaches the scanout with
	 * holes where those draws should be.  Under lavapipe (and under TCG on
	 * a share of a core) a pipeline can still be compiling long after that
	 * deadline, so the service asks the runtime for its exact wait: every
	 * draw waits for its pipeline, and a presented frame is whole.  The
	 * cost is that the guest's FIFO waits with it, which is the right
	 * trade for a boot that must not show torn output.  `service_exact=`
	 * overrides this (for example `all`) for software-driver diagnosis.
	 */
	if (!getenv("REIMS_VGPU_EXACT")) {
		char exact[64];

		if (cmdline_value("service_exact", exact, sizeof(exact)) &&
		    exact[0])
			setenv("REIMS_VGPU_EXACT", exact, 1);
		else
			setenv("REIMS_VGPU_EXACT", "pipeline_waits", 1);
	}

	/*
	 * The service always owns the KMS scanout.  If Gatehouse published the
	 * firmware framebuffer, it becomes the source the mirror thread copies
	 * into KMS until reims presents; otherwise KMS is the whole display
	 * path, as on bare metal.
	 */
	(void)boot_fb_init();
	g_card = open_display_card();
	if (g_card < 0) {
		perror("open /dev/dri/card*");
	} else if (modeset_pattern() == 0) {
		fprintf(stderr, "init: display owned; service idle\n");
	}

	/*
	 * A stress knob: `service_reims=<n>` runs the probe n times back to
	 * back, so a fault that only some heap layouts reach shows its rate
	 * without waiting for a whole guest boot each time.
	 */
	{
		unsigned probes = cmdline_u32("service_reims", 0);
		unsigned k;

		for (k = 0; k < probes; k++) {
			fprintf(stderr, "init: reims probe %u/%u\n", k + 1,
			    probes);
			reims_probe();
		}
	}

	if (counters_enabled())
		counters_start();

	/*
	 * Slice B: when Gatehouse published Lantern's mailbox in /chosen and
	 * the host consumer is disabled, the service answers XNU's Lantern
	 * MMIO itself and presents the guest's frames through KMS.  Runs
	 * forever while the mailbox is live.
	 */
	if (cmdline_has("lantern_mailbox=1"))
		(void)lantern_consumer_run();

	// The service has no other work: park.  On real metal this loop becomes
	// the doorbell wait (WFI) that Trestle wakes on a frame submit.
	for (;;)
		pause();
	return 0;
}
