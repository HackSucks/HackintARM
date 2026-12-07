// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors
//
// service/init.c - the co-located GPU service, first slice.
//
// This is the service as it runs on QEMU `virt`: PID 1, one static musl
// binary, no shell and no init system.  It opens the target's display path
// (virtio-gpu) through KMS and scans out a test pattern, which is the whole
// point of this slice -- it proves the service can own scanout on a target the
// way it will own the physical panel on real metal.  The Lantern transport and
// the reims-vgpu backend attach to this same /init next.
//
// It talks to DRM with raw ioctls: there is no libdrm in the service image,
// only the kernel's uapi headers.  Everything here is the minimum a KMS client
// needs -- get resources, pick a connected connector, create a dumb buffer,
// map it, add an fb, set the CRTC -- and nothing that would grow the image.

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
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

static int g_card = -1;

static int
dr_ioctl(unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(g_card, req, arg);
	} while (r == -1 && errno == EINTR);
	return r;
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
		for (j = 0; j < conn.count_modes && j < 128; j++) {
			if (modes[j].hdisplay == 1280 &&
			    modes[j].vdisplay == 720) {
				pick = j;
				break;
			}
		}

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
		dr_ioctl(DRM_IOCTL_MODE_DIRTYFB, &fbc);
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

int
main(void)
{
	// The console is a serial line; unbuffered so the log arrives live.
	setvbuf(stdout, 0, _IONBF, 0);
	setvbuf(stderr, 0, _IONBF, 0);

	fprintf(stderr, "init: service starting\n");

	// devtmpfs: the kernel mounts it itself when CONFIG_DEVTMPFS_MOUNT=y, but
	// mount it here too so the service does not depend on the initramfs
	// carrying a /dev directory.
	mkdir("/dev", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, "");

	g_card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (g_card < 0) {
		// The DRM node can appear a moment after init starts.
		int tries;

		for (tries = 0; tries < 50 && g_card < 0; tries++) {
			usleep(100000);
			g_card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		}
	}
	if (g_card < 0) {
		perror("open /dev/dri/card0");
	} else if (modeset_pattern() == 0) {
		fprintf(stderr, "init: display owned; service idle\n");
	}

	// The service has no work yet: park.  On real metal this loop becomes the
	// doorbell wait (WFI) that Trestle wakes on a frame submit.
	for (;;)
		pause();
	return 0;
}
