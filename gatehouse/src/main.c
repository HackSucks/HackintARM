// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/main.c - Gatehouse, the HackintARM ARM64 bootloader.
 *
 * Milestone 1: on QEMU `virt` + AAVMF, load an XNU kernelcache (arm64e), build
 * an XNU `boot_args`, provide a device tree, drop to EL1, and transfer control
 * to the kernel.  Everything here is designed to run unchanged on a real SoC:
 * nothing reads a QEMU-specific register or hard-codes a virtual-only device
 * beyond the device tree we *hand* to the kernel.
 */
#include "gh.h"
#include "board/board_rpi.h"
#include "board/adt_cpu.h"
#include "config.h"
#include "shadow.h"
#include "version.h"
#include "trestle_version.h"
#include "lantern_version.h"
#include "gh_logo_ascii.h"
#if GH_MACHINE_BOARD
#include "gh_picker_font.h"
#endif
#ifdef GH_TREE_FROM_TRESTLE
#include "trestle.h"
#include "machines.h"
#endif

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;
static EFI_HANDLE g_image_handle;
static EFI_HANDLE g_boot_volume;

/* Where the kernel image lands (V=P), chosen from the machine's RAM at run
 * time: the middle of the largest usable run, adjusted so the mach header
 * keeps the link-time congruence XNU's bootstrap mapping requires.  There is
 * deliberately no fixed base: a real machine may put RAM anywhere. */
/* L2 block size for XNU's bootstrap page tables (16 KB granule). */
#define GH_BOOT_L2_BLOCK    0x2000000ULL
#define GH_DT_MAX           0x00100000ULL  /* 1 MiB device tree ceiling */
#if GH_GIC_VERSION >= 3
#define GH_GIC_REDIST_FRAME GH_GICR_SIZE
#else
#define GH_GIC_REDIST_FRAME 0ull
#endif

/* iBoot's panic region.  XNU's check_for_panic_log() (pexpert/arm/pe_init.c)
 * reads its physical address from the ADT's /pram "reg" property and the size
 * from /chosen/embedded-panic-log-size, then maps it write-combined and uses
 * it for the embedded panic header and the panic log.  PE_update_panicheader_
 * nestedpanic() asserts ("Assertion failed: panic_info") when it is absent,
 * and _doprnt()ing the panic text to the console needs the header too.
 *
 * We place it above the image and boot data, inside the boot-data window that
 * main() reserves between the image and topOfKernelData: XNU never hands that
 * window to the VM allocator, so the log survives.  The offset is derived from
 * the loaded image and boot-data layout rather than a fixed kernel-collection
 * size, so a newer macOS VMApple kernel cannot collide with it.  build_adt.py
 * emits a placeholder; Gatehouse overwrites /pram with the actual address. */
#define GH_PANIC_OFF        0x05800000ULL  /* minimum, from the image base (88 MiB) */
#define GH_PANIC_ALIGN      0x00200000ULL  /* 2 MiB alignment */
#define GH_PANIC_SIZE       0x00080000ULL  /* 512 KiB, as iBoot uses */

/*
 * The kernel command line.
 *
 * The flags most useful to tune are read from `/gatehouse/config.txt` (see
 * include/config.h): the boot log (`-v`, the OpenCore-equivalent verbose
 * mode), the Apple logo/progress bar (`boot-logo`, which drops `-noprogress`),
 * the serial mode and the `debug=` bits.  This file composes the command line
 * from that config and the shipped base below; an absent config.txt gives the
 * same line Gatehouse has always passed.
 *
 * Why the flags exist:
 *
 *   debug= bits: 0x100 DB_KDP_GETC_ENA, 0x40 DB_KDP_BP_DIS, 0x08 DB_KPRT,
 *   0x04 DB_NMI, 0x02 DB_PRT.  DB_KPRT|DB_PRT make XNU emit its early boot
 *   log on the serial console, which is our only window into the kernel
 *   before the IOKit console driver exists.
 *
 *   -noprogress: PE_init_iokit() (pexpert/arm/pe_init.c) defaults
 *   show_progress to TRUE on macOS and then walks default_progress.dy away
 *   from display_size / 2.  Our boot_args carry no Video geometry (there is
 *   no display in the ADT), so display_size is 0, the loop condition never
 *   fails and the assert(*delta >= 0) trap fires.  A real vmapple guest has a
 *   paravirtualised display; we simply have nothing to draw on.  `boot-logo=1`
 *   asks for it anyway, which is only meaningful once a boot framebuffer is
 *   published.
 *
 *   serial=: XNU's pexpert decode of the boot-arg into `serialmode`
 *   (osfmk/console/serial_protos.h) bit 0x01 = SERIALMODE_OUTPUT, 0x02 =
 *   SERIALMODE_INPUT, 0x08 = SERIALMODE_BASE_TTY.  Output alone gives the
 *   kernel's own printf and nothing else; SERIALMODE_INPUT is what starts
 *   serial_keyboard_init()'s polling thread (osfmk/console/serial_general.c),
 *   the only thing that ever feeds characters into the BSD console queue, and
 *   XNU only exposes hw.serialdebugmode -- the sysctl launchd reads to decide
 *   whether to load the serial console job -- when output *and* input are both
 *   set (bsd/kern/kern_mib.c).  With serial=1 there is no way in at all.
 *
 *   cpus= is deliberately *not* here: the machine's CPU count is chosen once,
 *   in the device tree, and the command line carries it back out of that same
 *   tree (see the /cpus count below).  A compiled-in number could disagree
 *   with the tree the machine published, and ml_parse_cpu_topology() would
 *   then take the boot arg's word over the hardware.
 */
#define GH_CMD_BASE "keepsyms=1 exe_boothash_salt=0 -ignore_dpa"
#define GH_CMDLINE_MAX (GH_CONFIG_BOOTARGS_MAX + 320)

/* ------------------------------------------------------------------ */

static void putc_(char c) { gh_uart_putc(c); }
static void puts_(const char *s) { gh_uart_puts(s); }
static void nl(void) { gh_uart_putc('\n'); }

/* Bounded string append for the command line (no libc, no snprintf). */
static void cmd_add(char *out, u64 cap, u64 *n, const char *s)
{
	while (*s && *n + 1 < cap) {
		out[(*n)++] = *s++;
	}
	out[*n] = 0;
}

static void cmd_add_dec(char *out, u64 cap, u64 *n, int v)
{
	char b[12];
	int i = 0, j;

	if (v < 0) {
		v = 0;
	}
	do {
		b[i++] = (char)('0' + v % 10);
		v /= 10;
	} while (v && i < (int)sizeof(b) - 1);
	for (j = 0; j < i / 2; j++) {
		char t = b[j];
		b[j] = b[i - 1 - j];
		b[i - 1 - j] = t;
	}
	b[i] = 0;
	cmd_add(out, cap, n, b);
}

static void cmd_add_hex(char *out, u64 cap, u64 *n, u32 v)
{
	char b[12];
	int i = 0, sh, started = 0;

	for (sh = 28; sh >= 0; sh -= 4) {
		u32 nib = (v >> sh) & 0xfu;

		if (nib || started || sh == 0) {
			b[i++] = "0123456789abcdef"[nib];
			started = 1;
		}
	}
	b[i] = 0;
	cmd_add(out, cap, n, b);
}

/*
 * Compose the kernel command line from the shipped base and config.txt.
 * Returns the length written (excluding the NUL).  The caller then appends
 * cpus=N, the init/ramdisk suffix and any extra arguments.
 */
static u64 build_cmdline(char *out, u64 cap, const struct gh_config *c)
{
	u64 n = 0;

	out[0] = 0;
	cmd_add(out, cap, &n, GH_CMD_BASE);
	if (c->debug_set || c->boot_log) {
		cmd_add(out, cap, &n, " debug=0x");
		cmd_add_hex(out, cap, &n,
		    c->debug_set ? c->debug : GH_CONFIG_DEFAULT_DEBUG);
	}
	if (c->boot_log) {
		cmd_add(out, cap, &n, " -v kextlog=0xfff");
	}
	if (!c->boot_logo) {
		cmd_add(out, cap, &n, " -noprogress");
	}
	cmd_add(out, cap, &n, " serial=");
	cmd_add_dec(out, cap, &n, c->serial);
	return n;
}

static void print_ucs2(const CHAR16 *s)
{
	for (; *s; s++) {
		CHAR16 c = *s;
		putc_(c < 0x80 ? (char)c : '?');
	}
}

static void banner(void)
{
	char ver[8], tver[8], lver[8];

	puts_("\n");
	puts_(gh_logo_ascii);
	puts_("\n");
	puts_("================================================================\n");
	puts_("  HackintARM\n");
	puts_("  Apple Silicon macOS on non-Apple AArch64 hardware\n");
	puts_("----------------------------------------------------------------\n");
	puts_("  Gatehouse  ");
	puts_(gh_version_string(ver));
	puts_("  " GH_COMPILER "  built " GH_BUILD_DATE " " GH_BUILD_TIME "\n");
	puts_("  Trestle    ");
	puts_(trestle_version_string(tver));
	puts_("  " TRESTLE_COMPILER "  built " TRESTLE_BUILD_DATE " "
	    TRESTLE_BUILD_TIME "\n");
	puts_("  Lantern    ");
	puts_(lantern_version_string(lver));
	puts_("  " LANTERN_COMPILER "  built " LANTERN_BUILD_DATE " "
	    LANTERN_BUILD_TIME "\n");
	puts_("  firmware   ");
	print_ucs2(ST->FirmwareVendor);
	nl();
	puts_("  exception  EL");
	gh_uart_putdec(gh_current_el());
	nl();
	puts_("================================================================\n");
	puts_("Boots a macOS VMApple kernel collection: Trestle owns EL2,\n");
	puts_("XNU runs at EL1, and Lantern answers the paravirtual GPU traps.\n\n");
	gh_loghex("system table    : ", (u64)ST);
	gh_loghex("boot services   : ", (u64)BS);
	gh_loghex("firmware rev    : ", (u64)ST->FirmwareRevision);
}

static void dump_config_tables(void)
{
	UINTN i;
	gh_uart_puts("config tables   : ");
	gh_uart_putdec(ST->NumberOfTableEntries);
	nl();
	for (i = 0; i < ST->NumberOfTableEntries; i++) {
		EFI_GUID *g = &ST->ConfigurationTable[i].VendorGuid;
		gh_uart_puts("  ");
		gh_uart_puthex(g->Data1);
		gh_uart_puts("-");
		gh_uart_puthex(((u64)g->Data2 << 16) | g->Data3);
		gh_uart_puts("-");
		gh_uart_puthex(((u64)g->Data4[0] << 8) | g->Data4[1]);
		gh_uart_puts(" ");
		gh_uart_puthex((u64)ST->ConfigurationTable[i].VendorTable);
		nl();
	}
}

/* ------------------------------------------------------------------ */

static EFI_FILE_PROTOCOL *open_volume_handle(EFI_HANDLE handle)
{
	EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
	EFI_FILE_PROTOCOL *root = 0;

	if (!handle ||
	    EFI_ERROR(BS->HandleProtocol(handle, &fs_guid, (void **)&fs)) ||
	    !fs)
		return 0;
	if (EFI_ERROR(fs->OpenVolume(fs, &root)))
		return 0;
	return root;
}

static EFI_FILE_PROTOCOL *open_root(void)
{
	EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
	EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_LOADED_IMAGE *li = 0;
	EFI_HANDLE *handles = 0;
	UINTN n = 0, i;
	EFI_STATUS s;
	EFI_FILE_PROTOCOL *root;

	/* Prefer the volume the firmware loaded Gatehouse from: that is the
	 * ESP with \gatehouse\config.txt, the kernel and saved picker
	 * settings.  If the loaded-image path has no filesystem, fall back to
	 * the first SimpleFileSystem volume UEFI enumerates. */
	if (g_image_handle &&
	    !EFI_ERROR(BS->HandleProtocol(g_image_handle, &li_guid,
	        (void **)&li)) && li && li->DeviceHandle) {
		root = open_volume_handle(li->DeviceHandle);
		if (root) {
			g_boot_volume = li->DeviceHandle;
			return root;
		}
	}
	s = BS->LocateHandleBuffer(2 /* ByProtocol */, &fs_guid, 0, &n, &handles);
	if (EFI_ERROR(s) || !handles || !n) {
		gh_loghex("LocateHandleBuffer failed: ", s);
		return 0;
	}
	for (i = 0; i < n; i++) {
		root = open_volume_handle(handles[i]);
		if (root) {
			g_boot_volume = handles[i];
			BS->FreePool(handles);
			return root;
		}
	}
	BS->FreePool(handles);
	gh_log("no SimpleFileSystem volume found\n");
	return 0;
}

/* Read a whole file into a freshly allocated pool buffer.  `quiet` exists for
 * the optional handover files (the ramdisk, the second trust cache): an
 * ordinary boot legitimately has neither, and "open failed" for every one of
 * them would bury the lines that matter. */
static void *read_file_opt(EFI_FILE_PROTOCOL *root, const CHAR16 *path,
    u64 *out_size, int quiet)
{
	EFI_FILE_PROTOCOL *f;
	EFI_GUID info_id = EFI_FILE_INFO_ID;
	EFI_STATUS s;
	EFI_FILE_INFO *info;
	UINTN info_sz = 0;
	void *buf = 0;
	UINTN rsz;

	s = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(s)) {
		if (!quiet) {
			puts_("open failed: ");
			print_ucs2(path);
			gh_loghex(" status ", s);
		}
		return 0;
	}
	/* query size */
	s = f->GetInfo(f, &info_id, &info_sz, 0);
	if (s != EFI_BUFFER_TOO_SMALL || info_sz < sizeof(EFI_FILE_INFO)) {
		gh_loghex("GetInfo(size) failed: ", s);
		f->Close(f);
		return 0;
	}
	info_sz += 64;
	s = BS->AllocatePool(2 /* EfiLoaderData */, info_sz, (void **)&info);
	if (EFI_ERROR(s)) {
		gh_loghex("AllocatePool(info) failed: ", s);
		f->Close(f);
		return 0;
	}
	s = f->GetInfo(f, &info_id, &info_sz, info);
	if (EFI_ERROR(s)) {
		gh_loghex("GetInfo failed: ", s);
		BS->FreePool(info);
		f->Close(f);
		return 0;
	}
	*out_size = info->FileSize;
	BS->FreePool(info);

	/* Allocate at least one byte so an empty file still returns a non-NULL
	 * buffer distinct from a missing file (UEFI pool size 0 is not
	 * portable). */
	s = BS->AllocatePool(2, (UINTN)(*out_size ? *out_size : 1), &buf);
	if (EFI_ERROR(s)) {
		gh_loghex("AllocatePool(file) failed: ", s);
		f->Close(f);
		return 0;
	}
	rsz = 0;
	while (rsz < (UINTN)*out_size) {
		UINTN chunk = (UINTN)*out_size - rsz;

		s = f->Read(f, &chunk, (u8 *)buf + rsz);
		if (EFI_ERROR(s)) {
			gh_loghex("Read failed: ", s);
			gh_loghex("  bytes read: ", rsz);
			BS->FreePool(buf);
			f->Close(f);
			return 0;
		}
		if (chunk == 0)
			break;
		rsz += chunk;
	}
	if (rsz != (UINTN)*out_size) {
		gh_loghex("Short read: ", (u64)rsz);
		gh_loghex("  expected: ", *out_size);
		BS->FreePool(buf);
		f->Close(f);
		return 0;
	}
	f->Close(f);
	return buf;
}

static void *read_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path,
    u64 *out_size)
{
	return read_file_opt(root, path, out_size, 0);
}

/* ------------------------------------------------------------------ */

/*
 * Gatehouse-time kext injection staging.  Every \gatehouse\*.kext is a
 * kernel external component to append to the collection; see kext.c.
 * Returns the number read (0 if the directory is absent or empty) and fills
 * `out` with firmware-pool buffers the caller must free.
 */
#define GH_MAX_INJECT_KEXTS 8
static int collect_kexts(EFI_FILE_PROTOCOL *root, struct gh_kext_input *out)
{
	static const CHAR16 pre[] = L"\\gatehouse\\";
	static const CHAR16 ext[] = L".kext";
	EFI_FILE_PROTOCOL *dir = 0;
	EFI_FILE_INFO *info = 0;
	EFI_STATUS s;
	UINTN cap = 2048;
	int n = 0;

	s = root->Open(root, &dir, L"\\gatehouse", EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(s)) {
		return 0;
	}
	s = BS->AllocatePool(2, cap, (void **)&info);
	if (EFI_ERROR(s)) {
		dir->Close(dir);
		return 0;
	}
	for (;;) {
		CHAR16 path[256];
		UINTN sz = cap;
		UINTN i, len, base;
		u64 fsize = 0;
		void *buf;

		s = dir->Read(dir, &sz, info);
		if (s == EFI_BUFFER_TOO_SMALL) {
			BS->FreePool(info);
			cap = sz + 64;
			if (EFI_ERROR(BS->AllocatePool(2, cap, (void **)&info))) {
				break;
			}
			continue;
		}
		if (EFI_ERROR(s) || sz == 0 || info->FileName[0] == 0) {
			break;
		}
		/* skip directories (a .kext bundle is a directory on disk) */
		if (info->Attribute & 0x10) {
			continue;
		}
		len = 0;
		while (info->FileName[len]) {
			len++;
		}
		if (len < 5) {
			continue;
		}
		for (i = 0; i < 5; i++) {
			CHAR16 a = info->FileName[len - 5 + i];

			if (a >= 'A' && a <= 'Z') {
				a += 32;
			}
			if (a != ext[i]) {
				break;
			}
		}
		if (i != 5) {
			continue;
		}
		for (base = 0; pre[base]; base++) {
			path[base] = pre[base];
		}
		for (i = 0; info->FileName[i] && base + i < 255; i++) {
			path[base + i] = info->FileName[i];
		}
		path[base + i] = 0;

		buf = read_file(root, path, &fsize);
		if (buf && fsize && n < GH_MAX_INJECT_KEXTS) {
			out[n].data = (const u8 *)buf;
			out[n].size = fsize;
			n++;
		} else if (buf) {
			BS->FreePool(buf);
		}
	}
	BS->FreePool(info);
	dir->Close(dir);
	return n;
}

/* ------------------------------------------------------------------ */

static int make_range_executable(u64 base, u64 size)
{
	EFI_GUID g = EFI_MEMORY_ATTRIBUTE_PROTOCOL_GUID;
	EFI_MEMORY_ATTRIBUTE_PROTOCOL *p = 0;
	EFI_DXE_SERVICES *dxe;
	EFI_STATUS s;

	/*
	 * Ask the firmware to make a range executable (and writable).  AAVMF
	 * maps EfiLoaderData as no-execute, so the kernel image we just copied
	 * would fault on its first instruction fetch.  On real hardware the
	 * loader owns the page tables, but under UEFI we must go through the
	 * memory attribute protocol.
	 */

	/* Preferred: the UEFI 2.10 memory attribute protocol. */
	s = BS->LocateProtocol(&g, 0, (void **)&p);
	if (!EFI_ERROR(s) && p) {
		s = p->ClearMemoryAttributes(p, base, size, EFI_MEMORY_XP | EFI_MEMORY_RO);
		gh_loghex("clear XN|RO      : ", s);
		if (!EFI_ERROR(s)) {
			return 0;
		}
	}

	/* Fallback: the PI DXE services table (AAVMF has no attribute proto).
	 * EDK2/ArmVirt does install it; locate it by its leading Data1 only,
	 * since firmware variants vary the remaining fields. */
	dxe = 0;
	if (ST->ConfigurationTable) {
		UINTN i;
		for (i = 0; i < ST->NumberOfTableEntries; i++) {
			if (ST->ConfigurationTable[i].VendorGuid.Data1 == 0x05ad34baU) {
				dxe = (EFI_DXE_SERVICES *)ST->ConfigurationTable[i].VendorTable;
				break;
			}
		}
	}
	if (!dxe || !dxe->SetMemorySpaceAttributes) {
		gh_log("no DXE services table either\n");
		return -1;
	}
	s = dxe->SetMemorySpaceAttributes(base, size, EFI_MEMORY_WB);
	gh_loghex("set WB(RWX)      : ", s);
	return EFI_ERROR(s) ? -1 : 0;
}

/*
 * EDK2's OvmfPkg/VirtioGpuDxe GOP is Blt-only: it keeps the scanout in a
 * driver-private backing store and leaves EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE
 * .FrameBufferBase zero, so Gatehouse cannot hand it to XNU.  The structure
 * has been stable since the driver first landed; read the backing store out
 * of it (with a signature check) so the one virtio-gpu scanout can carry the
 * UEFI console, the HackintARM splash, XNU's early boot graphics and, later,
 * the service's frames instead of adding a second display device.
 *
 * This is a QEMU/AAVMF compatibility shim, not a general UEFI API: if the
 * layout ever changes, the signature check fails and the caller falls back to
 * the old no-GOP behaviour.  The fields below mirror OvmfPkg/VirtioGpuDxe/
 * VirtioGpu.h at the version this loader targets; the offset of BackingStore
 * from the installed EFI_GRAPHICS_OUTPUT_PROTOCOL pointer is fixed by the
 * three pointers and two structs that precede it.
 */
#define GH_VGPU_GOP_SIG   0x504f475f55504756ULL /* "VGPU_GOP" */
#define GH_VGPU_GOP_OFF   40u   /* offsetof(VGPU_GOP, Gop)     */
#define GH_VGPU_BS_OFF    112u  /* offsetof(VGPU_GOP, BackingStore) - 40 */

static u64 vgpu_backing_store(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
	u8 *p = (u8 *)gop;

	/*
	 * The protocol pointer lands inside VGPU_GOP.Gop; the wrapper starts
	 * GH_VGPU_GOP_OFF bytes before it and carries the signature.
	 */
	if (*(volatile u64 *)(p - GH_VGPU_GOP_OFF) != GH_VGPU_GOP_SIG) {
		return 0;
	}
	return *(volatile u64 *)(p + GH_VGPU_BS_OFF);
}

/*
 * VirtioGpuDxe resets the device on EVT_SIGNAL_EXIT_BOOT_SERVICES.  That
 * would tear down the scanout XNU and the service are about to share, so
 * close the driver's notification while leaving the device configured.
 * XNU does not drive the GPU; Lantern and the co-located service do.
 */
static void vgpu_keep_exit_boot_scanout(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
	u8 *p = (u8 *)gop;
	void *parent, *event;
	typedef EFI_STATUS (EFIAPI *close_event_fn)(void *);

	if (*(volatile u64 *)(p - GH_VGPU_GOP_OFF) != GH_VGPU_GOP_SIG)
		return;
	parent = *(void **)(p - GH_VGPU_GOP_OFF + 8);
	event = *(void **)((u8 *)parent + 120); /* VGPU_DEV.ExitBoot */
	if (event) {
		EFI_STATUS s = ((close_event_fn)BS->CloseEvent)(event);

		gh_loghex("video: exit event ", (u64)event);
		gh_loghex("video: close event: ", s);
		gh_uart_puts("video: kept virtio-gpu scanout across "
		    "ExitBootServices\n");
	}
}

/*
 * XNU's early screen helpers take the framebuffer's row bytes as given and
 * fault on a stride that is not 16-byte aligned ("Unaligned kernel data abort"
 * in `initialize_screen`).  EDK2's virtio-gpu GOP picks its mode from the
 * display info the host reports, and under an SDL window that can be a mode
 * with an unaligned row (939x1020 has a 3756-byte row).  Pick a mode whose row
 * bytes are aligned instead, preferring 1920x1080 so the firmware framebuffer
 * and the service's KMS scanout are the same size, then 1280x720, then the
 * largest aligned mode.  A failure leaves the current mode alone.
 */
static void gop_pick_mode(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
	EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
	UINTN size;
	u32 max, i, best = 0, best_score = 0;
	int have = 0;

	if (!gop || !gop->Mode || !gop->Mode->Info)
		return;
	if (gop->Mode->Info->HorizontalResolution == 1920 &&
	    gop->Mode->Info->VerticalResolution == 1080 &&
	    (gop->Mode->Info->PixelsPerScanLine & 3) == 0)
		return;	/* already the KMS scanout's size, aligned */
	max = gop->Mode->MaxMode;
	for (i = 0; i < max && i < 256; i++) {
		u32 w, h, score;

		info = 0;
		size = 0;
		if (EFI_ERROR(gop->QueryMode(gop, i, &size, &info)) || !info)
			continue;
		w = info->HorizontalResolution;
		h = info->VerticalResolution;
		/* Row bytes are PixelsPerScanLine * 4: 16-byte alignment means
		 * the line holds a multiple of 4 pixels. */
		if (w < 640 || !h || (info->PixelsPerScanLine & 3) != 0) {
			BS->FreePool(info);
			continue;
		}
		if (w == 1920 && h == 1080)
			score = 0xffffffffu;
		else if (w == 1280 && h == 720)
			score = 0xfffffffeu;
		else
			score = w * h;
		BS->FreePool(info);
		if (!have || score > best_score) {
			best = i;
			best_score = score;
			have = 1;
		}
	}
	if (!have || best == gop->Mode->Mode)
		return;
	if (!EFI_ERROR(gop->SetMode(gop, best))) {
		gh_uart_puts("video: chose a 16-byte-aligned mode\n");
		gh_loghex("video: mode index ", best);
	}
}

/*
 * Read the firmware's current Graphics Output Protocol mode into `v`.  This is
 * the framebuffer XNU's early boot graphics draw into.  Returns 0 when the
 * firmware exposes no usable framebuffer (a headless machine with no display
 * device), and then `v` is left empty so the caller keeps `-noprogress`.
 */
static int gop_video(struct gh_video *v)
{
	EFI_GUID g = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
	EFI_STATUS s;

	gh_memset(v, 0, sizeof(*v));
	s = BS->LocateProtocol(&g, 0, (void **)&gop);
	if (EFI_ERROR(s) || !gop || !gop->Mode || !gop->Mode->Info) {
		return 0;
	}
	gop_pick_mode(gop);
	v->base = gop->Mode->FrameBufferBase;
	if (!v->base) {
		v->base = vgpu_backing_store(gop);
	}
	v->width = gop->Mode->Info->HorizontalResolution;
	v->height = gop->Mode->Info->VerticalResolution;
	v->row_bytes = v->base ?
	    (u64)gop->Mode->Info->PixelsPerScanLine * 4u : 0;
	v->depth = 32;
	v->pixel_format = (u32)gop->Mode->Info->PixelFormat;
	if (!v->base || !v->width || !v->height) {
		gh_memset(v, 0, sizeof(*v));
		return 0;
	}
	return 1;
}

static void gop_flush_frame(EFI_GRAPHICS_OUTPUT_PROTOCOL *gop)
{
	if (gop && gop->Blt && gop->Mode && gop->Mode->Info) {
		gop->Blt(gop, 0, EfiBltVideoToVideo, 0, 0, 0, 0,
		    gop->Mode->Info->HorizontalResolution,
		    gop->Mode->Info->VerticalResolution, 0);
	}
}

/* ------------------------------------------------------------------ */
/* Persistent boot log and early UEFI-configuration diagnostics       */

/* Write the in-memory UART capture to \gatehouse\boot.log on the ESP.
 * Called before ExitBootServices (and on every early error path) so a
 * board with no serial header still leaves its Gatehouse log on USB. */
static void bootlog_flush(EFI_FILE_PROTOCOL *root)
{
	EFI_FILE_PROTOCOL *f = 0;
	EFI_STATUS s;
	const char *data = gh_log_capture_data();
	u64 len = gh_log_capture_size();
	UINTN off = 0;

	if (!BS || !root || !data || !len)
		return;
	s = root->Open(root, &f, L"\\gatehouse\\boot.log",
	    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
	if (!EFI_ERROR(s) && f) {
		f->Delete(f);
		f = 0;
	}
	s = root->Open(root, &f, L"\\gatehouse\\boot.log",
	    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
	if (EFI_ERROR(s) || !f)
		return;
	while (off < (UINTN)len) {
		UINTN chunk = (UINTN)len - off;
		UINTN wr;

		if (chunk > 8192)
			chunk = 8192;
		wr = chunk;
		s = f->Write(f, &wr, (void *)(data + off));
		if (EFI_ERROR(s) || wr == 0)
			break;
		off += wr;
	}
	f->Flush(f);
	f->Close(f);
}

#if GH_MACHINE_BOARD
static u32 err_pix(u32 rgb, const struct gh_video *v)
{
	u32 r = (rgb >> 16) & 0xff;
	u32 g = (rgb >> 8) & 0xff;
	u32 b = rgb & 0xff;

	if (v->pixel_format == PixelRedGreenBlueReserved8BitPerColor)
		return r | (g << 8) | (b << 16);
	if (v->pixel_format == PixelBlueGreenRedReserved8BitPerColor)
		return b | (g << 8) | (r << 16);
	if (v->pixel_format == PixelBitMask) {
		EFI_PIXEL_BITMASK *m = 0;
		(void)m;
	}
	return b | (g << 8) | (r << 16);
}

static void err_fill(struct gh_video *v, u32 rgb)
{
	volatile u32 *fb = (volatile u32 *)v->base;
	u64 stride = v->row_bytes / 4u;
	u32 px = err_pix(rgb, v);
	u64 x, y;

	for (y = 0; y < v->height; y++)
		for (x = 0; x < v->width; x++)
			fb[y * stride + x] = px;
}

static void err_text(struct gh_video *v, int x, int y, const char *s,
    int scale, u32 rgb)
{
	volatile u32 *fb = (volatile u32 *)v->base;
	u64 stride = v->row_bytes / 4u;
	u32 px = err_pix(rgb, v);
	int cx = x;

	for (; *s; s++) {
		unsigned char ch = (unsigned char)*s;
		const unsigned char *g;
		int gy, gx, sx, sy;

		if (ch < GH_PICKER_FONT_FIRST || ch > GH_PICKER_FONT_LAST) {
			cx += GH_PICKER_FONT_W * scale;
			continue;
		}
		g = &gh_picker_font[(ch - GH_PICKER_FONT_FIRST) *
		    GH_PICKER_FONT_H];
		for (gy = 0; gy < GH_PICKER_FONT_H; gy++) {
			unsigned char bits = g[gy];

			for (gx = 0; gx < GH_PICKER_FONT_W; gx++) {
				if (!(bits & (0x80u >> gx)))
					continue;
				for (sy = 0; sy < scale; sy++) {
					for (sx = 0; sx < scale; sx++) {
						int px_x = cx + gx * scale + sx;
						int px_y = y + gy * scale + sy;

						if (px_x >= 0 &&
						    (u32)px_x < v->width &&
						    px_y >= 0 &&
						    (u32)px_y < v->height)
							fb[(u64)px_y * stride +
							    (u32)px_x] = px;
					}
				}
			}
		}
		cx += GH_PICKER_FONT_W * scale;
	}
}

static int err_wrapped(struct gh_video *v, int x, int y, const char *s,
    int scale, int max_chars, u32 rgb)
{
	int line_y = y;

	while (*s) {
		int n = 0, last_space = -1;

		while (s[n] && n < max_chars) {
			if (s[n] == ' ')
				last_space = n;
			n++;
		}
		if (s[n] && last_space > 0)
			n = last_space;
		{
			char line[128];
			int k = n > (int)sizeof(line) - 1 ?
			    (int)sizeof(line) - 1 : n;

			gh_memcpy(line, s, (u64)k);
			line[k] = 0;
			err_text(v, x, line_y, line, scale, rgb);
			line_y += GH_PICKER_FONT_H * scale + 8;
		}
		while (*s && n-- > 0)
			s++;
		while (*s == ' ')
			s++;
	}
	return line_y;
}

static void dt_mode_error_screen(void)
{
	const char *msg = "System Table Mode is not DT mode!! Please reboot, "
	    "go into UEFI settings and select DT mode.";
	const char *hint = "UEFI setup: Device Manager -> Raspberry Pi "
	    "Configuration -> ACPI / Device Tree -> System Table Mode -> "
	    "Device Tree";
	EFI_GUID g = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = 0;
	struct gh_video v;
	int scale, margin, max_chars, y;

	gh_log("ERROR: ");
	gh_log(msg);
	nl();
	gh_log("UEFI setup: Device Manager -> Raspberry Pi Configuration -> "
	    "ACPI / Device Tree -> System Table Mode -> Device Tree\n");
	gh_log("The boot log is saved to \\gatehouse\\boot.log on the ESP.\n");

	if (!EFI_ERROR(BS->LocateProtocol(&g, 0, (void **)&gop)) && gop &&
	    gop_video(&v) && v.base && v.depth == 32 &&
	    v.width >= 320 && v.height >= 200) {
		scale = v.height >= 900 ? 3 : (v.height >= 600 ? 2 : 1);
		margin = (int)(v.width / 16u);
		max_chars = ((int)v.width - 2 * margin) /
		    (GH_PICKER_FONT_W * scale);
		if (max_chars < 16)
			max_chars = 16;
		err_fill(&v, 0x240000);
		y = (int)(v.height / 4u);
		err_text(&v, margin, y, "HackintARM UEFI configuration error",
		    scale, 0xffd166);
		y += GH_PICKER_FONT_H * scale + 24;
		y = err_wrapped(&v, margin, y, msg, scale, max_chars,
		    0xffffff);
		y += 16;
		err_wrapped(&v, margin, y, hint, scale, max_chars,
		    0xc8d0dc);
		gop_flush_frame(gop);
	}
	if (ST->ConOut && ST->ConOut->OutputString) {
		CHAR16 text[] = L"\r\nSystem Table Mode is not DT mode!! Please reboot, go into UEFI settings and select DT mode.\r\n";
		ST->ConOut->OutputString(ST->ConOut, text);
	}
}
#endif /* GH_MACHINE_BOARD */

/* Draw a bring-up marker at the top of the HDMI framebuffer.  This works
 * before logging/file I/O is available, so a hang during early init is
 * still visible on a board with no serial header. */
static void boot_screen_marker(const char *s)
{
#if GH_MACHINE_BOARD
	struct gh_video v;
	u64 x, y;

	if (!gop_video(&v) || v.width < 640)
		return;
	for (y = 0; y < 32; y++)
		for (x = 0; x < v.width; x++)
			((volatile u32 *)v.base)[y * (v.row_bytes / 4u) + x] = 0;
	err_text(&v, 8, 4, s, 1, 0xffffff);
	gh_flush_range((u64)v.base, v.row_bytes * 32u);
#else
	(void)s;
#endif
}

/* Screen-only marker for sub-steps inside a stage: log it and draw it,
 * without touching the USB. */
void gh_boot_marker(const char *s)
{
	gh_log(s);
	gh_log("\n");
	boot_screen_marker(s);
}

/* Bring-up marker: log it, save boot.log, and show it on HDMI so a board
 * with no serial header still shows the last stage it reached. */
void gh_boot_stage(EFI_FILE_PROTOCOL *root, const char *s)
{
	gh_log("stage ");
	gh_boot_marker(s);
	bootlog_flush(root);
}

/* ------------------------------------------------------------------ */

static u32 rd32le(const u8 *p)
{
	return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

static void wr32le(u8 *p, u32 v)
{
	p[0] = (u8)(v & 0xff);
	p[1] = (u8)((v >> 8) & 0xff);
	p[2] = (u8)((v >> 16) & 0xff);
	p[3] = (u8)((v >> 24) & 0xff);
}

static u64 rd64le(const u8 *p)
{
	return (u64)rd32le(p) | ((u64)rd32le(p + 4) << 32);
}

/* Big-endian store, for flattened-device-tree property cells. */
static void wr32be(u8 *p, u32 v)
{
	p[0] = (u8)(v >> 24);
	p[1] = (u8)(v >> 16);
	p[2] = (u8)(v >> 8);
	p[3] = (u8)v;
}

static void wr64le(u8 *p, u64 v)
{
	wr32le(p, (u32)v);
	wr32le(p + 4, (u32)(v >> 32));
}

/* Read one DER TLV.  IMG4 uses definite lengths only (short form or
 * 0x81/0x82/0x83), which is all Apple emits and all we need. */
static int der_next(const u8 **pp, const u8 *end, u8 *tag,
    const u8 **val, u64 *len)
{
	const u8 *p = *pp;
	u64 l;
	unsigned n, i;

	if (p >= end)
		return -1;
	*tag = *p++;
	if (p >= end)
		return -1;
	l = *p++;
	if (l & 0x80) {
		n = (unsigned)(l & 0x7F);
		if (n == 0 || n > 4 || (u64)(end - p) < n)
			return -1;
		l = 0;
		for (i = 0; i < n; i++)
			l = (l << 8) | *p++;
	}
	if (l > (u64)(end - p))
		return -1;
	*val = p;
	*len = l;
	*pp = p + l;
	return 0;
}

/*
 * Unwrap an IMG4 object of the given payload type ("trst" for a trust cache,
 * "rdsk" for a restore ramdisk) to the payload iBoot verifies and hands to the
 * kernel.  A file that is not an IMG4 wrapper is taken to be the payload
 * itself, so a raw object works too.
 */
static int img4_payload(const u8 *file, u64 fsize, const char *type4,
    const u8 **payload, u64 *plen)
{
	const u8 *p = file, *end = file + fsize, *v, *seq_end;
	u8 tag;
	u64 l;

	if (fsize >= 4 && file[0] == 0x30 &&
	    der_next(&p, end, &tag, &v, &l) == 0 && tag == 0x30) {
		seq_end = v + l;
		p = v;
		/* "IM4P": the container type */
		if (der_next(&p, seq_end, &tag, &v, &l) || tag != 0x16 ||
		    l != 4 || gh_memcmp(v, "IM4P", 4))
			return -1;
		/* the payload type; only the one we asked for is accepted */
		if (der_next(&p, seq_end, &tag, &v, &l) || tag != 0x16 ||
		    l != 4 || gh_memcmp(v, type4, 4))
			return -1;
		/* the object's version string */
		if (der_next(&p, seq_end, &tag, &v, &l) || tag != 0x16)
			return -1;
		/* the payload blob */
		if (der_next(&p, seq_end, &tag, &v, &l) || tag != 0x04)
			return -1;
		*payload = v;
		*plen = l;
		return 0;
	}
	*payload = file;
	*plen = fsize;
	return 0;
}

/*
 * Hand XNU the static trust caches, the way iBoot does.
 *
 * load_static_trust_cache() (bsd/kern/kern_trustcache.c) reads
 * /chosen/memory-map/TrustCache as a { paddr, length } pair and treats that
 * physical range as a trust_cache_offsets_t: a count followed by that many
 * byte offsets to the individual cache modules.
 *
 *     u32 num_caches; u32 offsets[num_caches]; <modules>
 *
 * A module is the IMG4 payload itself (version, uuid, entry count, entries) --
 * iBoot verifies the wrapper and the kernel never sees it.  The entry is
 * published by the caller after this returns.
 *
 * Only offsets[0] is loaded as the *static* trust cache; the rest are
 * "engineering" modules, which arm64 release kernels skip unless a boot-arg
 * opens them up.  So the cache that matters goes first, and which one that is
 * depends on what is about to become the root device: an ordinary boot runs
 * the platform binaries, a rooted ramdisk runs the restore environment, and
 * each is vouched for by a different cache (they are not interchangeable --
 * both name individual cdhashes).
 *
 * The range has to sit *below* the kernel image, because arm_vm_prot_init()
 * (osfmk/arm64/arm_vm_init.c) insists on it:
 *
 *     if (trustCacheRegion < segLOWEST) { ...EXTRADATA... }
 *     else { panic("TrustCache region is in an unexpected place"); }
 *
 * on release kernels, where segLOWEST is the kernel collection's mach header.
 * That is also the window iBoot describes in boot_args: physBase/virtBase name
 * the bottom of the boot data, not the kernel, and start.s moves both up to
 * the mach header for its own bootstrap mapping.  So the cache is allocated
 * immediately below the image, and the caller lowers the boot_args window base
 * to cover it.
 */
static int load_trust_cache(EFI_FILE_PROTOCOL *root, u64 img, int ramdisk_root,
    u64 *out_phys, u64 *out_len)
{
	/*
	 * Ordered by what will be the root device; see above.  The IMG4 payload
	 * type differs between the two: AppleImage4 wraps the platform's static
	 * cache as "trst" (trust cache) but the one generated for a restore
	 * ramdisk as "rtsc".  Both unwrap to the same trust_cache_offsets_t
	 * module, so only the wrapper matters.
	 */
	static const CHAR16 *paths[2] = {
		L"\\gatehouse\\ramdisktc",
		L"\\gatehouse\\trustcache",
	};
	static const char *types[2] = { "rtsc", "trst" };
	const u8 *payload[2];
	u64 plen[2];
	u8 *files[2] = { 0, 0 };
	int i, j, n = 0;
	u64 hdr, need, base, off;
	u8 *dst;

	for (i = 0; i < 2; i++) {
		/* Module 0 is the static cache: the ramdisk's when it is going
		 * to be the root device, the platform's otherwise. */
		int k = (i == 0) ? (ramdisk_root ? 0 : 1)
		    : (ramdisk_root ? 1 : 0);
		u8 *file;
		u64 fsize = 0;
		u32 ver, count, esz;

		file = read_file_opt(root, paths[k], &fsize, 1);
		if (!file) {
			continue;
		}
		if (img4_payload((const u8 *)file, fsize, types[k],
		    &payload[n], &plen[n]) != 0 || plen[n] < 24) {
			gh_log("trust cache     : not an IMG4 trust cache object\n");
			BS->FreePool(file);
			continue;
		}
		ver = rd32le(payload[n]);
		count = rd32le(payload[n] + 20);
		esz = (ver == 1) ? 22 : (ver == 2) ? 24 : 0;
		if (!esz || 24 + (u64)count * esz != plen[n]) {
			gh_loghex("trust cache     : unsupported object ", ver);
			BS->FreePool(file);
			continue;
		}
		gh_loghex(k ? "trust cache     : platform entries "
		    : "trust cache     : ramdisk entries ", count);
		files[n] = file;
		n++;
	}
	if (!n) {
		gh_log("trust cache     : not provided\n");
		return -1;
	}

	/* num_caches, then one u32 offset per module, then the modules
	 * themselves, each aligned so its version field is naturally aligned. */
	hdr = 4 + 4 * (u64)n;
	need = hdr;
	for (i = 0; i < n; i++) {
		need = (need + 7) & ~7ULL;
		need += plen[i];
	}
	*out_len = need;
	need = (need + GH_PAGE - 1) & ~(GH_PAGE - 1);

	/*
	 * Walk down from just below the image until the firmware lets us have
	 * the pages.  The steps are one L2 block, so the window base stays close
	 * to the kernel: arm_vm_prot_init() maps [physBase, segLOWEST) with the
	 * bootstrap L1 table, which only exists for the kernel's own gigabyte.
	 */
	if (need > img) {
		gh_log("trust cache     : no room below the image\n");
		for (i = 0; i < n; i++)
			BS->FreePool(files[i]);
		return -1;
	}
	base = (img - need) & ~(GH_PAGE - 1);
	for (j = 0; j < 32; j++, base -= GH_BOOT_L2_BLOCK) {
		EFI_PHYSICAL_ADDRESS pa = base;

		if (!EFI_ERROR(BS->AllocatePages(2 /* AllocateAddress */,
		    2 /* EfiLoaderData */, need / GH_EFI_PAGE, &pa))) {
			break;
		}
	}
	if (j == 32) {
		gh_log("trust cache     : no free pages below the image\n");
		for (i = 0; i < n; i++)
			BS->FreePool(files[i]);
		return -1;
	}

	dst = (u8 *)base;
	gh_memset(dst, 0, need);
	wr32le(dst, (u32)n);
	off = hdr;
	for (i = 0; i < n; i++) {
		off = (off + 7) & ~7ULL;
		wr32le(dst + 4 + 4 * (u64)i, (u32)off);
		gh_memcpy(dst + off, payload[i], plen[i]);
		off += plen[i];
	}
	for (i = 0; i < n; i++)
		BS->FreePool(files[i]);

	gh_loghex("trust cache     : ", base);
	gh_loghex("trust cache len : ", *out_len);
	gh_uart_puts("trust cache mods: ");
	gh_uart_putdec((u64)n);
	nl();
	*out_phys = base;
	return 0;
}


/*
 * iBoot's other handover for a restore boot: the ramdisk.  Returns the
 * payload (the APFS container) and its length, or 0 when the ESP has none.
 *
 * XNU's IOKitBSDInit turns /chosen/memory-map/RAMDisk into /dev/md0, and the
 * boot argument "rd=md0" makes that the root device (bsd_rooted_ramdisk(),
 * bsd/kern/bsd_init.c) -- which also routes around the whole root-volume
 * authentication path.  The bytes themselves are copied into the boot window
 * by load_and_jump(); see the layout comment there for why they have to live
 * inside it.
 */
static u64 read_ramdisk(EFI_FILE_PROTOCOL *root, const u8 **payload,
    u8 **out_file)
{
	u64 fsize = 0, plen = 0;
	u8 *file;

	if (out_file)
		*out_file = 0;
	file = read_file_opt(root, L"\\gatehouse\\ramdisk", &fsize, 1);
	if (!file) {
		return 0;
	}
	if (img4_payload((const u8 *)file, fsize, "rdsk", payload, &plen) != 0 ||
	    plen < GH_PAGE) {
		gh_log("ramdisk         : not an IMG4 rdsk object\n");
		BS->FreePool(file);
		return 0;
	}
	if (out_file)
		*out_file = file;
	else
		BS->FreePool(file);
	return plen;
}

/* The service guest (gh.h).  Zero unless load_service() placed one. */
u32 gh_svc_core;
u32 gh_svc_cores;
u64 gh_svc_entry;
u64 gh_svc_dtb;
u64 gh_svc_win_base;
u64 gh_svc_win_size;
u64 gh_svc_dma_base;
u64 gh_svc_dma_size;

/* Physical address of Lantern's host mailbox (in XNU's reserved boot-data
 * window).  Published in the service's /chosen so the co-located service can
 * map it via /dev/mem instead of scanning all of RAM for the magic. */
static u64 gh_svc_mb_pa;
static u64 g_svc_dtb_size;

/* Where XNU's memory must stop so its allocator never reissues the service's
 * window.  0 means no service (XNU keeps everything up to the VRAM carveout). */
static u64 gh_svc_ram_top;

/*
 * Reserve a small DMA-capable window below 4 GiB and below XNU's memory
 * window.  The service's /memory node only covers its own window at the top
 * of DRAM, which on a large board is above 4 GiB.  BCM2712's firmware mailbox
 * passes a 32-bit property-buffer address, and platform devices default to a
 * 32-bit coherent mask, so without some low RAM the service cannot allocate
 * mailbox buffers (rpi_firmware_property_list() fails with -ENOMEM).  The
 * pages are handed to the service as a second /memory bank and mapped Normal
 * in its stage-2 table; they are below XNU's dram-base so XNU never sees them.
 */
static int service_alloc_dma(u64 *out_base, u64 *out_size)
{
	static const u64 sizes[] = {
		0x04000000ull,	/* 64 MiB */
		0x02000000ull,	/* 32 MiB */
		0x01000000ull,	/* 16 MiB */
		0x00800000ull,	/* 8 MiB */
		0x00400000ull,	/* 4 MiB */
		0x00200000ull,	/* 2 MiB */
		0x00100000ull,	/* 1 MiB */
	};
	u64 limit = gh_memory_base();
	u32 i;

	if (limit > 0x100000000ull)
		limit = 0x100000000ull;
	for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		u64 sz = sizes[i];
		EFI_PHYSICAL_ADDRESS pa;
		EFI_STATUS s;

		if (limit <= sz)
			continue;
		/* AllocateMaxAddress: either UEFI interpretation of the input
		 * limit leaves the whole range strictly below `limit`. */
		pa = limit - sz;
		s = BS->AllocatePages(AllocateMaxAddress, EfiLoaderData,
		    sz / GH_EFI_PAGE, &pa);
		if (EFI_ERROR(s))
			continue;
		if (!pa || pa + sz <= pa || pa + sz > limit) {
			BS->FreePages(pa, sz / GH_EFI_PAGE);
			continue;
		}
		gh_memset((void *)pa, 0, sz);
		gh_flush_range(pa, sz);
		*out_base = pa;
		*out_size = sz;
		return 0;
	}
	return -1;
}

/*
 * Place the co-located service guest (docs/two-guest.md).  Its Linux Image,
 * initramfs and device tree come from the ESP and land in one RAM window at
 * the top of DRAM, just below the GPU carveout; XNU's window is then trimmed
 * to end where the service's begins.  The device tree is a template built by
 * gatehouse/dt/build_service_dtb.py from QEMU's own machine tree; only the
 * values a loader alone knows (RAM base/size, initramfs placement) are patched
 * here, in place.
 *
 * Returns 0 with the gh_svc_* globals set, or -1 (and nothing placed) so the
 * caller can abort the boot rather than run the service half-initialised.
 */
static int load_service(EFI_FILE_PROTOCOL *root, u64 floor)
{
	void *kfile = 0, *ifile = 0, *dfile = 0;
	u64 ksize = 0, isize = 0, dsize = 0;
	EFI_PHYSICAL_ADDRESS pa;
	EFI_STATUS s;
	u64 top, base, cand;
	int found = 0;
	u8 *dt;
	u8 dtreg[32];
	u64 istart, iend;
	u64 dma_base = 0, dma_size = 0;

	if (!gh_memory_base() || gh_memory_top() <= gh_memory_base()) {
		gh_log("service: no RAM window to place it in\n");
		return -1;
	}
	if (GH_SVC_SIZE + GH_VRAM_SIZE >= gh_memory_size()) {
		gh_log("service: RAM too small for the service window\n");
		return -1;
	}

	kfile = read_file_opt(root, L"\\gatehouse\\service-kernel", &ksize, 1);
	if (!kfile || !ksize) {
		gh_log("service: no \\gatehouse\\service-kernel\n");
		return -1;
	}
	ifile = read_file_opt(root, L"\\gatehouse\\service-initramfs", &isize, 1);
	if (!ifile || !isize) {
		gh_log("service: no \\gatehouse\\service-initramfs\n");
		BS->FreePool(kfile);
		return -1;
	}
	dfile = read_file_opt(root, L"\\gatehouse\\service.dtb", &dsize, 1);
	if (!dfile || !dsize) {
		gh_log("service: no \\gatehouse\\service.dtb\n");
		BS->FreePool(kfile);
		BS->FreePool(ifile);
		return -1;
	}
	if (ksize > GH_SVC_DTB_OFF ||
	    dsize > (GH_SVC_INITRD_OFF - GH_SVC_DTB_OFF) ||
	    isize > (GH_SVC_SIZE - GH_SVC_INITRD_OFF)) {
		gh_log("service: image, dtb or initramfs does not fit\n");
		BS->FreePool(kfile);
		BS->FreePool(ifile);
		BS->FreePool(dfile);
		return -1;
	}

	/*
	 * Place the window as high as free memory allows, 2 MiB aligned (the
	 * Linux Image requirement).  The merged run reaches the top of DRAM,
	 * but the firmware reserves its last pages (ACPI tables, runtime
	 * services) and AllocatePages will not hand those out, so walk the
	 * window down a page at a time until it lands in genuinely free memory.
	 * The window never goes below `floor`, the end of XNU's own window.
	 */
	top = gh_memory_top() - GH_VRAM_SIZE;
	base = (top - GH_SVC_SIZE) & ~(0x200000ull - 1);
	floor = (floor + 0x200000ull - 1) & ~(0x200000ull - 1);
	if (base < floor) {
		gh_log("service: no room above XNU for the service window\n");
		BS->FreePool(kfile);
		BS->FreePool(ifile);
		BS->FreePool(dfile);
		return -1;
	}
	for (cand = base; cand >= floor; cand -= 0x200000ull) {
		pa = cand;
		s = BS->AllocatePages(2 /* AllocateAddress */,
		    1 /* EfiLoaderCode */, GH_SVC_SIZE / GH_EFI_PAGE, &pa);
		if (!EFI_ERROR(s)) {
			base = cand;
			found = 1;
			break;
		}
		if (cand < 0x200000ull) {
			break;
		}
	}
	if (!found) {
		gh_loghex("service: no free RAM for the window below ", base);
		BS->FreePool(kfile);
		BS->FreePool(ifile);
		BS->FreePool(dfile);
		return -1;
	}
	make_range_executable(base, GH_SVC_SIZE);

	if (service_alloc_dma(&dma_base, &dma_size) != 0) {
		gh_log("service: no low DMA window available\n");
		dma_base = 0;
		dma_size = 0;
	} else {
		gh_loghex("service dma     : ", dma_base);
		gh_loghex("service dma size: ", dma_size);
	}
	gh_svc_dma_base = dma_base;
	gh_svc_dma_size = dma_size;

	gh_memcpy((void *)base, kfile, ksize);
	gh_memcpy((void *)(base + GH_SVC_INITRD_OFF), ifile, isize);
	gh_memcpy((void *)(base + GH_SVC_DTB_OFF), dfile, dsize);

	/* FDT properties are big-endian; `reg` is two 64-bit cells per memory
	 * bank (the service window plus the optional low DMA bank) and the
	 * initrd properties one each, so each is two BE words. */
	dt = (u8 *)(base + GH_SVC_DTB_OFF);
	wr32be(dtreg + 0, (u32)(base >> 32));
	wr32be(dtreg + 4, (u32)base);
	wr32be(dtreg + 8, (u32)(GH_SVC_SIZE >> 32));
	wr32be(dtreg + 12, (u32)GH_SVC_SIZE);
	wr32be(dtreg + 16, (u32)(dma_base >> 32));
	wr32be(dtreg + 20, (u32)dma_base);
	wr32be(dtreg + 24, (u32)(dma_size >> 32));
	wr32be(dtreg + 28, (u32)dma_size);
	if (gh_fdt_setprop(dt, "memory", "reg", dtreg, 32) != 0)
		gh_log("service: could not set /memory/reg\n");
	istart = base + GH_SVC_INITRD_OFF;
	iend = istart + isize;
	wr32be(dtreg, (u32)(istart >> 32));
	wr32be(dtreg + 4, (u32)istart);
	if (gh_fdt_setprop(dt, "chosen", "linux,initrd-start",
	    dtreg, 8) != 0)
		gh_log("service: could not set linux,initrd-start\n");
	wr32be(dtreg, (u32)(iend >> 32));
	wr32be(dtreg + 4, (u32)iend);
	if (gh_fdt_setprop(dt, "chosen", "linux,initrd-end", dtreg, 8) != 0)
		gh_log("service: could not set linux,initrd-end\n");
	/*
	 * Tell the service where Lantern's mailbox and the DRAM window are, so
	 * its consumer can map them via /dev/mem and drive the PVG directly
	 * (Slice B: the service owns the mailbox instead of the host process).
	 */
	{
		const char *names[3] = { "lantern,mailbox", "lantern,ram-base",
					 "lantern,ram-size" };
		u64 vals[3] = { gh_svc_mb_pa, gh_memory_base(),
				gh_memory_size() };
		int k;

		for (k = 0; k < 3; k++) {
			wr32be(dtreg + 0, (u32)(vals[k] >> 32));
			wr32be(dtreg + 4, (u32)vals[k]);
			if (gh_fdt_setprop(dt, "chosen", names[k], dtreg, 8) != 0)
				gh_log("service: could not set lantern chosen\n");
		}
	}

	gh_svc_entry = base;
	gh_svc_dtb = base + GH_SVC_DTB_OFF;
	g_svc_dtb_size = dsize;
	gh_svc_win_base = base;
	gh_svc_win_size = GH_SVC_SIZE;
	gh_svc_cores = 1;
	gh_svc_ram_top = base;
	/* gh_svc_core is set beside gh_secondary_count, once the tree's CPU
	 * count is known: the service runs on the first core above XNU's. */

	gh_loghex("service window  : ", base);
	gh_loghex("service kernel  : ", ksize);
	gh_loghex("service initrd  : ", isize);
	gh_loghex("service dtb     : ", gh_svc_dtb);

	/* Read the service's SPI INTIDs from its device tree for the software
	 * distributor, before the guest can touch the GIC. */
	gh_svgic_init((const void *)gh_svc_dtb, dsize);
	/* The service's interrupts come through the paravirtual controller,
	 * not the GIC it does not have. */
	gh_pv_init();

	/* The service core comes up with its caches off and reads the window
	 * and these globals straight from DRAM; clean the boot CPU's dirty
	 * lines so it cannot see stale bytes.  (gh_svc_core is set later,
	 * beside gh_secondary_count, and cleaned there.) */
	gh_flush_range(gh_svc_win_base, gh_svc_win_size);
	gh_flush_range((u64)&gh_svc_entry, sizeof(gh_svc_entry));
	gh_flush_range((u64)&gh_svc_dtb, sizeof(gh_svc_dtb));
	gh_flush_range((u64)&gh_svc_win_base, sizeof(gh_svc_win_base));
	gh_flush_range((u64)&gh_svc_win_size, sizeof(gh_svc_win_size));
	gh_flush_range((u64)&gh_svc_dma_base, sizeof(gh_svc_dma_base));
	gh_flush_range((u64)&gh_svc_dma_size, sizeof(gh_svc_dma_size));
	gh_flush_range((u64)&gh_svc_cores, sizeof(gh_svc_cores));

	BS->FreePool(kfile);
	BS->FreePool(ifile);
	BS->FreePool(dfile);
	return 0;
}

/* Does the whitespace-separated token list `hay` contain a token starting with
 * `needle`?  Boot args are a flat string here; matching at token boundaries
 * avoids false positives such as "xfips_mode=" for "fips_mode=" and stays
 * inside the string instead of reading past its terminator. */
static int cmd_has(const char *hay, const char *needle)
{
	u64 n = gh_strlen(needle);
	u64 hlen, i;

	if (!n) {
		return 1;
	}
	if (!hay) {
		return 0;
	}
	hlen = gh_strlen(hay);
	if (n > hlen) {
		return 0;
	}
	for (i = 0; i + n <= hlen; i++) {
		if ((i == 0 || hay[i - 1] == ' ' || hay[i - 1] == '\t') &&
		    gh_memcmp(hay + i, needle, n) == 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * Resolve the runtime CPU topology.  Preference: an explicit config.txt
 * cpus= override, then the firmware device tree (which knows which cores are
 * populated and how they are clustered), then the machine description / ADT
 * template count.  The result is capped to the Gatehouse/XNU per-CPU tables
 * and always contains at least one CPU.
 */
static int resolve_cpu_topology(const struct gh_config *cfg, u32 fallback,
    gh_cpu_topology *out, u32 *out_count)
{
	const gh_cpu_topology *fw = gh_board_rpi_cpu_topology();
	u32 target;
	int source;

	gh_memset(out, 0, sizeof(*out));
	if (fw && fw->count) {
		*out = *fw;
		source = 1;
	} else {
		source = 0;
	}

	if (cfg->cpus_set) {
		target = cfg->cpus;
		source = 2;
	} else if (out->count) {
		target = out->count;
	} else {
		target = fallback ? fallback : 1;
	}
	if (target < 1)
		target = 1;
	if (target > GH_CPU_MAX) {
		gh_loghex("cpus: count clamped to GH_MAX_CPUS: ",
		    (u64)GH_CPU_MAX);
		target = GH_CPU_MAX;
	}
	if (out->count > target) {
		out->count = target;
	} else while (out->count < target) {
		u32 i = out->count;
		gh_cpu_desc *d = &out->cpus[i];

		gh_memset(d, 0, sizeof(*d));
		d->mpidr = i;
		d->aff1 = (i >> 8) & 0xffu;
		d->aff0 = i & 0xffu;
		if (out->cpus[0].compatible_len) {
			d->compatible_len = out->cpus[0].compatible_len;
			gh_memcpy(d->compatible, out->cpus[0].compatible,
			    d->compatible_len);
		}
		out->count++;
	}
	gh_cpu_topology_recluster(out);

	/* Publish the MPIDR -> linear index table before any secondary or the
	 * service starts.  The secondaries run with caches off, so clean it to
	 * the point of coherency as well. */
	{
		u32 n = out->count < GH_MAX_CPUS ? out->count : GH_MAX_CPUS;
		u32 i;

		for (i = 0; i < n; i++)
			gh_cpu_mpidr[i] = out->cpus[i].mpidr & 0xffffu;
		gh_cpu_mpidr_count = n;
		gh_flush_range((u64)gh_cpu_mpidr, sizeof(gh_cpu_mpidr));
		gh_flush_range((u64)&gh_cpu_mpidr_count,
		    sizeof(gh_cpu_mpidr_count));
	}

	gh_log("cpus            : ");
	gh_uart_putdec(out->count);
	gh_log(" (");
	if (source == 2)
		gh_log("config.txt override");
	else if (source == 1)
		gh_log("firmware device tree");
	else
		gh_log("machine template");
	gh_log("), ");
	gh_uart_putdec(out->cluster_count);
	gh_log(" cluster(s)\n");
	*out_count = out->count;
	return 0;
}

/*
 * Rewrite the ADT's /cpus, GIC geometry and /chosen/boot-args from the runtime
 * topology.  The new tree is assembled in a scratch window and copied back
 * before deviceTreeP or boot_args references are published; the ADT has
 * variable-length properties, so the old tree must not be edited in place
 * while growing or shrinking /cpus.
 */
static u64 gh_rd_timebase_hz(void)
{
	u64 v = 0;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v ? v : GH_TIMEBASE_HZ;
}

static int rewrite_dt_cpus(u64 dt_phys, u64 *dtsize,
    const gh_cpu_topology *topo)
{
	EFI_PHYSICAL_ADDRESS scratch = 0;
	UINTN pages = (GH_DT_MAX + GH_EFI_PAGE - 1) / GH_EFI_PAGE;
	EFI_STATUS s;
	u64 out_size = 0;
	u64 timebase = gh_rd_timebase_hz();

	if (!dt_phys || !dtsize || !*dtsize || !topo)
		return 0;
	s = BS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages,
	    &scratch);
	if (EFI_ERROR(s) || !scratch) {
		gh_log("device tree     : no scratch window for CPU rewrite\n");
		return -1;
	}
	if (gh_adt_rewrite_cpus((const u8 *)dt_phys, *dtsize,
	    (u8 *)scratch, GH_DT_MAX, &out_size, topo, timebase,
	    GH_GIC_VERSION, GH_GIC_REDIST_FRAME) != 0) {
		gh_log("device tree     : CPU topology rewrite failed\n");
		BS->FreePages(scratch, pages);
		return -1;
	}
	gh_memcpy((void *)dt_phys, (void *)scratch, out_size);
	*dtsize = out_size;
	BS->FreePages(scratch, pages);
	gh_loghex("device tree     : timebase hz ", timebase);
	gh_loghex("device tree     : rewritten, size ", *dtsize);
	return 0;
}

static int load_and_jump(void)
{
	EFI_FILE_PROTOCOL *root;
	void *kfile = 0;
#ifndef GH_TREE_FROM_TRESTLE
	void *dtfile = 0;
#endif
	u64 ksize = 0, dtsize = 0;
	static gh_macho m;
	u64 span, alloc_sz, npages;
	u64 dt_off, ba_off, boot_off, panic_off, top_off, xa_off = 0;
	EFI_PHYSICAL_ADDRESS img = 0;
	EFI_STATUS s;
	u64 dt_phys, ba_phys, top_of_kernel;
	u8 *p;
	u64 tc_phys = 0, tc_len = 0;
	const u8 *rd_payload = 0;
	u8 *rd_file = 0;
	u64 rd_len = 0, rd_off = 0;
#ifdef GH_LANTERN_HOST_TRANSPORT
	u64 mb_off = 0;
#endif
	int init_arg = 0;
	u32 intx_lines = 0;
	static struct gh_config cfg;
	struct gh_kext_input kx[GH_MAX_INJECT_KEXTS];
	int nk = 0;
	u64 auxkc_size = 0;
	u64 auxkc_pa = 0;
	struct gh_video video;
	int have_video;
	static gh_cpu_topology cpu_topo;
	u32 resolved_cpus = 0;
	static char picker_bootargs[GH_CONFIG_BOOTARGS_MAX];
	int have_picker_bootargs = 0;

	root = open_root();
	if (!root) {
		return -1;
	}

	/*
	 * The optional configuration, read before anything that consumes it --
	 * in particular the CPU count, which the device tree's /cpus and the
	 * GIC redistributor region follow from.  \gatehouse\config.txt sits next
	 * to the kernel on the ESP; an absent file keeps every default.
	 */
	gh_boot_stage(root, "1: reading config");
	gh_config_defaults(&cfg);
	{
		u64 csize = 0;
		u8 *cfile = read_file_opt(root, L"\\gatehouse\\config.txt",
		    &csize, 1);

		if (cfile) {
			gh_config_parse(&cfg, (const char *)cfile, csize);
			BS->FreePool(cfile);
		}
		gh_picker_load_settings(BS, root, &cfg);
		gh_config_describe(&cfg);
	}

	gh_boot_stage(root, "2: starting boot picker");
	/* The picker draws on the firmware GOP before XNU claims it. */
	gh_memset(&video, 0, sizeof(video));
	have_video = gop_video(&video);
	if (cfg.picker && have_video) {
		for (;;) {
			struct gh_picker_result pr;

			gh_memset(&pr, 0, sizeof(pr));
			if (gh_picker_show(ST, BS, g_image_handle,
			    g_boot_volume, &video, &cfg, root, &pr) != 0) {
				gh_log("picker: unavailable; booting default\n");
				break;
			}
			if (pr.action == GH_PICKER_CHAINLOAD) {
				gh_picker_chainload(ST, BS, g_image_handle,
				    pr.volume, pr.path);
				/* A returning EFI image comes back to the picker. */
				gh_memset(&video, 0, sizeof(video));
				have_video = gop_video(&video);
				if (!have_video)
					break;
				continue;
			}
			if (pr.action == GH_PICKER_BOOT_MACOS) {
				if (pr.volume && pr.volume != g_boot_volume) {
					EFI_FILE_PROTOCOL *nr =
					    gh_picker_open_volume(BS, pr.volume);

					if (nr) {
						root->Close(root);
						root = nr;
						g_boot_volume = pr.volume;
					}
				}
				if (pr.bootargs_set) {
					u64 k = 0;
					while (pr.bootargs[k] &&
					    k + 1 < sizeof(picker_bootargs)) {
						picker_bootargs[k] =
						    pr.bootargs[k];
						k++;
					}
					picker_bootargs[k] = 0;
					have_picker_bootargs = 1;
				}
				gh_uart_puts("picker: selected macOS");
				if (have_picker_bootargs)
					gh_uart_puts(" (edited boot args)");
				gh_uart_putc('\n');
			}
			break;
		}
	}
	gh_boot_stage(root, "3: startup chime");
	if (cfg.boot_chime) {
		gh_audio_play_startup(BS, root, &cfg, cfg.chime_max);
	}
	gh_overcommit = cfg.overcommit;
	gh_shadow_request = cfg.shadow;

	gh_boot_stage(root, "4: loading kernel");
	kfile = read_file(root, L"\\gatehouse\\kernel", &ksize);
	if (!kfile) {
		gh_log("kernel read failed\n");
		return -1;
	}
	gh_loghex("kernel file size: ", ksize);

	gh_boot_stage(root, "5: preparing kernel and service");
	if (gh_macho_parse(&m, (const u8 *)kfile, ksize) != 0) {
		gh_log("macho parse failed\n");
		return -1;
	}
	gh_loghex("link base       : ", m.link_base);
	gh_loghex("entry (VA)      : ", m.entry);
	gh_loghex("image span      : ", m.text_size);
	gh_uart_puts("segments        : ");
	gh_uart_putdec(m.nsegs);
	nl();
	if (m.is_fileset) {
		gh_uart_puts("image kind      : kernel collection (MH_FILESET)\n");
		gh_loghex("fileset slices  : ", m.nfileset);
		gh_loghex("kernel slice VA : ", m.kslice_vmaddr);

		/*
		 * Gatehouse-time kext injection.  The Boot KC's header page is
		 * full, so the kexts go into an in-memory auxiliary kernel
		 * collection instead (see kext.c's gh_auxkc_build); it is built
		 * once the window below the trust cache is reserved, further
		 * down.  Collect and measure here.
		 */
		nk = collect_kexts(root, kx);
		if (nk > 0) {
			auxkc_size = gh_auxkc_size(kx, (u32)nk);
			if (auxkc_size == 0) {
				gh_log("kext: none could be parsed\n");
			} else {
				gh_loghex("auxkc size      : ", auxkc_size);
			}
		}
	}

	/*
	 * One contiguous window, laid out so that XNU's "everything below
	 * topOfKernelData belongs to the kernel" rule keeps the panic region
	 * alive:
	 *
	 *   [trust cache][image][device tree][boot_args] ... [panic log][ramdisk]
	 *
	 * The panic region sits at a fixed offset from the image base, and
	 * Gatehouse writes /pram from the address the image actually landed
	 * at (the tree is a template, not a layout).
	 *
	 * A restore ramdisk, when the ESP carries one, goes above the panic log
	 * and inside the same window: arm_vm_physmap_init() maps everything from
	 * end_kern up to topOfKernelData in one go -- "Device Tree (if not
	 * locked down), RAM Disk (if present), bootArgs" -- and hands only what
	 * is above topOfKernelData to the VM layer.  A ramdisk anywhere else is
	 * free memory that the allocator reissues underneath the guest.
	 */
	span = (m.text_size + GH_PAGE - 1) & ~(GH_PAGE - 1);
	dt_off = span;
	ba_off = (dt_off + GH_DT_MAX + GH_PAGE - 1) & ~(GH_PAGE - 1);
	boot_off = ba_off + GH_PAGE * 4;
	panic_off = (boot_off + GH_PANIC_ALIGN - 1) & ~(GH_PANIC_ALIGN - 1);
	if (panic_off < GH_PANIC_OFF)
		panic_off = GH_PANIC_OFF;
	if (panic_off < boot_off) {
		gh_log("panic region collides with boot data\n");
		return -1;
	}
	top_off = (panic_off + GH_PANIC_SIZE + GH_PAGE - 1) & ~(GH_PAGE - 1);
	rd_len = read_ramdisk(root, &rd_payload, &rd_file);
	if (rd_len) {
		rd_off = top_off;
		top_off = (rd_off + rd_len + GH_PAGE - 1) & ~(GH_PAGE - 1);
	}
#ifdef GH_LANTERN_HOST_TRANSPORT
	/*
	 * Lantern's host mailbox rides at the end of the same reserved window.
	 * That window is what boot_args calls topOfKernelData, so XNU maps it
	 * but never gives it to the VM allocator: the page survives the boot
	 * without carving a hole in the machine's DRAM window.
	 */
	mb_off = top_off;
	top_off += GH_PAGE;
#endif
	/*
	 * The xART host-state window (see gh.h): the persisted keystore seeds.
	 * It rides in the same reserved kernel window as the mailbox, so it
	 * survives after XNU takes over and the co-located service can map it.
	 */
	xa_off = top_off;
	top_off += GH_XART_STATE_SIZE;
	/*
	 * AllocatePages() counts 4 KiB pages whatever the CPU's translation
	 * granule is, so the count must use GH_EFI_PAGE.  GH_PAGE stays in the
	 * alignment arithmetic below, where XNU's 16 KiB granule is what matters.
	 */
	alloc_sz = top_off;
	npages = (alloc_sz + GH_EFI_PAGE - 1) / GH_EFI_PAGE;

	/*
	 * Ask the firmware what RAM this machine has.  Everything below --
	 * the kernel window, /chosen dram-base and dram-size, the stage-2
	 * map -- is derived from this answer; no build-time constant guesses
	 * the machine.
	 */
	if (gh_memory_discover(BS) != 0) {
		gh_log("cannot determine the machine's RAM\n");
		return -1;
	}
	gh_loghex("RAM base        : ", gh_memory_base());
	gh_loghex("RAM top         : ", gh_memory_top());

	/*
	 * Pick the physical base of the kernel image.  The constraints are in
	 * the block below; the short version is that the mach header's
	 * physical address has to be congruent to its link address modulo the
	 * L2 block size, and the whole window has to fit in the machine's RAM.
	 */
	{
		/*
		 * XNU builds its bootstrap KVA mapping out of L2 block
		 * descriptors (32 MB with the 16 KB granule) and maps
		 * virtualBase to physBase one block at a time.  It also
		 * computes every kernel address as "physical + (virtualBase -
		 * physBase)", while the addresses baked into the Mach-O are
		 * the virtual ones.  Together those force the physical base of
		 * the mach header to be congruent to the link base modulo the
		 * L2 block size; iBoot guarantees this on real hardware and
		 * XNU is entitled to assume it.  A 16 KB offset here silently
		 * shifts the whole KVA mapping into unmapped memory, so every
		 * candidate is congruent by construction.
		 *
		 * The middle of the machine's RAM is the first choice: it
		 * leaves the largest possible room above for firmware runtime
		 * data and below for the banner and boot objects, and it is
		 * where iBoot's own layout lands on the bring-up machine.
		 * Firmware may already own pages there, so walk outwards until
		 * the allocation succeeds, staying inside the RAM window.
		 */
		const u64 plane = GH_BOOT_L2_BLOCK;
		const u64 low = m.link_base & (plane - 1);
		const u64 base = gh_memory_base();
		const u64 top = gh_memory_top();
		u64 lo_lim, up_lim, lim, cand, c;
		int found = 0;

		if (low & (GH_PAGE - 1)) {
			gh_log("kernel window: link base is not 16K aligned\n");
			return -1;
		}
		if (top <= base || alloc_sz > top - base) {
			gh_log("kernel window: does not fit in RAM\n");
			return -1;
		}

		/* Smallest/largest congruent addresses that still fit. */
		lim = top - alloc_sz;
		if (lim < low) {
			gh_log("kernel window: no congruent address fits\n");
			return -1;
		}
		lo_lim = (base & ~(plane - 1)) + low;
		if (lo_lim < base)
			lo_lim += plane;
		up_lim = (lim & ~(plane - 1)) + low;
		if (up_lim > lim) {
			if (up_lim < plane) {
				gh_log("kernel window: no congruent address fits\n");
				return -1;
			}
			up_lim -= plane;
		}

		cand = lo_lim;
		/*
		 * Prefer the lowest congruent address.  XNU is handed
		 * [physBase, physBase + boot_args.memSize), and Gatehouse sets
		 * memSize to the RAM above the window -- so a window near the
		 * bottom of RAM reports (hw.memsize) and manages nearly all of
		 * it.  iBoot lands in the middle of RAM on real hardware, but
		 * nothing here depends on that, and a middle window halves the
		 * memory the kernel sees (About This Mac, and the jetsam limits
		 * that follow from it).  The candidate is still congruent to
		 * the link base modulo the L2 block, which is the real
		 * constraint.
		 */
		if (cand < lo_lim)
			cand = lo_lim;
		if (cand > up_lim)
			cand = up_lim;
		if (cand < lo_lim) {
			gh_log("kernel window: no congruent address fits\n");
			return -1;
		}

		for (c = cand; c >= lo_lim && c <= up_lim; c -= plane) {
			EFI_PHYSICAL_ADDRESS pa = c;

			s = BS->AllocatePages(2 /* AllocateAddress */,
			    1 /* EfiLoaderCode */, npages, &pa);
			if (!EFI_ERROR(s)) {
				img = c;
				found = 1;
				break;
			}
			if (c < plane)
				break;
		}
		if (!found) {
			for (c = cand + plane; c <= up_lim; c += plane) {
				EFI_PHYSICAL_ADDRESS pa = c;

				s = BS->AllocatePages(2 /* AllocateAddress */,
				    1 /* EfiLoaderCode */, npages, &pa);
				if (!EFI_ERROR(s)) {
					img = c;
					found = 1;
					break;
				}
			}
		}
		if (!found) {
			gh_log("no free RAM for the kernel window\n");
			return -1;
		}
	}
	gh_loghex("image phys      : ", img);

	/*
	 * Now that the image base is final, publish the mailbox address the
	 * service will map.  It rides at img + mb_off, and the service DTB patch
	 * (load_service) needs the real value -- computing it earlier, before
	 * img was allocated, published a wrong address and the service rejected
	 * the mailbox as outside its RAM window.
	 */
#ifdef GH_LANTERN_HOST_TRANSPORT
	gh_svc_mb_pa = img + mb_off;
#endif

	if (gh_macho_load_flat(&m, img, &top_of_kernel) != 0) {
		gh_log("flat load failed\n");
		return -1;
	}
	gh_loghex("top of kernel   : ", top_of_kernel);

	/*
	 * Place the service guest, if asked for.  Doing it here fixes the
	 * service window address before the device tree's dram-size and the
	 * boot_args memSize are computed further down, so XNU is told about
	 * exactly the memory the service does not own.
	 */
	if (cfg.service) {
		if (load_service(root, img + alloc_sz) != 0) {
			gh_log("service: failed to place the service guest\n");
			return -1;
		}
		/* Under overcommit the service is a context on core 0, not a
		 * PSCI-started core: nothing to bring up separately. */
		if (cfg.overcommit) {
			gh_svc_cores = 0;
		}
		bootlog_flush(root);
	}
#ifdef GH_LANTERN_HOST_TRANSPORT
	if (gh_lantern_mailbox_init(img + mb_off) != 0)
		return -1;
#endif
	gh_xart_state_init(img + xa_off);
	if (rd_len) {
		gh_memcpy((u8 *)img + rd_off, rd_payload, rd_len);
		BS->FreePool(rd_file);
		rd_file = 0;
		gh_loghex("ramdisk         : ", img + rd_off);
		gh_loghex("ramdisk size    : ", rd_len);
	}

	/*
	 * Complete the load.  An ordinary kernel is linked but not relocated:
	 * its pointers are still in their encoded LC_DYLD_CHAINED_FIXUPS form
	 * and resolving them is what iBoot does before jumping into a raw
	 * kernel (arm_init dereferences one a few hundred instructions in).
	 *
	 * A kernel collection is different: everything in it is already
	 * resolved against the collection base and XNU *itself* walks the
	 * chains, PAC-signing each rebase with the VA configuration its own
	 * start.s installed (arm_slide_rebase_and_sign_image ->
	 * kernel_collection_slide).  Fixing it up here would sign it under
	 * UEFI's VA size and break every authenticated pointer in the image.
	 */
	if (m.is_fileset) {
		gh_log("chained fixups  : deferred to XNU (kernel collection)\n");
	} else {
		gh_apply_fixups(&m, (u8 *)img);
	}

	/*
	 * The device tree, in Apple's encoding (see dt/build_adt.py): XNU's
	 * pexpert parses boot_args->deviceTreeP as an ADT, not as a .dtb.  It is
	 * read before the kernel is patched, because its properties are machine
	 * values -- the PCIe INTx fold below needs /arm-io/pcie's line count.
	 */
	dt_phys = img + dt_off;
#ifdef GH_TREE_FROM_TRESTLE
	/*
	 * Build the tree with Trestle, the platform library, in place of the
	 * ESP's gatehouse.adt.  The two trees are the same -- tools/adt_diff.py
	 * checks them node for node -- so this is the standalone extraction
	 * running on the boot path.  The boot facts Trestle cannot know (RAM,
	 * the panic region, the CPU count) are filled in first; the machine
	 * description carries the rest.
	 */
	{
		trestle_machine *tm = trestle_machine_selected();
		usize twritten = 0;

		tm->dt_base = dt_phys;
		tm->dt_capacity = GH_DT_MAX;
		tm->panic_phys = img + panic_off;
		tm->panic_size = GH_PANIC_SIZE;
		trestle_machine_set_memory(tm, gh_memory_base(),
		    gh_memory_size() - GH_VRAM_SIZE);
		resolve_cpu_topology(&cfg, tm->cpu_count, &cpu_topo,
		    &resolved_cpus);
		trestle_machine_set_cpus(tm, resolved_cpus);

		if (trestle_main(tm, &twritten) == TRESTLE_OK && twritten != 0) {
			dtsize = (u64)twritten;
			if (rewrite_dt_cpus(dt_phys, &dtsize, &cpu_topo) != 0)
				gh_loghex("device tree     : keeping Trestle size ",
				    dtsize);
			gh_log("device tree     : built by Trestle\n");
			gh_loghex("device tree     : ", dt_phys);
			gh_loghex("device tree size: ", dtsize);
		} else {
			gh_log("trestle build failed\n");
			dtsize = 0;
			dt_phys = 0;
		}
	}
#else
	dtfile = read_file(root, L"\\gatehouse\\gatehouse.adt", &dtsize);
	if (dtfile && dtsize) {
		if (dtsize > GH_DT_MAX) {
			gh_log("device tree too large, truncating\n");
			dtsize = GH_DT_MAX;
		}
		gh_memcpy((void *)dt_phys, dtfile, dtsize);
		BS->FreePool(dtfile);
		dtfile = 0;
		{
			int tmpl = gh_adt_count_children((const u8 *)dt_phys,
			    dtsize, "cpus");

			resolve_cpu_topology(&cfg,
			    tmpl > 0 ? (u32)tmpl : 1u, &cpu_topo,
			    &resolved_cpus);
			(void)rewrite_dt_cpus(dt_phys, &dtsize, &cpu_topo);
		}
		gh_loghex("device tree     : ", dt_phys);
		gh_loghex("device tree size: ", dtsize);
	} else {
		gh_log("no device tree provided\n");
		dtsize = 0;
		dt_phys = 0;
	}
#endif
	if (dtsize) {
		const u8 *v = 0;
		u32 vlen = 0;

		if (gh_adt_get_property((const u8 *)dt_phys, dtsize,
		    "arm-io/pcie", "interrupt-line-count", &v, &vlen) == 0 &&
		    vlen >= 4) {
			intx_lines = (u32)v[0] | ((u32)v[1] << 8) |
			    ((u32)v[2] << 16) | ((u32)v[3] << 24);
		}
	}

	/* Deliberate deviations from the shipped image (see patch.c). */
	{
		int np = gh_patch_kernel((u8 *)img, span, &m, intx_lines);
		gh_loghex("kernel patches  : ", (u64)np);
	}

	/*
	 * Bring-up handover (see patch.c): an optional one-line file on the
	 * ESP naming the program to run as PID 1.  Present only while a machine
	 * is being brought up -- a complete root volume does not need it -- and
	 * absent by default, so an ordinary boot runs launchd.
	 */
	{
		char init[64];
		u64 fsize = 0;
		u8 *file = read_file(root, L"\\gatehouse\\init", &fsize);

		if (file) {
			u64 n = 0;

			while (n < fsize && (file[n] == ' ' || file[n] == '\t')) {
				n++;
			}
			gh_memcpy(init, file, fsize - n < sizeof(init) - 1 ?
			    fsize - n : sizeof(init) - 1);
			init[fsize - n < sizeof(init) - 1 ? fsize - n :
			    sizeof(init) - 1] = 0;
			for (n = 0; init[n] && init[n] != '\n' &&
			    init[n] != '\r'; n++) {
			}
			init[n] = 0;
			if (n) {
				gh_log("init override   : ");
				gh_log(init);
				nl();
				gh_loghex("init override   : ",
				    (u64)gh_patch_init_program((u8 *)img, span,
				    &m, init));
			}
			if (n) {
				/*
				 * XNU gives PID 1 one argument, and only when
				 * RB_SINGLE is set.  A rescue shell wants a
				 * path there ("sh /dev/console"), so that it
				 * opens the console itself -- PID 1 starts
				 * with no descriptors, so nothing else can
				 * read the console for it.
				 */
				char initarg[64];
				u64 asize = 0;
				u8 *afile = read_file_opt(root,
				    L"\\gatehouse\\initarg", &asize, 1);

				if (afile) {
					u64 k = 0;

					while (k < asize && (afile[k] == ' ' ||
					    afile[k] == '\t')) {
						k++;
					}
					gh_memcpy(initarg, afile,
					    asize - k < sizeof(initarg) - 1 ?
					    asize - k : sizeof(initarg) - 1);
					initarg[asize - k < sizeof(initarg) - 1 ?
					    asize - k : sizeof(initarg) - 1] = 0;
					for (k = 0; initarg[k] &&
					    initarg[k] != '\n' &&
					    initarg[k] != '\r'; k++) {
					}
					initarg[k] = 0;
					if (k) {
						gh_log("init argument   : ");
						gh_log(initarg);
						nl();
						init_arg =
						    gh_patch_init_argument(
						    (u8 *)img, span, top_off,
						    &m, initarg, boot_off);
						gh_loghex("init argument   : ",
						    (u64)init_arg);
					}
					BS->FreePool(afile);
				}
			}
			BS->FreePool(file);
		}
	}

	/*
	 * The device tree was read above, before the kernel was patched, so its
	 * machine values were available to patch.c.  dt_phys/dtsize are live.
	 */

	/*
	 * iBoot's other job for the kernel's trust caches: find the static cache
	 * the boot chain is willing to vouch for, put it in memory below
	 * topOfKernelData, and publish its range in /chosen/memory-map.  XNU's
	 * load_static_trust_cache() reads exactly that property; without it
	 * AMFI rejects every platform binary (launchd included).
	 */
	if (dtsize) {
		if (load_trust_cache(root, img, rd_len != 0,
		    &tc_phys, &tc_len) == 0) {
			u64 range[2];

			range[0] = tc_phys;
			range[1] = tc_len;
			if (gh_adt_add_property((u8 *)dt_phys, GH_DT_MAX,
			    "chosen/memory-map", "TrustCache", range,
			    sizeof(range), &dtsize) == 0) {
				gh_loghex("memory-map      : TrustCache ", tc_phys);
				gh_loghex("memory-map      : length ", tc_len);
			} else {
				gh_log("memory-map      : could not publish TrustCache\n");
			}
		}

		/*
		 * The injected kexts live in an in-memory auxiliary kernel
		 * collection, published the same way (arm_vm_prot_init() reads
		 * "AuxKC" and "AuxKC-mach_header").  arm_vm_auxkc_init()
		 * requires the AuxKC's read-only top to meet the address just
		 * below the Boot KC and the static trust cache, so it is placed
		 * immediately below the trust cache, filling the gap exactly.
		 */
		if (auxkc_size && tc_phys) {
			u8 kcuuid[16];
			u64 apages = auxkc_size;
			EFI_PHYSICAL_ADDRESS pa = (tc_phys - apages) &
			    ~(GH_PAGE - 1);
			u64 arange[2], hrange[2];

			s = BS->AllocatePages(2 /* AllocateAddress */,
			    1 /* EfiLoaderCode */, apages / GH_EFI_PAGE, &pa);
			if (EFI_ERROR(s)) {
				gh_log("auxkc: no pages below the trust cache\n");
			} else if (gh_kc_uuid(&m, kcuuid) != 0) {
				gh_log("auxkc: no boot KC UUID\n");
				BS->FreePages(pa, apages / GH_EFI_PAGE);
			} else if (gh_auxkc_build((u8 *)pa, auxkc_size, kx,
			    (u32)nk, m.cputype, m.cpusubtype,
			    0 /* vmaddrs are offsets; XNU slides by auxkc_base */,
			    kcuuid) != 0) {
				gh_log("auxkc: build failed\n");
				BS->FreePages(pa, apages / GH_EFI_PAGE);
			} else {
				auxkc_pa = pa;
				arange[0] = pa;
				arange[1] = apages;
				hrange[0] = pa;
				hrange[1] = 0x4000;
				if (gh_adt_add_property((u8 *)dt_phys,
				    GH_DT_MAX, "chosen/memory-map", "AuxKC",
				    arange, sizeof(arange), &dtsize) == 0 &&
				    gh_adt_add_property((u8 *)dt_phys,
				    GH_DT_MAX, "chosen/memory-map",
				    "AuxKC-mach_header", hrange,
				    sizeof(hrange), &dtsize) == 0) {
					gh_loghex("memory-map      : AuxKC ", pa);
					gh_loghex("memory-map      : length ", apages);
				} else {
					gh_log("memory-map      : could not publish AuxKC\n");
				}
			}
		}

		/* The collection has a copy of the kexts; release the originals. */
		{
			int ki;

			for (ki = 0; ki < nk; ki++) {
				BS->FreePool((void *)kx[ki].data);
			}
			nk = 0;
		}

		/*
		 * A restore ramdisk is handed over the same way: a { paddr,
		 * length } pair that IOKitBSDInit turns into /dev/md0 before
		 * the root device is picked.
		 */
		if (rd_len) {
			u64 range[2];

			range[0] = img + rd_off;
			range[1] = rd_len;
			if (gh_adt_add_property((u8 *)dt_phys, GH_DT_MAX,
			    "chosen/memory-map", "RAMDisk", range,
			    sizeof(range), &dtsize) == 0) {
				gh_loghex("memory-map      : RAMDisk ", range[0]);
				gh_loghex("memory-map      : length ", rd_len);
			} else {
				gh_log("memory-map      : could not publish RAMDisk\n");
			}
		}
	}

	/*
	 * The tree is a template.  The machine's DRAM window, the panic
	 * region's address and the SoC window that ends where RAM begins all
	 * depend on the firmware map and on where the image landed, so patch
	 * them here, before XNU sees the tree.  Every edit is in place: no
	 * property grows or shrinks, so boot_args->deviceTreeP stays valid.
	 */
	if (dtsize) {
		u64 dram[2];
		u64 pram[2];
		u64 vram[2];
		u8 ranges[24];
		const u8 *old = 0;
		u32 old_len = 0;

		dram[0] = gh_memory_base();
		/*
		 * The top GH_VRAM_SIZE of DRAM is the GPU's carveout, not
		 * memory XNU may allocate.  The Lantern mailbox still publishes
		 * the full window, so the host maps the carveout too.  When the
		 * service guest is present its window sits just below the
		 * carveout and XNU's window ends where the service's begins.
		 */
		if (gh_svc_ram_top) {
			dram[1] = gh_svc_ram_top - gh_memory_base();
		} else {
			dram[1] = gh_memory_size() - GH_VRAM_SIZE;
		}
		pram[0] = img + panic_off;
		pram[1] = GH_PANIC_SIZE;
		vram[0] = gh_memory_top() - GH_VRAM_SIZE;
		vram[1] = GH_VRAM_SIZE;

		if (gh_adt_set_property((u8 *)dt_phys, GH_DT_MAX, "chosen",
		    "dram-base", &dram[0], sizeof(dram[0]), &dtsize) != 0 ||
		    gh_adt_set_property((u8 *)dt_phys, GH_DT_MAX, "chosen",
		    "dram-size", &dram[1], sizeof(dram[1]), &dtsize) != 0)
			gh_log("device tree     : could not set the dram window\n");

		if (gh_adt_set_property((u8 *)dt_phys, GH_DT_MAX, "pram",
		    "reg", pram, sizeof(pram), &dtsize) != 0)
			gh_log("device tree     : could not set the panic region\n");

		/*
		 * The size is a separate property, and XNU maps exactly that
		 * many bytes.  A template that says 0 maps nothing, and
		 * check_for_panic_log() takes a level-3 translation fault on
		 * its first read.
		 */
		{
			u32 panic_size = (u32)GH_PANIC_SIZE;

			if (gh_adt_set_property((u8 *)dt_phys, GH_DT_MAX,
			    "chosen", "embedded-panic-log-size", &panic_size,
			    sizeof(panic_size), &dtsize) != 0)
				gh_log("device tree     : could not set the panic log size\n");
		}

		/*
		 * /vram is what iBoot fills with the GPU carveout.  IOSurface
		 * registers "PurpleGfxMem" from it, and the default framebuffer
		 * waits for that region before the GPU can finish starting.
		 */
		if (gh_adt_set_property((u8 *)dt_phys, GH_DT_MAX, "vram",
		    "reg", vram, sizeof(vram), &dtsize) != 0)
			gh_log("device tree     : could not set the VRAM window\n");

		/*
		 * /arm-io "ranges" is { child 0, SoC base, window size }: the
		 * device window runs from the SoC base to the start of RAM.
		 * XNU resolves every arm-io child's reg through it, so a
		 * machine whose RAM begins somewhere else needs it to match.
		 */
		if (gh_adt_get_property((const u8 *)dt_phys, dtsize, "arm-io",
		    "ranges", &old, &old_len) == 0 &&
		    old_len == sizeof(ranges)) {
			u64 soc;

			gh_memcpy(ranges, old, sizeof(ranges));
			soc = rd64le(ranges + 8);
			if (gh_memory_base() > soc) {
				wr64le(ranges + 16,
				    gh_memory_base() - soc);
				if (gh_adt_set_property((u8 *)dt_phys,
				    GH_DT_MAX, "arm-io", "ranges", ranges,
				    sizeof(ranges), &dtsize) != 0)
					gh_log("device tree     : could not set "
					    "the arm-io window\n");
			}
		}

		gh_loghex("dram base       : ", dram[0]);
		gh_loghex("dram size       : ", dram[1]);

		/*
		 * With the tree final, take Lantern's windows, interrupts and
		 * GIC distributor from it.  Stage 2 runs after this and maps
		 * exactly what the machine description says.
		 */
		gh_lantern_configure_adt((const u8 *)dt_phys, dtsize);
	}

	/* boot args */
	ba_phys = img + ba_off;
	{
		/*
		 * The boot_args window starts at the bottom of the boot data,
		 * not at the kernel: start.s moves both bases up to the mach
		 * header before it builds the bootstrap mapping, so the kernel's
		 * own addresses are unaffected, while the trust cache -- which
		 * arm_vm_prot_init() only accepts below segLOWEST -- is inside
		 * the physical aperture it maps.
		 */
		u64 win_base = auxkc_pa ? auxkc_pa :
		    (tc_len ? tc_phys : img);
		u64 win_virt = m.link_base - (img - win_base);
		/*
		 * deviceTreeP is a *virtual* address, as it is on Apple
		 * hardware: XNU dereferences it directly once its bootstrap
		 * KVA mapping is live, and SecureDTIsLockedDown() decides
		 * whether the tree sits in front of the kernel by comparing
		 * kvtophys(deviceTreeP) against kvtophys(&_mh_execute_header).
		 * Handing over a physical address there makes that comparison
		 * meaningless (it reads as "locked down", which puts the tree
		 * in EXTRADATA, and then requires the trust cache to sit
		 * immediately after it).
		 */
		u64 dt_va = win_virt + (dt_phys - win_base);
		/*
		 * topOfKernelData must cover every byte of boot data: the
		 * kernel maps [end_kern, topOfKernelData) read-write, slides
		 * the device tree inside it (PE_slide_devicetree) and then
		 * hands everything from topOfKernelData up to the VM layer as
		 * free memory.
		 *
		 * It must also sit at least one L2 block length ("twig") above
		 * physBase.  arm_vm_physmap_init() packs the physical aperture
		 * into the separate physmap window as a list of slices whose
		 * virtual addresses are block-aligned one after another, and its
		 * final check
		 *
		 *   assert((temp_ptov_table[ptov_index-1].va +
		 *           temp_ptov_table[ptov_index-1].len) <= physmap_end)
		 *
		 * works out to "adj0 + L0 + ((D - L0) % TWIG) - D <= 0", where
		 * D is topOfKernelData - physBase, L0 is the boot data below
		 * the kernel (segLOWEST - virtBase) and adj0 is the
		 * block-alignment shift of the window (0..TWIG-1).  Since
		 * D - L0 is topOfKernelData - img, i.e. the whole boot-data span, the inequality holds whatever the window base
		 * is; with no trust cache it degenerates to D >= TWIG.
		 */
		u64 top_of_boot = img + top_off;
		/*
		 * A rooted ramdisk has no other way in: it is the restore
		 * environment, it keeps /etc and /var on itself, and launchd's
		 * single-user shell on /dev/console is what puts us at a
		 * prompt.  An init override that also names an argument needs
		 * RB_SINGLE for the same reason: it is the only thing that
		 * makes XNU pass a second argv entry to PID 1.  Both belong to
		 * the handover, so an ordinary boot leaves the shipped command
		 * line alone.
		 */
		/*
		 * Optional configuration, all next to the kernel on the ESP:
		 *
		 *   \gatehouse\config.txt  boot args, boot log, logo/progress,
		 *                          serial/debug (see include/config.h);
		 *   \gatehouse\bootargs    the older one-line extra-args file.
		 *
		 * Both are absent on an ordinary boot, which then gets exactly
		 * the command line Gatehouse always passed.
		 */
		char extra[160];
		u64 ei = 0;

		extra[0] = 0;
		{
			u64 bsize = 0;
			u8 *bfile = read_file_opt(root,
			    L"\\gatehouse\\bootargs", &bsize, 1);

			if (bfile) {
				u64 k = 0;

				while (k < bsize && (bfile[k] == ' ' ||
				    bfile[k] == '\t')) {
					k++;
				}
				while (k < bsize && bfile[k] != '\n' &&
				    bfile[k] != '\r' &&
				    ei < sizeof(extra) - 1) {
					extra[ei++] = bfile[k++];
				}
				extra[ei] = 0;
				if (extra[0]) {
					gh_log("boot args extra : ");
					gh_log(extra);
					nl();
				}
				BS->FreePool(bfile);
			}
		}

		static char cmdline[GH_CMDLINE_MAX];
		const char *suffix = "";
		u64 cn;
		int sz;

		/*
		 * Publish the firmware framebuffer for the boot graphics, before
		 * the command line is composed so `boot-logo` only drops
		 * `-noprogress` when there is somewhere to draw.  This is also
		 * the macOS-only boot logo: chainloaded EFI images never reach
		 * this code.
		 */
		if (have_video) {
			EFI_GUID gg = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
			EFI_GRAPHICS_OUTPUT_PROTOCOL *ggop = 0;

			if (!EFI_ERROR(BS->LocateProtocol(&gg, 0,
			    (void **)&ggop)) && ggop)
				vgpu_keep_exit_boot_scanout(ggop);
			gh_loghex("video base      : ", video.base);
			gh_loghex("video width     : ", video.width);
			gh_loghex("video height    : ", video.height);
			gh_loghex("video row bytes : ", video.row_bytes);
			if (cfg.boot_logo) {
				gh_logo_draw(&video);
				gop_flush_frame(ggop);
			}
		} else if (cfg.boot_logo) {
			gh_uart_puts("boot-logo: no GOP framebuffer; "
			    "keeping -noprogress\n");
			cfg.boot_logo = 0;
		}

		/*
		 * The service owns the same scanout once XNU starts.  Publish
		 * the firmware framebuffer it should write reims frames into,
		 * so there is one display rather than a UEFI ramfb window and
		 * a separate service virtio-gpu window.
		 */
		if (have_video && gh_svc_dtb) {
			u8 cells[20];
			u8 fbreg[16], fbcell[4];
			u64 fbsize = video.row_bytes * video.height;
			const char *fmt =
			    video.pixel_format ==
			    PixelRedGreenBlueReserved8BitPerColor ?
			    "x8b8g8r8" : "x8r8g8b8";

			/* Device-tree properties are big-endian: the
			 * framebuffer address as two cells, then width,
			 * height and stride. */
			wr32be(cells + 0, (u32)(video.base >> 32));
			wr32be(cells + 4, (u32)video.base);
			wr32be(cells + 8, (u32)video.width);
			wr32be(cells + 12, (u32)video.height);
			wr32be(cells + 16, (u32)video.row_bytes);
			if (gh_fdt_setprop((u8 *)gh_svc_dtb, "chosen",
			    "hackintarm,boot-fb", cells, sizeof(cells)) != 0)
				gh_log("service: could not set boot-fb\n");

			/* The simple-framebuffer child of /chosen is what
			 * Linux's simpledrm binds to.  Gatehouse fills in
			 * the GOP address and geometry before the service
			 * boots; the placeholders in service.dtb have the
			 * exact final widths. */
			wr32be(fbreg + 0, (u32)(video.base >> 32));
			wr32be(fbreg + 4, (u32)video.base);
			wr32be(fbreg + 8, (u32)(fbsize >> 32));
			wr32be(fbreg + 12, (u32)fbsize);
			if (gh_fdt_setprop_path((u8 *)gh_svc_dtb,
			    "chosen/framebuffer@0", "reg", fbreg,
			    sizeof(fbreg)) != 0)
				gh_log("service: could not set simplefb reg\n");
			wr32be(fbcell, (u32)video.width);
			if (gh_fdt_setprop_path((u8 *)gh_svc_dtb,
			    "chosen/framebuffer@0", "width", fbcell, 4) != 0)
				gh_log("service: could not set simplefb width\n");
			wr32be(fbcell, (u32)video.height);
			if (gh_fdt_setprop_path((u8 *)gh_svc_dtb,
			    "chosen/framebuffer@0", "height", fbcell, 4) != 0)
				gh_log("service: could not set simplefb height\n");
			wr32be(fbcell, (u32)video.row_bytes);
			if (gh_fdt_setprop_path((u8 *)gh_svc_dtb,
			    "chosen/framebuffer@0", "stride", fbcell, 4) != 0)
				gh_log("service: could not set simplefb stride\n");
			if (gh_fdt_setprop_path((u8 *)gh_svc_dtb,
			    "chosen/framebuffer@0", "format", fmt, 9) != 0)
				gh_log("service: could not set simplefb format\n");
			if (g_svc_dtb_size)
				gh_flush_range(gh_svc_dtb, g_svc_dtb_size);
		}

		cn = build_cmdline(cmdline, sizeof(cmdline), &cfg);

		/*
		 * cpus=N, read back out of the tree's own /cpus count.  The
		 * machine description is the one place the number is chosen,
		 * so the boot arg and the hardware stay in step by
		 * construction; ml_parse_cpu_topology() takes the first N
		 * /cpus children.  A tree with no (or an unparseable) /cpus
		 * stays single-CPU, which is what the bring-up machine ran
		 * before the count was published.
		 */
		{
			int ncpu = dtsize ?
			    gh_adt_count_children((const u8 *)dt_phys, dtsize,
			        "cpus") : -1;

			if (ncpu < 1) {
				ncpu = 1;
			}
			gh_secondary_count = (u32)ncpu;
			/* The service runs on the first physical core above
			 * XNU's own; the caller must launch QEMU with at
			 * least one more vCPU than the tree publishes. */
			if (cfg.service) {
				gh_svc_core = (u32)ncpu;
				gh_loghex("service core    : ", gh_svc_core);
				gh_flush_range((u64)&gh_svc_core,
				    sizeof(gh_svc_core));
			}
			cmd_add(cmdline, sizeof(cmdline), &cn, " cpus=");
			cmd_add_dec(cmdline, sizeof(cmdline), &cn, ncpu);
		}

		if (rd_len) {
			suffix = " rd=md0 -s";
		} else if (init_arg) {
			suffix = " -s";
		}
		cmd_add(cmdline, sizeof(cmdline), &cn, suffix);

		/*
		 * corecrypto's FIPS power-on self-test hashes its own text.
		 * PAC rewriting changes that text, so the POST would fail with
		 * -2074 and the boot stops.  fips_mode=4 lets the POST pass
		 * without the hashes -- the same in-memory trust model as the
		 * code-signing page decision -- and only when we are actually
		 * rewriting.  A fips_mode= in the boot config wins.
		 */
		{
			const char *cfg_args = have_picker_bootargs ?
			    picker_bootargs : cfg.bootargs;
			const char *extra_args = have_picker_bootargs ? "" :
			    extra;

			if (gh_pac_rewriting() &&
			    !cmd_has(cfg_args, "fips_mode=") &&
			    !cmd_has(extra_args, "fips_mode=")) {
				cmd_add(cmdline, sizeof(cmdline), &cn,
				    " fips_mode=4");
			}

			if (cfg_args[0]) {
				cmd_add(cmdline, sizeof(cmdline), &cn, " ");
				cmd_add(cmdline, sizeof(cmdline), &cn,
				    cfg_args);
			}
			if (extra_args[0]) {
				cmd_add(cmdline, sizeof(cmdline), &cn, " ");
				cmd_add(cmdline, sizeof(cmdline), &cn,
				    extra_args);
			}
		}

		/* The panic region the ADT advertises must be where the image
		 * landed, must not collide with the image, device tree,
		 * boot_args or trust cache, and must stay inside
		 * topOfKernelData. */
		if (img + panic_off < img + boot_off ||
		    (tc_len && img + panic_off < tc_phys + tc_len) ||
		    img + panic_off + GH_PANIC_SIZE > top_of_boot) {
			gh_uart_puts("bad panic region placement\n");
			return 1;
		}
		gh_loghex("panic region    : ", img + panic_off);

		gh_loghex("kernel window   : ", win_base);
		gh_loghex("kernel window VA: ", win_virt);
		gh_loghex("device tree VA  : ", dt_va);

		{
			u64 dram_top = gh_svc_ram_top ? gh_svc_ram_top :
			    gh_memory_top() - GH_VRAM_SIZE;

			gh_log("boot args       : ");
			gh_log(cmdline);
			nl();
			sz = gh_bootargs_build((void *)ba_phys, win_virt,
			    win_base, dram_top - win_base,
			    dram_top - gh_memory_base(), top_of_boot, dt_va,
			    (u32)dtsize, cmdline, &video);
			/* XNU starts with caches off: push everything we loaded out to RAM */
			gh_flush_range(win_base, top_of_boot - win_base);
		}
		gh_uart_puts("boot_args size  : ");
		gh_uart_putdec((u64)sz);
		nl();
	}

	p = (u8 *)ba_phys;
	(void)p;
	gh_loghex("boot_args phys  : ", ba_phys);
	gh_boot_args_pa = ba_phys;
	gh_loghex("jump entry (PA) : ", img + (m.entry - m.link_base));

	/* The image must be fetchable before we branch into it. */
	make_range_executable(img, alloc_sz);

	/* The virtual PCIe root complex must exist before gh_stage2_init(),
	 * which leaves its ECAM out of the identity map. */
	/* Last chance to write the stick and use Boot Services.  The board
	 * drivers below reset the xHCI UEFI is using, and the handoff leaves
	 * UEFI behind for good. */
	gh_boot_stage(root, "7: resetting USB, then jumping to XNU");
#if GH_MACHINE_BOARD
	if (have_video && video.depth == 32 && video.base &&
	    video.width >= 640 && video.height >= 400) {
		gh_diag_set_video(video.base, video.row_bytes,
		    video.width, video.height);
		gh_diag_redraw();
		{
			u64 fh = video.height < 384 ? video.height : 384;

			gh_flush_range(video.base, video.row_bytes * fh);
		}
	}
#endif
	/*
	 * UEFI is done.  Retry once because GetMemoryMap itself can allocate
	 * and invalidate the map key; the second ExitBootServices uses the key
	 * from the second map.  No Boot Services call is legal past here.
	 */
	{
		static u8 map[131072] __attribute__((aligned(8)));
		UINTN sz, key, dsz;
		UINT32 ver;
		EFI_STATUS s = 1;

		for (int i = 0; i < 2 && s; i++) {
			sz = sizeof(map);
			s = BS->GetMemoryMap(&sz,
			    (EFI_MEMORY_DESCRIPTOR *)map, &key, &dsz, &ver);
			if (!s)
				s = BS->ExitBootServices(g_image_handle, key);
		}
		if (s) {
			gh_loghex("ExitBootServices failed: ", s);
			gh_diag_redraw();
			for (;;) {}
		}
		__asm__ volatile("msr daifset, #0xf");
	}
	gh_log("ExitBootServices ok\n");
#if GH_MACHINE_BOARD
	/* Firmware may leave device interrupts enabled or pending.  XNU
	 * has no handler for them yet, so hand over a quiet distributor:
	 * disable, unpend and deactivate every SPI. */
	{
		volatile u32 *d = (volatile u32 *)(u64)GH_GICD_BASE;
		u32 i, n = d[1] & 0x1fu;	/* GICD_TYPER.ITLinesNumber */

		for (i = 1; i <= n; i++) {
			if (d[0x100 / 4 + i])
				gh_loghex("gic: firmware left on ",
				    ((u64)i << 32) | d[0x100 / 4 + i]);
			d[0x180 / 4 + i] = 0xffffffffu;
			d[0x280 / 4 + i] = 0xffffffffu;
			d[0x380 / 4 + i] = 0xffffffffu;
		}
		__asm__ volatile("dsb sy" ::: "memory");
	}
#endif

	gh_pci_init();
	gh_trace_reset();

	puts_("\n== transferring control to XNU ==\n\n");

	gh_jump_to_kernel(img + (m.entry - m.link_base), ba_phys,
	    img + top_off - 0x100, /* provisional stack; kernel uses its own */
	    img, alloc_sz);        /* region to flush before dropping the MMU */
	return 0;
}

/* ------------------------------------------------------------------ */

unsigned long long efi_main(void *image_handle, EFI_SYSTEM_TABLE *st)
{
	EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_LOADED_IMAGE *li = 0;

	ST = st;
	BS = st->BootServices;
	g_image_handle = (EFI_HANDLE)image_handle;

	/*
	 * Remember where the firmware loaded this PE.  The guest gets one
	 * contiguous DRAM window, and on a large machine the loader can land in
	 * the middle of it; discovery cuts this range out so XNU cannot reuse
	 * (and overwrite) the loader's code and EL2 state.
	 */
	if (!EFI_ERROR(BS->HandleProtocol(image_handle, &li_guid, (void **)&li)) &&
	    li && li->ImageBase && li->ImageSize) {
		gh_memory_set_loader((u64)li->ImageBase, li->ImageSize);
	}

	boot_screen_marker("0: Gatehouse entry");
	gh_uart_init();
	gh_log_capture_reset();
	banner();
	dump_config_tables();
	gh_board_rpi_early(st);
#if GH_MACHINE_BOARD
	if (!gh_board_rpi_dtb_present()) {
		EFI_FILE_PROTOCOL *root;

		dt_mode_error_screen();
		root = open_root();
		if (root) {
			bootlog_flush(root);
			root->Close(root);
		}
		for (;;) {
		}
	}
#endif

	boot_screen_marker("0: board check passed, entering loader");
	if (load_and_jump() != 0) {
		EFI_FILE_PROTOCOL *root = open_root();

		if (root) {
			bootlog_flush(root);
			root->Close(root);
		}
	}

	/* If we ever get here the jump did not happen. */
	puts_("\nGatehouse: returned / halted.\n");
	for (;;) {
	}
}
