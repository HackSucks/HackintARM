/*
 * Stevedore.kext - the lantern-service's scheduler.
 *
 * A freestanding arm64e kext (the model is kexts/README.md and
 * HackintARMFixup.c): Gatehouse appends it to the kernel collection and XNU
 * starts it as a kernel external component.  It does one thing: it spawns a
 * single kernel thread that repeatedly calls GH_SVC_HVC, and Gatehouse lends
 * that thread's core to the co-located lantern-service for a bounded slice,
 * returning when the service parks, its slice ends, or an XNU interrupt is
 * pending.
 *
 * A stevedore is the docker who loads and unloads a ship: this thread keeps
 * the GPU service's work moving onto the SoC's cores, under XNU's own
 * scheduler -- its priority, its migration, its accounting -- with no pthread
 * to pin and no hypervisor preempt landing inside XNU.  The switch happens
 * only at the HVC, a known kernel point, so XNU is saved and restored where
 * the scheduler already put it, and a lock holder is never frozen while the
 * other cores spin.
 *
 * The service has one vCPU.  The thread asks for a slice (x0 = 1) and reads
 * the answer back in x0:
 *   0  nothing ran (no service yet, or another core holds it) -> sleep a bit
 *   1  a slice ran, work may remain                           -> ask again
 *   3  a slice ran and the service parked (idle)              -> sleep a bit
 */

typedef unsigned long long u64;
typedef int kern_return_t;

struct kmod_info;
typedef kern_return_t kmod_start_func_t(struct kmod_info *, void *);
typedef kern_return_t kmod_stop_func_t(struct kmod_info *, void *);

/* kmod_info_t and the arm64e start/stop discriminator must match TrestleSEP /
 * HackintARMFixup (OSKext::start() authenticates start/stop with it). */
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

#ifndef KTS_ADDR
#error "KTS_ADDR (kernel_thread_start) must be supplied by build.sh"
#endif
#ifndef AWD_ADDR
#error "AWD_ADDR (assert_wait_deadline) must be supplied by build.sh"
#endif
#ifndef TB_ADDR
#error "TB_ADDR (thread_block) must be supplied by build.sh"
#endif
#ifndef MAT_ADDR
#error "MAT_ADDR (mach_absolute_time) must be supplied by build.sh"
#endif
#ifndef IOLOG_ADDR
#error "IOLOG_ADDR must be supplied by build.sh"
#endif

/* The HVC immediate Gatehouse recognises (gatehouse/include/gh.h GH_SVC_HVC). */
#define GH_SVC_HVC_IMM 0x5e00

/*
 * Call a kernel function by its sampled address.  The arm64e kernel signs its
 * exported function pointers (key IA), and a call through one is an
 * authenticated branch (`blraaz`), so the address has to be signed the same
 * way first -- an unsigned address faults with "PAC failure ... IA key".
 */
#define KFN(addr) ((void *)__builtin_ptrauth_sign_unauthenticated( \
    (void *)(addr), 0, 0))

typedef void (*iolog_fn)(const char *, ...);
typedef u64 (*mat_fn)(void);
typedef void (*awd_fn)(void *event, int interruptible, u64 deadline);
typedef void (*tb_fn)(void (*continuation)(void *, int));

typedef void (*thread_continue_t)(void *, int);
/* kernel_thread_start takes the continuation as a plain pointer here: the
 * kext signs it itself (below), so the call must not sign it again. */
typedef kern_return_t (*kts_fn)(void *, void *, void **);

#define THREAD_INTERRUPTIBLE 1

/* A private wait event: only this thread ever waits on it, and it only ever
 * wakes on the timeout, so any unique kernel address will do.  Initialised
 * (not zero) so it lands in __data: the injector has no zero-fill section to
 * place. */
static u64 stevedore_event = 0x5354455645444f52ull;	/* "STEVEDOR" */

/* One tick of the service's sleep between idle slices.  Long enough that an
 * idle service costs almost nothing, short enough that it resumes promptly
 * when the guest starts a new GPU job. */
#define STEVEDORE_IDLE_MS 5

static u64
stevedore_idle_ticks(void)
{
	u64 frq;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	if (frq == 0)
		frq = 24000000ull;	/* Apple's timebase, if the counter is off */
	return (frq / 1000ull) * STEVEDORE_IDLE_MS;
}

static void
stevedore_sleep(void)
{
	mat_fn mat = (mat_fn)KFN(MAT_ADDR);
	awd_fn awd = (awd_fn)KFN(AWD_ADDR);
	tb_fn tb = (tb_fn)KFN(TB_ADDR);

	awd(&stevedore_event, THREAD_INTERRUPTIBLE,
	    mat() + stevedore_idle_ticks());
	tb(0);				/* THREAD_CONTINUE_NULL */
}

static void
stevedore_thread(void *param, int result)
{
	(void)param;
	(void)result;
	for (;;) {
		register u64 x0 __asm__("x0") = 1;

		__asm__ volatile("hvc #0x5e00" : "+r"(x0) : : "memory");
		/*
		 * Nothing ran, or the service parked: it has no work right now,
		 * so sleep instead of spinning a core.  A new GPU job arrives
		 * through the doorbell path, which lends the service directly,
		 * so a short sleep costs nothing.
		 */
		if ((x0 & 1u) == 0 || (x0 & 2u) != 0)
			stevedore_sleep();
	}
}

/* Gatehouse reads these to describe the kext in __PRELINK_INFO and to name its
 * LC_FILESET_ENTRY.  Both must be plain, NUL-terminated strings. */
const char gh_bundle_id[] = "com.hackintarm.driver.stevedore";
const char gh_executable_name[] = "Stevedore";

static kern_return_t
stevedore_start(struct kmod_info *ki, void *data)
{
	iolog_fn log = (iolog_fn)KFN(IOLOG_ADDR);
	kts_fn kts = (kts_fn)KFN(KTS_ADDR);
	void *thread = 0;
	kern_return_t kr;
	u64 disc = __builtin_ptrauth_type_discriminator(thread_continue_t);
	u64 raw = (u64)(unsigned long long)__builtin_ptrauth_strip(
	    (void *)stevedore_thread, 0);
	register u64 cont __asm__("x0") = raw;
	register u64 mod __asm__("x16") = disc;

	(void)ki;
	(void)data;
	/*
	 * XNU enters a thread's continuation with Call_continuation's
	 * `blraa x20, x21`, where x21 is the thread_continue_t type
	 * discriminator, so the pointer must be signed with key IA and that
	 * discriminator as the modifier.  A plain function-pointer assignment
	 * is not enough: this build emits `paciza` (modifier 0) for it, which
	 * Call_continuation's authentication rejects.  Strip any signature the
	 * compiler made and sign it explicitly.
	 */
	__asm__ volatile("pacia x0, x16" : "+r"(cont) : "r"(mod));
	kr = kts((void *)cont, 0, &thread);
	log("Stevedore: service thread %s (kr=%d)\n",
	    kr == 0 ? "started" : "failed", kr);
	return 0;
}

static kern_return_t
stevedore_stop(struct kmod_info *ki, void *data)
{
	(void)ki;
	(void)data;
	return 0;
}

struct kmod_info kmod_info = {
	0, 1, (unsigned int)-1,
	{ "com.hackintarm.driver.stevedore" },
	{ "1.0" },
	-1, 0, 0, 0, 0,
	stevedore_start, stevedore_stop
};
