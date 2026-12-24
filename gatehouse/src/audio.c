// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 HackintARM contributors

/*
 * gatehouse/src/audio.c - startup sound for the boot picker.
 *
 * The file is `startup.wav` or `startup.mp3`, either on the root of the ESP or
 * in \gatehouse.  WAV supports PCM 8/16/24/32 and IEEE float; MP3 uses
 * minimp3 (CC0, third_party/minimp3).  Everything is converted to 48 kHz
 * stereo signed 16-bit and played through:
 *
 *   - a PCI Intel HDA controller, using the codec's immediate-command path
 *     and a bus-master stream descriptor; or
 *   - a DesignWare I2S block in PIO mode, in I2S or TDM format, described by
 *     the machine's [audio] table.
 *
 * Both paths run before ExitBootServices.  Failure is non-fatal: a boot with
 * no audio hardware simply proceeds quietly.
 */
#include "gh.h"
#include "config.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"

#define AU_RATE          48000u
#define AU_CHANNELS      2u
#define AU_MAX_PCM       (8u * 1024u * 1024u)
#define AU_MAX_FILE      (64u * 1024u * 1024u)
#define AU_S16_MAX       32767
#define AU_S16_MIN       (-32768)
static EFI_BOOT_SERVICES *au_bs;

#define BS_AUDIO_ALLOC(sz, out) \
	(au_bs->AllocatePool(EfiLoaderData, (UINTN)(sz), (void **)(out)))
#define BS_AUDIO_FREE(p) (au_bs->FreePool((void *)(p)))


/* ------------------------------------------------------------------ */
/* EFI file reader                                                    */

static void *au_read_file(EFI_FILE_PROTOCOL *root, const CHAR16 *path,
    u64 *out_size)
{
	EFI_FILE_PROTOCOL *f = 0;
	EFI_GUID info_id = EFI_FILE_INFO_ID;
	EFI_FILE_INFO *info;
	UINTN info_sz = 0;
	EFI_STATUS s;
	void *buf = 0;
	UINTN rsz;
	u64 size;

	if (out_size)
		*out_size = 0;
	if (!root || !path)
		return 0;
	if (EFI_ERROR(root->Open(root, &f, (CHAR16 *)path,
	    EFI_FILE_MODE_READ, 0)) || !f)
		return 0;
	s = f->GetInfo(f, &info_id, &info_sz, 0);
	if (s != EFI_BUFFER_TOO_SMALL || info_sz < sizeof(EFI_FILE_INFO)) {
		f->Close(f);
		return 0;
	}
	info_sz += 64;
	if (EFI_ERROR(BS_AUDIO_ALLOC(info_sz, (void **)&info))) {
		f->Close(f);
		return 0;
	}
	s = f->GetInfo(f, &info_id, &info_sz, info);
	if (EFI_ERROR(s)) {
		BS_AUDIO_FREE(info);
		f->Close(f);
		return 0;
	}
	size = info->FileSize;
	BS_AUDIO_FREE(info);
	if (size == 0 || size > AU_MAX_FILE) {
		f->Close(f);
		return 0;
	}
	if (EFI_ERROR(BS_AUDIO_ALLOC((UINTN)size, &buf))) {
		f->Close(f);
		return 0;
	}
	rsz = 0;
	while (rsz < (UINTN)size) {
		UINTN chunk = (UINTN)size - rsz;

		s = f->Read(f, &chunk, (u8 *)buf + rsz);
		if (EFI_ERROR(s) || chunk == 0) {
			f->Close(f);
			BS_AUDIO_FREE(buf);
			return 0;
		}
		rsz += chunk;
	}
	f->Close(f);
	if (out_size)
		*out_size = size;
	return buf;
}

/* ------------------------------------------------------------------ */
/* Resampling to fixed 48 kHz stereo                                  */

struct au_resamp {
	short *out;
	u32 cap_frames;
	u32 frames;
	u32 src_rate;
	u64 step;
	u64 phase;
	int last_l, last_r;
	int have_last;
};

static void au_rs_init(struct au_resamp *r, short *out, u32 cap_frames,
    u32 src_rate)
{
	gh_memset(r, 0, sizeof(*r));
	r->out = out;
	r->cap_frames = cap_frames;
	r->src_rate = src_rate ? src_rate : AU_RATE;
	/*
	 * phase advances in output samples and is spent at 65536 (one source
	 * frame) per input frame, so each output step is one output frame in
	 * units of source frames: src_rate / AU_RATE.  The inverse here made
	 * every file play at (src_rate / 48 kHz)^2 speed and pitch.
	 */
	r->step = ((u64)r->src_rate << 16) / AU_RATE;
	if (!r->step)
		r->step = 1;
}

static int au_clamp16(int v)
{
	if (v > AU_S16_MAX)
		return AU_S16_MAX;
	if (v < AU_S16_MIN)
		return AU_S16_MIN;
	return v;
}

static void au_rs_frame(struct au_resamp *r, int l, int lr)
{
	if (r->frames >= r->cap_frames)
		return;
	if (!r->have_last) {
		r->last_l = l;
		r->last_r = lr;
		r->have_last = 1;
		r->phase = 0;
		return;
	}
	while (r->phase < 65536u && r->frames < r->cap_frames) {
		int t = (int)r->phase;
		/* 16-bit delta * 16-bit weight overflows int; it needs 64 bits. */
		int ol = r->last_l + (int)(((long long)(l - r->last_l) *
		    t) >> 16);
		int or_ = r->last_r + (int)(((long long)(lr - r->last_r) *
		    t) >> 16);

		r->out[r->frames * 2] = (short)au_clamp16(ol);
		r->out[r->frames * 2 + 1] = (short)au_clamp16(or_);
		r->frames++;
		r->phase += r->step;
	}
	r->phase -= 65536u;
	r->last_l = l;
	r->last_r = lr;
}

/* ------------------------------------------------------------------ */
/* WAV                                                                */

static u16 au_rd16(const u8 *p)
{
	return (u16)(p[0] | (u16)p[1] << 8);
}

static u32 au_rd32(const u8 *p)
{
	return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 |
	    (u32)p[3] << 24;
}

static int au_id4(const u8 *p, const char *s)
{
	return p[0] == (u8)s[0] && p[1] == (u8)s[1] && p[2] == (u8)s[2] &&
	    p[3] == (u8)s[3];
}

static int au_f2s16(double d)
{
	if (d != d)	/* NaN */
		return 0;
	if (d > 1.0)
		d = 1.0;
	else if (d < -1.0)
		d = -1.0;
	return (int)(d * 32767.0);
}

static int au_wav_decode(const u8 *buf, u64 len, struct au_resamp *rs)
{
	u16 format = 0, channels = 0, bits = 0;
	u32 rate = 0, block_align = 0;
	const u8 *data = 0;
	u64 data_len = 0, p;

	if (len < 12 || !au_id4(buf, "RIFF") || !au_id4(buf + 8, "WAVE"))
		return -1;
	p = 12;
	while (p + 8 <= len) {
		u32 csize = au_rd32(buf + p + 4);
		const u8 *body = buf + p + 8;

		if ((u64)csize > len - p - 8)
			break;
		if (au_id4(buf + p, "fmt ") && csize >= 16) {
			format = au_rd16(body);
			channels = au_rd16(body + 2);
			rate = au_rd32(body + 4);
			block_align = au_rd16(body + 12);
			bits = au_rd16(body + 14);
			if (format == 0xfffe && csize >= 40) {
				/* WAVE_FORMAT_EXTENSIBLE: sub-format GUID's first
				 * two bytes are the plain format tag. */
				format = au_rd16(body + 24);
			}
		} else if (au_id4(buf + p, "data")) {
			data = body;
			data_len = csize;
		}
		p += 8 + csize + (csize & 1u);
	}
	if (!data || !channels || !rate || !bits || !block_align)
		return -1;
	if (format != 1 && format != 3)
		return -1;
	if (format == 1 && bits != 8 && bits != 16 && bits != 24 &&
	    bits != 32)
		return -1;
	if (format == 3 && bits != 32 && bits != 64)
		return -1;
	if (channels > 8 || bits > 64)
		return -1;
	if (block_align < (u32)channels * (u32)(bits / 8))
		return -1;
	au_rs_init(rs, rs->out, rs->cap_frames, rate);

	{
		u64 frames = data_len / block_align;
		u64 i;

		for (i = 0; i < frames && rs->frames < rs->cap_frames; i++) {
			const u8 *s = data + i * block_align;
			int l = 0, r = 0;
			unsigned c;

			for (c = 0; c < channels && c < 2; c++) {
				const u8 *sp = s + c * (bits / 8);
				int v = 0;

				if (format == 3 && bits == 32) {
					u32 x = au_rd32(sp);
					float f;
					gh_memcpy(&f, &x, 4);
					v = au_f2s16((double)f);
				} else if (format == 3 && bits == 64) {
					u64 x = (u64)au_rd32(sp) |
					    ((u64)au_rd32(sp + 4) << 32);
					double d;
					gh_memcpy(&d, &x, 8);
					v = au_f2s16(d);
				} else if (bits == 8) {
					v = ((int)sp[0] - 128) << 8;
				} else if (bits == 16) {
					v = (short)au_rd16(sp);
				} else if (bits == 24) {
					u32 x = (u32)sp[0] << 8 |
					    (u32)sp[1] << 16 |
					    (u32)sp[2] << 24;
					v = (int)((int)x >> 16);
				} else if (bits == 32) {
					v = (int)((int)au_rd32(sp) >> 16);
				}
				if (c == 0)
					l = v;
				else
					r = v;
			}
			if (channels == 1)
				r = l;
			au_rs_frame(rs, l, r);
		}
	}
	return rs->frames ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* MP3                                                                */

static int au_mp3_decode(const u8 *buf, u64 len, struct au_resamp *rs)
{
	mp3dec_t *dec;
	short *frame;
	u64 p = 0;
	int started = 0;
	EFI_STATUS s;

	if (len >= 10 && au_id4(buf, "ID3")) {
		u32 sz = ((u32)buf[6] & 0x7f) << 21 |
		    ((u32)buf[7] & 0x7f) << 14 |
		    ((u32)buf[8] & 0x7f) << 7 |
		    ((u32)buf[9] & 0x7f);
		p = 10 + sz;
		if (p > len)
			return -1;
	}
	s = BS_AUDIO_ALLOC(sizeof(*dec), (void **)&dec);
	if (EFI_ERROR(s))
		return -1;
	s = BS_AUDIO_ALLOC(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(short),
	    (void **)&frame);
	if (EFI_ERROR(s)) {
		BS_AUDIO_FREE(dec);
		return -1;
	}
	mp3dec_init(dec);
	while (p + 4 < len && rs->frames < rs->cap_frames) {
		mp3dec_frame_info_t info;
		int samples;

		gh_memset(&info, 0, sizeof(info));
		samples = mp3dec_decode_frame(dec, buf + p, (int)(len - p),
		    frame, &info);
		if (info.frame_bytes <= 0)
			break;
		if (samples > 0) {
			int ch = info.channels ? info.channels : 1;
			int i;

			if (!started) {
				au_rs_init(rs, rs->out, rs->cap_frames,
				    info.hz ? (u32)info.hz : AU_RATE);
				started = 1;
			}
			for (i = 0; i < samples &&
			    rs->frames < rs->cap_frames; i++) {
				int l = frame[i * ch];
				int r = ch > 1 ? frame[i * ch + 1] : l;

				au_rs_frame(rs, l, r);
			}
		}
		p += (u64)info.frame_bytes;
	}
	BS_AUDIO_FREE(frame);
	BS_AUDIO_FREE(dec);
	return rs->frames ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* HDA                                                                */

/* HD-audio controller registers (Intel HDA / Azalia). */
#define HDA_GCAP       0x00
#define HDA_GCTL       0x08
#define HDA_STATESTS   0x0e
#define HDA_INTCTL     0x20
#define HDA_IRS        0x68
#define HDA_IC         0x60
#define HDA_IR         0x64
#define HDA_GCTL_RESET 0x01

#define HDA_VERB_PARAM       0x0f00
#define HDA_VERB_SET_STREAM  0x0200
#define HDA_VERB_AMP_OUT     0x0300
#define HDA_VERB_CONNECT_SEL 0x0701
#define HDA_VERB_POWER       0x0705
#define HDA_VERB_STREAM_ID   0x0706
#define HDA_VERB_PIN_CTL     0x0707
#define HDA_VERB_EAPD        0x070c
#define HDA_PAR_NODE_COUNT   0x04
#define HDA_PAR_WIDGET_CAP   0x09
#define HDA_PAR_PCM          0x0a
#define HDA_PAR_PIN_CAP      0x0c
#define HDA_PIN_OUT          0x0010
#define HDA_WIDGET_TYPE      (0x0fu << 20)
#define HDA_WIDGET_TYPE_SHIFT 20
#define HDA_WIDGET_DIGITAL   (1u << 9)

/* Stream descriptors start at 0x80; output descriptor 0 follows the
 * controller's input descriptors (GCAP.ISS), as Linux's azx_init_streams()
 * does. */
#define HDA_SD_BASE    0x80
#define HDA_SD_CTL     0x00
#define HDA_SD_STS     0x03
#define HDA_SD_LPIB    0x04
#define HDA_SD_CBL     0x08
#define HDA_SD_LVI     0x0c
#define HDA_SD_FORMAT  0x12
#define HDA_SD_BDLPL   0x18
#define HDA_SD_BDLPU   0x1c
#define HDA_SD_DMA     0x02
#define HDA_SD_RESET   0x01

struct au_hda {
	EFI_PCI_IO_PROTOCOL *pio;
	u32 codec;
	u16 afg;
	u16 dac;
	u16 pin;
	u32 pcm_rates;
};

static u32 hda_rd32(struct au_hda *h, u32 off)
{
	u32 v = 0;

	h->pio->Mem.Read(h->pio, EfiPciIoWidthUint32, 0, off, 1, &v);
	return v;
}

static u16 hda_rd16(struct au_hda *h, u32 off)
{
	u16 v = 0;

	h->pio->Mem.Read(h->pio, EfiPciIoWidthUint16, 0, off, 1, &v);
	return v;
}

static u8 hda_rd8(struct au_hda *h, u32 off)
{
	u8 v = 0;

	h->pio->Mem.Read(h->pio, EfiPciIoWidthUint8, 0, off, 1, &v);
	return v;
}

static void hda_wr32(struct au_hda *h, u32 off, u32 v)
{
	h->pio->Mem.Write(h->pio, EfiPciIoWidthUint32, 0, off, 1, &v);
}

static void hda_wr16(struct au_hda *h, u32 off, u16 v)
{
	h->pio->Mem.Write(h->pio, EfiPciIoWidthUint16, 0, off, 1, &v);
}

static void hda_wr8(struct au_hda *h, u32 off, u8 v)
{
	h->pio->Mem.Write(h->pio, EfiPciIoWidthUint8, 0, off, 1, &v);
}

static void au_stall_us(u64 us)
{
	if (au_bs && au_bs->Stall)
		au_bs->Stall(us);
}

static int hda_cmd(struct au_hda *h, u16 nid, u16 verb, u16 payload,
    u32 *resp)
{
	u16 st;
	int i;
	u32 cmd = (h->codec << 28) | ((u32)nid << 20) |
	    ((u32)verb << 8) | payload;

	for (i = 0; i < 1000; i++) {
		st = hda_rd16(h, HDA_IRS);
		if (!(st & 1))
			break;
		au_stall_us(10);
	}
	if (i == 1000)
		return -1;
	hda_wr16(h, HDA_IRS, (u16)(st | 2));
	hda_wr32(h, HDA_IC, cmd);
	st = hda_rd16(h, HDA_IRS);
	hda_wr16(h, HDA_IRS, (u16)(st | 1));
	for (i = 0; i < 1000; i++) {
		st = hda_rd16(h, HDA_IRS);
		if (st & 2) {
			u32 v = hda_rd32(h, HDA_IR);

			if (resp)
				*resp = v;
			return 0;
		}
		au_stall_us(10);
	}
	return -1;
}

static int hda_param(struct au_hda *h, u16 nid, u16 par, u32 *out)
{
	return hda_cmd(h, nid, HDA_VERB_PARAM, par, out);
}

static int hda_reset(struct au_hda *h)
{
	u8 g;
	int i;

	hda_wr16(h, HDA_INTCTL, 0);
	hda_wr16(h, HDA_IRS, 3);
	g = hda_rd8(h, HDA_GCTL);
	if (g & HDA_GCTL_RESET)
		hda_wr16(h, HDA_STATESTS, 0x7fff);
	hda_wr8(h, HDA_GCTL, (u8)(g & ~HDA_GCTL_RESET));
	for (i = 0; i < 200; i++) {
		if (!(hda_rd8(h, HDA_GCTL) & HDA_GCTL_RESET))
			break;
		au_stall_us(1000);
	}
	au_stall_us(1000);
	hda_wr8(h, HDA_GCTL, (u8)(hda_rd8(h, HDA_GCTL) |
	    HDA_GCTL_RESET));
	for (i = 0; i < 200; i++) {
		if (hda_rd8(h, HDA_GCTL) & HDA_GCTL_RESET)
			break;
		au_stall_us(1000);
	}
	au_stall_us(2000);
	return (hda_rd8(h, HDA_GCTL) & HDA_GCTL_RESET) ? 0 : -1;
}

static int hda_probe(struct au_hda *h)
{
	EFI_GUID pci_guid = EFI_PCI_IO_PROTOCOL_GUID;
	EFI_HANDLE *handles = 0;
	UINTN n = 0, i;
	EFI_STATUS s;

	gh_memset(h, 0, sizeof(*h));
	if (!au_bs)
		return -1;
	s = au_bs->LocateHandleBuffer(2, &pci_guid, 0, &n, &handles);
	if (EFI_ERROR(s) || !handles)
		return -1;
	for (i = 0; i < n; i++) {
		EFI_PCI_IO_PROTOCOL *pio = 0;
		u32 cls = 0, cmd = 0;

		if (EFI_ERROR(au_bs->HandleProtocol(handles[i], &pci_guid,
		    (void **)&pio)) || !pio)
			continue;
		pio->Pci.Read(pio, EfiPciIoWidthUint32, 0x08, 1, &cls);
		if (((cls >> 24) & 0xff) != 0x04 ||
		    ((cls >> 16) & 0xff) != 0x03)
			continue;
		h->pio = pio;
		pio->Pci.Read(pio, EfiPciIoWidthUint32, 0x04, 1, &cmd);
		cmd |= 0x7; /* I/O space, memory space, bus master */
		pio->Pci.Write(pio, EfiPciIoWidthUint32, 0x04, 1, &cmd);
		au_bs->FreePool(handles);
		return 0;
	}
	au_bs->FreePool(handles);
	return -1;
}

static int hda_graph(struct au_hda *h)
{
	u32 v = 0, mask;
	u16 start = 0, count = 0, nid;
	u16 best_dac = 0, best_pin = 0;
	int have_afg = 0;
	int i;

	mask = hda_rd16(h, HDA_STATESTS) & 0x7fff;
	hda_wr16(h, HDA_STATESTS, 0x7fff);
	for (i = 0; i < 15; i++) {
		if (mask & (1u << i)) {
			h->codec = (u32)i;
			break;
		}
	}
	if (!mask)
		return -1;
	if (hda_param(h, 0, HDA_PAR_NODE_COUNT, &v) != 0)
		return -1;
	start = (u16)((v >> 16) & 0x7fff);
	count = (u16)(v & 0x7fff);
	for (i = 0; i < count && i < 64; i++) {
		u32 ft = 0;
		nid = (u16)(start + i);
		if (hda_param(h, nid, 0x05, &ft) != 0)
			continue;
		if ((ft & 0xff) == 1) {
			h->afg = nid;
			have_afg = 1;
			break;
		}
	}
	if (!have_afg)
		return -1;
	if (hda_param(h, h->afg, HDA_PAR_NODE_COUNT, &v) != 0)
		return -1;
	start = (u16)((v >> 16) & 0x7fff);
	count = (u16)(v & 0x7fff);
	for (i = 0; i < count && i < 128; i++) {
		u32 wc = 0, type;

		nid = (u16)(start + i);
		if (hda_param(h, nid, HDA_PAR_WIDGET_CAP, &wc) != 0)
			continue;
		type = (wc & HDA_WIDGET_TYPE) >> HDA_WIDGET_TYPE_SHIFT;
		if (type == 0 && !(wc & HDA_WIDGET_DIGITAL) && !best_dac)
			best_dac = nid;
		if (type == 4) {
			u32 pc = 0;
			if (hda_param(h, nid, HDA_PAR_PIN_CAP, &pc) == 0 &&
			    (pc & HDA_PIN_OUT) && !best_pin)
				best_pin = nid;
		}
	}
	if (!best_dac)
		return -1;
	h->dac = best_dac;
	h->pin = best_pin;
	gh_uart_puts("audio: HDA codec ");
	gh_uart_puthex(h->codec);
	gh_uart_puts(" afg ");
	gh_uart_puthex(h->afg);
	gh_uart_puts(" dac ");
	gh_uart_puthex(h->dac);
	gh_uart_puts(" pin ");
	gh_uart_puthex(h->pin);
	gh_uart_putc('\n');
	return 0;
}

static void hda_configure(struct au_hda *h)
{
	u32 v = 0, start = 0, count = 0, i;

	/* Power up the function group and configure every output-capable
	 * widget on the path.  Values are HDA amp payloads: output amp,
	 * unmuted, maximum gain. */
	hda_cmd(h, h->afg, HDA_VERB_POWER, 0, 0);
	if (hda_param(h, h->afg, HDA_PAR_NODE_COUNT, &v) == 0) {
		start = (v >> 16) & 0x7fff;
		count = v & 0x7fff;
	}
	for (i = 0; i < count && i < 128; i++) {
		u16 nid = (u16)(start + i);
		u32 wc = 0, type, pc = 0;

		if (hda_param(h, nid, HDA_PAR_WIDGET_CAP, &wc) != 0)
			continue;
		type = (wc & HDA_WIDGET_TYPE) >> HDA_WIDGET_TYPE_SHIFT;
		hda_cmd(h, nid, HDA_VERB_POWER, 0, 0);
		if (type == 0) {
			hda_cmd(h, nid, HDA_VERB_SET_STREAM, 0x0011, 0);
			hda_cmd(h, nid, HDA_VERB_STREAM_ID, 1u << 4, 0);
			hda_cmd(h, nid, HDA_VERB_AMP_OUT, 0x807f, 0);
		} else if (type == 2 || type == 3) {
			if (type == 3)
				hda_cmd(h, nid, HDA_VERB_CONNECT_SEL, 0, 0);
			hda_cmd(h, nid, HDA_VERB_AMP_OUT, 0x807f, 0);
		} else if (type == 4) {
			if (hda_param(h, nid, HDA_PAR_PIN_CAP, &pc) == 0 &&
			    (pc & HDA_PIN_OUT)) {
				hda_cmd(h, nid, HDA_VERB_PIN_CTL, 0x40, 0);
				hda_cmd(h, nid, HDA_VERB_AMP_OUT, 0x807f, 0);
				hda_cmd(h, nid, HDA_VERB_EAPD, 0x02, 0);
			}
		}
	}
}

/* BDL entry: 64-bit address, 32-bit length, 32-bit flags. */
struct hda_bdl {
	u64 addr;
	u32 len;
	u32 flags;
};

static int hda_play(struct au_hda *h, const short *pcm, u32 bytes)
{
	EFI_PHYSICAL_ADDRESS dma_pa = 0, bdl_pa = 0;
	u8 *dma;
	struct hda_bdl *bdl;
	u32 entries, i;
	u64 pages;
	u64 ms;
	u32 src_bytes = bytes;
	u32 gcap, capture_streams, base;

	if (!h->pio || !h->dac)
		return -1;
	gcap = hda_rd32(h, HDA_GCAP);
	capture_streams = (gcap >> 8) & 0x0fu;
	if (capture_streams > 4)
		capture_streams = 4;
	base = HDA_SD_BASE + capture_streams * 0x20u;
	/* 32 KiB per BDL entry, at most 256 entries: 8 MiB of PCM. */
	entries = (bytes + 32767u) / 32768u;
	if (entries > 256)
		entries = 256;
	if (!entries)
		return -1;
	bytes = entries * 32768u;
	pages = (bytes + 4095u) / 4096u;
	if (EFI_ERROR(au_bs->AllocatePages(AllocateAnyPages, EfiLoaderData,
	    (UINTN)pages, &dma_pa)))
		return -1;
	if (EFI_ERROR(au_bs->AllocatePages(AllocateAnyPages, EfiLoaderData,
	    1, &bdl_pa))) {
		au_bs->FreePages(dma_pa, (UINTN)pages);
		return -1;
	}
	dma = (u8 *)dma_pa;
	bdl = (struct hda_bdl *)bdl_pa;
	gh_memcpy(dma, pcm, src_bytes);
	gh_memset(dma + src_bytes, 0, bytes - src_bytes);
	for (i = 0; i < entries; i++) {
		bdl[i].addr = dma_pa + (u64)i * 32768u;
		bdl[i].len = 32768u;
		bdl[i].flags = (i == entries - 1) ? 1u : 0u;
	}
	/* Stream zero, tag one, 16-bit stereo 48 kHz. */
	hda_wr32(h, base + HDA_SD_CTL, 0);
	hda_wr8(h, base + HDA_SD_STS, 0x1c);
	hda_wr8(h, base + HDA_SD_CTL, HDA_SD_RESET);
	for (i = 0; i < 100; i++) {
		if (hda_rd8(h, base + HDA_SD_CTL) & HDA_SD_RESET)
			break;
		au_stall_us(1000);
	}
	hda_wr8(h, base + HDA_SD_CTL, 0);
	for (i = 0; i < 100; i++) {
		if (!(hda_rd8(h, base + HDA_SD_CTL) & HDA_SD_RESET))
			break;
		au_stall_us(1000);
	}
	hda_wr32(h, base + HDA_SD_CTL, 1u << 20);
	hda_wr32(h, base + HDA_SD_CBL, bytes);
	hda_wr16(h, base + HDA_SD_FORMAT, 0x0011);
	hda_wr16(h, base + HDA_SD_LVI, (u16)(entries - 1));
	hda_wr32(h, base + HDA_SD_BDLPL, (u32)bdl_pa);
	hda_wr32(h, base + HDA_SD_BDLPU, (u32)(bdl_pa >> 32));
	hda_wr8(h, base + HDA_SD_CTL, HDA_SD_DMA);

	ms = (u64)bytes * 1000u / (AU_RATE * AU_CHANNELS * 2u) + 120u;
	while (ms > 0) {
		u64 step = ms > 10 ? 10 : ms;

		au_stall_us(step * 1000u);
		ms -= step;
	}
	hda_wr8(h, base + HDA_SD_CTL, 0);
	hda_wr8(h, base + HDA_SD_STS, 0x1c);
	au_bs->FreePages(bdl_pa, 1);
	au_bs->FreePages(dma_pa, (UINTN)pages);
	return 0;
}

/* ------------------------------------------------------------------ */
/* DesignWare I2S / TDM (PIO)                                         */

#define DW_IER        0x000
#define DW_ITER       0x008
#define DW_CER        0x00c
#define DW_CCR        0x010
#define DW_TXFFR      0x018
#define DW_ISR(x)     (0x40u * (x) + 0x038u)
#define DW_TER(x)     (0x40u * (x) + 0x02cu)
#define DW_TCR(x)     (0x40u * (x) + 0x034u)
#define DW_TFCR(x)    (0x40u * (x) + 0x04cu)
#define DW_LTHR(x)    (0x40u * (x) + 0x020u)
#define DW_RTHR(x)    (0x40u * (x) + 0x024u)
#define DW_TSLOT(x)   (0x4u * (x) + 0x224u)
#define DW_ISR_TXFE   0x10u
#define DW_TER_TXCHEN 0x01u
#define DW_IER_IEN    0x01u
#define DW_IER_INTF   0x02u

static volatile u32 *dw_reg(u32 off)
{
	return (volatile u32 *)(GH_AUDIO_BASE + off);
}

static int dw_play(const short *pcm, u32 bytes)
{
	u32 frames = bytes / AU_CHANNELS / 2u;
	u32 i = 0;
	u32 slots = GH_AUDIO_SLOTS ? GH_AUDIO_SLOTS : 2;
	u32 fifo = GH_AUDIO_FIFO_TH ? GH_AUDIO_FIFO_TH : 8;
	u32 slot_bits = GH_AUDIO_SLOT_WIDTH;
	u32 ier = DW_IER_IEN;
	u32 ter = DW_TER_TXCHEN;
	u32 tcr, ccr;
	u64 guard;
	int idle = 0;

	if (!GH_AUDIO_KIND)
		return -1;
	if (GH_AUDIO_IS_TDM && slots < 2)
		slots = 2;
	if (slot_bits != 16 && slot_bits != 24 && slot_bits != 32)
		slot_bits = 16;
	if (slot_bits == 24) {
		tcr = 0x04u;
		ccr = 0x08u;
	} else if (slot_bits == 32) {
		tcr = 0x05u;
		ccr = 0x10u;
	} else {
		tcr = 0x02u;
		ccr = 0x00u;
	}
	if (GH_AUDIO_IS_TDM) {
		ier |= ((slots - 1u) << 8) | DW_IER_INTF |
		    ((u32)GH_AUDIO_FRAME_OFFSET << 5);
		/* Stereo occupies TDM slots 0 and 1. */
		ter |= 0x3u << 8;
	}
	*dw_reg(DW_TCR(0)) = tcr;
	*dw_reg(DW_TFCR(0)) = fifo - 1u;
	*dw_reg(DW_TER(0)) = ter;
	*dw_reg(DW_CCR) = ccr;
	*dw_reg(DW_TXFFR) = 1;
	*dw_reg(DW_IER) = ier;
	*dw_reg(DW_ITER) = 1;
	*dw_reg(DW_CER) = 1;

	while (i < frames) {
		u32 n;
		u32 isr = *dw_reg(DW_ISR(0));

		if (!(isr & DW_ISR_TXFE)) {
			au_stall_us(50);
			if (++idle > 200000) {
				gh_log("audio: I2S FIFO stalled\n");
				break;
			}
			continue;
		}
		idle = 0;
		for (n = 0; n < fifo && i < frames; n++, i++) {
			signed int l = pcm[i * 2];
			signed int r = pcm[i * 2 + 1];
			u32 lv, rv;

			if (slot_bits == 32) {
				lv = (u32)(l << 16);
				rv = (u32)(r << 16);
			} else if (slot_bits == 24) {
				lv = (u32)(l << 8);
				rv = (u32)(r << 8);
			} else {
				lv = (u32)(unsigned short)l;
				rv = (u32)(unsigned short)r;
			}
			if (GH_AUDIO_IS_TDM) {
				*dw_reg(DW_TSLOT(0)) = lv;
				*dw_reg(DW_TSLOT(1)) = rv;
			} else {
				*dw_reg(DW_LTHR(0)) = lv;
				*dw_reg(DW_RTHR(0)) = rv;
			}
		}
		au_stall_us(100);
	}
	/* Let the last FIFO drain, then stop the transmitter. */
	for (guard = 0; guard < 200000; guard++) {
		if (*dw_reg(DW_ISR(0)) & DW_ISR_TXFE)
			break;
		au_stall_us(50);
	}
	*dw_reg(DW_TER(0)) = 0;
	*dw_reg(DW_ITER) = 0;
	*dw_reg(DW_CER) = 0;
	*dw_reg(DW_IER) = 0;
	return 0;
}

/* ------------------------------------------------------------------ */
/* Public entry                                                       */

static int au_pick_backend(const struct gh_config *cfg)
{
	if (cfg->audio == GH_AUDIO_NONE)
		return 0;
	if (cfg->audio == GH_AUDIO_HDA)
		return 1;
	if (cfg->audio == GH_AUDIO_I2S || cfg->audio == GH_AUDIO_TDM)
		return GH_AUDIO_KIND ? 2 : 0;
	/* auto: the machine's own controller is the more faithful choice. */
	if (GH_AUDIO_KIND == 2 || GH_AUDIO_KIND == 3)
		return 2;
	return 1;
}

static int au_find_startup(EFI_FILE_PROTOCOL *root, CHAR16 *path, u64 cap,
    char *name, u64 name_cap)
{
	static const CHAR16 *paths[] = {
		L"\\startup.wav", L"\\startup.mp3",
		L"\\STARTUP.WAV", L"\\STARTUP.MP3",
		L"\\gatehouse\\startup.wav", L"\\gatehouse\\startup.mp3",
		L"\\gatehouse\\STARTUP.WAV", L"\\gatehouse\\STARTUP.MP3",
	};
	u64 i;

	for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		EFI_FILE_PROTOCOL *f = 0;

		if (!EFI_ERROR(root->Open(root, &f, (CHAR16 *)paths[i],
		    EFI_FILE_MODE_READ, 0)) && f) {
			EFI_GUID info_id = EFI_FILE_INFO_ID;
			EFI_FILE_INFO *info;
			UINTN isz = 0;
			EFI_STATUS s = f->GetInfo(f, &info_id, &isz, 0);
			u64 fsize = 0;

			if (s != EFI_BUFFER_TOO_SMALL ||
			    isz < sizeof(EFI_FILE_INFO)) {
				f->Close(f);
				continue;
			}
			isz += 64;
			if (EFI_ERROR(BS_AUDIO_ALLOC(isz, (void **)&info))) {
				f->Close(f);
				continue;
			}
			s = f->GetInfo(f, &info_id, &isz, info);
			if (!EFI_ERROR(s))
				fsize = info->FileSize;
			BS_AUDIO_FREE(info);
			f->Close(f);
			if (!fsize)
				continue;
			{
				u64 k;
				for (k = 0; k + 1 < cap && paths[i][k]; k++)
					path[k] = paths[i][k];
				path[k] = 0;
			}
			if (name) {
				u64 k;
				const CHAR16 *p = paths[i] +
				    (paths[i][1] == 'g' ? 11 : 1);
				for (k = 0; k + 1 < name_cap && p[k]; k++)
					name[k] = (p[k] < 0x80) ?
					    (char)p[k] : '?';
				name[k] = 0;
			}
			return 0;
		}
	}
	return -1;
}

int gh_audio_play_startup(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL *root,
    const struct gh_config *cfg, u64 max_seconds)
{
	char path_name[48];
	CHAR16 path[192];
	void *file;
	u64 fsize = 0;
	short *pcm;
	u32 cap_bytes, max_bytes;
	int kind, rc;

	(void)max_seconds;
	au_bs = bs;
	if (!au_bs || !root || !cfg || cfg->audio == GH_AUDIO_NONE)
		return -1;
	kind = au_pick_backend(cfg);
	if (!kind) {
		gh_uart_puts("audio: no backend selected\n");
		return -1;
	}
	if (au_find_startup(root, path, 192, path_name, sizeof(path_name)) != 0) {
		gh_uart_puts("audio: no startup.wav / startup.mp3 on ESP\n");
		return -1;
	}
	file = au_read_file(root, path, &fsize);
	if (!file) {
		gh_uart_puts("audio: could not read ");
		gh_uart_puts(path_name);
		gh_uart_putc('\n');
		return -1;
	}
	max_bytes = AU_MAX_PCM;
	if (cfg->chime_max) {
		u64 lim = (u64)cfg->chime_max * AU_RATE * AU_CHANNELS * 2u;

		if (lim < max_bytes)
			max_bytes = (u32)lim;
	}
	cap_bytes = max_bytes & ~3u;
	if (cap_bytes < 4096)
		cap_bytes = 4096;
	if (EFI_ERROR(BS_AUDIO_ALLOC(cap_bytes, (void **)&pcm))) {
		BS_AUDIO_FREE(file);
		return -1;
	}
	gh_uart_puts("audio: decoding ");
	gh_uart_puts(path_name);
	gh_uart_putc('\n');
	{
		struct au_resamp rs;
		u64 pcm_bytes;

		gh_memset(&rs, 0, sizeof(rs));
		rs.out = pcm;
		rs.cap_frames = cap_bytes / 4u;
		if (fsize >= 12 && au_id4((const u8 *)file, "RIFF"))
			rc = au_wav_decode((const u8 *)file, fsize, &rs);
		else
			rc = au_mp3_decode((const u8 *)file, fsize, &rs);
		if (rc != 0 || !rs.frames) {
			gh_uart_puts("audio: unsupported or empty sound file\n");
			BS_AUDIO_FREE(pcm);
			BS_AUDIO_FREE(file);
			return -1;
		}
		pcm_bytes = (u64)rs.frames * 4u;
		gh_uart_puts("audio: ");
		gh_uart_putdec(rs.frames);
		gh_uart_puts(" frames at 48 kHz\n");
		if (kind == 1) {
			struct au_hda h;

			if (hda_probe(&h) != 0 || hda_reset(&h) != 0 ||
			    hda_graph(&h) != 0) {
				gh_uart_puts("audio: no usable HDA codec\n");
			} else {
				hda_configure(&h);
				rc = hda_play(&h, pcm, (u32)pcm_bytes);
				gh_uart_puts(rc == 0 ? "audio: HDA played\n" :
				    "audio: HDA playback failed\n");
			}
		} else if (kind == 2) {
			rc = dw_play(pcm, (u32)pcm_bytes);
			gh_uart_puts(rc == 0 ? "audio: I2S/TDM played\n" :
			    "audio: I2S/TDM playback failed\n");
		}
	}
	BS_AUDIO_FREE(pcm);
	BS_AUDIO_FREE(file);
	return 0;
}
