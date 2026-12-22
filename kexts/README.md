# Injected kexts

The full developer guide is [`docs/kexts.md`](../docs/kexts.md). This page is
the quick reference for the kexts in this directory and the injection model.

Gatehouse can append locally built kexts to an in-memory auxiliary kernel
collection before it jumps to XNU. This follows OpenCore's model: a flat
`MH_KEXT_BUNDLE` file is placed after the collection, its load commands are
slid, its chained rebases are re-encoded, a `__MOSCOW101` segment covers it, and
a dictionary is appended to `__PRELINK_INFO` so XNU creates the `OSKext` and
starts it as a kernel external component. The collection on disk is never
modified.

The implementation is [`gatehouse/src/kext.c`](../gatehouse/src/kext.c).

## Building

`./buildnrun` rebuilds every kext against the kernel collection it fetched
(`build/bnr/ipsw/kernel.kc`) before it assembles the ESP.  To build one by hand:

```
./kexts/HackintARMFixup/build.sh
# or with a linker of your own:
LD=/path/to/cctools/bin/aarch64-apple-darwin-ld ./kexts/HackintARMFixup/build.sh
```

`build.sh` reads the target kernel collection (`KC=`, default
`kernel/kernelcache.release.vma2.kc`) to sample kernel symbol addresses, then
links the kext with cctools `ld64`. `qemu/run.sh` stages every `kexts/*.kext`
and `build/kexts/*.kext` into `\gatehouse` on the ESP; `boot_lantern.sh` stages
`kexts/*.kext` on the service path. Gatehouse injects up to eight.

## Placement and position independence

The loader decides where the kext goes, and the kext must work at that address.
That is why injected kexts are **position independent**:

- Calls to kernel functions go through a pointer materialised at run time
  (`movz`/`movk`) and stored in the kext's own data, not through a direct `bl`
  to an absolute symbol. A direct `bl` is PC-relative and would jump
  `delta_va` past the target once the kext is moved.
- Internal code and data references are PC-relative to symbols that move with
  the kext, and internal data pointers are rebased by the injector.

`kext_check_pic()` verifies this at injection time: it scans the executable
sections and rejects any direct `B`/`BL` whose target lies outside the kext,
printing the offending address. A kext linked at any kernel-space base
therefore injects correctly; `-seg1addr` only has to keep the image in kernel
address space.

Kernel **symbol addresses** still depend on the kernel build, which is
unavoidable for a kernel kext; sample them from the collection you will boot
(`build.sh` does this automatically). The injector does not support chained
imports; every external call must use a sampled address.

## Load order and dependencies

The injector emits `AppleKernelExternalComponent=true` and the `com.apple.kpi.*`
`OSBundleLibraries` that the KEC convention uses. XNU's
`loadKernelExternalComponents()` starts it during bootstrap, before the root
volume is mounted.

The injector currently supplies a generic `IOResources` personality so the
kext's `start()` runs. A full IOKit driver that needs to match a hardware
provider needs a personality extension in `kext.c`; a copied `Info.plist` is
not enough by itself.

## Pointer authentication

Two things must match XNU's arm64e ABI or the kernel panics with a PAC failure
as soon as the kext starts:

- `kmod_info.start`/`stop` carry the **function-pointer type discriminator**
  for `kern_return_t (kmod_info_t *, void *)`, which is `0xe4fe`. XNU's
  `OSKext::start()` authenticates them with `autia x16, x17` where `x17` is
  that constant. The kext declares the pointers with
  `__ptrauth(0, 0, 0xe4fe)`, and the injector also supplies `0xe4fe` if a kext
  was linked without the qualifier.
- A kernel address materialised for an indirect call must be **signed** for
  the key the compiler will authenticate with. `TrestleSEP` builds its
  `IOLog` pointer with
  `__builtin_ptrauth_sign_unauthenticated(addr, 0, 0)` so the emitted
  `blraaz` verifies it. `Stevedore` does the same for its thread continuation
  with the `thread_continue_t` discriminator.

## The kexts

### HackintARMFixup

[`HackintARMFixup/`](HackintARMFixup/) is the general fixup kext. It is
self-contained, not a Lilu plugin: Gatehouse already injects kexts and there is
no Lilu load path on arm64 VMApple yet. A small named registry in
`HackintARMFixup.c` can grow one macOS fix at a time:

- `about` — About This Mac identity (model/chip/memory). The ADT
  (`/product`, `/chosen`) is the natural source; the kernel-side
  `AppleSystemInfo` strings can be patched here.
- `oobe` — the one-time Setup Assistant completion. The state is userspace, so
  the marker is written after the first full OOBE and later boots skip; this is
  the kernel-side enforcement point.

### Stevedore

[`Stevedore/`](Stevedore/) is the co-located service's scheduler thread. It
spawns one kernel thread that repeatedly calls `GH_SVC_HVC`; Gatehouse lends
that thread's core to the service for a bounded slice and returns when the
service parks, its slice ends, or an XNU interrupt is pending. It is how the
service runs without a pinned core or an async preemption landing inside XNU.

### TrestleSEP

[`TrestleSEP/`](TrestleSEP/) forces AppleKeyStore's cached
`safe_xart_is_supported()` result off by pre-seeding the byte pair
`_safe_xart_is_supported.called` / `.answer` in the target collection. This
makes the virtual-platform keystore use its software-seed path instead of a
SEP/XART backend this machine does not have. `build.sh` samples the two
addresses from the KC.

Serial confirms the change:

```
TrestleSEP: AppleKeyStore forced to software (XART cache off)
AppleCredentialManager: init: ... (ready=NO AVP=YES ... USESEP=NO) -> true.
```

The post-login keystore still returns `kIOReturnNotFound` for selector 17: the
user keybag itself is absent. The XART-backed keybag is volatile in this
emulation, so it has to be created and persisted on the Data volume through the
software path; the kext cannot invent the user's passcode.

## Adding a kext

Copy the closest directory, change the source and `build.sh`, build it, stage
the flat `.kext` file, and boot with `TAG=` so the serial log is preserved. See
[`docs/kexts.md`](../docs/kexts.md) for the full contract, skeleton, PAC rules,
debugging table and checklist.