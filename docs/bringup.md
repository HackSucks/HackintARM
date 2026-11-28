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

**The disk image.** `combined_lss2.img` / `combined_dbg.img` are 40 GB
containers built by `tools/mkcombined`: decrypted dyld shared cache, the
transplanted `libLaunchServicesSupport.dylib`, and (for diagnostics) a root
LaunchDaemon on the Data volume. A writable, non-full container matters: the
older 28 GB image hit APFS checkpoint `ENOSPC` under TCG.

---

## The current wall: WindowServer

`WindowServer` is launched by launchd, runs for about **70 seconds**, and then
exits with **SIGABRT sent by itself** (from the unified log: `exit due to
SIGABRT | sent by [self], ran for 70307ms`). It never issues a GPU command:

- `lantern-host` status stays `requests=53 guest=0 host=0 linked=0`,
- the host never sees a task creation beyond the root task,
- the display shared state page exists but the guest never sets the cursor
  (`linked` is false until it does).

So this is a **userspace startup assertion or timeout**, not a GPU fault. It is
also not the tiled-texture bug documented for x86-64 guests (arm64 SkyLight
uses private textures) and not the isolation `backing_for_id` failure (the
host logs argument buffers on and isolates user tasks).

What is ruled out so far:

- **ADT contract** — the `/arm-io/gfx` and `/arm-io/iosurface-mapper` nodes
  match the authentic VMApple tree property for property.
- **Connection types** — the guest decodes `0x1234 >> 2*port & 3`; type 2 means
  "external", 0 (ours) is the normal internal case.
- **Display modes** — the window config offers 1920×1080 and the standard sizes
  within it.
- **Sandbox profile** — `com.apple.WindowServer.sb` is present in the image.

What is still unknown:

- whether `AppleParavirtDisplay` / `IOMobileFramebuffer` / `IOAccelerator` are
  actually published to userspace by the time WindowServer runs;
- the assertion text and stack (SIGABRT leaves no `.ips` here: ReportCrash
  starts but writes nothing, and launchd gives jobs a zero core limit);
- whether macOS 27's WindowServer needs a userspace resource that the
  cryptex-less image does not carry (the same class of failure as
  `libLaunchServicesSupport.dylib`).

### How to see it

Gatehouse patches AMFI's core-dump policy to allow dumps, but launchd still
sets `RLIMIT_CORE=0` for jobs, so no core is written. Editing
`com.apple.WindowServer.plist` is refused by launchd (`Operation not
permitted`; the sealed plist's `_Conclave` trust no longer holds).

The working channel is a **root LaunchDaemon injected on the Data volume**
(`-data-inject`), which runs `/bin/sh /var/tmp/wsdump.sh`. It can run `ioreg`,
`log show`, `launchctl print`, `ps`, `sysctl` and copy anything it finds to
`/var/tmp/wsdump.txt`, which the host reads out of the image with the go-apfs
reader (`tools/apfsprobe`, or the throwaway `apfsls` helper). This is the
instrument for the next step.

### The next diagnosis

1. Dump `ioreg -c AppleParavirtGPU / AppleParavirtDisplay /
   IOMobileFramebuffer / IOAccelerator` at boot and after the crash.
2. Dump `log show` for `process == "WindowServer"` — the assertion message.
3. If the services are missing: the GPU/display driver did not publish; fix
   the device or its start path.
4. If the services are present: WindowServer cannot use them; look for a
   missing userspace dependency (cryptex) or a 27-only requirement.
5. If the assertion is a watchdog on slowness: TCG runs one vCPU here (PSCI
   `CPU_ON` is not implemented yet, so `-smp 1`); SMP and more RAM are the
   levers.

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