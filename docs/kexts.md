# Writing an injected kext

This is the developer guide for macOS-side code that has to live inside XNU:
a fixup, a hardware driver, or a shim for a device that is not a virtio
function. It is **not** the guide for a Trestle device backend; those are in
[`backends.md`](backends.md).

The short version: a HackintARM kext is a freestanding `MH_KEXT_BUNDLE` Mach-O
file that Gatehouse appends to an in-memory auxiliary kernel collection (AuxKC)
at boot. There is no signed-kext loading from disk, no `kextload`, and no
on-disk modification of macOS.

## 1. Choose the right layer

Before writing a kext, check whether the work belongs somewhere else:

| The device is... | Put it in... | Why |
|---|---|---|
| Boot-critical storage, or anything macOS must see before userland | A Trestle virtio class + backend | The device exists before XNU starts and needs no macOS driver |
| A normal PCIe/USB device with a macOS driver already in the KC | Native driver, possibly a small fixup kext | e.g. xHCI + USB HID |
| A laptop PS/2 keyboard, I2C trackpad, sensor, fan or GPIO | A kext | There is no virtio transport for these; the hardware needs a native driver |
| Audio, WiFi or Ethernet after handover | A kext or a service-backed device | Not boot-critical; either shape is valid |
| GPU | Lantern / the co-located service | XNU keeps the SoC; see [`lantern.md`](lantern.md) |

`AppleVirtIOInputKeyboard`, `AppleVirtIOInputMouse` and
`AppleVirtIOInputTrackpad` are **virtio-input** front ends. They are not PS/2 or
I2C drivers and cannot drive a laptop's 8042 controller or I2C HID trackpad.
Those need a native transport kext, typically a port of the VoodooPS2 or
VoodooI2C family.

## 2. How injection works

Gatehouse scans `\gatehouse\*.kext` on the ESP. Each entry is a **flat
Mach-O file** with a `.kext` suffix, not a bundle directory. The injector:

1. page-aligns each kext after the kernel collection's last segment and slides
   its load commands;
2. converts its chained rebases into the kernel collection's fixup format;
3. adds an `LC_FILESET_ENTRY` for the kext and a `__MOSCOW101` segment covering
   the appended region;
4. appends a dictionary to `__PRELINK_INFO` so XNU creates the `OSKext` and
   starts it as a kernel external component.

The implementation is [`gatehouse/src/kext.c`](../gatehouse/src/kext.c). The
current limits are 8 injected kexts, 16 segments each, and a 64 MiB appended
region. The collection is edited in memory only; the files under `kernel/` and
on the guest disk are never patched.

The injector supplies a generic `IOResources` personality so the kext's
`start()` runs during bootstrap. It does **not** parse an `Info.plist` or carry
arbitrary driver personalities. A kext that only performs fixups or starts a
kernel thread fits the current model directly. A full IOKit driver that needs
to match a hardware provider may need a personality extension in `kext.c`; do
not assume a copied `Info.plist` will be honoured.

## 3. Toolchain

You need:

- clang with the `arm64e-apple-macos` target (the host clang is usually fine);
- cctools-port's `aarch64-apple-darwin-ld`;
- the kernel collection you will boot, for symbol sampling:
  `kernel/kernelcache.release.vma2.kc`.

`ld64.lld` does not implement `-kext` or the arm64e `__ptrauth` start/stop
relocations reliably. Use cctools ld64. `./buildnrun run deps` builds it from
source into `build/cctools/bin/aarch64-apple-darwin-ld` (the build scripts pick
that path automatically); to build just the linker manually:

```sh
tools/bnr/build-cctools.sh
```

The build needs the host's `libuuid` and `libbsd` development files
(`uuid-dev` and `libbsd-dev` on Debian/Ubuntu), plus cmake for the bundled
libdispatch. Or put your own `aarch64-apple-darwin-ld` on `PATH` / set `LD=...`.

The build scripts sample kernel symbol addresses from the target collection and
pass them to the compiler as `-D` values. That is deliberate: the kext has no
imports and no bind fixups, and Gatehouse can place it anywhere in kernel
space.

## 4. Skeleton

Start from [`kexts/HackintARMFixup/`](../kexts/HackintARMFixup/). It is the
smallest complete example: a flat kext, a `kmod_info`, PAC-qualified
`start`/`stop`, a console pointer sampled from the collection, and a build
script.

The required pieces are:

```c
typedef unsigned long long u64;
typedef int kern_return_t;

struct kmod_info;
typedef kern_return_t kmod_start_func_t(struct kmod_info *, void *);
typedef kern_return_t kmod_stop_func_t(struct kmod_info *, void *);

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

/* Gatehouse reads these two; both must be plain NUL-terminated strings. */
const char gh_bundle_id[] = "com.example.driver.mydriver";
const char gh_executable_name[] = "MyDriver";

static kern_return_t
mydriver_start(struct kmod_info *ki, void *data)
{
    (void)ki;
    (void)data;
    /* Do early, data-only work here. */
    return 0;
}

static kern_return_t
mydriver_stop(struct kmod_info *ki, void *data)
{
    (void)ki;
    (void)data;
    return 0;
}

struct kmod_info kmod_info = {
    0, 1, (unsigned int)-1,
    { "com.example.driver.mydriver" },
    { "1.0" },
    -1, 0, 0, 0, 0,
    mydriver_start, mydriver_stop
};
```

The `__ptrauth(0, 0, 0xe4fe)` qualifier matters. XNU's `OSKext::start()`
authenticates `kmod_info.start` and `.stop` with the arm64e function-pointer
discriminator for `kern_return_t (kmod_info_t *, void *)`, which is `0xe4fe`.
Without it the kext panics as soon as it starts. If a link path loses the
qualifier, the injector also writes `0xe4fe`; declaring it correctly is still
the right thing to do.

## 5. Position independence and kernel calls

The injector rejects a kext with a direct `B`/`BL` to a target outside the kext
(`kext: not position independent`). A PC-relative branch would jump by the
wrong delta once Gatehouse slides the kext.

Call kernel functions through an address sampled from the collection:

```c
#ifndef IOLOG_ADDR
#error "IOLOG_ADDR must be supplied by build.sh"
#endif

typedef void (*iolog_fn)(const char *, ...);

iolog_fn log = (iolog_fn)__builtin_ptrauth_sign_unauthenticated(
    (void *)(unsigned long long)IOLOG_ADDR, 0, 0);
log("MyDriver: started\n");
```

The signature is not optional. Kernel function pointers use key IA; an
unsigned address faults with a PAC failure when the compiler emits an
authenticated branch. `__builtin_ptrauth_sign_unauthenticated(addr, 0, 0)` is
the pattern used by the existing kexts.

For a kernel thread continuation, XNU enters it through `Call_continuation`'s
authenticated branch with the `thread_continue_t` type discriminator. Strip any
compiler signature, then sign explicitly with `pacia`, as
[`kexts/Stevedore/Stevedore.c`](../kexts/Stevedore/Stevedore.c) does.

Do not call libc. The kext is freestanding: no `malloc`, no `printf`, no
`memcpy` unless you provide it. Use static storage and the kernel functions you
have sampled deliberately.

## 6. Build script

Copy an existing directory and change the names:

```sh
cp -r kexts/HackintARMFixup kexts/MyDriver
# edit kexts/MyDriver/MyDriver.c and kexts/MyDriver/build.sh
./kexts/MyDriver/build.sh
# or override the linker explicitly:
LD=/path/to/cctools/bin/aarch64-apple-darwin-ld ./kexts/MyDriver/build.sh
```

The script should:

1. require `KC` (default `kernel/kernelcache.release.vma2.kc`);
2. sample every kernel symbol the kext calls from the `com.apple.kernel`
   fileset slice;
3. compile with
   `-target arm64e-apple-macos27 -ffreestanding -fno-stack-protector
   -fno-builtin -fno-common -O2` and the sampled `-D` values;
4. link with `-kext -arch arm64e -platform_version macos 27.0 27.0
   -seg1addr <kernel-space address>`;
5. write `kexts/MyDriver.kext`.

Any kernel-space `-seg1addr` works; the injector slides the image. The existing
scripts use `0xfffffe000bdac000`.

`ci/build.sh` builds Gatehouse, Trestle and the service, but it does not build
the kexts. `./buildnrun` rebuilds all of them against the IPSW kernel
collection before assembling the ESP. Build the kext you are changing
explicitly and stage it when working outside the wizard.

## 7. Stage and boot

For the manual ESP flow, copy the flat file into `\gatehouse`:

```sh
mcopy -o -i build/esp.img kexts/MyDriver.kext ::/gatehouse/MyDriver.kext
```

`qemu/run.sh` stages every `kexts/*.kext` and `build/kexts/*.kext`;
`boot_lantern.sh` stages `kexts/*.kext` on the service path. Up to eight are
injected.

The serial log should show:

```
kext injection   : N kext(s), region Va ...
...
MyDriver: started
```

If injection fails, look for:

- `kext: not position independent` — a direct external branch; route it
  through a sampled address.
- `kext: chained imports unsupported` — an import the injector cannot bind;
  make the call indirect instead.
- `kext: no bundle id` / `kext: no executable name` — the two exported strings
  are missing or not NUL-terminated.
- a PAC panic immediately after `start` — the `start`/`stop` discriminator or a
  sampled function pointer was not signed correctly.
- the kext is registered but `start` never runs — the current injector starts
  it through an `IOResources` personality; a driver that needs a hardware
  provider needs a personality extension.

Use `TAG=` and inspect `build/run/serial-$TAG.log`. The injector's messages use
`gh_log`/`gh_uart_puts`, so they appear before XNU's own logging starts.

## 8. Driver-specific notes

### PS/2 and I2C laptops

There is no `VirtIOPS2` or `VirtIOI2C`. A laptop keyboard/trackpad port needs
the native transport:

- **PS/2:** VoodooPS2Controller (and its keyboard/trackpad/mouse plugins), with
  ARM64 port I/O, interrupt and ACPI/DT glue.
- **I2C HID:** VoodooI2C + VoodooI2CHID + VoodooInput, plus the board's I2C
  controller, GPIO/pinctrl, interrupts and power management.

This is a real port, not a rebuild: it needs the board's controller drivers and
the VoodooInput multitouch stack. On SBCs and MiniPCs, USB HID is the preferred
path and needs no new kext beyond the normal xHCI/HID stack.

### SEP / keystore

`TrestleSEP` forces AppleKeyStore's software-seed path by seeding two cached
bytes in the target collection. The implementation notes and user-keybag
limitations are in [`kexts/README.md`](../kexts/README.md). The kext cannot
invent a user passcode; the keybag has to be created and persisted through the
software path.

### Fixups

`HackintARMFixup` is the general registry for small kernel-side fixes. Keep
early `start()` work data-only. If a fix needs to run after IOKit or in
userland, either defer it to a later hook or add a userspace patcher
deliberately; do not make `start()` wait for a service that has not started.

## 9. Rules

- **Never patch signed Apple binaries on disk.** All fixups are in memory.
- **No Apple binaries in git.** The kext sources here are ours; the kernel
  collection is supplied by the user.
- **Keep the kext freestanding and PIC.** The injector's checks are the contract.
- **Sign every kernel function pointer** for the key and discriminator the
  callee expects.
- **Prefer the smallest layer.** A virtio backend or machine file is usually
  less code and less risk than a kext.
- **License:** HackintARM kexts are GPL-2.0-or-later. Acidanthera code is
  GPL-3.0-or-later; a port that combines with it follows the GPLv3 terms in
  [`LICENSING.md`](../LICENSING.md).

## 10. Checklist

- [ ] The work is not better served by a Trestle backend or machine file.
- [ ] The kext is a flat arm64e `MH_KEXT_BUNDLE`, not a bundle directory.
- [ ] `gh_bundle_id` and `gh_executable_name` are present.
- [ ] `start`/`stop` use discriminator `0xe4fe`.
- [ ] Every kernel call goes through a sampled, signed address.
- [ ] No external `B`/`BL`, no imports, no libc.
- [ ] The kext is staged in `\gatehouse` and the log shows it starting.
- [ ] A cold QEMU boot reaches `launchd` with no PAC panic or data abort.
- [ ] If it needs a hardware provider personality, `kext.c` has been extended
      and the extension is documented.