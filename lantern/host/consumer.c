/* SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <reims_vgpu.h>
#include "consumer.h"
#include "input.h"
#include "lantern_version.h"

static volatile sig_atomic_t stopping;
/*
 * Per-write MMIO tracing is off by default: the guest writes the GPU's FIFO
 * doorbell in a tight loop (tens of thousands of writes), and a line each is
 * pure log cost.  Set LANTERN_TRACE=1 to see every write.
 */
static int lantern_trace;
struct irq_context {
	const struct lantern_host_transport *transport;
	uint32_t device;
};
static void stop(int sig) { (void)sig; stopping = 1; }

/* The paravirtual window's input goes into QEMU's USB tablet/keyboard. */
static void win_pointer(void *ctx, uint16_t x, uint16_t y, uint16_t width,
			uint16_t height, uint32_t buttons)
{
	(void)ctx;
	lantern_input_pointer(x, y, width, height, buttons);
}

static void win_key(void *ctx, uint16_t usage, bool down)
{
	(void)ctx;
	lantern_input_key(usage, down ? 1 : 0);
}

static void win_close(void *ctx)
{
	(void)ctx;
	stopping = 1;
}

/* ---- readback sink ----------------------------------------------------- */
/*
 * With LANTERN_SINK=/path/frame.ppm set, each guest present is encoded into a
 * frame target and read back on the CPU, then written as a P6 PPM.  This is
 * the scanout sink the co-located service owns on real metal: it reads the
 * frame the guest presented without needing the host's window, so it works on
 * a machine with no GPU-backed display (a headless compositor cannot accept a
 * Vulkan swapchain, so the window path alone stays black).
 */
struct sink {
	RvgDisplay *display;
	RvgFrameTarget *target;
	uint32_t width, height;
	unsigned char *pixels;
	const char *path;
	int ready;
};

static void
sink_new_frame(void *ctx)
{
	struct sink *s = ctx;
	RvgFrame *frame = NULL;
	RvgStatus st;
	char tmp[512];
	FILE *f;

	if (!__atomic_load_n(&s->ready, __ATOMIC_ACQUIRE) || !s->path)
		return;
	st = rvg_display_encode_frame(s->display, s->target, NULL, &frame);
	if (st != RVG_OK)
		return;
	st = rvg_frame_commit(frame);
	if (st == RVG_OK)
		st = rvg_frame_wait(frame);
	if (st == RVG_OK)
		st = rvg_frame_target_read_pixels(s->target, s->pixels,
		    (size_t)s->width * 4, (size_t)s->width * s->height * 4);
	rvg_frame_release(frame);
	if (st != RVG_OK)
		return;

	if (snprintf(tmp, sizeof(tmp), "%s.tmp", s->path) >= (int)sizeof(tmp))
		return;
	f = fopen(tmp, "wb");
	if (!f)
		return;
	if (fprintf(f, "P6\n%u %u\n255\n", s->width, s->height) < 0) {
		fclose(f);
		remove(tmp);
		return;
	}
	{
		size_t npix = (size_t)s->width * s->height;
		size_t bytes = npix * 3;
		unsigned char *rgb;
		size_t i, wrote = 0;
		int ok = 1;

		if (npix == 0 || bytes / 3 != npix) {
			fclose(f);
			remove(tmp);
			return;
		}
		rgb = malloc(bytes);
		if (!rgb) {
			fclose(f);
			remove(tmp);
			return;
		}
		for (i = 0; i < npix; i++) {
			rgb[i * 3 + 0] = s->pixels[i * 4 + 2]; /* R (BGRA8) */
			rgb[i * 3 + 1] = s->pixels[i * 4 + 1]; /* G */
			rgb[i * 3 + 2] = s->pixels[i * 4 + 0]; /* B */
		}
		wrote = fwrite(rgb, 1, bytes, f);
		free(rgb);
		if (wrote != bytes) {
			fprintf(stderr,
			    "lantern-host: sink short write %zu/%zu (%ux%u)\n",
			    wrote, bytes, s->width, s->height);
			ok = 0;
		}
		if (fflush(f) != 0)
			ok = 0;
		if (fsync(fileno(f)) != 0)
			ok = 0;
		if (fclose(f) != 0)
			ok = 0;
		if (!ok) {
			remove(tmp);
			return;
		}
		if (rename(tmp, s->path) != 0) {
			perror("lantern-host: sink rename");
			remove(tmp);
		}
	}
}

static void log_line(void *ctx, RvgLogLevel level, const char *target,
		     size_t target_length, const char *message,
		     size_t message_length)
{
	(void)ctx;
	fprintf(stderr, "rvg[%u] %.*s: %.*s\n", level,
		(int)target_length, target, (int)message_length, message);
}

static unsigned long irq_raised[2];
static unsigned char seen_rd[2][0x20000 / 8];
static unsigned char seen_wr[2][0x20000 / 8];
static unsigned long probe_reads[0x40];

static void note_access(uint32_t device, int write, uint64_t offset, uint64_t value)
{
	unsigned char *seen = (write ? seen_wr : seen_rd)[device];
	const char *dev = device == LANTERN_DEVICE_GFX ? "gfx" : "ios";
	unsigned long i;
	unsigned char b;

	if (offset >= 0x20000) {
		fprintf(stderr, "lantern-host: %s %s off %#llx large = %#llx\n",
			dev, write ? "wr" : "rd",
			(unsigned long long)offset, (unsigned long long)value);
		return;
	}
	i = (unsigned long)(offset >> 3);
	b = (unsigned char)(1u << (offset & 7));
	if (!(seen[i] & b)) {
		seen[i] |= b;
		fprintf(stderr, "lantern-host: %s %s off %#llx first = %#llx\n",
			dev, write ? "wr" : "rd",
			(unsigned long long)offset, (unsigned long long)value);
	}
}

static void raise_irq(void *ctx, uint32_t vector)
{
	const struct irq_context *irq = ctx;
	unsigned long n = __atomic_add_fetch(&irq_raised[irq->device], 1,
					     __ATOMIC_RELAXED);
	if (n <= 64)
		fprintf(stderr, "lantern-host: raise_irq device=%u vector=%u #%lu\n",
			irq->device, vector, n);
	__atomic_fetch_or(&irq->transport->mailbox->irq_pending,
			  irq->device == LANTERN_DEVICE_IOSFC ?
			  LANTERN_IRQ_IOSFC : LANTERN_IRQ_GFX,
			  __ATOMIC_RELEASE);
}

int lantern_host_consume(const struct lantern_host_transport *transport)
{
	RvgHostCallbacks gfx_callbacks = {0};
	RvgIOSurfaceCallbacks iosfc_callbacks = {0};
	RvgDeviceConfig gfx_config = {0};
	RvgIOSurfaceDeviceConfig iosfc_config = {0};
	RvgWindowConfig window_config = {0};
	RvgWindowCallbacks win_cb = {0};
	RvgDisplayConfig display_config = {0};
	RvgDisplayCallbacks disp_cb = {0};
	struct sink sink = {0};
	RvgDevice *gfx = NULL;
	RvgIOSurfaceDevice *iosfc = NULL;
	RvgDisplay *display = NULL;
	struct timespec pause = {0, 100000};
	RvgStatus status;
	struct irq_context gfx_irq = {transport, LANTERN_DEVICE_GFX};
	struct irq_context iosfc_irq = {transport, LANTERN_DEVICE_IOSFC};
	uint32_t last_fifo_read = UINT32_MAX;
	uint64_t last_guest_presents = 0;
	time_t last_present_poll = 0;
	time_t last_status = 0;
	unsigned long requests = 0;
	int result = 1;

	if (!transport || !transport->mailbox || !transport->memory_map ||
	    !transport->memory_files)
		return 2;
	lantern_trace = getenv("LANTERN_TRACE") != NULL;
	lantern_input_init(getenv("QMP_SOCK"));
	signal(SIGINT, stop);
	signal(SIGTERM, stop);
	/* The library's own trace channel is quiet unless LANTERN_TRACE is set:
	 * at RVG_LOG_TRACE the Rust side formats a line for every GPU operation,
	 * which is pure overhead during bring-up. */
	rvg_log_set_handler(log_line, NULL,
			    lantern_trace ? RVG_LOG_TRACE : RVG_LOG_WARN);

	iosfc_callbacks.struct_size = sizeof(iosfc_callbacks);
	iosfc_callbacks.ctx = &iosfc_irq;
	iosfc_callbacks.raise_interrupt = raise_irq;
	iosfc_config.struct_size = sizeof(iosfc_config);
	iosfc_config.memory_map = transport->memory_map;
	iosfc_config.callbacks = &iosfc_callbacks;
	status = rvg_iosurface_device_create(&iosfc_config, &iosfc);
	if (status != RVG_OK) {
		fprintf(stderr, "lantern-host: create IOSurface: %s\n",
			rvg_status_message(status));
		goto done;
	}

	gfx_callbacks.struct_size = sizeof(gfx_callbacks);
	gfx_callbacks.ctx = &gfx_irq;
	gfx_callbacks.raise_interrupt = raise_irq;
	gfx_config.struct_size = sizeof(gfx_config);
	gfx_config.display_port_count = 1;
	gfx_config.feature_level = 0;
	gfx_config.use_iosurface_mapper = true;
	/*
	 * Apple's arm64 GPU driver makes a user task only through the
	 * isolated-task service: in-process there is no writable cursor for
	 * the task's info replies, and the guest waits forever for the task
	 * handshake.  QEMU's apple-gfx-pci sets both of these, and with
	 * process_isolation_follows_guest a task is isolated exactly when the
	 * guest has given the IOSurface mapper a descriptor table, which its
	 * arm64 mapper driver does before the GPU driver makes a task.
	 */
	gfx_config.process_isolation = true;
	gfx_config.process_isolation_follows_guest = true;
	gfx_config.memory_map = transport->memory_map;
	gfx_config.memory_files = transport->memory_files;
	gfx_config.callbacks = &gfx_callbacks;
	status = rvg_device_create(&gfx_config, &gfx);
	if (status != RVG_OK) {
		fprintf(stderr, "lantern-host: create GPU: %s\n",
			rvg_status_message(status));
		goto done;
	}

	window_config.struct_size = sizeof(window_config);
	window_config.flags = RVG_WINDOW_MATCH_HOST_SCREEN;
	win_cb.struct_size = sizeof(win_cb);
	win_cb.pointer = win_pointer;
	win_cb.key = win_key;
	win_cb.close = win_close;
	window_config.callbacks = &win_cb;
	/* The reference wiring offers 1920x1080 first.  Under TCG the guest's
	 * WindowServer burns most of its CPU painting pixels, and both the guest
	 * and the host pay per pixel, so a bring-up may offer a smaller mode:
	 * LNT_MODE=WxH (e.g. 1280x720). */
	window_config.mode_width = 1920;
	window_config.mode_height = 1080;
	{
		const char *mode = getenv("LNT_MODE");
		unsigned w = 0, h = 0;

		if (mode && sscanf(mode, "%ux%u", &w, &h) == 2 &&
		    w > 0 && w <= 0xffffu && h > 0 && h <= 0xffffu) {
			window_config.mode_width = (uint16_t)w;
			window_config.mode_height = (uint16_t)h;
			fprintf(stderr, "lantern-host: guest mode %ux%u\n", w, h);
		}
	}
	display_config.struct_size = sizeof(display_config);
	display_config.serial_number = 1;
	display_config.port = 0;
	display_config.name = LANTERN_WINDOW_TITLE;
	display_config.name_length = sizeof(LANTERN_WINDOW_TITLE) - 1;
	/* QEMU's apple-gfx uses a 400x300 mm panel; a window adopts the screen's. */
	display_config.width_millimeters = 400.0;
	display_config.height_millimeters = 300.0;
	sink.path = getenv("LANTERN_SINK");
	if (sink.path) {
		disp_cb.struct_size = sizeof(disp_cb);
		disp_cb.ctx = &sink;
		disp_cb.new_frame = sink_new_frame;
		display_config.callbacks = &disp_cb;
	}
	display_config.window = &window_config;
	status = rvg_display_create(gfx, &display_config, &display);
	if (status != RVG_OK)
		fprintf(stderr, "lantern-host: create display: %s (headless mode)\n",
			rvg_status_message(status));
	else
		fprintf(stderr, "lantern-host: display created (windowed)\n");

	if (sink.path && display) {
		RvgFrameTargetConfig tcfg = {0};

		tcfg.struct_size = sizeof(tcfg);
		tcfg.width = window_config.mode_width;
		tcfg.height = window_config.mode_height;
		tcfg.format = RVG_PIXEL_FORMAT_BGRA8_UNORM;
		sink.width = tcfg.width;
		sink.height = tcfg.height;
		sink.display = display;
		sink.pixels = malloc((size_t)sink.width * sink.height * 4);
		if (sink.pixels &&
		    rvg_frame_target_create(gfx, &tcfg, &sink.target) == RVG_OK) {
			__atomic_store_n(&sink.ready, 1, __ATOMIC_RELEASE);
			fprintf(stderr,
			    "lantern-host: readback sink -> %s (%ux%u PPM)\n",
			    sink.path, sink.width, sink.height);
		} else {
			fprintf(stderr, "lantern-host: readback sink setup failed\n");
			free(sink.pixels);
			sink.pixels = NULL;
		}
	}

	/*
	 * Both devices exist now, so the guest may talk to us.  This is the
	 * last field it waits on; publish it with release so the devices'
	 * state is visible before the first request arrives.
	 */
	__atomic_store_n(&transport->mailbox->host_ready, 1, __ATOMIC_RELEASE);
	{
		char lver[8];

		fprintf(stderr,
			"lantern-host: Lantern %s (%s, built %s %s) "
			"consuming guest MMIO and FIFO requests\n",
			lantern_version_string(lver), LANTERN_COMPILER,
			LANTERN_BUILD_DATE, LANTERN_BUILD_TIME);
	}
	while (!stopping) {
		volatile struct lantern_mailbox *mailbox = transport->mailbox;
		if (__atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) ==
		    LANTERN_REQ_READY) {
			uint64_t value = mailbox->value;
			uint64_t offset = mailbox->offset;
			uint64_t result_value = 0;
			uint32_t device = mailbox->device;
			uint32_t write = mailbox->write;
			struct timespec t0, t1;

			clock_gettime(CLOCK_MONOTONIC, &t0);
			requests++;

			if (device == LANTERN_DEVICE_GFX) {
				if (write) {
					if (lantern_trace &&
					    offset >= 0x1000 && offset <= 0x103c)
						fprintf(stderr,
							"lantern-host: gfx  wr %#04"
							PRIx64 " = %#"
							PRIx64 "\n", offset,
							value);
					rvg_device_mmio_write(gfx, offset,
							     (uint32_t)value);
					note_access(device, 1, offset, value);
				} else {
					result_value = rvg_device_mmio_read(gfx, offset);
					note_access(device, 0, offset, result_value);
					/*
					 * FIFO_READ is the guest's completion
					 * counter.  Print it only when it
					 * moves, so a stalled ring is
					 * obvious without flooding the log.
					 */
					if (offset == 0x100c &&
					    result_value != last_fifo_read) {
						last_fifo_read = result_value;
						fprintf(stderr,
							"lantern-host: fifo read %#"
							PRIx64 "\n",
							result_value);
					}
					/*
					 * The display interrupt bits are the
					 * guest's mode-change/present-complete
					 * source; log the value answered so a
					 * missed connect is visible.
					 */
					if ((offset == 0x1014 || offset == 0x1018) &&
					    probe_reads[offset == 0x1014 ? 0 : 1] < 128) {
						probe_reads[offset == 0x1014 ? 0 : 1]++;
						fprintf(stderr,
							"lantern-host: gfx rd off %#llx = %#llx\n",
							(unsigned long long)offset,
							(unsigned long long)result_value);
					}
				}
			} else if (device == LANTERN_DEVICE_IOSFC) {
				if (write) {
					rvg_iosurface_device_mmio_write(iosfc,
								       offset, value);
					note_access(device, 1, offset, value);
				} else {
					result_value = rvg_iosurface_device_mmio_read(
						iosfc, offset);
					note_access(device, 0, offset, result_value);
				}
			} else {
				fprintf(stderr, "lantern-host: invalid device %u\n", device);
			}
			clock_gettime(CLOCK_MONOTONIC, &t1);
			{
				long ms = (t1.tv_sec - t0.tv_sec) * 1000L +
					  (t1.tv_nsec - t0.tv_nsec) / 1000000L;
				/* The guest used to abandon the host after 2 s. */
				if (ms >= 250)
					fprintf(stderr,
						"lantern-host: SLOW %s %s off %#llx took %ld ms\n",
						device == LANTERN_DEVICE_GFX ? "gfx" : "ios",
						write ? "wr" : "rd",
						(unsigned long long)offset, ms);
			}
			mailbox->result = result_value;
			__atomic_store_n(&mailbox->state, LANTERN_REQ_DONE,
					 __ATOMIC_RELEASE);
		} else {
			/*
			 * 1 Hz status.  guest = the guest's presents, host =
			 * the host's encodes of a new frame.  By the library's
			 * own accounting host can lead guest by at most one, so
			 * the pair says which side of the present is missing.
			 * "linked" is false until the guest has linked the
			 * display (its cursor reads 65535,65535 before that).
			 */
			struct timespec now;

			clock_gettime(CLOCK_MONOTONIC, &now);
			if (now.tv_sec != last_status) {
				uint64_t g = 0, h = 0;
				int linked = 0;

				last_status = now.tv_sec;
				if (display) {
					RvgDisplayCoord c;

					rvg_display_present_counts(display, &g, &h);
					c = rvg_display_cursor_position(display);
					linked = !(c.x == 65535 && c.y == 65535);
				}
				if (g != last_guest_presents || (now.tv_sec % 10) == 0)
					fprintf(stderr,
						"lantern-host: status requests=%lu guest=%" PRIu64
						" host=%" PRIu64 " linked=%d irq(gfx=%lu ios=%lu)\n",
						requests, g, h, linked,
						irq_raised[LANTERN_DEVICE_GFX],
						irq_raised[LANTERN_DEVICE_IOSFC]);
				last_guest_presents = g;
			}
			(void)last_present_poll;
			nanosleep(&pause, NULL);
		}
	}
	result = 0;

done:
	__atomic_store_n(&transport->mailbox->host_ready, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&sink.ready, 0, __ATOMIC_RELEASE);
	if (sink.target)
		rvg_frame_target_release(sink.target);
	free(sink.pixels);
	if (display)
		rvg_display_release(display);
	if (gfx)
		rvg_device_release(gfx);
	if (iosfc)
		rvg_iosurface_device_release(iosfc);
	return result;
}
