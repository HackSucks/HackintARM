# Injected kexts

Gatehouse can append locally built kexts to the in-memory kernel collection
before it jumps to XNU.  This follows OpenCore's model: the kext is placed after
the collection, its load commands are slid, its chained rebases are re-encoded
into the collection's fixup format, a `__MOSCOW101` segment covers it, and a
dictionary is appended to `__PRELINK_INFO` so XNU creates the `OSKext` and
starts it as a kernel external component (`com.apple.kec.*`).

The implementation is [`gatehouse/src/kext.c`](../gatehouse/src/kext.c).

## Building

```
LD=/path/to/cctools/bin/aarch64-apple-darwin-ld ./kexts/TrestleSEP/build.sh
```

`build.sh` reads the target kernel collection (`KC=`, default
`kernel/kernelcache.release.vma2.kc`) to sample kernel symbol addresses, then
links the kext.  The output is `kexts/TrestleSEP.kext`; `qemu/run.sh` stages
every `kexts/*.kext` into `\gatehouse` on the ESP.

## Placement: you do not choose it

The loader decides where the kext goes (the first one lands at
`link_base + align(collection_size, 16K)`), and the kext must work at that
address.  That is why injected kexts are **position independent**:

- Calls to kernel functions go through a pointer materialised at run time
  (`movz`/`movk`) and stored in the kext's own data, not through a direct `bl`
  to an absolute symbol.  A direct `bl` is PC-relative and would jump
  `delta_va` past the target once the kext is moved.
- Internal code and data references are PC-relative to symbols that move with
  the kext, and internal data pointers are rebased by the injector.

`kext_check_pic()` in `kext.c` verifies this at injection time: it scans the
executable sections and rejects any direct `B`/`BL` whose target lies outside
the kext, printing the offending address.  A kext linked at any kernel-space
base therefore injects correctly; `-seg1addr` only has to keep the image in
kernel address space.

Kernel **symbol addresses** still depend on the kernel build, which is
unavoidable for a kernel kext; sample them from the collection you will boot
(`build.sh` does this automatically).

## Load order and dependencies

The injector emits `AppleKernelExternalComponent=true` and the `com.apple.kpi.*`
`OSBundleLibraries` that the KEC convention uses.  XNU's
`loadKernelExternalComponents()` starts it during bootstrap, before the root
volume is mounted.

## Pointer authentication

Two things must match XNU's arm64e ABI or the kernel panics with a PAC failure
as soon as the kext starts:

- `kmod_info.start`/`stop` carry the **function-pointer type discriminator**
  for `kern_return_t (kmod_info_t *, void *)`, which is `0xe4fe`.  XNU's
  `OSKext::start()` authenticates them with `autia x16, x17` where `x17` is
  that constant.  The kext declares the pointers with
  `__ptrauth(0, 0, 0xe4fe)`, and the injector also supplies `0xe4fe` if a kext
  was linked without the qualifier.
- A kernel address materialised for an indirect call must be **signed** for
  the key the compiler will authenticate with.  `TrestleSEP` builds its
  `kprintf` pointer with `__builtin_ptrauth_sign_unauthenticated(addr, 0, 0)`
  so the emitted `blraaz` verifies it.

## Current TrestleSEP work

The probe now forces AppleKeyStore's cached `safe_xart_is_supported()` result
off by pre-seeding the byte pair `_safe_xart_is_supported.called` /
`.answer` in the target collection.  This makes the virtual-platform keystore
use its software-seed path instead of a SEP/XART backend this machine does not
have.  `build.sh` samples the two addresses from the KC.

Serial confirms the change:

```
TrestleSEP: AppleKeyStore forced to software (XART cache off)
AppleCredentialManager: init: ... (ready=NO AVP=YES ... USESEP=NO) -> true.
```

The post-login keystore still returns `kIOReturnNotFound` for selector 17:
the user keybag itself is absent.  The XART-backed keybag is volatile in this
emulation, so it has to be created and persisted on the Data volume through the
software path (the next step); the kext cannot invent the user's passcode.
## HackintARMFixup (general fixup kext)

`kexts/HackintARMFixup/` is the project's general fixup kext. It is
**self-contained**, not a Lilu plugin:

- Gatehouse already injects kexts and there is no Lilu load path on arm64
  VMApple yet. Porting Lilu's kernel + userspace patchers to macOS 27 with PAC
  and 16K pages is a project of its own.
- A small named-fixup registry in `HackintARMFixup.c` can grow one macOS fix at
  a time without that dependency:
  - `about` — About This Mac identity (model/chip/memory). The ADT
    (`/product`, `/chosen`) is the natural source; the kernel-side
    `AppleSystemInfo` strings can be patched here.
  - `oobe` — the one-time Setup Assistant completion. The state is userspace,
    so the marker is written after the first full OOBE (quietoobe) and later
    boots skip; this is the kernel-side enforcement point.
- If a userspace page patch (RestrictEvents-style `AppleSystemInfo` /
  `AboutExtension`) becomes necessary, a Lilu-like `UserPatcher` can be added
  behind the same registry. Building Lilu itself for macOS 27 remains an option
  but is not required for the self-contained fixes.

Build it with the cctools linker (the same one TrestleSEP uses):

```sh
LD=/path/to/cctools/bin/aarch64-apple-darwin-ld ./kexts/HackintARMFixup/build.sh
```

`ld64.lld` does not implement `-kext` or the arm64e `__ptrauth` start/stop
relocations, so it cannot link this kext. Once built, `kexts/*.kext` is staged
into `\gatehouse` on the ESP and injected by Gatehouse.
