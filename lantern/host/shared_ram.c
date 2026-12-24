/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 HackintARM contributors */

/*
 * lantern/host/shared_ram.c - the QEMU shared-file adapter.
 *
 * QEMU's memory-backend-file,share=on hands the guest's RAM to the host as a
 * plain shared file whose byte 0 is the guest's first physical byte.  This
 * adapter maps it, finds Gatehouse's mailbox by its magic, and hands the
 * consumer the guest's DRAM window and the mailbox.
 *
 * Nothing here knows a RAM base or a capacity: the mailbox carries both, so
 * the same binary works with -m 1G or -m 8G, and a different machine only
 * needs a different adapter that maps its own guest RAM (a hypervisor
 * mapping, a shared-memory object, or a bare-metal host's window) and calls
 * lantern_host_consume() with the same mailbox.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <pthread.h>
#include "consumer.h"

static volatile sig_atomic_t stopping;
static void stop(int sig) { (void)sig; stopping = 1; }

/*
 * The xART host-state window (mirrors gatehouse/include/gh.h).  Gatehouse
 * stamps the magic at boot; the window rides in the guest RAM file, so we find
 * it by scanning for the magic.  This adapter keeps one durable seed blob
 * (partition 1, "xrtP") in a sidecar file so the guest's keystore state
 * survives a guest reboot; on real metal the co-located service does the same
 * against the target's block device.
 */
#define XART_MAGIC        0x3130545354524158ull	/* "XARTST01" */
#define XART_DIRTY_OFF    0x08u
#define XART_LEN_OFF      0x10u
#define XART_PART_MAX     0x23000u
#define XART_PART1_OFF    (0x20u + XART_PART_MAX)

static unsigned char *g_xart_base;
static char g_xart_path[4096];

static unsigned char *
find_xart_window(void *ram, uint64_t ram_bytes)
{
	const uint64_t magic = XART_MAGIC;
	uint64_t off;

	for (off = 0; off + 0x1000u <= ram_bytes; off += 0x1000u) {
		unsigned char *p = (unsigned char *)ram + off;

		if (memcmp(p, &magic, sizeof(magic)) == 0)
			return p;
	}
	return NULL;
}

static ssize_t
read_upto(int fd, void *buf, size_t cap)
{
	size_t total = 0;

	while (total < cap) {
		ssize_t n = read(fd, (char *)buf + total, cap - total);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			break;
		total += (size_t)n;
	}
	return (ssize_t)total;
}

static int
write_all(int fd, const void *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, (const char *)buf + off, len - off);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static void
xart_seed_from_file(void)
{
	uint64_t len;
	ssize_t n;
	int fd;

	fd = open(g_xart_path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;			/* first boot: nothing saved yet */
	n = read_upto(fd, g_xart_base + XART_PART1_OFF, XART_PART_MAX);
	close(fd);
	if (n <= 0)
		return;
	len = (uint64_t)n;
	memcpy(g_xart_base + XART_LEN_OFF + 8, &len, sizeof(len));
	*(volatile uint64_t *)(g_xart_base + XART_DIRTY_OFF) = 0;
	fprintf(stderr, "lantern-host: xART seed loaded %" PRIu64
		" bytes from %s\n", len, g_xart_path);
}

static void *
xart_persist_thread(void *arg)
{
	(void)arg;
	while (!stopping) {
		struct timespec ts = {1, 0};

		if (g_xart_base &&
		    *(volatile uint64_t *)(g_xart_base + XART_DIRTY_OFF)) {
			uint64_t len = *(volatile uint64_t *)
			    (g_xart_base + XART_LEN_OFF + 8);
			char tmp[sizeof(g_xart_path) + 8];
			int fd, ok = -1;

			if (len > XART_PART_MAX)
				len = XART_PART_MAX;
			if (snprintf(tmp, sizeof(tmp), "%s.tmp", g_xart_path) >=
			    (int)sizeof(tmp)) {
				fprintf(stderr, "lantern-host: xART state path too long\n");
				nanosleep(&ts, NULL);
				continue;
			}
			/* Write a complete replacement beside the old seed, fsync it,
			 * then rename.  Only clear the dirty bit after the rename
			 * succeeds, so a short write or full disk retries next tick
			 * instead of losing the guest's keystore update. */
			fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
			if (fd >= 0) {
				if (write_all(fd, g_xart_base + XART_PART1_OFF,
				    (size_t)len) == 0 && fsync(fd) == 0)
					ok = 0;
				if (close(fd) != 0)
					ok = -1;
				if (ok == 0 && rename(tmp, g_xart_path) != 0)
					ok = -1;
				if (ok != 0)
					unlink(tmp);
			}
			if (ok == 0) {
				fprintf(stderr, "lantern-host: xART seed saved "
					"%" PRIu64 " bytes to %s\n", len,
					g_xart_path);
				*(volatile uint64_t *)(g_xart_base +
				    XART_DIRTY_OFF) = 0;
			} else {
				fprintf(stderr, "lantern-host: xART seed save "
					"failed, will retry\n");
			}
		}
		nanosleep(&ts, NULL);
	}
	return NULL;
}

static void
xart_start(void *ram, uint64_t ram_bytes, const char *shm_path)
{
	const char *env = getenv("LANTERN_XART_STATE");
	unsigned char *w = NULL;
	pthread_t t;
	int i;

	for (i = 0; i < 100 && !w && !stopping; i++) {
		struct timespec ts = {0, 100000000};

		w = find_xart_window(ram, ram_bytes);
		if (!w)
			nanosleep(&ts, NULL);
	}
	if (!w) {
		fprintf(stderr, "lantern-host: no xART window found\n");
		return;
	}
	g_xart_base = w;
	if (env && *env)
		snprintf(g_xart_path, sizeof(g_xart_path), "%s", env);
	else
		snprintf(g_xart_path, sizeof(g_xart_path), "%s.xart", shm_path);
	xart_seed_from_file();
	fprintf(stderr, "lantern-host: xART window at +%#" PRIx64
		", state %s\n", (uint64_t)(w - (unsigned char *)ram), g_xart_path);
	if (pthread_create(&t, NULL, xart_persist_thread, NULL) == 0)
		pthread_detach(t);
}

static int parse_address(const char *text, uint64_t *value)
{
	char *end = NULL;
	unsigned long long parsed;

	errno = 0;
	parsed = strtoull(text, &end, 0);
	if (errno || !text[0] || !end || *end)
		return -1;
	*value = (uint64_t)parsed;
	return 0;
}

/*
 * Find the mailbox and validate the geometry it publishes.  The mailbox rides
 * in Gatehouse's reserved boot-data window inside the guest's DRAM, so the
 * address the host maps it at must equal self_phys minus the window base, and
 * the window itself must be a subrange of this file.
 */
static volatile struct lantern_mailbox *find_mailbox(void *ram, uint64_t ram_bytes,
						     uint64_t *ram_base,
						     uint64_t *ram_size,
						     uint64_t expect_base,
						     int have_expect)
{
	unsigned char *resident = NULL;
	uint64_t pos;
	long host_page_size = sysconf(_SC_PAGESIZE);
	size_t scan_page_count = 4096;

	if (host_page_size < 4096 || host_page_size % 4096) {
		fprintf(stderr, "lantern-host: unsupported host page size\n");
		return NULL;
	}
	resident = calloc(scan_page_count, 1);
	if (!resident) {
		perror("lantern-host: allocate mailbox scan map");
		return NULL;
	}

	while (!stopping) {
		for (pos = 0; pos < ram_bytes && !stopping; pos +=
		     scan_page_count * (size_t)host_page_size) {
			size_t bytes = scan_page_count * (size_t)host_page_size;
			size_t count, i, within;

			if (bytes > ram_bytes - pos)
				bytes = (size_t)(ram_bytes - pos);
			count = (bytes + (size_t)host_page_size - 1) /
				(size_t)host_page_size;
			if (mincore((char *)ram + pos, bytes, resident) != 0) {
				perror("lantern-host: inspect shared RAM residency");
				free(resident);
				return NULL;
			}
			for (i = 0; i < count && !stopping; i++) {
				if (!(resident[i] & 1))
					continue;
				for (within = 0; within < (size_t)host_page_size;
				     within += 4096) {
					volatile struct lantern_mailbox *m =
						(volatile struct lantern_mailbox *)
						((char *)ram + pos +
						 i * (size_t)host_page_size +
						 within);
					uint64_t base, size, found;

					if (__atomic_load_n(&m->magic,
					    __ATOMIC_ACQUIRE) !=
					    LANTERN_MAILBOX_MAGIC)
						continue;
					base = m->ram_base;
					size = m->ram_size;
					found = m->self_phys;
					{
						uint64_t off = pos +
						    i * (size_t)host_page_size +
						    within;
						uint64_t derived;

						if (m->abi_version !=
						    LANTERN_ABI_VERSION ||
						    m->struct_size != sizeof(*m) ||
						    size == 0 || base + size < base ||
						    found < base ||
						    found >= base + size ||
						    found < off) {
							fprintf(stderr,
							    "lantern-host: mailbox at %#" PRIx64
							    " does not describe this RAM "
							    "(abi %u size %u)\n",
							    found, m->abi_version,
							    m->struct_size);
							free(resident);
							return NULL;
						}
						/*
						 * The mailbox's ram_base is the
						 * guest's managed DRAM window; the
						 * file, however, starts at the
						 * machine's RAM base, which can be
						 * lower (the loader image is cut
						 * out of the window).  The file
						 * offset of the mailbox gives the
						 * true base of byte 0.
						 */
						derived = found - off;
						if (have_expect &&
						    derived != expect_base) {
							fprintf(stderr,
							    "lantern-host: RAM base %#" PRIx64
							    ", expected %#" PRIx64 "\n",
							    derived, expect_base);
							free(resident);
							return NULL;
						}
						if (found - derived > ram_bytes ||
						    ram_bytes == 0) {
							fprintf(stderr,
							    "lantern-host: mailbox RAM window "
							    "is outside the file\n");
							free(resident);
							return NULL;
						}
						*ram_base = derived;
						*ram_size = ram_bytes;
						free(resident);
						return m;
					}
				}
			}
		}
		{
			struct timespec pause = {0, 1000000};

			nanosleep(&pause, NULL);
		}
	}
	free(resident);
	return NULL;
}

int main(int argc, char **argv)
{
	int fd = -1, result = 1;
	struct stat st;
	uint64_t ram_size = 0, ram_base = 0, expect_base = 0;
	int have_expect = 0;
	unsigned char *ram = NULL;
	RvgMemoryRange range;
	RvgMemoryRangeFile file;
	RvgMemoryMap map;
	struct lantern_host_transport transport;
	volatile struct lantern_mailbox *mailbox;

	if (argc < 2 || argc > 3 ||
	    (argc == 3 && parse_address(argv[2], &expect_base))) {
		fprintf(stderr, "usage: %s SHARED-RAM-FILE [GUEST-PHYSICAL-BASE]\n",
			argv[0]);
		return 2;
	}
	have_expect = argc == 3;
	fd = open(argv[1], O_RDWR | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &st)) {
		perror("lantern-host: open shared RAM");
		goto done;
	}
	if (st.st_size < (off_t)(1ull << 20) ||
	    (uint64_t)st.st_size > SIZE_MAX) {
		fprintf(stderr, "lantern-host: invalid RAM mapping\n");
		goto done;
	}
	ram = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE,
		   MAP_SHARED, fd, 0);
	if (ram == MAP_FAILED) {
		perror("lantern-host: mmap shared RAM");
		ram = NULL;
		goto done;
	}
	signal(SIGINT, stop);
	signal(SIGTERM, stop);

	fprintf(stderr, "lantern-host: waiting for the guest mailbox\n");
	mailbox = find_mailbox(ram, (uint64_t)st.st_size, &ram_base, &ram_size,
			       expect_base, have_expect);
	if (!mailbox)
		goto done;

	fprintf(stderr, "lantern-host: shared RAM [%#" PRIx64 ", %#" PRIx64
		"), mailbox %#" PRIx64 "\n", ram_base, ram_base + ram_size,
		(uint64_t)mailbox->self_phys);

	xart_start(ram, (uint64_t)st.st_size, argv[1]);

	range = (RvgMemoryRange){ram_base, ram_size, ram};
	map = (RvgMemoryMap){&range, 1};
	file = (RvgMemoryRangeFile){fd, 0, 0};
	transport.memory_map = &map;
	transport.memory_files = &file;
	transport.mailbox = mailbox;
	result = lantern_host_consume(&transport);

done:
	if (fd >= 0)
		close(fd);
	return result;
}
