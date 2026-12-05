/*
 * TrestleSEP.kext - Gatehouse-injected kernel external component.
 *
 * This first version is a probe: its only job is to prove that Gatehouse can
 * append a locally built arm64e kext to the in-memory kernel collection and
 * have XNU start it (loadKernelExternalComponents -> loadKextWithIdentifier).
 * It will grow into the SEP D-key/UIK shim.
 *
 * It is built as a freestanding MH_KEXT_BUNDLE with no imports: the few kernel
 * functions it calls are linked as absolute addresses sampled from the kernel
 * collection's symbol table (see build.sh), which is sound because Gatehouse
 * runs the collection at its link addresses.
 */

typedef unsigned long long u64;
typedef unsigned char u8;
typedef int kern_return_t;

struct kmod_info;
typedef kern_return_t kmod_start_func_t(struct kmod_info *, void *);
typedef kern_return_t kmod_stop_func_t(struct kmod_info *, void *);

/*
 * kmod_info_t (libkern/libkern/kmod.h) is #pragma pack(4); the start and stop
 * pointers sit at +180 and +188 and are rebased/authenticated by XNU when it
 * slides the collection.  Do not change this layout.
 *
 * The function pointers carry the arm64e type discriminator for
 * kern_return_t (kmod_info_t *, void *), which is 0xe4fe.  XNU's
 * OSKext::start() authenticates the start pointer with that discriminator
 * (`autia x16, x17`), so a plain function pointer linked with diversity 0
 * panics with a PAC failure.  The qualifier makes the linker emit the value.
 */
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

/*
 * Kernel addresses are sampled from the target collection by build.sh and
 * passed in.  They are materialised at run time (movz/movk) rather than used
 * as a direct branch target, so the kext is position independent and can be
 * placed anywhere in the collection.
 */
#ifndef IOLOG_ADDR
#error "IOLOG_ADDR must be supplied by build.sh"
#endif

typedef void (*iolog_fn)(const char *, ...);

#ifdef XART_CALLED
/*
 * AppleKeyStore caches the result of safe_xart_is_supported() in a byte pair
 * (.called, .answer).  This machine emulates the AES/XART registers but has
 * no SEP/XART key backend, so the XART path cannot create or load the d-key.
 * Pre-seed the cache with "not supported" so AppleKeyStore takes its
 * software-seed path (the AppleVPKeyStore seeds) instead.
 *
 * The two addresses are sampled from the target kernel collection by
 * build.sh; they are in the kernel's writable __DATA.
 */
static void
trestlesep_disable_xart(void)
{
	volatile u8 *called = (volatile u8 *)(unsigned long long)XART_CALLED;
	volatile u8 *answer = (volatile u8 *)(unsigned long long)XART_ANSWER;

	*called = 1;
	*answer = 0;
}
#endif

/* Gatehouse reads these to describe the kext in __PRELINK_INFO and to name its
 * LC_FILESET_ENTRY.  Both must be plain, NUL-terminated strings. */
const char gh_bundle_id[] = "com.apple.kec.trestlesep";
const char gh_executable_name[] = "TrestleSEP";

static kern_return_t
trestlesep_start(struct kmod_info *ki, void *data)
{
	iolog_fn fn;

	(void)ki;
	(void)data;
	/*
	 * The indirect call is authenticated (blraaz) by the ptrauth ABI, so
	 * the raw kernel address has to be signed for the same key and
	 * discriminator the compiler will authenticate with.  Keep it in a
	 * local: the kext's __DATA is mapped read-only.  IOLog is the console
	 * path used by OSKextLog; kprintf is the kdb path at this stage.
	 */
	fn = (iolog_fn)__builtin_ptrauth_sign_unauthenticated(
	    (void *)(unsigned long long)IOLOG_ADDR, 0, 0);
#ifdef XART_CALLED
	trestlesep_disable_xart();
	fn("TrestleSEP: AppleKeyStore forced to software (XART cache off)\n");
#else
	fn("TrestleSEP: injected kext started\n");
#endif
	return 0;
}

static kern_return_t
trestlesep_stop(struct kmod_info *ki, void *data)
{
	(void)ki;
	(void)data;
	return 0;
}

struct kmod_info kmod_info = {
	0, 1, (unsigned int)-1,
	{ "com.apple.kec.trestlesep" },
	{ "1.0" },
	-1, 0, 0, 0, 0,
	trestlesep_start, trestlesep_stop
};