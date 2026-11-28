# Bring-up status

This is the current state of the boot, the evidence behind it, and the one wall
in front of a desktop. The top-level [`README.md`](../README.md) is the
summary; this file is the working record.

Target: the retail macOS 27 "Golden Gate" VMApple kernel collection, booted by
Gatehouse on QEMU `virt` on an x86-64 Linux host under TCG, with Lantern
(reims-vgpu) as the paravirtual GPU. Ultimate target: bare-metal AArch64.

---

## Where the boot is

```
EDK2 (QEMU virt)
  └─ Gatehouse (UEFI)          builds ADT/NVRAM/trust cache/boot_args,
     │                         patches the staged kernel collection
     └─ Trestle at EL2         stage 2, Lantern MMIO traps, GIC SPI injection,
        │                      PSCI, WFI polling
        └─ XNU at EL1          stock VMApple kernel
           └─ launchd          Early boot complete, multi-user
              ├─ loginwindow   starts (fixed, see below)
              └─ WindowServer  starts, then self-aborts  <- the current wall
```

The machine is QEMU `virt` with `virtualization=on`. Gatehouse runs at EL2 (the
firmware's EL), installs Trestle's vectors and stage 2 in `gh_jump_to_kernel`,
and `eret`s to XNU at EL1. **The `virtualization=on` flag is not optional**:
without it the firmware enters Gatehouse at EL1, `gh_stage2_init` never runs,
no Lantern window is trapped, and the guest's first GPU register access reaches
QEMU as an unbacked physical address and kills the boot with a synchronous
external abort. That single omission masqueraded as a GPU-driver bug for a long
time.

`boot_lantern.sh` is the current harness (the older `qemu/run.sh` still stages
`build/esp` but the Lantern path needs the shared RAM object and the host
consumer). It boots `build/esp.img` through EDK2, with guest RAM in
`/tmp/lantern.shm` (`memory-backend-file,share=on`), and starts the
`lantern-host` consumer on the same file.

---

## What is proven

**The paravirtual device path works end to end.**

- The guest's `AppleParavirtGPUIOGPUFamily` and `AppleParavirtIOSurface` kexts
  load and start.
- The host sees real MMIO from the guest: binary-version negotiation, root
  page, FIFO length/start/base/enable, display-port count/connection types,
  and the IOSurface descriptor table and ring.
- The root FIFO is serviced: `FIFO_READ` advances (`0 → 0x9c`) as the guest
  writes commands.
- Interrupts are delivered: the guest's handler reads `0x1018`/`0x1014`, and
  the host's `raise_irq` counter climbs.
- The guest creates its display shared state page; the host logs
  `guest display on port 0 created`.
- The display connects and the guest acks (`raise 0x4`, `ack 1 expected 1`,
  state 2).
- `AppleParavirtGPU` registers, `WindowServer` gets a Metal device and stays
  running, the display links (`linked=1`), and the guest presents frames
  (`status requests=124 guest=2 host=1 linked=1`).
- No kernel panic. Stage 2 is up (the boot log carries
  `stage 2 …`, `stage 2 window : 0xb000000/0xb010000`).

**Userspace boots.** `launchd` reaches "Early boot complete. Continuing system
boot", exits bootstrap mode, and spawns the full daemon set.

**The kernel collection needs only one small patch.** Six reads of Apple
implementation-defined system registers (`mrs …, s3_6_c15_c0_0` and friends,
in the AMX/impl-state save path the GPU driver reaches) trap under QEMU's
`-cpu max` and panic. The staged copy replaces those six reads with `mov xN,
xzr`. Nothing else in the kernel is patched for the cryptex-less image. The
patch is applied by `tools/patch_kernel.py` to
`build/esp/gatehouse/kernel`; `kernel/` stays pristine.

---

## The fixes that mattered

**`virtualization=on`.** See above. This is the difference between "no MMIO at
all" and a working device.

**The loginwindow crash was a missing file, not the GPU.**

```
Library not loaded: /usr/lib/libLaunchServicesSupport.dylib
  Referenced from: loginwindow
```

`libLaunchServicesSupport.dylib` lives in the SystemOS cryptex, not on the
System volume. The bring-up image transplants the decrypted dylib to
`/usr/lib/` and adds its cdhash to the platform trust cache
(`tools/trustcache_add.py`, output passed to Gatehouse), with
`amfi-allows-trust-cache-load = 1` in `/chosen`. With that, `loginwindow`
stops crashing.

**An empty `Preboot/…/cryptex1/current` is fatal.** `libignition` opens the
directory, finds no objects, and fails hard enough that `launchd` exits
(`initproc failed to start … subcode 0xb`) before dyld loads the shared cache.
With no `current` directory the open fails and the graft is skipped, and the
boot continues. `tools/mkcombined` therefore creates it only when cryptex
preboot files are supplied.

**The GPU was blocked in `/vram`, not in the Metal plugin.** A kernel
stackshot showed `AppleParavirtGPU::start` inside
`IOMobileFramebufferLegacy::create_default_fb_surface` →
`IOSurfaceRoot::lookupMemoryRegion("PurpleGfxMem")` → `lck_mtx_sleep`, waiting
forever. `IOSurfaceRoot::start` registers `PurpleGfxMem` only when the ADT
`/vram` node describes a non-empty range; the authentic template's `reg` is
zero because iBoot fills it. Gatehouse now publishes `/vram` as the top 64 MiB
of DRAM (like iBoot) and excludes the same range from the memory XNU manages
(`memSize`/`/chosen dram-size`), while the Lantern mailbox still advertises the
whole RAM window so the host maps the carveout. The default framebuffer then
allocates inside the carveout instead of the kernel's managed pages (the first
attempt without the reservation panicked in `pmap_recycle_page: page
0xfc054000 is referenced`).

**The display connect is poked unconditionally.** In reims-vgpu, the state
machine only raised the connect interrupt when the guest's enabled mask
already contained it; `AppleParavirtDisplay` enables interrupts *after* it
sets the page, so the connect was lost and the display start blocked. The
local reims-vgpu build pokes on every raise; the guest's handler still ignores
bits it did not enable, so the change is safe.

**The disk image.** `combined_lss2.img` / `combined_dbg.img` are 40 GB
containers built by `tools/mkcombined`: decrypted dyld shared cache, the
transplanted `libLaunchServicesSupport.dylib`, and (for diagnostics) a root
LaunchDaemon on the Data volume. A writable, non-full container matters: the
older 28 GB image hit APFS checkpoint `ENOSPC` under TCG.

---

## The current wall: the OOBE does not draw

The GPU, display and window server are up. The wall that remains is visible on
the screen: the guest presents a black frame, the pointer is live, and the
first-boot Setup Assistant (OOBE) never draws.

At the milestone boot the host reported `requests=124 guest=2 host=1 linked=1`;
`WindowServer[128]` stayed running (it initialised
`com.apple.MTLCompilerService`), `loginwindow[130]` was running, and there was
no panic. So the display links and the guest submits frames; there are just two
of them, and they are black.

What is not established:

- whether `loginwindow` is waiting for `Setup Assistant` to attach, for a
  display mode or asset, or whether the OOBE process itself fails to start;
- whether the black frame is the login background (expected before a session)
  or a present-path problem (the cursor is an overlay and does not prove
  composited content);
- how much is simply TCG speed (one vCPU, `-smp 1`) versus a missing userspace
  dependency in the cryptex-less image.

### The next diagnosis

1. Ask the guest (the in-guest `log show` channel below) for
   `process == "loginwindow" OR process == "Setup Assistant" OR
   subsystem == "com.apple.SkyLight"` after the first presents.
2. Check whether `Setup Assistant`/`setupassistantd` exists and what it is
   blocked on.
3. If both are idle, click into the window (it captures pointer/key input) and
   see whether a click causes another present.
4. If TCG speed is the limit, the levers are real SMP (`PSCI CPU_ON` is still
   unimplemented, so `-smp 1`) and a larger VRAM carveout.

### How to see inside the guest

Gatehouse patches AMFI's core-dump policy to allow dumps, but launchd sets
`RLIMIT_CORE=0`, so no core is written; editing `com.apple.WindowServer.plist`
is refused by launchd (the sealed plist's `_Conclave` trust no longer holds).
The working channels are a **root LaunchDaemon injected on the Data volume**
(`-data-inject`, running `/bin/sh /var/tmp/wsdump.sh`) and a **single-user
shell** (`-s` in `build/esp/gatehouse/bootargs`, `SER_SOCK` in
`boot_lantern.sh`) that starts a background script before `exit` and lets it
run in the normal boot. Both write `ioreg`, `log show`, `spindump` and `ps`
into `/var/tmp`, which the host reads out of the image with the go-apfs reader.
The kernel stackshot above was taken that way (`spindump -noTarget -noIPC`).

---

## Reference point

[Orchard](https://github.com/MakrSas/orchard-ios) boots arm64 macOS under
QEMU/TCG on Linux with the same reims-vgpu core, but through the **real Apple
firmware chain** (`AVPBooter → iBoot → XNU`, QEMU's `apple-vm` machine) and on
**macOS 13 Ventura**. reims-vgpu itself has been exercised under TCG with
macOS 14/15/26. macOS 27 under TCG on x86-64 is new ground; the pipeline below
the WindowServer is proven, so the remaining work is a macOS-27 userspace
question, not a device-model one.

---

## Rules

- `kernel/` stays pristine. Workarounds are applied to the staged copy at load
  time (Gatehouse `patch.c`, or `tools/patch_kernel.py` for the binary probes),
  documented, and byte-verified.
- Never patch signed Apple binaries in the tree. The transplanted
  `libLaunchServicesSupport.dylib` is a whole-file replacement with a trust
  cache entry, not an edit.
- Machine values live in `gatehouse/dt/build_adt.py`; the QEMU device placement
  and the ADT come from the same numbers.
- Diagnostics are reversible and opt-in.