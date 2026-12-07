/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */
/*
 * service/counters.h - the co-located service's counter page.
 *
 * The boot harness reads these counters to enforce the runtime gates in
 * docs/lantern-service.md (idle wakeups, RSS, frame-submit p99).  The page is
 * plain, fixed-width data so both the guest and a host-side reader agree on
 * the bytes.  On a target the page is published where the hypervisor can map
 * it (a reserved region the device tree names); on the QEMU development shelf
 * the service also prints one `service-counters {...}` line per interval so the
 * gates can be checked from the serial log with no shared mapping.
 */
#ifndef SERVICE_COUNTERS_H
#define SERVICE_COUNTERS_H

#include <stdint.h>

#define SERVICE_COUNTERS_MAGIC   0x53434e5431ull	/* "SCNT1" */
#define SERVICE_COUNTERS_VERSION 1u

struct service_counters {
	uint64_t magic;
	uint32_t version;
	uint32_t struct_size;

	/* Idle: the service parks in pause(); a wake is one trip through the
	 * doorbell/wake loop.  A correctly idle service accumulates none. */
	uint64_t wakeups;

	/* Frames: submitted, and the p99/p99.9 submit latency in ns.  Zero on
	 * a target (the QEMU shelf) that has no submit path. */
	uint64_t frames;
	uint64_t submits;
	uint64_t submit_p99_ns;
	uint64_t submit_p999_ns;

	/* Service RSS in KiB, sampled when the line is printed. */
	uint32_t rss_kib;
	uint32_t _pad;

	/* CLOCK_MONOTONIC at the last update. */
	uint64_t uptime_ns;
} __attribute__((packed));

#endif /* SERVICE_COUNTERS_H */