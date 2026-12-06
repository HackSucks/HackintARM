/*
 * HackintARMFixup.kext - Gatehouse-injected general fixup kext.
 *
 * This is the project's self-contained fixup kext.  It follows TrestleSEP's
 * model: a freestanding arm64e MH_KEXT_BUNDLE with no imports, appended to the
 * in-memory kernel collection by Gatehouse and started as a kernel external
 * component.  Kernel functions it calls are linked as addresses sampled from
 * the target collection (see build.sh) and materialised at run time, so the
 * image is position independent.
 *
 * Why self-contained rather than a Lilu plugin:
 *   - Gatehouse already injects kexts; there is no Lilu load path for arm64
 *     VMApple yet, and porting Lilu's kernel + userspace patchers to macOS 27
 *     with PAC and 16K pages is a project of its own.
 *   - A small registry here can grow one fix at a time (About This Mac, the
 *     one-time OOBE marker, future macOS workarounds) without that dependency.
 *   - If a userspace page patch is needed (the RestrictEvents approach), a
 *     Lilu-like UserPatcher can be added behind the same registry.
 *
 * The registry is intentionally plain: each entry is a named apply function
 * called from start().  A fixup that must run after IOKit can either patch a
 * kernel string/data address sampled by build.sh, or be deferred to a later
 * hook; keep the early start() path to data-only fixes.
 */

typedef unsigned long long u64;
typedef unsigned char u8;
typedef int kern_return_t;

struct kmod_info;
typedef kern_return_t kmod_start_func_t(struct kmod_info *, void *);
typedef kern_return_t kmod_stop_func_t(struct kmod_info *, void *);

/* kmod_info_t layout and the arm64e start/stop pointer discriminator must
 * match TrestleSEP / XNU's OSKext::start(); see kexts/TrestleSEP. */
#define GH_KMOD_FN_DISCRIMINATOR 0xe4fe
typedef kern_return_t (* __ptrauth(0, 0, GH_KMOD_FN_DISCRIMINATOR)
    kmod_start_ptr_t)(struct kmod_info *, void *);
typedef kern_return_t (* __ptrauth(0, 0, GH_KMOD_FN_DISCRIMINATOR)
    kmod_stop_ptr_t)(struct kmod_info *, void *);

struct kmod_info {
	struct kmod_info *next;
	int info_version;
	unsigned int id;
	char name[64];
	char version[64];
	int reference_count;
	void *reference_list;
	u64 address;
	u64 size;
	u64 hdr_size;
	kmod_start_ptr_t start;
	kmod_stop_ptr_t stop;
} __attribute__((packed, aligned(4)));

#ifndef IOLOG_ADDR
#error "IOLOG_ADDR must be supplied by build.sh"
#endif

typedef void (*iolog_fn)(const char *, ...);

/* ---- fixup registry ---------------------------------------------------- */

struct fixup {
	const char *name;
	void (*apply)(iolog_fn log);
};

/*
 * About This Mac: the identity shown in System Settings comes from the ADT
 * (/product: model, target-type, product-name) and AppleSystemInfo
 * (cpu-brand, memory).  Gatehouse supplies the ADT, so the real host values
 * can be injected there; this fixup is the kernel-side hook for the cases
 * that need a string/data patch (for example the AppleSystemInfo cpu-brand
 * in the kernel collection).  The configured values are read from boot-args
 * by Gatehouse/Trestle and logged here until the patch lands.
 */
static void
fixup_about(iolog_fn log)
{
	log("HackintARMFixup: about (model/chip/memory from the ADT)\n");
}

/*
 * OOBE-once: the Setup Assistant completion is userspace state, so the skip
 * must not be baked into a fresh image.  The intended flow is:
 *   1. the first boot runs the OOBE normally;
 *   2. a userspace helper (quietoobe) writes a persistent completion marker
 *      and the SetupAssistant state once the OOBE finished;
 *   3. later boots can skip the OOBE.
 * This fixup is the kernel-side place to enforce that state (or to patch the
 * SetupAssistant/loginwindow page); the marker check itself belongs to the
 * userspace helper until a userspace patcher exists.
 */
static void
fixup_oobe(iolog_fn log)
{
	log("HackintARMFixup: oobe (one-time completion marker)\n");
}

#ifdef XART_CALLED
/*
 * SEP/XART: this machine emulates the AES/XART registers but has no SEP key
 * backend, so the XART path cannot create or load the d-key.  AppleKeyStore
 * caches the safe_xart_is_supported() decision in a byte pair (.called,
 * .answer); pre-seed it with "not supported" so the keystore takes its
 * software-seed path (the AppleVPKeyStore seeds) instead.  This is the
 * TrestleSEP probe's fixup, carried here because Gatehouse's kernel-collection
 * header budget fits exactly one injected kext (see Gatehouse src/kext.c).
 */
static void
fixup_xart(iolog_fn log)
{
	volatile u8 *called = (volatile u8 *)(unsigned long long)XART_CALLED;
	volatile u8 *answer = (volatile u8 *)(unsigned long long)XART_ANSWER;

	*called = 1;
	*answer = 0;
	log("HackintARMFixup: xart (AppleKeyStore forced to software seed)\n");
}
#endif

static struct fixup g_fixups[] = {
#ifdef XART_CALLED
	{ "xart",  fixup_xart  },
#endif
	{ "about", fixup_about },
	{ "oobe",  fixup_oobe  },
};

/* Gatehouse reads these to describe the kext in __PRELINK_INFO and to name its
 * LC_FILESET_ENTRY.  Both must be plain, NUL-terminated strings. */
const char gh_bundle_id[] = "com.apple.kec.hackintarmfixup";
const char gh_executable_name[] = "HackintARMFixup";

static kern_return_t
hackintarmfixup_start(struct kmod_info *ki, void *data)
{
	iolog_fn fn;
	unsigned int i;

	(void)ki;
	(void)data;
	fn = (iolog_fn)__builtin_ptrauth_sign_unauthenticated(
	    (void *)(unsigned long long)IOLOG_ADDR, 0, 0);
	fn("HackintARMFixup: started (%u fixups)\n",
	    (unsigned int)(sizeof(g_fixups) / sizeof(g_fixups[0])));
	for (i = 0; i < sizeof(g_fixups) / sizeof(g_fixups[0]); i++) {
		if (g_fixups[i].apply != 0)
			g_fixups[i].apply(fn);
	}
	return 0;
}

static kern_return_t
hackintarmfixup_stop(struct kmod_info *ki, void *data)
{
	(void)ki;
	(void)data;
	return 0;
}

struct kmod_info kmod_info = {
	0, 1, (unsigned int)-1,
	{ "com.apple.kec.hackintarmfixup" },
	{ "1.0" },
	-1, 0, 0, 0, 0,
	hackintarmfixup_start, hackintarmfixup_stop
};