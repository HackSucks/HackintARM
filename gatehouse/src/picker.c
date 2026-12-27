// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/picker.c - graphical boot picker.
 *
 * Drawn on the firmware GOP framebuffer before ExitBootServices.  Entries are
 * discovered from every SimpleFileSystem volume UEFI exposes: a volume with a
 * \gatehouse\kernel is a macOS entry, and every *.efi under \EFI is offered as
 * a chainload target.  The UI is original but modelled closely on
 * OpenCanopy's dark theme: a black backdrop, one centred row of round entry
 * buttons with the label underneath, a circular "selector" button under the
 * chosen entry, scroll arrows when the row overflows, and round action
 * buttons along the bottom.
 */
#include "gh.h"
#include "config.h"
#include "picker.h"
#include "gh_picker_font.h"
#include "version.h"
#include "trestle_version.h"
#include "lantern_version.h"

static int pk_strcaseeq_u16(const CHAR16 *a, const CHAR16 *b);
static void pk_copy_u16(CHAR16 *dst, u64 cap, const CHAR16 *src);

static int pk_imin(int a, int b) { return a < b ? a : b; }
static int pk_imax(int a, int b) { return a > b ? a : b; }

/* ------------------------------------------------------------------ */
/* Small ASCII helpers                                                */

static int pk_lower(int c)
{
	return (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
}

static int pk_strcaseeq(const char *a, const char *b)
{
	while (*a && *b) {
		if (pk_lower((unsigned char)*a) != pk_lower((unsigned char)*b))
			return 0;
		a++;
		b++;
	}
	return !*a && !*b;
}

static void pk_copy(char *dst, u64 cap, const char *src)
{
	u64 i = 0;

	if (!cap)
		return;
	while (src && src[i] && i + 1 < cap) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = 0;
}

static void pk_append(char *dst, u64 cap, const char *src)
{
	u64 n = gh_strlen(dst);
	u64 i = 0;

	while (src && src[i] && n + 1 < cap) {
		dst[n++] = src[i++];
	}
	dst[n] = 0;
}

static void pk_u16_to_ascii(const CHAR16 *src, u64 slen, char *dst, u64 cap)
{
	u64 i = 0;

	if (!cap)
		return;
	while (i < slen && src[i] && i + 1 < cap) {
		CHAR16 c = src[i];
		dst[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
		i++;
	}
	dst[i] = 0;
}

static void pk_copy_u16(CHAR16 *dst, u64 cap, const CHAR16 *src)
{
	u64 i = 0;

	if (!cap)
		return;
	while (src && src[i] && i + 1 < cap) {
		dst[i] = src[i];
		i++;
	}
	dst[i] = 0;
}

static u64 pk_u16len(const CHAR16 *s)
{
	u64 n = 0;

	while (s && s[n])
		n++;
	return n;
}

/* ------------------------------------------------------------------ */
/* EFI file helpers                                                   */

static EFI_FILE_PROTOCOL *pk_volume_root(EFI_BOOT_SERVICES *bs,
    EFI_HANDLE handle)
{
	EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
	EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = 0;
	EFI_FILE_PROTOCOL *root = 0;

	if (!bs || !handle)
		return 0;
	if (EFI_ERROR(bs->HandleProtocol(handle, &fs_guid, (void **)&fs)) || !fs)
		return 0;
	if (EFI_ERROR(fs->OpenVolume(fs, &root)))
		return 0;
	return root;
}

EFI_FILE_PROTOCOL *gh_picker_open_volume(EFI_BOOT_SERVICES *bs,
    EFI_HANDLE handle)
{
	return pk_volume_root(bs, handle);
}

static void *pk_read_file(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    const CHAR16 *path, u64 *out_size, int quiet)
{
	EFI_FILE_PROTOCOL *f = 0;
	EFI_GUID info_id = EFI_FILE_INFO_ID;
	EFI_STATUS s;
	EFI_FILE_INFO *info;
	UINTN info_sz = 0;
	void *buf = 0;
	UINTN rsz;

	if (out_size)
		*out_size = 0;
	if (!bs || !root || !path)
		return 0;
	s = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(s)) {
		if (!quiet)
			gh_loghex("picker: open failed: ", s);
		return 0;
	}
	s = f->GetInfo(f, &info_id, &info_sz, 0);
	if (s != EFI_BUFFER_TOO_SMALL || info_sz < sizeof(EFI_FILE_INFO)) {
		f->Close(f);
		return 0;
	}
	info_sz += 64;
	s = bs->AllocatePool(EfiLoaderData, info_sz, (void **)&info);
	if (EFI_ERROR(s)) {
		f->Close(f);
		return 0;
	}
	s = f->GetInfo(f, &info_id, &info_sz, info);
	if (EFI_ERROR(s)) {
		bs->FreePool(info);
		f->Close(f);
		return 0;
	}
	{
		u64 fsize = info->FileSize;

		bs->FreePool(info);
		if (!out_size) {
			f->Close(f);
			return 0;
		}
		*out_size = fsize;
	}
	if (*out_size > (u64)0x8000000ull) { /* 128 MiB safety cap */
		f->Close(f);
		return 0;
	}
	s = bs->AllocatePool(EfiLoaderData, (UINTN)(*out_size ? *out_size : 1),
	    &buf);
	if (EFI_ERROR(s)) {
		f->Close(f);
		return 0;
	}
	rsz = 0;
	while (rsz < (UINTN)*out_size) {
		UINTN chunk = (UINTN)*out_size - rsz;

		s = f->Read(f, &chunk, (u8 *)buf + rsz);
		if (EFI_ERROR(s) || chunk == 0) {
			bs->FreePool(buf);
			f->Close(f);
			return 0;
		}
		rsz += chunk;
	}
	f->Close(f);
	return buf;
}

static int pk_file_size(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    const CHAR16 *path, u64 *out_size)
{
	EFI_FILE_PROTOCOL *f = 0;
	EFI_GUID info_id = EFI_FILE_INFO_ID;
	EFI_FILE_INFO *info;
	UINTN info_sz = 0;
	EFI_STATUS s;

	if (out_size)
		*out_size = 0;
	if (!bs || !root || !path)
		return 0;
	if (EFI_ERROR(root->Open(root, &f, (CHAR16 *)path,
	    EFI_FILE_MODE_READ, 0)))
		return 0;
	s = f->GetInfo(f, &info_id, &info_sz, 0);
	if (s != EFI_BUFFER_TOO_SMALL || info_sz < sizeof(EFI_FILE_INFO)) {
		f->Close(f);
		return 0;
	}
	info_sz += 64;
	if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, info_sz,
	    (void **)&info))) {
		f->Close(f);
		return 0;
	}
	s = f->GetInfo(f, &info_id, &info_sz, info);
	if (!EFI_ERROR(s) && out_size)
		*out_size = info->FileSize;
	bs->FreePool(info);
	f->Close(f);
	return !EFI_ERROR(s);
}

/* ------------------------------------------------------------------ */
/* Discovery                                                          */

static int pk_removable(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle)
{
	EFI_GUID bio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;
	EFI_BLOCK_IO_PROTOCOL *bio = 0;

	if (EFI_ERROR(bs->HandleProtocol(handle, &bio_guid, (void **)&bio)) ||
	    !bio || !bio->Media)
		return 0;
	return bio->Media->RemovableMedia ? 1 : 0;
}

static void pk_own_image(EFI_BOOT_SERVICES *bs, EFI_HANDLE image,
    EFI_HANDLE *volume, CHAR16 *path, u64 path_cap)
{
	EFI_GUID li_guid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
	EFI_LOADED_IMAGE *li = 0;
	const u8 *p;
	u64 n = 0;

	if (volume)
		*volume = 0;
	if (path && path_cap)
		path[0] = 0;
	if (!image || !path || !path_cap)
		return;
	if (EFI_ERROR(bs->HandleProtocol(image, &li_guid, (void **)&li)) ||
	    !li)
		return;
	if (volume)
		*volume = li->DeviceHandle;
	p = (const u8 *)li->FilePath;
	if (!p)
		return;
	for (n = 0; n < 64; n++) {
		u8 type = p[0], sub = p[1];
		u16 len = (u16)(p[2] | (u16)p[3] << 8);
		u64 i;

		if (len < 4)
			break;
		if (type == 4 && sub == 4 && len > 4) {
			u64 chars = (len - 4) / 2;
			u64 k = 0;

			for (i = 0; i < chars && k + 1 < path_cap; i++) {
				CHAR16 ch = (CHAR16)(p[4 + i * 2] |
				    (CHAR16)p[4 + i * 2 + 1] << 8);
				if (!ch)
					break;
				path[k++] = ch;
			}
			path[k] = 0;
			return;
		}
		if (type == 0x7f && sub == 0xff)
			break;
		p += len;
	}
}

static void pk_make_efi_label(const char *name, const char *dir,
    char *label, u64 lcap, char *detail, u64 dcap)
{
	char stem[48];
	u64 n = 0, len = gh_strlen(name);

	while (n + 1 < sizeof(stem) && n < len) {
		stem[n] = name[n];
		n++;
	}
	stem[n] = 0;
	if (n > 4 && pk_strcaseeq(stem + n - 4, ".efi"))
		stem[n - 4] = 0;
	if (pk_strcaseeq(stem, "bootmgfw") || pk_strcaseeq(stem, "bootmgr")) {
		pk_copy(label, lcap, "Windows");
	} else if (pk_strcaseeq(stem, "grubaa64") ||
	    pk_strcaseeq(stem, "grubx64") || pk_strcaseeq(stem, "shimaa64") ||
	    pk_strcaseeq(stem, "shimx64")) {
		pk_copy(label, lcap, "Linux");
	} else if (pk_strcaseeq(stem, "bootaa64") ||
	    pk_strcaseeq(stem, "bootx64")) {
		pk_copy(label, lcap, "EFI Boot");
	} else if (stem[0]) {
		pk_copy(label, lcap, stem);
	} else {
		pk_copy(label, lcap, "EFI");
	}
	pk_copy(detail, dcap, dir && dir[0] ? dir : "EFI");
}

struct pk_layout {
	int margin;
	int bottom_h;
	int tiny_scale;
	int label_scale;
	int disc;	/* entry button diameter */
	int cell_w;	/* horizontal pitch of one entry */
	int cols;	/* == number of entries: the row never wraps */
	int rows;
	int first;	/* first visible entry (row scrolls horizontally) */
	int vis;	/* number of entries that fit on screen */
	int card_h;	/* disc + label + selector */
	int grid_x;
	int grid_y;
	int sel_r;	/* selector button radius */
	int arrow_r;	/* scroll arrow button radius */
	int btn_w;	/* round action buttons: btn_w == btn_h */
	int btn_h;
	int btn_gap;
	int btn_x;
	int btn_y;
};

enum pk_mode {
	MODE_MAIN = 0,
	MODE_SETTINGS = 1,
	MODE_EDITOR = 2,
};

struct pk_ctx {
	EFI_SYSTEM_TABLE *st;
	EFI_BOOT_SERVICES *bs;
	EFI_HANDLE image_handle;
	EFI_HANDLE boot_volume;
	EFI_FILE_PROTOCOL *settings_root;
	struct gh_config *cfg;
	struct gh_picker_entry entries[GH_PICKER_MAX_ENTRIES];
	int nentries;
	int selected;
	int focus;
	int mode;
	int settings_sel;
	int editor_sel;
	int dirty;
	int tick;
	int any_input;
	int e_armed_until;
	int timeout_ticks;
	int ptr_x, ptr_y, ptr_has, prev_left;
	EFI_SIMPLE_TEXT_INPUT_PROTOCOL *cin;
	EFI_SIMPLE_POINTER_PROTOCOL *ptr;
	EFI_ABSOLUTE_POINTER_PROTOCOL *absptr;
	int abs_has, abs_prev_left;
	struct gh_video video;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
	volatile u32 *fb;
	int blt_only;
	int w, h, stride, fmt;
	u32 *bg;
	char version[32];
	int have_version;
	char editor[GH_PICKER_MAX_BOOTARGS];
	int editor_len, editor_pos;
	char startup_name[48];
	struct pk_layout lay;
	struct gh_picker_result *out;
	int done;
};

static int pk_strcaseeq_u16(const CHAR16 *a, const CHAR16 *b)
{
	while (*a && *b) {
		CHAR16 ca = *a, cb = *b;

		if (ca >= 'A' && ca <= 'Z')
			ca = (CHAR16)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (CHAR16)(cb - 'A' + 'a');
		if (ca != cb)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

static int pk_detect_version(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    char *out, u64 cap)
{
	static const CHAR16 *paths[] = {
		L"\\System\\Library\\CoreServices\\SystemVersion.plist",
		L"\\gatehouse\\SystemVersion.plist",
		L"\\SystemVersion.plist",
	};
	u64 i;

	out[0] = 0;
	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		u64 sz = 0;
		char *buf = (char *)pk_read_file(bs, root, paths[i], &sz, 1);

		if (!buf)
			continue;
		{
			const char *key = "<key>ProductVersion</key>";
			u64 klen = gh_strlen(key);
			u64 j;

			for (j = 0; j + klen <= sz; j++) {
				u64 k;
				for (k = 0; k < klen; k++)
					if (buf[j + k] != key[k])
						break;
				if (k == klen) {
					u64 p = j + klen;
					while (p + 8 <= sz &&
					    buf[p] != '<')
						p++;
					if (p + 8 <= sz) {
						const char *tag = "<string>";
						u64 t;
						for (t = 0; t < 8; t++)
							if (buf[p + t] != tag[t])
								break;
						if (t == 8) {
							p += 8;
							k = 0;
							while (p + k < sz &&
							    buf[p + k] != '<' &&
							    buf[p + k] != '\r' &&
							    buf[p + k] != '\n' &&
							    k + 1 < cap) {
								out[k] = buf[p + k];
								k++;
							}
							out[k] = 0;
							break;
						}
					}
				}
			}
		}
		bs->FreePool(buf);
		if (out[0])
			return 1;
	}
	/* A tiny file beside the kernel wins over parsing the collection. */
	{
		u64 sz = 0;
		char *buf = (char *)pk_read_file(bs, root,
		    L"\\gatehouse\\macos-version", &sz, 1);

		if (buf) {
			u64 k = 0;
			while (k < sz && (buf[k] == ' ' || buf[k] == '\t'))
				k++;
			while (k < sz && buf[k] != '\r' && buf[k] != '\n' &&
			    k + 1 < cap) {
				out[k] = buf[k];
				k++;
			}
			out[k] = 0;
			bs->FreePool(buf);
			if (out[0])
				return 1;
		}
	}
	/* The kernel collection embeds "Darwin Kernel Version X.Y.Z" in its
	 * first megabyte.  Reading just that chunk keeps discovery quick. */
	{
		EFI_FILE_PROTOCOL *f = 0;
		EFI_STATUS s;
		u8 *buf;
		UINTN rsz = 1024 * 1024;

		gh_boot_marker("2d1: picker open kernel for version");
		if (EFI_ERROR(root->Open(root, &f, L"\\gatehouse\\kernel",
		    EFI_FILE_MODE_READ, 0)) || !f)
			return 0;
		if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, rsz,
		    (void **)&buf))) {
			f->Close(f);
			return 0;
		}
		gh_boot_marker("2d2: picker reading 1MB of kernel");
		s = f->Read(f, &rsz, buf);
		f->Close(f);
		gh_boot_marker("2d3: picker kernel version read done");
		if (!EFI_ERROR(s)) {
			const char *needle = "Darwin Kernel Version ";
			u64 nlen = gh_strlen(needle);
			u64 j;

			for (j = 0; j + nlen < rsz; j++) {
				u64 k, m = 0;

				for (k = 0; k < nlen; k++)
					if (buf[j + k] != (u8)needle[k])
						break;
				if (k != nlen)
					continue;
				j += nlen;
				while (j < rsz && buf[j] >= '0' &&
				    buf[j] <= '9' && m + 1 < cap) {
					out[m++] = (char)buf[j++];
					if (j < rsz && buf[j] == '.' &&
					    m + 1 < cap) {
						out[m++] = '.';
						j++;
					}
				}
				out[m] = 0;
				break;
			}
		}
		bs->FreePool(buf);
	}
	if (!out[0])
		return 0;
	return 1;
}

static void pk_trim_version(char *v)
{
	u64 n = gh_strlen(v);

	while (n > 2 && v[n - 2] == '.' && v[n - 1] == '0') {
		n -= 2;
		v[n] = 0;
	}
}

static void pk_add_entry(struct pk_ctx *c, int kind, EFI_HANDLE vol,
    const CHAR16 *path, const char *label, const char *detail,
    int removable, const char *version)
{
	struct gh_picker_entry *e;
	int i;

	if (c->nentries >= GH_PICKER_MAX_ENTRIES) {
		gh_log("picker: entry table full; ignoring more\n");
		return;
	}
	for (i = 0; i < c->nentries; i++) {
		if (c->entries[i].kind == kind &&
		    c->entries[i].volume == vol &&
		    (kind == GH_PICKER_MACOS ||
		     pk_strcaseeq_u16(c->entries[i].path, path)))
			return;
	}
	e = &c->entries[c->nentries++];
	gh_memset(e, 0, sizeof(*e));
	e->kind = kind;
	e->volume = vol;
	e->removable = removable;
	if (path)
		pk_copy_u16(e->path, sizeof(e->path) / sizeof(e->path[0]), path);
	pk_copy(e->label, sizeof(e->label), label);
	pk_copy(e->detail, sizeof(e->detail), detail);
	if (version && version[0]) {
		pk_copy(e->version, sizeof(e->version), version);
		e->has_version = 1;
	}
}

static void pk_scan_dir(struct pk_ctx *c, EFI_FILE_PROTOCOL *root,
    EFI_HANDLE volume, const CHAR16 *dirpath, int depth, int removable,
    EFI_HANDLE own_volume, const CHAR16 *own_path)
{
	EFI_FILE_PROTOCOL *dir = 0;
	EFI_FILE_INFO *info;
	EFI_STATUS s;
	UINTN cap = 4096;
	EFI_BOOT_SERVICES *bs = c->bs;
	u64 dlen;

	if (depth > 4 || c->nentries >= GH_PICKER_MAX_ENTRIES)
		return;
	if (EFI_ERROR(root->Open(root, &dir, (CHAR16 *)dirpath,
	    EFI_FILE_MODE_READ, 0)) || !dir)
		return;
	if (EFI_ERROR(bs->AllocatePool(EfiLoaderData, cap, (void **)&info))) {
		dir->Close(dir);
		return;
	}
	dlen = pk_u16len(dirpath);
	for (;;) {
		UINTN sz = cap;
		u64 nlen, i;
		char name[80];

		s = dir->Read(dir, &sz, info);
		if (EFI_ERROR(s) || sz == 0)
			break;
		if (info->FileName[0] == '.' &&
		    (info->FileName[1] == 0 ||
		     (info->FileName[1] == '.' && info->FileName[2] == 0)))
			continue;
		nlen = pk_u16len(info->FileName);
		pk_u16_to_ascii(info->FileName, nlen, name, sizeof(name));
		if (info->Attribute & 0x10) {
			CHAR16 child[192];
			u64 k = 0;

			if (depth >= 4)
				continue;
			for (i = 0; i < dlen && k + 1 < 192; i++)
				child[k++] = dirpath[i];
			if (k + 1 < 192 && (k == 0 || child[k - 1] != '\\'))
				child[k++] = '\\';
			for (i = 0; i < nlen && k + 1 < 192; i++)
				child[k++] = info->FileName[i];
			child[k] = 0;
			pk_scan_dir(c, root, volume, child, depth + 1,
			    removable, own_volume, own_path);
		} else {
			u64 nl = gh_strlen(name);

			if (nl > 4 && pk_strcaseeq(name + nl - 4, ".efi")) {
				CHAR16 full[192];
				u64 k = 0;
				char label[64], detail[64], dname[80];

				pk_u16_to_ascii(dirpath + 1,
				    dlen > 0 ? dlen - 1 : 0, dname,
				    sizeof(dname));

				for (i = 0; i < dlen && k + 1 < 192; i++)
					full[k++] = dirpath[i];
				if (k + 1 < 192 && (k == 0 ||
				    full[k - 1] != '\\'))
					full[k++] = '\\';
				for (i = 0; i < nlen && k + 1 < 192; i++)
					full[k++] = info->FileName[i];
				full[k] = 0;
				if (volume == own_volume &&
				    pk_strcaseeq_u16(full, own_path))
					continue;
				pk_make_efi_label(name, dname, label,
				    sizeof(label), detail, sizeof(detail));
				pk_add_entry(c, GH_PICKER_EFI, volume, full,
				    label, detail, removable, 0);
				if (c->nentries >= GH_PICKER_MAX_ENTRIES)
					break;
			}
		}
	}
	bs->FreePool(info);
	dir->Close(dir);
}

static void pk_discover(struct pk_ctx *c)
{
	EFI_GUID fs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
	EFI_HANDLE *handles = 0;
	EFI_HANDLE own_vol = 0;
	CHAR16 own_path[192];
	UINTN n = 0, i;
	EFI_STATUS s;

	gh_boot_marker("2a: picker own image");
	pk_own_image(c->bs, c->image_handle, &own_vol, own_path,
	    sizeof(own_path) / sizeof(own_path[0]));
	gh_boot_marker("2a1: picker own image done");
	if (!own_path[0])
		pk_copy_u16(own_path, 192, L"\\EFI\\BOOT\\BOOTAA64.EFI");
	gh_boot_marker("2a2: picker locate volumes");
	s = c->bs->LocateHandleBuffer(2, &fs_guid, 0, &n, &handles);
	gh_boot_marker("2a3: picker locate returned");
	if (EFI_ERROR(s) || !handles)
		return;
	gh_boot_marker("2b: picker volume scan");
	for (i = 0; i < n && c->nentries < GH_PICKER_MAX_ENTRIES; i++) {
		EFI_FILE_PROTOCOL *root = pk_volume_root(c->bs, handles[i]);
		u64 ksize = 0;
		int rem;

		if (!root)
			continue;
		rem = pk_removable(c->bs, handles[i]);
		gh_boot_marker("2c: picker volume open");
		if (pk_file_size(c->bs, root, L"\\gatehouse\\kernel", &ksize) &&
		    ksize) {
			char ver[32], label[64], detail[64];
			int have;
			gh_boot_marker("2d: picker detect macOS version");
			have = pk_detect_version(c->bs, root, ver,
			    sizeof(ver));
			gh_boot_marker("2e: picker version done");

			if (have)
				pk_trim_version(ver);
			pk_copy(label, sizeof(label), "macOS");
			if (have && ver[0]) {
				pk_append(label, sizeof(label), " ");
				pk_append(label, sizeof(label), ver);
			}
			pk_copy(detail, sizeof(detail),
			    rem ? "Removable drive" : "HackintARM");
			pk_add_entry(c, GH_PICKER_MACOS, handles[i], 0,
			    label, detail, rem, have ? ver : 0);
		}
		gh_boot_marker("2f: picker scan EFI dir");
		pk_scan_dir(c, root, handles[i], L"\\EFI", 0, rem,
		    own_vol ? own_vol : c->boot_volume, own_path);
		gh_boot_marker("2g: picker EFI scan done");
		root->Close(root);
	}
	c->bs->FreePool(handles);
	gh_boot_marker("2h: picker discovery done");

	/* Keep macOS entries ahead of chainload targets (stable in-place
	 * partition; avoids a large temporary array on the firmware stack). */
	{
		int out = 0, j;

		for (j = 0; j < c->nentries; j++) {
			if (c->entries[j].kind == GH_PICKER_MACOS) {
				if (j != out) {
					struct gh_picker_entry tmp = c->entries[j];

					c->entries[j] = c->entries[out];
					c->entries[out] = tmp;
				}
				out++;
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* Settings persistence and reset                                     */

void gh_picker_load_settings(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    struct gh_config *cfg)
{
	u64 sz = 0;
	char *buf;

	if (!bs || !root || !cfg)
		return;
	buf = (char *)pk_read_file(bs, root, GH_PICKER_SETTINGS_FILE, &sz, 1);
	if (!buf)
		return;
	gh_config_parse(cfg, buf, sz);
	bs->FreePool(buf);
}

static void pk_save_settings(struct pk_ctx *c)
{
	EFI_FILE_PROTOCOL *root = c->settings_root;
	EFI_FILE_PROTOCOL *f = 0;
	char text[160];
	UINTN len, w;

	if (!root)
		return;
	pk_copy(text, sizeof(text), "# Gatehouse boot picker settings\n");
	pk_append(text, sizeof(text), "picker-icon=");
	pk_append(text, sizeof(text),
	    c->cfg->picker_icon_version ? "version\n" : "generic\n");
	pk_append(text, sizeof(text), "boot-chime=");
	pk_append(text, sizeof(text), c->cfg->boot_chime ? "on\n" : "off\n");
	len = (UINTN)gh_strlen(text);
	if (!EFI_ERROR(root->Open(root, &f, GH_PICKER_SETTINGS_FILE,
	    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0))) {
		f->Delete(f);
	}
	if (EFI_ERROR(root->Open(root, &f, GH_PICKER_SETTINGS_FILE,
	    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE,
	    0))) {
		gh_log("picker: could not save settings\n");
		return;
	}
	w = len;
	if (!EFI_ERROR(f->Write(f, &w, text)))
		f->Flush(f);
	f->Close(f);
	gh_uart_puts("picker: saved settings\n");
}

void gh_picker_reset(EFI_SYSTEM_TABLE *st, int shutdown)
{
	if (st && st->RuntimeServices && st->RuntimeServices->ResetSystem) {
		st->RuntimeServices->ResetSystem(shutdown ? EFI_RESET_SHUTDOWN :
		    EFI_RESET_COLD, EFI_SUCCESS, 0, 0);
	}
	for (;;) {
		if (st && st->BootServices && st->BootServices->Stall)
			st->BootServices->Stall(1000000);
	}
}

int gh_picker_chainload(EFI_SYSTEM_TABLE *st, EFI_BOOT_SERVICES *bs,
    EFI_HANDLE image_handle, EFI_HANDLE volume, const CHAR16 *path)
{
	EFI_FILE_PROTOCOL *root;
	void *buf;
	u64 size = 0;
	EFI_HANDLE child = 0;
	EFI_STATUS s;
	UINTN exit_size = 0;
	CHAR16 *exit_data = 0;

	(void)st;
	root = pk_volume_root(bs, volume);
	if (!root) {
		gh_log("chainload: cannot open volume\n");
		return -1;
	}
	buf = pk_read_file(bs, root, path, &size, 0);
	root->Close(root);
	if (!buf || !size) {
		gh_log("chainload: could not read image\n");
		if (buf)
			bs->FreePool(buf);
		return -1;
	}
	gh_uart_puts("chainload: ");
	{
		char name[80];
		pk_u16_to_ascii(path, pk_u16len(path), name, sizeof(name));
		gh_uart_puts(name);
		gh_uart_puts("\n");
	}
	s = bs->LoadImage(0, image_handle, 0, buf, (UINTN)size, &child);
	bs->FreePool(buf);
	if (EFI_ERROR(s) || !child) {
		gh_loghex("chainload: LoadImage failed: ", s);
		return -1;
	}
	s = bs->StartImage(child, &exit_size, &exit_data);
	if (EFI_ERROR(s))
		gh_loghex("chainload: StartImage returned: ", s);
	else
		gh_uart_puts("chainload: image returned to picker\n");
	if (exit_data)
		bs->FreePool(exit_data);
	bs->UnloadImage(child);
	return EFI_ERROR(s) ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Graphics primitives                                                */

static u32 pk_pix(u32 rgb, int fmt)
{
	u32 r = (rgb >> 16) & 0xff, g = (rgb >> 8) & 0xff, b = rgb & 0xff;

	if (fmt == PixelRedGreenBlueReserved8BitPerColor)
		return r | (g << 8) | (b << 16);
	return b | (g << 8) | (r << 16);
}

static void pk_put_pixel(struct pk_ctx *c, int x, int y, u32 rgb)
{
	if (x < 0 || y < 0 || x >= c->w || y >= c->h)
		return;
	c->fb[(u64)y * c->stride + (u64)x] = pk_pix(rgb, c->fmt);
}

static void pk_blend_pixel(struct pk_ctx *c, int x, int y, u32 rgb, u32 a)
{
	u32 dst, dr, dg, db, r, g, b;
	int out;

	if (a > 255)
		a = 255;
	if (x < 0 || y < 0 || x >= c->w || y >= c->h)
		return;
	dst = c->fb[(u64)y * c->stride + (u64)x];
	if (c->fmt == PixelRedGreenBlueReserved8BitPerColor) {
		dr = dst & 0xff;
		dg = (dst >> 8) & 0xff;
		db = (dst >> 16) & 0xff;
	} else {
		db = dst & 0xff;
		dg = (dst >> 8) & 0xff;
		dr = (dst >> 16) & 0xff;
	}
	r = (rgb >> 16) & 0xff;
	g = (rgb >> 8) & 0xff;
	b = rgb & 0xff;
	out = (int)((r * a + dr * (255 - a)) / 255);
	{
		u32 gg = (u32)((g * a + dg * (255 - a)) / 255);
		u32 bb = (u32)((b * a + db * (255 - a)) / 255);

		c->fb[(u64)y * c->stride + (u64)x] =
		    pk_pix(((u32)out << 16) | (gg << 8) | bb, c->fmt);
	}
}

static void pk_fill_rect(struct pk_ctx *c, int x, int y, int w, int h,
    u32 rgb)
{
	u32 px = pk_pix(rgb, c->fmt);
	int yy, xx;

	if (w <= 0 || h <= 0)
		return;
	for (yy = y; yy < y + h; yy++) {
		if (yy < 0 || yy >= c->h)
			continue;
		for (xx = x; xx < x + w; xx++) {
			if (xx < 0 || xx >= c->w)
				continue;
			c->fb[(u64)yy * c->stride + (u64)xx] = px;
		}
	}
}

static void pk_blend_rect(struct pk_ctx *c, int x, int y, int w, int h,
    u32 rgb, u32 a)
{
	int yy, xx;

	for (yy = y; yy < y + h; yy++)
		for (xx = x; xx < x + w; xx++)
			pk_blend_pixel(c, xx, yy, rgb, a);
}

static void pk_fill_round_rect(struct pk_ctx *c, int x, int y, int w, int h,
    int r, u32 rgb)
{
	u32 px = pk_pix(rgb, c->fmt);
	int yy, xx;

	if (w <= 0 || h <= 0)
		return;
	if (r < 0)
		r = 0;
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	for (yy = 0; yy < h; yy++) {
		int py = y + yy;

		if (py < 0 || py >= c->h)
			continue;
		for (xx = 0; xx < w; xx++) {
			int px_x = x + xx;
			int dx = 0, dy = 0;

			if (px_x < 0 || px_x >= c->w)
				continue;
			if (xx < r)
				dx = r - xx - 1;
			else if (xx >= w - r)
				dx = xx - (w - r);
			if (yy < r)
				dy = r - yy - 1;
			else if (yy >= h - r)
				dy = yy - (h - r);
			if (dx && dy && dx * dx + dy * dy > r * r)
				continue;
			c->fb[(u64)py * c->stride + (u64)px_x] = px;
		}
	}
}

static void pk_blend_round_rect(struct pk_ctx *c, int x, int y, int w, int h,
    int r, u32 rgb, u32 a)
{
	int yy, xx;

	if (w <= 0 || h <= 0)
		return;
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	for (yy = 0; yy < h; yy++) {
		for (xx = 0; xx < w; xx++) {
			int dx = 0, dy = 0;

			if (xx < r)
				dx = r - xx - 1;
			else if (xx >= w - r)
				dx = xx - (w - r);
			if (yy < r)
				dy = r - yy - 1;
			else if (yy >= h - r)
				dy = yy - (h - r);
			if (dx && dy && dx * dx + dy * dy > r * r)
				continue;
			pk_blend_pixel(c, x + xx, y + yy, rgb, a);
		}
	}
}

static int pk_in_round_rect(int px, int py, int x, int y, int w, int h,
    int r)
{
	int dx = 0, dy = 0;

	if (px < x || py < y || px >= x + w || py >= y + h)
		return 0;
	if (r > w / 2)
		r = w / 2;
	if (r > h / 2)
		r = h / 2;
	if (px - x < r)
		dx = r - (px - x) - 1;
	else if (px >= x + w - r)
		dx = px - (x + w - r);
	if (py - y < r)
		dy = r - (py - y) - 1;
	else if (py >= y + h - r)
		dy = py - (y + h - r);
	return !(dx && dy && dx * dx + dy * dy > r * r);
}

static void pk_blend_circle_clip(struct pk_ctx *c, int cx, int cy, int r,
    int x, int y, int w, int h, int rad, u32 rgb, u32 a)
{
	int yy, xx;

	for (yy = -r; yy <= r; yy++)
		for (xx = -r; xx <= r; xx++) {
			int px = cx + xx, py = cy + yy;

			if (xx * xx + yy * yy > r * r)
				continue;
			if (!pk_in_round_rect(px, py, x, y, w, h, rad))
				continue;
			pk_blend_pixel(c, px, py, rgb, a);
		}
}

static void pk_fill_circle(struct pk_ctx *c, int cx, int cy, int r, u32 rgb)
{
	int yy, xx;

	for (yy = -r; yy <= r; yy++)
		for (xx = -r; xx <= r; xx++)
			if (xx * xx + yy * yy <= r * r)
				pk_put_pixel(c, cx + xx, cy + yy, rgb);
}

/* Coverage (0..255) of a pixel at squared distance d2 from the centre of a
 * circle of radius r.  Linear across a one-pixel band: cheap anti-aliasing
 * without needing sqrt in a freestanding build. */
static u32 pk_cov(int d2, int r)
{
	int in, out;

	if (r < 1)
		r = 1;
	in = (r - 1) * (r - 1);
	out = (r + 1) * (r + 1);
	if (d2 <= in)
		return 255;
	if (d2 >= out)
		return 0;
	return (u32)((out - d2) * 255 / (4 * r));
}

static void pk_aa_disc(struct pk_ctx *c, int cx, int cy, int r, u32 rgb,
    u32 a)
{
	int yy, xx;

	for (yy = -r - 1; yy <= r + 1; yy++) {
		for (xx = -r - 1; xx <= r + 1; xx++) {
			u32 cov = pk_cov(xx * xx + yy * yy, r);

			if (!cov)
				continue;
			cov = cov * a / 255;
			if (cov >= 255)
				pk_put_pixel(c, cx + xx, cy + yy, rgb);
			else
				pk_blend_pixel(c, cx + xx, cy + yy, rgb, cov);
		}
	}
}

/* Ring of thickness th.  When gw > 0, pixels on the (gx, gy) side (a
 * direction scaled by 100) within gw of that axis are skipped, leaving a gap
 * in the ring (used by the power and restart glyphs). */
static void pk_aa_arc(struct pk_ctx *c, int cx, int cy, int r, int th,
    u32 rgb, u32 a, int gx, int gy, int gw)
{
	int yy, xx;

	for (yy = -r - 1; yy <= r + 1; yy++) {
		for (xx = -r - 1; xx <= r + 1; xx++) {
			int d2 = xx * xx + yy * yy;
			u32 cov = pk_cov(d2, r);

			if (!cov)
				continue;
			if (gw > 0 && xx * gx + yy * gy > 0) {
				int cr = xx * gy - yy * gx;

				if (cr < 0)
					cr = -cr;
				if (cr / 100 < gw)
					continue;
			}
			cov = cov * (255 - pk_cov(d2, r - th)) / 255;
			if (cov)
				pk_blend_pixel(c, cx + xx, cy + yy, rgb,
				    cov * a / 255);
		}
	}
}

static void pk_aa_ring(struct pk_ctx *c, int cx, int cy, int r, int th,
    u32 rgb, u32 a)
{
	pk_aa_arc(c, cx, cy, r, th, rgb, a, 0, 0, 0);
}

static void pk_thick_line(struct pk_ctx *c, int x0, int y0, int x1, int y1,
    int rad, u32 rgb)
{
	int dx = x1 - x0, dy = y1 - y0;
	int steps = dx < 0 ? -dx : dx;
	int s;

	if ((dy < 0 ? -dy : dy) > steps)
		steps = dy < 0 ? -dy : dy;
	if (steps < 1)
		steps = 1;
	for (s = 0; s <= steps; s++)
		pk_aa_disc(c, x0 + dx * s / steps, y0 + dy * s / steps, rad,
		    rgb, 255);
}

static int pk_text_w(const char *s, int scale)
{
	return (int)gh_strlen(s) * GH_PICKER_FONT_W * scale;
}

static void pk_text(struct pk_ctx *c, int x, int y, const char *s, int scale,
    u32 rgb)
{
	int cx = x;

	if (scale < 1)
		scale = 1;
	for (; *s; s++) {
		unsigned char ch = (unsigned char)*s;
		const unsigned char *g;
		int gy, gx;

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
				if (scale == 1) {
					pk_put_pixel(c, cx + gx, y + gy, rgb);
				} else {
					int sx, sy;

					for (sy = 0; sy < scale; sy++)
						for (sx = 0; sx < scale; sx++)
							pk_put_pixel(c,
							    cx + gx * scale + sx,
							    y + gy * scale + sy,
							    rgb);
				}
			}
		}
		cx += GH_PICKER_FONT_W * scale;
	}
}

static void pk_text_shadow(struct pk_ctx *c, int x, int y, const char *s,
    int scale, u32 rgb)
{
	pk_text(c, x + 1, y + 1, s, scale, 0x000000);
	pk_text(c, x, y, s, scale, rgb);
}

static void pk_text_center(struct pk_ctx *c, int cx, int y, const char *s,
    int scale, u32 rgb)
{
	pk_text_shadow(c, cx - pk_text_w(s, scale) / 2, y, s, scale, rgb);
}

static void pk_text_right(struct pk_ctx *c, int rx, int y, const char *s,
    int scale, u32 rgb)
{
	pk_text_shadow(c, rx - pk_text_w(s, scale), y, s, scale, rgb);
}

/* ------------------------------------------------------------------ */
/* Icons and chrome                                                   */

static void pk_background(struct pk_ctx *c)
{
	int x, y;

	/* OpenCanopy's dark variant: black, with a barely-there lift toward
	 * the bottom so the buttons do not float on a dead-flat plane. */
	for (y = 0; y < c->h; y++) {
		u32 v = (u32)(2 + y * 9 / (c->h ? c->h : 1));
		u32 rgb = (v << 16) | (v << 8) | v;

		for (x = 0; x < c->w; x++) {
			if (c->bg)
				c->bg[(u64)y * c->w + x] = pk_pix(rgb, c->fmt);
			else
				pk_put_pixel(c, x, y, rgb);
		}
	}
}

static void pk_blit_bg(struct pk_ctx *c)
{
	int y;

	if (!c->bg)
		return;
	for (y = 0; y < c->h; y++) {
		volatile u32 *dst = c->fb + (u64)y * c->stride;
		const u32 *src = c->bg + (u64)y * c->w;
		int x;

		for (x = 0; x < c->w; x++)
			dst[x] = src[x];
	}
}

static void pk_icon_drive(struct pk_ctx *c, int x, int y, int s, int removable)
{
	int pad = s / 12;
	int bw = s - pad * 2;
	int bh = s * 5 / 10;
	int by = y + s * 24 / 100;
	int i;

	/* Drop shadow and aluminium body. */
	pk_blend_round_rect(c, x + pad + s / 24, by + s / 20, bw, bh, s / 10,
	    0x000000, 110);
	pk_fill_round_rect(c, x + pad, by, bw, bh, s / 10, 0x20242c);
	pk_fill_round_rect(c, x + pad + 2, by + 2, bw - 4, bh - 4, s / 10,
	    0xc8cdd6);
	pk_blend_round_rect(c, x + pad + 2, by + 2, bw - 4, bh / 3, s / 10,
	    0xffffff, 80);
	/* front lip and slot */
	pk_blend_round_rect(c, x + pad + 2, by + bh * 62 / 100, bw - 4,
	    bh * 38 / 100, s / 10, 0x59616d, 90);
	pk_fill_round_rect(c, x + pad + bw / 8, by + bh * 74 / 100,
	    bw * 3 / 4, s / 18, s / 36, 0x11151c);
	pk_fill_circle(c, x + pad + bw - s / 8, by + bh * 78 / 100, s / 48,
	    0x48d17b);
	if (removable) {
		/* Eject/USB-style upward arrow badge on the corner. */
		int ax = x + pad + bw - s / 7;
		int ay = by - s / 12;
		pk_fill_round_rect(c, ax - s / 12, ay - s / 12, s / 6, s / 6,
		    s / 24, 0x2e7bd6);
		for (i = 0; i < s / 10; i++) {
			int half = i / 2;

			pk_fill_rect(c, ax - half, ay - s / 30 + i, half * 2 + 1,
			    1, 0xffffff);
		}
		pk_fill_rect(c, ax - s / 40, ay - s / 30 + s / 10, s / 20,
		    s / 14, 0xffffff);
	}
}

static void pk_icon_efi(struct pk_ctx *c, int x, int y, int s)
{
	int pad = s / 8;
	int size = s - pad * 2;
	int i, t = s / 11;
	int tw, ts;

	pk_blend_round_rect(c, x + pad + s / 24, y + pad + s / 20, size, size,
	    s / 9, 0x000000, 100);
	pk_fill_round_rect(c, x + pad, y + pad, size, size, s / 9, 0x1a2233);
	pk_blend_round_rect(c, x + pad + 2, y + pad + 2, size - 4, size / 2,
	    s / 9, 0x3b6fb5, 70);
	/* chip pins */
	for (i = 0; i < 4; i++) {
		int p = x + pad + size * (i + 1) / 5;
		pk_fill_rect(c, p - t / 2, y + pad - s / 18, t, s / 18,
		    0x8fa5c4);
		pk_fill_rect(c, p - t / 2, y + pad + size, t, s / 18,
		    0x8fa5c4);
		p = y + pad + size * (i + 1) / 5;
		pk_fill_rect(c, x + pad - s / 18, p - t / 2, s / 18, t,
		    0x8fa5c4);
		pk_fill_rect(c, x + pad + size, p - t / 2, s / 18, t,
		    0x8fa5c4);
	}
	ts = s / 34;
	if (ts < 1)
		ts = 1;
	tw = pk_text_w("EFI", ts);
	pk_text(c, x + pad + (size - tw) / 2,
	    y + pad + (size - GH_PICKER_FONT_H * ts) / 2, "EFI", ts,
	    0xf2f6ff);
}

static void pk_icon_macos(struct pk_ctx *c, int x, int y, int s,
    const char *ver)
{
	static const u32 pal[6][2] = {
		{ 0x1b6b8f, 0x62c7d6 }, { 0x8a4b1f, 0xe0a25a },
		{ 0x3a2d7c, 0x8b7ae6 }, { 0x7a2440, 0xe0668c },
		{ 0x1e5b3a, 0x67c98a }, { 0x4b4b55, 0xa8a8b8 },
	};
	int pad = s / 10;
	int size = s - pad * 2;
	int major = 0;
	const char *p = ver;
	int ts, ms, tw;
	u32 c1 = pal[0][0], c2 = pal[0][1];

	while (*p >= '0' && *p <= '9') {
		major = major * 10 + (*p - '0');
		p++;
	}
	if (major > 0) {
		c1 = pal[major % 6][0];
		c2 = pal[major % 6][1];
	}
	pk_blend_round_rect(c, x + pad + s / 24, y + pad + s / 20, size, size,
	    s / 7, 0x000000, 110);
	pk_fill_round_rect(c, x + pad, y + pad, size, size, s / 7, c1);
	pk_blend_circle_clip(c, x + pad + size * 78 / 100,
	    y + pad + size * 22 / 100, size * 46 / 100,
	    x + pad, y + pad, size, size, s / 7, c2, 150);
	pk_blend_circle_clip(c, x + pad + size * 18 / 100,
	    y + pad + size * 86 / 100, size * 40 / 100,
	    x + pad, y + pad, size, size, s / 7, c2, 100);
	/* A couple of wallpaper-like arcs. */
	pk_blend_circle_clip(c, x + pad + size * 50 / 100,
	    y + pad + size * 108 / 100, size * 55 / 100,
	    x + pad, y + pad, size, size, s / 7, c1, 160);
	ms = s / 64;
	if (ms < 1)
		ms = 1;
	ts = s / 32;
	if (ts < 1)
		ts = 1;
	if (ver && ver[0]) {
		tw = pk_text_w(ver, ts);
		if (tw > size - 12)
			ts = (size - 12) / ((int)gh_strlen(ver) * 8);
		if (ts < 1)
			ts = 1;
		tw = pk_text_w(ver, ts);
		pk_text(c, x + pad + (size - tw) / 2,
		    y + pad + size * 42 / 100, ver, ts, 0xffffff);
	}
	tw = pk_text_w("macOS", ms);
	pk_text(c, x + pad + (size - tw) / 2,
	    y + pad + size * 72 / 100, "macOS", ms, 0xffffff);
}

static void pk_icon_gear(struct pk_ctx *c, int cx, int cy, int r, u32 rgb,
    u32 hole)
{
	static const int dir[8][2] = {
		{ 100, 0 }, { 71, 71 }, { 0, 100 }, { -71, 71 },
		{ -100, 0 }, { -71, -71 }, { 0, -100 }, { 71, -71 },
	};
	int i, t = pk_imax(1, r / 4);

	for (i = 0; i < 8; i++)
		pk_thick_line(c, cx + dir[i][0] * r * 70 / 10000,
		    cy + dir[i][1] * r * 70 / 10000,
		    cx + dir[i][0] * r * 100 / 10000,
		    cy + dir[i][1] * r * 100 / 10000, t, rgb);
	pk_aa_disc(c, cx, cy, r * 78 / 100, rgb, 255);
	pk_aa_disc(c, cx, cy, pk_imax(1, r * 30 / 100), hole, 255);
}

static void pk_icon_restart(struct pk_ctx *c, int cx, int cy, int r, u32 rgb)
{
	int th = pk_imax(2, r / 5);
	int tx = cx + r * 42 / 100, ty = cy - r * 91 / 100;	/* arrow tip */
	int w = pk_imax(2, r * 50 / 100);

	/* Open ring, gap on the upper right; arrow head at the gap's edge. */
	pk_aa_arc(c, cx, cy, r, th, rgb, 255, 74, -67, r * 40 / 100);
	pk_thick_line(c, tx + r * 14 / 100, ty + r * 6 / 100,
	    tx - w * 91 / 100 - w * 42 / 100 / 2, ty - w * 42 / 100 + w * 91 / 100 / 2,
	    pk_imax(1, th / 2), rgb);
	pk_thick_line(c, tx + r * 14 / 100, ty + r * 6 / 100,
	    tx - w * 91 / 100 * 3 / 10 + w * 42 / 100, ty + w * 91 / 100 * 7 / 10,
	    pk_imax(1, th / 2), rgb);
}

static void pk_icon_power(struct pk_ctx *c, int cx, int cy, int r, u32 rgb)
{
	int th = pk_imax(2, r / 5);

	pk_aa_arc(c, cx, cy, r, th, rgb, 255, 0, -100, r * 40 / 100);
	pk_thick_line(c, cx, cy - r * 115 / 100, cx, cy - r * 15 / 100,
	    pk_imax(1, th / 2), rgb);
}

/* ------------------------------------------------------------------ */
/* Layout and rendering                                               */


static void pk_make_layout(struct pk_ctx *c)
{
	struct pk_layout *l = &c->lay;
	int n = c->nentries;
	int i, maxlw = 0, avail_w, bd, gap;

	l->margin = pk_imax(12, c->w / 28);
	l->bottom_h = pk_imax(34, c->h / 15);
	/* Text scales with the screen (1x at 800p, 2x at 1080p, 4x at 4K). */
	l->tiny_scale = pk_imax(1, (c->h + 80) / 540);
	l->label_scale = pk_imax(1, (c->h + 100) / 500);
	l->disc = pk_imax(40, c->h * 15 / 100);
	l->sel_r = pk_imax(7, l->disc / 9);
	l->arrow_r = pk_imax(10, l->disc / 6);
	for (i = 0; i < n; i++)
		maxlw = pk_imax(maxlw,
		    pk_text_w(c->entries[i].label, l->label_scale));
	gap = l->disc * 3 / 10;
	l->cell_w = pk_imax(l->disc + gap, maxlw + 28);

	/* One row that scrolls sideways; the arrows live in the margins. */
	avail_w = c->w - 2 * (l->margin + 2 * l->arrow_r + 12);
	l->vis = pk_imax(1, avail_w / l->cell_w);
	if (n > 0 && l->vis > n)
		l->vis = n;
	if (c->selected < l->first)
		l->first = c->selected;
	if (c->selected >= l->first + l->vis)
		l->first = c->selected - l->vis + 1;
	if (l->first > n - l->vis)
		l->first = n - l->vis;
	if (l->first < 0)
		l->first = 0;
	l->cols = n > 0 ? n : 1;
	l->rows = n > 0 ? 1 : 0;

	l->card_h = l->disc + 16 + GH_PICKER_FONT_H * l->label_scale + 4 +
	    GH_PICKER_FONT_H * l->tiny_scale + 16 + 2 * l->sel_r;
	l->grid_x = (c->w - l->vis * l->cell_w) / 2;
	l->grid_y = pk_imax(8, (c->h - l->card_h) / 2 - c->h / 24);

	/* Round Settings / Restart / Shut Down buttons, centred at the foot. */
	bd = pk_imax(28, c->h * 5 / 100);
	l->btn_w = bd;
	l->btn_h = bd;
	l->btn_gap = bd * 6 / 10;
	l->btn_x = (c->w - (3 * bd + 2 * l->btn_gap)) / 2;
	l->btn_y = c->h - l->bottom_h - bd -
	    (GH_PICKER_FONT_H * l->tiny_scale + 8) - c->h / 40;
}

static void pk_entry_rect(const struct pk_ctx *c, int idx, int *x, int *y,
    int *w, int *h)
{
	const struct pk_layout *l = &c->lay;

	*x = l->grid_x + (idx - l->first) * l->cell_w;
	*y = l->grid_y;
	*w = l->cell_w;
	*h = l->card_h;
}

static void pk_btn_rect(const struct pk_ctx *c, int idx, int *x, int *y,
    int *w, int *h)
{
	const struct pk_layout *l = &c->lay;

	*x = l->btn_x + idx * (l->btn_w + l->btn_gap);
	*y = l->btn_y;
	*w = l->btn_w;
	*h = l->btn_h;
}

static int pk_hit(int mx, int my, int x, int y, int w, int h)
{
	return mx >= x && my >= y && mx < x + w && my < y + h;
}

static void pk_arrow_rect(const struct pk_ctx *c, int right, int *x, int *y,
    int *w, int *h)
{
	const struct pk_layout *l = &c->lay;
	int d = 2 * l->arrow_r;

	*w = d;
	*h = d;
	*x = right ? c->w - l->margin - d : l->margin;
	*y = l->grid_y + l->disc / 2 - l->arrow_r;
}

static void pk_settings_panel(const struct pk_ctx *c, int *px, int *py,
    int *pw, int *ph)
{
	*pw = pk_imax(420, c->w * 62 / 100);
	*ph = pk_imax(300, c->h * 60 / 100);
	*px = (c->w - *pw) / 2;
	*py = (c->h - *ph) / 2;
}

static void pk_settings_row_rect(const struct pk_ctx *c, int row, int *x,
    int *y, int *w, int *h)
{
	int px, py, pw, ph;
	int pad = c->w / 32;
	int rh = pk_imax(48, c->h / 11);

	pk_settings_panel(c, &px, &py, &pw, &ph);
	*x = px + pad;
	*y = py + pk_imax(70, c->h / 11) + row * (rh + 8);
	*w = pw - 2 * pad;
	*h = rh;
}

static void pk_editor_panel(const struct pk_ctx *c, int *px, int *py,
    int *pw, int *ph)
{
	*pw = pk_imax(520, c->w * 86 / 100);
	*ph = pk_imax(340, c->h * 58 / 100);
	*px = (c->w - *pw) / 2;
	*py = (c->h - *ph) / 2;
}

static void pk_editor_button_rect(const struct pk_ctx *c, int which,
    int *x, int *y, int *w, int *h)
{
	int px, py, pw, ph;
	int bw = pk_imax(110, c->w / 9);
	int bh = pk_imax(32, c->h / 16);

	pk_editor_panel(c, &px, &py, &pw, &ph);
	*h = bh;
	*w = bw;
	*x = px + pw - (2 - which) * (bw + 14) - c->w / 32;
	*y = py + ph - bh - c->h / 26;
}

static void pk_flush(struct pk_ctx *c)
{
	/* A cacheable firmware framebuffer keeps CPU writes off the screen. */
	if (!c->blt_only && c->fb)
		gh_flush_range((u64)c->fb, (u64)c->stride * 4u * (u64)c->h);
	if (c->blt_only && c->gop && c->gop->Blt) {
		c->gop->Blt(c->gop, 0, EfiBltVideoToVideo, 0, 0, 0, 0,
		    (UINTN)c->w, (UINTN)c->h, 0);
	}
}

static void pk_draw_cursor(struct pk_ctx *c)
{
	int x = c->ptr_x, y = c->ptr_y;
	int i;

	if (!c->ptr_has)
		return;
	for (i = 0; i < 16; i++) {
		int w = i / 2;
		pk_fill_rect(c, x - 1, y + i, w + 3, 1, 0x000000);
		pk_fill_rect(c, x, y + i, w + 1, 1, 0xffffff);
	}
	pk_fill_rect(c, x + 1, y + 13, 3, 7, 0x000000);
	pk_fill_rect(c, x + 2, y + 13, 2, 5, 0xffffff);
}

static void pk_draw_main(struct pk_ctx *c)
{
	struct pk_layout *l = &c->lay;
	char ver[8], tver[8], lver[8];
	char line[160];
	int i, hint_y;

	if (c->bg)
		pk_blit_bg(c);
	else
		pk_background(c);
	pk_make_layout(c);
	hint_y = l->btn_y - GH_PICKER_FONT_H * l->tiny_scale - 12;

	if (!c->nentries) {
		pk_text_center(c, c->w / 2, c->h / 2,
		    "No bootable volumes found", 2, 0xf2f2f7);
	} else {
		int last = pk_imin(c->nentries, l->first + l->vis);
		int label_h = GH_PICKER_FONT_H * l->label_scale;
		int lit = (c->focus == 0);

		for (i = l->first; i < last; i++) {
			struct gh_picker_entry *e = &c->entries[i];
			int x, y, w, h;
			int sel = (i == c->selected);
			int r = l->disc / 2;
			int cx, cy, isz, label_y;

			pk_entry_rect(c, i, &x, &y, &w, &h);
			cx = x + w / 2;
			cy = y + r;

			/* Entry button: dark disc, bright and haloed when chosen. */
			if (sel) {
				pk_aa_disc(c, cx, cy, r + 16, 0xffffff,
				    lit ? 9 : 4);
				pk_aa_disc(c, cx, cy, r + 10, 0xffffff,
				    lit ? 14 : 6);
				pk_aa_disc(c, cx, cy, r + 5, 0xffffff,
				    lit ? 24 : 10);
				pk_aa_disc(c, cx, cy, r + 2, 0xffffff,
				    lit ? 44 : 18);
				pk_aa_disc(c, cx, cy, r, lit ? 0xe4e4e9 :
				    0x8a8a90, 255);
			} else {
				pk_aa_disc(c, cx, cy, r, 0x2e2e32, 255);
				pk_aa_ring(c, cx, cy, r, 2, 0xffffff, 22);
			}

			isz = l->disc * 74 / 100;
			if (e->kind == GH_PICKER_MACOS &&
			    c->cfg->picker_icon_version && e->has_version)
				pk_icon_macos(c, cx - isz / 2, cy - isz / 2,
				    isz, e->version);
			else if (e->kind == GH_PICKER_MACOS)
				pk_icon_drive(c, cx - isz / 2, cy - isz / 2,
				    isz, e->removable);
			else
				pk_icon_efi(c, cx - isz / 2, cy - isz / 2, isz);

			label_y = y + l->disc + 16;
			pk_text_center(c, cx, label_y, e->label, l->label_scale,
			    sel ? 0xffffff : 0x98989f);
			if (sel) {
				int sy = y + h - l->sel_r;
				int sr = l->sel_r;
				int t = pk_imax(1, sr / 9);
				u32 ink = 0x2c2c2e;

				pk_text_center(c, cx, label_y + label_h + 4,
				    e->detail, l->tiny_scale, 0x8e8e93);
				/* Selector: round button with an up arrow. */
				pk_aa_disc(c, cx, sy, sr + 2, 0xffffff,
				    lit ? 30 : 12);
				pk_aa_disc(c, cx, sy, sr, lit ? 0xe4e4e9 :
				    0x6c6c72, 255);
				pk_thick_line(c, cx, sy + sr * 4 / 10, cx,
				    sy - sr * 4 / 10, t, ink);
				pk_thick_line(c, cx, sy - sr * 4 / 10,
				    cx - sr * 38 / 100,
				    sy - sr * 4 / 10 + sr * 38 / 100, t, ink);
				pk_thick_line(c, cx, sy - sr * 4 / 10,
				    cx + sr * 38 / 100,
				    sy - sr * 4 / 10 + sr * 38 / 100, t, ink);
			}
		}

		/* Scroll arrows when the row overflows the screen. */
		for (i = 0; i < 2; i++) {
			int x, y, w, h, cx, cy, ar = l->arrow_r;
			int hw = ar * 35 / 100, dp = ar * 18 / 100;
			int tipx, backx, t = pk_imax(1, ar / 10);

			if ((i == 0 && l->first <= 0) ||
			    (i == 1 && last >= c->nentries))
				continue;
			pk_arrow_rect(c, i, &x, &y, &w, &h);
			cx = x + ar;
			cy = y + ar;
			pk_aa_disc(c, cx, cy, ar, 0x2e2e32, 255);
			pk_aa_ring(c, cx, cy, ar, 2, 0xffffff, 22);
			tipx = cx + (i ? dp : -dp);
			backx = cx + (i ? -dp : dp);
			pk_thick_line(c, backx, cy - hw, tipx, cy, t,
			    0xf2f2f7);
			pk_thick_line(c, backx, cy + hw, tipx, cy, t,
			    0xf2f2f7);
		}
	}

	/* Countdown / editing hint, centred above the toolbar. */
	if (c->timeout_ticks > 0 && c->mode == MODE_MAIN &&
	    !c->any_input) {
		int secs = (c->timeout_ticks + 99) / 100;
		char msg[64] = "Booting in ";

		if (secs > 0) {
			int v = secs;
			char num[8];
			int ni = 0;
			do {
				num[ni++] = (char)('0' + v % 10);
				v /= 10;
			} while (v && ni < 7);
			while (ni > 0) {
				u64 nl = gh_strlen(msg);
				if (nl + 1 < sizeof(msg)) {
					msg[nl] = num[--ni];
					msg[nl + 1] = 0;
				} else {
					ni--;
				}
			}
		}
		pk_append(msg, sizeof(msg), "s  (any key cancels)");
		pk_text_center(c, c->w / 2, hint_y, msg, l->tiny_scale,
		    0xa1a1a8);
	} else if (c->mode == MODE_MAIN) {
		if (c->e_armed_until > c->tick && c->nentries > 0 &&
		    c->entries[c->selected].kind == GH_PICKER_MACOS)
			pk_text_center(c, c->w / 2, hint_y,
			    "E held: press Enter or click to edit boot arguments",
			    l->tiny_scale, 0xd1d1d6);
		else
			pk_text_center(c, c->w / 2, hint_y,
			    "Arrows / mouse: select   Enter: boot   E + Enter: edit args   Tab: buttons",
			    l->tiny_scale, 0x7c7c82);
	}

	/* Round action buttons.  The label appears under the focused or
	 * hovered one, as in OpenCanopy. */
	{
		static const char *names[3] = { "Settings", "Restart", "Shut Down" };
		for (i = 0; i < 3; i++) {
			int x, y, w, h, cx, cy, r, ir;
			int on = (c->focus == i + 1);
			u32 face, ink;

			pk_btn_rect(c, i, &x, &y, &w, &h);
			if (c->ptr_has && c->mode == MODE_MAIN &&
			    pk_hit(c->ptr_x, c->ptr_y, x, y, w, h))
				on = 1;
			r = w / 2;
			cx = x + r;
			cy = y + r;
			ir = w * 33 / 100;
			face = on ? 0xe4e4e9 : 0x2e2e32;
			ink = on ? 0x1c1c1e : 0xf2f2f7;
			if (on)
				pk_aa_disc(c, cx, cy, r + 4, 0xffffff, 28);
			pk_aa_disc(c, cx, cy, r, face, 255);
			if (!on)
				pk_aa_ring(c, cx, cy, r, 2, 0xffffff, 22);
			if (i == 0)
				pk_icon_gear(c, cx, cy, ir, ink, face);
			else if (i == 1)
				pk_icon_restart(c, cx, cy, ir, ink);
			else
				pk_icon_power(c, cx, cy + ir / 8, ir, ink);
			if (on)
				pk_text_center(c, cx, y + h + 8, names[i],
				    l->tiny_scale, 0xf2f2f7);
		}
	}

	/* Bottom credits and versions: present, but out of the way. */
	{
		int by = c->h - l->bottom_h +
		    (l->bottom_h - GH_PICKER_FONT_H * l->tiny_scale) / 2;

		pk_text(c, l->margin, by, "<3 from the team", l->tiny_scale,
		    0x636366);
		line[0] = 0;
		pk_append(line, sizeof(line), "Gatehouse ");
		pk_append(line, sizeof(line), gh_version_string(ver));
		pk_append(line, sizeof(line), "  |  Trestle ");
		pk_append(line, sizeof(line), trestle_version_string(tver));
		pk_append(line, sizeof(line), "  |  Lantern ");
		pk_append(line, sizeof(line), lantern_version_string(lver));
		pk_text_right(c, c->w - l->margin, by, line, l->tiny_scale,
		    0x636366);
	}

	/* Modal overlays. */
	if (c->mode == MODE_SETTINGS) {
		int px, py, pw, ph, row;

		pk_blend_rect(c, 0, 0, c->w, c->h, 0x000000, 150);
		pk_settings_panel(c, &px, &py, &pw, &ph);
		pk_fill_round_rect(c, px, py, pw, ph, 18, 0x1c1c1e);
		pk_blend_round_rect(c, px, py, pw, 3, 1, 0xffffff, 40);
		pk_text(c, px + c->w / 32, py + c->h / 32, "Settings",
		    2, 0xf2f2f7);
		for (row = 0; row < 3; row++) {
			int x, y, w, h;
			int on = row == c->settings_sel;
			char val[160] = "";

			pk_settings_row_rect(c, row, &x, &y, &w, &h);
			pk_blend_round_rect(c, x, y, w, h, 10,
			    on ? 0x48484d : 0x2c2c2e, on ? 220 : 180);
			if (row == 0) {
				pk_append(val, sizeof(val),
				    "Use macOS version icon");
				pk_text(c, x + 16, y + 8, val, 1, 0xf2f2f7);
				if (c->have_version) {
					char sub[96] = "Detected: macOS ";
					pk_append(sub, sizeof(sub), c->version);
					pk_append(sub, sizeof(sub),
					    " (auto-detected from kernel)");
					pk_text(c, x + 16, y + h - 20, sub,
					    1, 0x8e8e93);
				} else {
					pk_text(c, x + 16, y + h - 20,
					    "No macOS version detected",
					    1, 0x8e8e93);
				}
				pk_text_right(c, x + w - 16, y + h / 2 - 8,
				    c->cfg->picker_icon_version ? "ON" : "OFF",
				    1, c->cfg->picker_icon_version ?
				    0x30d158 : 0x98989f);
			} else if (row == 1) {
				pk_append(val, sizeof(val),
				    "Play startup sound");
				pk_text(c, x + 16, y + 8, val, 1, 0xf2f2f7);
				if (c->startup_name[0]) {
					char sub[96] = "File: ";
					pk_append(sub, sizeof(sub),
					    c->startup_name);
					pk_text(c, x + 16, y + h - 20, sub,
					    1, 0x8e8e93);
				} else {
					pk_text(c, x + 16, y + h - 20,
					    "No startup.wav / startup.mp3 on ESP",
					    1, 0x8e8e93);
				}
				pk_text_right(c, x + w - 16, y + h / 2 - 8,
				    c->cfg->boot_chime ? "ON" : "OFF", 1,
				    c->cfg->boot_chime ? 0x30d158 : 0x98989f);
			} else {
				pk_text(c, x + (w - pk_text_w("Close", 1)) / 2,
				    y + (h - GH_PICKER_FONT_H) / 2,
				    "Close", 1, 0xf2f2f7);
			}
		}
		pk_text_center(c, c->w / 2, py + ph - c->h / 28,
		    "Up/Down: select   Enter/Space: toggle    Esc: back",
		    1, 0x8e8e93);
	}

	if (c->mode == MODE_EDITOR) {
		int px, py, pw, ph;
		int bx, by, bw, bh;
		int ty = c->h / 28;
		int tx, tw;
		int scale = c->h >= 900 ? 2 : 1;
		int max_chars = 48;
		int shown_start = 0, i;

		pk_blend_rect(c, 0, 0, c->w, c->h, 0x000000, 155);
		pk_editor_panel(c, &px, &py, &pw, &ph);
		pk_fill_round_rect(c, px, py, pw, ph, 18, 0x1c1c1e);
		pk_blend_round_rect(c, px, py, pw, 3, 1, 0xffffff, 40);
		{
			char title[96] = "Boot arguments";
			if (c->have_version) {
				pk_append(title, sizeof(title), " - macOS ");
				pk_append(title, sizeof(title), c->version);
			}
			pk_text(c, px + c->w / 32, py + ty, title, 2,
			    0xf2f2f7);
		}
		tx = px + c->w / 32;
		tw = pw - 2 * (c->w / 32);
		ty = py + pk_imax(64, c->h / 10);
		pk_fill_round_rect(c, tx, ty, tw, ph - (ty - py) - c->h / 6, 10,
		    0x0c0c0e);
		pk_text(c, tx + 14, ty + 10, "User boot arguments:", 1,
		    0x8e8e93);
		/* Show the tail around the caret when the line is long. */
		if (c->editor_pos > max_chars - 4)
			shown_start = c->editor_pos - (max_chars - 4);
		{
			char vis[64];
			int n = 0;
			for (i = shown_start; i < c->editor_len &&
			    n < (int)sizeof(vis) - 1; i++)
				vis[n++] = c->editor[i];
			vis[n] = 0;
			pk_text(c, tx + 14, ty + 34, vis, scale, 0xf2f2f7);
			if ((c->tick / 50) % 2 == 0) {
				int caret = (c->editor_pos - shown_start) *
				    GH_PICKER_FONT_W * scale;
				pk_fill_rect(c, tx + 14 + caret, ty + 34,
				    pk_imax(2, scale), GH_PICKER_FONT_H * scale,
				    0xffffff);
			}
			if (shown_start > 0)
				pk_text(c, tx + 14, ty + 34 + GH_PICKER_FONT_H *
				    scale + 6,
				    "... (showing end of line)", 1, 0x8e8e93);
		}
		pk_text(c, tx + 14, ty + 34 + GH_PICKER_FONT_H * scale + 26,
		    "Enter: boot with these args    Esc: cancel    Backspace: delete",
		    1, 0x7c7c82);
		pk_text(c, tx + 14, ty + 34 + GH_PICKER_FONT_H * scale + 48,
		    "Edits apply to this boot only; config.txt is not modified.",
		    1, 0x636366);
		pk_editor_button_rect(c, 0, &bx, &by, &bw, &bh);
		pk_blend_round_rect(c, bx, by, bw, bh, bh / 2, 0xe4e4e9, 245);
		pk_text(c, bx + (bw - pk_text_w("Boot", 1)) / 2,
		    by + (bh - GH_PICKER_FONT_H) / 2, "Boot", 1, 0x1c1c1e);
		pk_editor_button_rect(c, 1, &bx, &by, &bw, &bh);
		pk_blend_round_rect(c, bx, by, bw, bh, bh / 2, 0x3a3a3c, 235);
		pk_text(c, bx + (bw - pk_text_w("Cancel", 1)) / 2,
		    by + (bh - GH_PICKER_FONT_H) / 2, "Cancel", 1, 0xf2f2f7);
	}

	pk_draw_cursor(c);
	c->dirty = 0;
}

/* ------------------------------------------------------------------ */
/* Input and actions                                                  */

#define PK_SC_UP     0x01
#define PK_SC_DOWN   0x02
#define PK_SC_RIGHT  0x03
#define PK_SC_LEFT   0x04
#define PK_SC_HOME   0x05
#define PK_SC_END    0x06
#define PK_SC_DELETE 0x08
#define PK_SC_ESC    0x17

static int pk_is_enter(const EFI_INPUT_KEY *k)
{
	return k->UnicodeChar == '\r' || k->UnicodeChar == '\n';
}

static int pk_is_esc(const EFI_INPUT_KEY *k)
{
	return k->UnicodeChar == 0x1b || k->ScanCode == PK_SC_ESC;
}

static int pk_is_space(const EFI_INPUT_KEY *k)
{
	return k->UnicodeChar == ' ';
}

static void pk_start_boot(struct pk_ctx *c, int edit)
{
	if (c->focus != 0 || c->selected < 0 ||
	    c->selected >= c->nentries) {
		if (c->focus == 1) {
			c->mode = MODE_SETTINGS;
			c->settings_sel = 0;
			c->dirty = 1;
		} else if (c->focus == 2) {
			gh_picker_reset(c->st, 0);
		} else if (c->focus == 3) {
			gh_picker_reset(c->st, 1);
		}
		return;
	}
	{
		struct gh_picker_entry *e = &c->entries[c->selected];

		if (e->kind == GH_PICKER_MACOS) {
			if (edit) {
				u64 sz = 0;
				char *extra;
				u64 len;

				c->editor[0] = 0;
				pk_copy(c->editor, sizeof(c->editor),
				    c->cfg->bootargs);
				extra = (char *)pk_read_file(c->bs,
				    c->settings_root, L"\\gatehouse\\bootargs",
				    &sz, 1);
				if (extra) {
					u64 k = 0;
					if (c->editor[0])
						pk_append(c->editor,
						    sizeof(c->editor), " ");
					while (k < sz && extra[k] != '\r' &&
					    extra[k] != '\n' &&
					    gh_strlen(c->editor) + 1 <
					    sizeof(c->editor)) {
						u64 l =
						    gh_strlen(c->editor);
						c->editor[l] = extra[k];
						c->editor[l + 1] = 0;
						k++;
					}
					c->bs->FreePool(extra);
				}
				c->editor_len =
				    (int)gh_strlen(c->editor);
				c->editor_pos = c->editor_len;
				len = (u64)c->editor_len;
				(void)len;
				c->mode = MODE_EDITOR;
				c->editor_sel = 0;
				c->dirty = 1;
				return;
			}
			c->out->action = GH_PICKER_BOOT_MACOS;
			c->out->index = c->selected;
			c->out->volume = e->volume;
			pk_copy_u16(c->out->path, 192, e->path);
			c->out->bootargs_set = 0;
			c->done = 1;
		} else {
			c->out->action = GH_PICKER_CHAINLOAD;
			c->out->index = c->selected;
			c->out->volume = e->volume;
			pk_copy_u16(c->out->path, 192, e->path);
			c->out->bootargs_set = 0;
			c->done = 1;
		}
	}
}

static void pk_toggle_setting(struct pk_ctx *c, int row)
{
	if (row == 0)
		c->cfg->picker_icon_version =
		    c->cfg->picker_icon_version ? 0 : 1;
	else if (row == 1)
		c->cfg->boot_chime = c->cfg->boot_chime ? 0 : 1;
	else
		return;
	pk_save_settings(c);
	c->dirty = 1;
}

static void pk_handle_key(struct pk_ctx *c, const EFI_INPUT_KEY *k)
{
	c->any_input = 1;

	if (c->mode == MODE_EDITOR) {
		if (pk_is_esc(k)) {
			c->mode = MODE_MAIN;
			c->dirty = 1;
			return;
		}
		if (pk_is_enter(k)) {
			struct gh_picker_entry *e;

			if (c->selected < 0 || c->selected >= c->nentries)
				return;
			e = &c->entries[c->selected];
			if (e->kind != GH_PICKER_MACOS)
				return;
			c->out->action = GH_PICKER_BOOT_MACOS;
			c->out->index = c->selected;
			c->out->volume = e->volume;
			pk_copy_u16(c->out->path, 192, e->path);
			pk_copy(c->out->bootargs, sizeof(c->out->bootargs),
			    c->editor);
			c->out->bootargs_set = 1;
			c->done = 1;
			return;
		}
		if (k->ScanCode == PK_SC_LEFT || k->ScanCode == 0x4b) {
			if (c->editor_pos > 0)
				c->editor_pos--;
			c->dirty = 1;
			return;
		}
		if (k->ScanCode == PK_SC_RIGHT || k->ScanCode == 0x4d) {
			if (c->editor_pos < c->editor_len)
				c->editor_pos++;
			c->dirty = 1;
			return;
		}
		if (k->ScanCode == PK_SC_HOME) {
			c->editor_pos = 0;
			c->dirty = 1;
			return;
		}
		if (k->ScanCode == PK_SC_END) {
			c->editor_pos = c->editor_len;
			c->dirty = 1;
			return;
		}
		if (k->UnicodeChar == 0x08 || k->UnicodeChar == 0x7f ||
		    (k->UnicodeChar == 0 && k->ScanCode == PK_SC_DELETE)) {
			if (k->UnicodeChar == 0 && k->ScanCode == PK_SC_DELETE) {
				if (c->editor_pos < c->editor_len) {
					int i;
					for (i = c->editor_pos; i <
					    c->editor_len; i++)
						c->editor[i] =
						    c->editor[i + 1];
					c->editor_len--;
				}
			} else if (c->editor_pos > 0) {
				int i;
				for (i = c->editor_pos - 1; i <
				    c->editor_len; i++)
					c->editor[i] = c->editor[i + 1];
				c->editor_pos--;
				c->editor_len--;
			}
			c->dirty = 1;
			return;
		}
		if (k->UnicodeChar >= 0x20 && k->UnicodeChar < 0x7f) {
			if (c->editor_len + 1 <
			    (int)sizeof(c->editor)) {
				int i;
				for (i = c->editor_len; i >= c->editor_pos;
				    i--)
					c->editor[i + 1] = c->editor[i];
				c->editor[c->editor_pos++] =
				    (char)k->UnicodeChar;
				c->editor_len++;
				c->dirty = 1;
			}
		}
		return;
	}

	if (c->mode == MODE_SETTINGS) {
		if (pk_is_esc(k)) {
			c->mode = MODE_MAIN;
			c->focus = 0;
			c->dirty = 1;
			return;
		}
		if (k->ScanCode == PK_SC_UP) {
			c->settings_sel = (c->settings_sel + 2) % 3;
			c->dirty = 1;
			return;
		}
		if (k->ScanCode == PK_SC_DOWN) {
			c->settings_sel = (c->settings_sel + 1) % 3;
			c->dirty = 1;
			return;
		}
		if (pk_is_enter(k) || pk_is_space(k) ||
		    k->UnicodeChar == 'y' || k->UnicodeChar == 'Y') {
			if (c->settings_sel == 2) {
				c->mode = MODE_MAIN;
				c->focus = 0;
				c->dirty = 1;
			} else {
				pk_toggle_setting(c, c->settings_sel);
			}
			return;
		}
		return;
	}

	/* MODE_MAIN */
	if (k->UnicodeChar == 'e' || k->UnicodeChar == 'E') {
		c->e_armed_until = c->tick + 250; /* ~2.5 s */
		c->dirty = 1;
		return;
	}
	if (pk_is_enter(k)) {
		pk_start_boot(c, c->e_armed_until > c->tick);
		return;
	}
	if (k->UnicodeChar == '\t') { /* Tab */
		c->focus = c->focus == 0 ? 1 : 0;
		c->dirty = 1;
		return;
	}
	if (k->ScanCode == PK_SC_LEFT || k->ScanCode == PK_SC_RIGHT ||
	    k->ScanCode == 0x4b || k->ScanCode == 0x4d) {
		int left = (k->ScanCode == PK_SC_LEFT ||
		    k->ScanCode == 0x4b);
		if (c->focus > 0) {
			c->focus = 1 + ((c->focus - 1 + (left ? 2 : 1)) % 3);
		} else if (c->nentries > 0) {
			if (left)
				c->selected = (c->selected + c->nentries - 1) %
				    c->nentries;
			else
				c->selected = (c->selected + 1) %
				    c->nentries;
		}
		c->dirty = 1;
		return;
	}
	if (k->ScanCode == PK_SC_UP || k->ScanCode == 0x48 ||
	    k->ScanCode == PK_SC_DOWN || k->ScanCode == 0x50) {
		int up = (k->ScanCode == PK_SC_UP ||
		    k->ScanCode == 0x48);
		if (c->focus > 0) {
			c->focus = 0;
		} else if (c->nentries > 0) {
			if (up) {
				if (c->selected >= c->lay.cols)
					c->selected -= c->lay.cols;
			} else if (c->selected + c->lay.cols <
			    c->nentries) {
				c->selected += c->lay.cols;
			}
		}
		c->dirty = 1;
		return;
	}
}

static void pk_handle_click(struct pk_ctx *c, int mx, int my)
{
	int i;

	if (c->mode == MODE_MAIN) {
		struct pk_layout *l = &c->lay;

		for (i = 0; i < 2; i++) {
			int x, y, w, h;

			pk_arrow_rect(c, i, &x, &y, &w, &h);
			if (!pk_hit(mx, my, x, y, w, h))
				continue;
			if (i == 0 && l->first > 0) {
				c->selected = l->first - 1;
				c->dirty = 1;
				return;
			}
			if (i == 1 && l->first + l->vis < c->nentries) {
				c->selected = l->first + l->vis;
				c->dirty = 1;
				return;
			}
		}
		for (i = l->first; i < c->nentries && i < l->first + l->vis;
		    i++) {
			int x, y, w, h;

			pk_entry_rect(c, i, &x, &y, &w, &h);
			if (pk_hit(mx, my, x, y, w, h)) {
				int armed = c->e_armed_until > c->tick;

				c->selected = i;
				c->focus = 0;
				pk_start_boot(c, armed);
				return;
			}
		}
		for (i = 0; i < 3; i++) {
			int x, y, w, h;

			pk_btn_rect(c, i, &x, &y, &w, &h);
			if (!pk_hit(mx, my, x, y, w, h))
				continue;
			c->focus = i + 1;
			if (i == 0) {
				c->mode = MODE_SETTINGS;
				c->settings_sel = 0;
				c->dirty = 1;
			} else if (i == 1) {
				gh_picker_reset(c->st, 0);
			} else {
				gh_picker_reset(c->st, 1);
			}
			return;
		}
		c->focus = 0;
		c->dirty = 1;
		return;
	}
	if (c->mode == MODE_SETTINGS) {
		for (i = 0; i < 3; i++) {
			int x, y, w, h;

			pk_settings_row_rect(c, i, &x, &y, &w, &h);
			if (!pk_hit(mx, my, x, y, w, h))
				continue;
			c->settings_sel = i;
			if (i == 2) {
				c->mode = MODE_MAIN;
				c->focus = 0;
				c->dirty = 1;
			} else {
				pk_toggle_setting(c, i);
			}
			return;
		}
		return;
	}
	if (c->mode == MODE_EDITOR) {
		int x, y, w, h;

		pk_editor_button_rect(c, 0, &x, &y, &w, &h);
		if (pk_hit(mx, my, x, y, w, h)) {
			EFI_INPUT_KEY k;

			gh_memset(&k, 0, sizeof(k));
			k.UnicodeChar = '\r';
			pk_handle_key(c, &k);
			return;
		}
		pk_editor_button_rect(c, 1, &x, &y, &w, &h);
		if (pk_hit(mx, my, x, y, w, h)) {
			c->mode = MODE_MAIN;
			c->dirty = 1;
		}
		return;
	}
}

static void pk_poll_pointer(struct pk_ctx *c)
{
	EFI_SIMPLE_POINTER_STATE ps;
	EFI_ABSOLUTE_POINTER_STATE as;
	int new_left = 0;

	if (c->absptr && c->absptr->GetState) {
		EFI_ABSOLUTE_POINTER_MODE *am = c->absptr->Mode;
		int ox = c->ptr_x, oy = c->ptr_y, moved;

		if (EFI_ERROR(c->absptr->GetState(c->absptr, &as)))
			return;
		if (am && am->AbsoluteMaxX > am->AbsoluteMinX &&
		    am->AbsoluteMaxY > am->AbsoluteMinY) {
			u64 dx = am->AbsoluteMaxX - am->AbsoluteMinX;
			u64 dy = am->AbsoluteMaxY - am->AbsoluteMinY;
			u64 vx = as.CurrentX, vy = as.CurrentY;

			if (vx < am->AbsoluteMinX) vx = am->AbsoluteMinX;
			if (vx > am->AbsoluteMaxX) vx = am->AbsoluteMaxX;
			if (vy < am->AbsoluteMinY) vy = am->AbsoluteMinY;
			if (vy > am->AbsoluteMaxY) vy = am->AbsoluteMaxY;
			c->ptr_x = (int)((vx - am->AbsoluteMinX) *
			    (u64)(c->w - 1) / dx);
			c->ptr_y = (int)((vy - am->AbsoluteMinY) *
			    (u64)(c->h - 1) / dy);
		}
		new_left = as.LeftButton ? 1 : 0;
		moved = !c->abs_has || c->ptr_x != ox || c->ptr_y != oy ||
		    new_left != c->abs_prev_left;
		c->abs_has = 1;
		c->ptr_has = 1;
		if (moved)
			c->dirty = 1;
		if (new_left && !c->abs_prev_left) {
			c->any_input = 1;
			pk_handle_click(c, c->ptr_x, c->ptr_y);
		}
		c->abs_prev_left = new_left;
		return;
	}
	if (!c->ptr)
		return;
	if (EFI_ERROR(c->ptr->GetState(c->ptr, &ps)))
		return;
	if (!c->ptr_has) {
		c->ptr_has = 1;
		c->ptr_x = c->w / 2;
		c->ptr_y = c->h / 2;
	}
	{
		EFI_SIMPLE_POINTER_MODE *m = c->ptr->Mode;
		int abs = m && m->AbsoluteMaxX > m->AbsoluteMinX &&
		    m->AbsoluteMaxY > m->AbsoluteMinY;
		int ox = c->ptr_x, oy = c->ptr_y;

		if (abs) {
			long long vx = ps.RelativeMovementX;
			long long vy = ps.RelativeMovementY;
			long long minx = (long long)m->AbsoluteMinX;
			long long maxx = (long long)m->AbsoluteMaxX;
			long long miny = (long long)m->AbsoluteMinY;
			long long maxy = (long long)m->AbsoluteMaxY;

			if (vx < minx) vx = minx;
			if (vx > maxx) vx = maxx;
			if (vy < miny) vy = miny;
			if (vy > maxy) vy = maxy;
			c->ptr_x = (int)((vx - minx) * (c->w - 1) /
			    (maxx - minx ? maxx - minx : 1));
			c->ptr_y = (int)((vy - miny) * (c->h - 1) /
			    (maxy - miny ? maxy - miny : 1));
		} else {
			c->ptr_x += ps.RelativeMovementX;
			c->ptr_y += ps.RelativeMovementY;
			if (c->ptr_x < 0) c->ptr_x = 0;
			if (c->ptr_y < 0) c->ptr_y = 0;
			if (c->ptr_x >= c->w) c->ptr_x = c->w - 1;
			if (c->ptr_y >= c->h) c->ptr_y = c->h - 1;
		}
		if (c->ptr_x != ox || c->ptr_y != oy)
			c->dirty = 1;
	}
	new_left = ps.LeftButton ? 1 : 0;
	if (new_left != c->prev_left)
		c->dirty = 1;
	if (new_left && !c->prev_left) {
		c->any_input = 1;
		pk_handle_click(c, c->ptr_x, c->ptr_y);
	}
	c->prev_left = new_left;
}

static void pk_find_startup(struct pk_ctx *c)
{
	static const CHAR16 *paths[] = {
		L"\\startup.wav", L"\\startup.mp3",
		L"\\STARTUP.WAV", L"\\STARTUP.MP3",
		L"\\gatehouse\\startup.wav", L"\\gatehouse\\startup.mp3",
		L"\\gatehouse\\STARTUP.WAV", L"\\gatehouse\\STARTUP.MP3",
	};
	u64 i;

	c->startup_name[0] = 0;
	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		u64 sz = 0;

		if (pk_file_size(c->bs, c->settings_root, paths[i], &sz) &&
		    sz) {
			pk_u16_to_ascii(paths[i] + 1, pk_u16len(paths[i]) - 1,
			    c->startup_name, sizeof(c->startup_name));
			return;
		}
	}
}

static int pk_video_ok(const struct gh_video *v)
{
	return v && v->base && v->depth == 32 && v->width >= 320 &&
	    v->height >= 200 && v->row_bytes >= v->width * 4;
}

int gh_picker_show(EFI_SYSTEM_TABLE *st, EFI_BOOT_SERVICES *bs,
    EFI_HANDLE image_handle, EFI_HANDLE boot_volume,
    const struct gh_video *video, struct gh_config *cfg,
    EFI_FILE_PROTOCOL *settings_root, struct gh_picker_result *out)
{
	static struct pk_ctx c;
	EFI_GUID sp_guid = EFI_GUID_INIT(0x31878c87, 0x0b75, 0x11d5,
	    0x9a, 0x4f, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d);
	int last_draw = -1000;

	if (!bs || !cfg || !out)
		return -1;
	gh_memset(&c, 0, sizeof(c));
	c.st = st;
	c.bs = bs;
	c.image_handle = image_handle;
	c.boot_volume = boot_volume;
	c.settings_root = settings_root;
	c.cfg = cfg;
	c.out = out;
	c.mode = MODE_MAIN;
	c.focus = 0;
	c.e_armed_until = -1;
	if (!pk_video_ok(video)) {
		gh_log("picker: no usable GOP framebuffer\n");
		return -1;
	}
	c.video = *video;
	c.fb = (volatile u32 *)video->base;
	c.w = (int)video->width;
	c.h = (int)video->height;
	c.stride = (int)(video->row_bytes / 4u);
	c.fmt = (int)video->pixel_format;
	c.blt_only = (video->pixel_format == PixelBltOnly);
	if (c.fmt != PixelRedGreenBlueReserved8BitPerColor &&
	    c.fmt != PixelBlueGreenRedReserved8BitPerColor)
		c.fmt = PixelBlueGreenRedReserved8BitPerColor;
	{
		EFI_GUID gop_guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
		EFI_GRAPHICS_OUTPUT_PROTOCOL *g = 0;

		if (!EFI_ERROR(bs->LocateProtocol(&gop_guid, 0,
		    (void **)&g)))
			c.gop = g;
	}
	c.cin = st ? st->ConIn : 0;
	if (st && st->ConOut && st->ConOut->EnableCursor)
		st->ConOut->EnableCursor(st->ConOut, 0);
	if (bs->LocateProtocol) {
		EFI_GUID ap_guid = EFI_GUID_INIT(0x8d59d32b, 0xc655, 0x4ae9,
		    0x9b, 0x15, 0xf2, 0x59, 0x92, 0xd0, 0x09, 0xe4);
		EFI_SIMPLE_POINTER_PROTOCOL *p = 0;
		EFI_ABSOLUTE_POINTER_PROTOCOL *ap = 0;

		if (!EFI_ERROR(bs->LocateProtocol(&sp_guid, 0,
		    (void **)&p)))
			c.ptr = p;
		if (!EFI_ERROR(bs->LocateProtocol(&ap_guid, 0,
		    (void **)&ap)))
			c.absptr = ap;
	}

	pk_discover(&c);
	if (c.nentries > 0) {
		c.selected = 0;
		if (c.entries[0].has_version) {
			pk_copy(c.version, sizeof(c.version),
			    c.entries[0].version);
			c.have_version = 1;
		}
	}
	if (!c.have_version) {
		EFI_FILE_PROTOCOL *r = pk_volume_root(bs, boot_volume);
		if (r) {
			char v[32];
			if (pk_detect_version(bs, r, v, sizeof(v))) {
				pk_trim_version(v);
				pk_copy(c.version, sizeof(c.version), v);
				c.have_version = 1;
			}
			r->Close(r);
		}
	}
	gh_boot_marker("2i: picker startup check");
	pk_find_startup(&c);
	gh_boot_marker("2j: picker startup check done");
	c.timeout_ticks = cfg->picker_timeout ? (int)cfg->picker_timeout * 100 : 0;
	gh_uart_puts("picker: entries=");
	gh_uart_putdec((u64)c.nentries);
	if (c.have_version) {
		gh_uart_puts(" macos=");
		gh_uart_puts(c.version);
	}
	if (c.startup_name[0]) {
		gh_uart_puts(" startup=");
		gh_uart_puts(c.startup_name);
	}
	gh_uart_putc('\n');
	{
		int i;
		for (i = 0; i < c.nentries; i++) {
			gh_uart_puts("picker:   ");
			gh_uart_puts(c.entries[i].kind == GH_PICKER_MACOS ?
			    "macOS " : "EFI   ");
			gh_uart_puts(c.entries[i].label);
			gh_uart_puts(" [");
			gh_uart_puts(c.entries[i].detail);
			gh_uart_puts("]\n");
		}
	}
	gh_boot_marker("2k: picker drawing background");
	if (bs->AllocatePool) {
		u64 bytes = (u64)c.w * (u64)c.h * 4u;
		if (!EFI_ERROR(bs->AllocatePool(EfiLoaderData, (UINTN)bytes,
		    (void **)&c.bg)))
			pk_background(&c);
	}
	gh_boot_marker("2l: picker background drawn");
	pk_draw_main(&c);
	gh_boot_marker("2m: picker main drawn");
	pk_flush(&c);
	gh_boot_marker("2n: picker flushed, waiting for input");
	last_draw = 0;

	while (!c.done) {
		u64 guard = 0;

		if (c.cin && c.cin->ReadKeyStroke) {
			EFI_INPUT_KEY key;
			while (!EFI_ERROR(c.cin->ReadKeyStroke(c.cin, &key))) {
				pk_handle_key(&c, &key);
				if (c.done)
					break;
			}
		}
		if (!c.done)
			pk_poll_pointer(&c);
		if (c.done)
			break;
		if (bs->Stall)
			bs->Stall(10000); /* 10 ms */
		else {
			for (guard = 0; guard < 1000000; guard++)
				__asm__ volatile("" ::: "memory");
		}
		c.tick++;
		if (c.timeout_ticks > 0 && c.mode == MODE_MAIN &&
		    !c.any_input) {
			c.timeout_ticks--;
			if (c.timeout_ticks <= 0) {
				c.focus = 0;
				pk_start_boot(&c, 0);
				if (c.done)
					break;
			}
		}
		if (c.dirty || c.tick - last_draw >=
		    (c.mode == MODE_EDITOR ? 50 : 100)) {
			pk_draw_main(&c);
			pk_flush(&c);
			last_draw = c.tick;
		}
	}
	if (c.bg && bs->FreePool)
		bs->FreePool(c.bg);
	if (st && st->ConOut && st->ConOut->EnableCursor)
		st->ConOut->EnableCursor(st->ConOut, 1);
	return 0;
}
