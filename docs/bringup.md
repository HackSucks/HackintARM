# Boot and bring-up record

This is the reference boot record for the QEMU target: what is proven, what
changed, and the diagnostics behind it. The top-level [`README.md`](../README.md)
is the summary; this file is the working record.

Target: the retail macOS 27.x VMApple kernel collection (27.0 and 27.3 tested;
27.3 is the newest), booted by Gatehouse on QEMU `virt` on an x86-64 Linux host
under TCG, with Lantern (reims-vgpu) as the paravirtual GPU. Ultimate target:
bare-metal AArch64.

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
              ├─ Setup Assistant  completes the OOBE, creates the account
              └─ WindowServer     draws the login screen and then the desktop
```

The machine is QEMU `virt` with `virtualization=on`. Gatehouse runs at EL2 (the
firmware's EL), installs Trestle's vectors and stage 2 in `gh_jump_to_kernel`,
and `eret`s to XNU at EL1. **The `virtualization=on` flag is not optional**:
without it the firmware enters Gatehouse at EL1, `gh_stage2_init` never runs,
no Lantern window is trapped, and the guest's first GPU register access reaches
QEMU as an unbacked physical address and kills the boot with a synchronous
external abort. That single omission masqueraded as a GPU-driver bug for a long
time.

`boot_lantern.sh` is the current harness. It boots `build/esp.img` through
EDK2 with guest RAM in `/tmp/lantern.shm` (`memory-backend-file,share=on`) and
the co-located lantern-service owning the Lantern mailbox by default
(`SVC=1 OCC=1 HOST=0`): the service runs as a second EL1 guest time-shared on
XNU's core 0, with no host process. `HOST=1` still starts the standalone
`lantern-host` consumer on the same RAM object as a legacy diagnostic path;
the older `qemu/run.sh` script stages `build/esp` and uses that legacy host
path.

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
  (`status requests=122 guest=3 host=3 linked=1`).
- No kernel panic. Stage 2 is up (the boot log carries
  `stage 2 …`, `stage 2 window : 0xb000000/0xb010000`).

**SMP works.** With `-smp 2`, both vCPUs reach EL1 and run XNU. The boot's
`dlil_init` wait — which deadlocked every earlier SMP attempt — now completes:
"All the created dlil kernel threads have been scheduled at least once."
Gatehouse owns CPU bring-up because the platform's PSCI conduit is SMC and an
SMC at EL2 is UNDEFINED; see "SMP" below.

**Userspace boots.** `launchd` reaches "Early boot complete. Continuing system
boot", exits bootstrap mode, and spawns the full daemon set.

**The staged kernel needs one binary patch.** Six reads of Apple
implementation-defined system registers (`mrs …, s3_6_c15_c0_0` and friends,
in the AMX/impl-state save path the GPU driver reaches) trap under QEMU's
`-cpu max` and panic. The staged copy replaces those six reads with `mov xN,
xzr`. Gatehouse then applies its version-independent in-memory fixups; the
binary patch is applied by `tools/patch_kernel.py` to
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

## SMP

XNU starts secondaries with PSCI `CPU_ON`, called with `HVC`, which traps to
Trestle. Trestle cannot just re-issue it: the machine is booted with the
virtualization extensions, so its PSCI conduit is `SMC` (it expects the
hypervisor to forward `SMC` to its fake EL3), and an `SMC` executed at EL2 is
UNDEFINED. The platform also starts a PSCI target at EL2, while XNU's entry is
EL1 code.

So Gatehouse brings the secondaries up itself, once, during the handoff, while
it still owns EL1 and the EL1 MMU is off. `gh_el1_smc` eret's to a bare EL1
stub that issues the `SMC` and traps back to EL2 with `hvc #0x4e00`;
`gh_psci_bringup_secondaries` does that for every CPU the machine description
names, entering `gh_secondary_park`, which installs the boot CPU's EL2 world and
waits on a release latch. When XNU later calls `CPU_ON`, `gh_psci` records the
EL1 entry and releases the parked CPU.

The ADT must mark `cpu0` `"running"` and every other CPU `"waiting"`, exactly
as iBoot's tree does. Marking a secondary `"running"` makes XNU count it but
never issue `CPU_ON`, so `dlil_init` waits forever for a thread that can never
be scheduled.

The PAC key copy reads APIA/APIB in `C2_C1_0..3`, APDA/APDB in `C2_C2_0..3`
and APGA in `C2_C3_0..1`. The naive `C2_C1_0..C2_C5_1` enumeration reaches
UNALLOCATED registers (`C2_C4_*`, `C2_C5_*`) and takes an undefined-instruction
exception at EL2.

---

## SEP activation and the desktop

With the AES/XART accelerator emulated in Trestle and the host display
attached, the guest presents frames, the host window encodes them 1:1, Setup
Assistant completes all the way through account creation, and **the `nvme`
login reaches a usable desktop**.

### Desktop reached (2026-12-04)

The `relogin2` boot logged in and settled into a real user session:

```
launchd[…] (gui/501/com.apple.Siri.agent) <Notice>: bootout initiated by: assistantd[…]
"Siri.agent" replaced by "assistantd" for per-user agents
… ACM: createCredentialSet … SUID=501
```

`gui/501` is the `nvme` user. The desktop appeared after the first-login work
(font registration, home directory, per-user agents) finished — tens of minutes
under TCG on an x86-64 host. The user confirmed Dock, menu bar and desktop.
This is the project's fundamental goal met: **a usable macOS desktop on
non-Apple hardware through Gatehouse + Lantern.**

No framebuffer capture of the finished desktop survived (the host rebooted
overnight and the temporary capture directory was on tmpfs); the login capture
in `docs/login.png` remains. The image with the completed session is preserved
as `/mnt/windows2/combined_oobe_done.img`.

`AppleKeyStore` (`AppleVPKeyStore`) initializes — `safe xART is supported`,
`oik initialized` — once Trestle answers `SecureRoot`/DPA and completes the AES
command FIFO. The per-client `kIOReturnNotFound`/`NotPermitted` results below
are useful when diagnosing SEP-gated services; they do not block login or the
desktop:

### The Finder home-folder alert: one missing firmlink target

The post-login "The home folder for user nvme isn't located in the usual
place" alert was not a bad user record or a missing directory: the Data
volume's `/Users/nvme` existed with the right uid and home plist. The failure
was the APFS firmlink list:

```
nx_volume_group_get_firmlinks: disk3 Found 18 firmlinks in group …
APFSContainerVolumeGroupGetFirmlinks:4825: Unable to resolve filename: 2
GetFirmlinks from APFS failed with error 49154
Firmlink mapping failed, attempting to read firmlinks from file
… invalid path returned by NSFileManager…homeDirectoryForCurrentUser: file:///Users/nvme
```

`/usr/share/firmlinks` lists 19 targets. Two independent defects kept the
user client from resolving them:

1. The writer only marked existing Data targets and skipped the one absent
   target (`/AppleInternal`); the Apple root has no System source for it
   either. The kernel skips an unresolvable entry (hence "Found 18"), but
   `APFSContainerVolumeGroupGetFirmlinks` fails the *entire* query on the first
   one. `mkcombined` now creates both ends: an empty directory (mode 0755
   root:wheel) with `SF_FIRMLINK`, and the `com.apple.fs.firmlink` EA on the
   System source.

2. More fundamentally, the writer numbered the System user inodes from the
   2020 APFS reference's `UNIFIED_ID_SPACE_MARK` (`0x0800000000000000`). macOS
   26/27 numbers them from **`0x0FFFFFFFF0000000`**: the Apple root's
   `/Applications` is `0x0FFFFFFFF0000015` and `/System` is
   `0x0FFFFFFFF0000017`. With the old mark every System inode was in a space
   the kernel's file-ID lookup rejected, so even a complete firmlink map left
   `/.file/id=…` at `fnfErr` and `homeDirectoryForCurrentUser` invalid. The
   writer's `unifiedIDSpaceMark` now matches the target root; the rebuilt
   `/System` is `0x0FFFFFFFF0000018` and the lookups resolve.

`firmlinkcheck` verifies both ends and reports `problems: 0`; the boot log
then says `Found 19 firmlinks`.

### Post-login OOBE ran every boot

`.AppleSetupDone` alone does not stop macOS 27's post-login OOBE. It is driven
by the per-user `com.apple.SetupAssistant` domain: an incomplete `DidSee*`
pane or `InitialAccountOnMac=false` makes MiniBuddy resume the flow at every
login. `mkimage.sh` (QUIET_OOBE=1) now injects a completed plist and
`quietoobe.sh` re-asserts it before login.

### AES transfer addresses are 36-bit (fixed)

`_prepareTransfer` builds a four-word transfer descriptor per command:

- word 0 = `0x50000000 | flags | (length & 0xffffff)` — the `0x50` opcode word
  **also carries the transfer byte length in its low 24 bits**;
- word 1 = `dst[32..41]` in bits 0..9, `src[32..41]` in bits 16..25;
- word 2 = src low 32 bits;
- word 3 = dst low 32 bits.

So each DMA address is 36-bit, with the high bits riding in word 1. With RAM
above 4 GiB every buffer has bit 32 set, so reading only the low word sent the
model to the wrong page and every buffer looked zero. A probe at
`IOAESAccelerator::performAES`'s `getPhysicalAddress()` showed the real PA
(e.g. `0x10b38d400`) beside the truncated command value (`0x0b38d400`).

Gatehouse rebuilds `PA = (high << 32) | low` and does an identity `src -> dst`
copy (clean+invalidate around the EL2 Device accesses). That took
`AppleVPKeyStore` `sel 17` failures from ~131 to ~0.

**Length field (fixed).** The earlier parser took the length from the trailer
word 4 words after the start word (it always reads `0x80000100`). That made the
model copy ~`0x100` bytes for every transfer, so a command whose real length was
e.g. `0x10` overwrote `0xF0` bytes past its destination — which corrupts
whatever follows, including a stacked canary. That was the stack-canary panic
seen during OOBE account creation: `__unmanaged_vek_unwrap_from_kek` has a
0x28-byte buffer immediately before its canary, and the ACM `hw_crypt` output
runs through the AES engine. The parser now reads the length from the start
word's low 24 bits and extracts `src[32..41]`/`dst[32..41]` the right way round.

### OOBE completes; login reaches the desktop

With the length fix in place the OOBE runs end to end: language, country,
accessibility, account creation (`nvme`), then the closing ToS/welcome/Get
Started sequence. The account is committed to the Data volume and survives
reboots; every boot goes straight to the login screen with the account tile.
The stack-canary panic that used to fire during account creation is gone.

Logging in also works. The login keybag is unlocked — the serial log shows the
first-unlock transition for the login handle:

```
"AppleVPKeyStore":pid:0:4154: Sending First Unlock notification for handle -501
"AppleVPKeyStore":pid:0:4164: Sending lock state change unlocked (0) for handle -501 (0x1)
"AppleVPKeyStore":pid:963:10711: group unlock: 0
```

The first login is *slow*, not stuck: the spinner keeps turning while the
per-user session is built. Under TCG on this host it took tens of minutes
(font caches, `homed`, per-user agents), then the desktop painted. Earlier
readings of this log mistook that wait for a hard block.

The SEP-backed device key is still absent:

```
AppleVPKeyStore: no D-key present
AppleVPKeyStore: D-key is not set yet, cant derive key
AppleVPKeyStore: both m key and d key need to be loaded
AppleVPKeyStore: user b4e38bef… unlock failed (-5)
```

Those lines do not stop login or the desktop; they track the SEP-only path.
What still fails for want of a D-key/UIK is activation and other SEP-gated
services — `mobileactivationd` aborts with `Invalid UIK/UCRT`. The login keybag
on this image's non-content-protected Data volume unlocks without the D-key.

### D-key: what the binary shows and the decided design

Reading the shipped `com.apple.driver.AppleVPKeyStore` and
`AppleVirtualPlatform` kexts (KC 12377.121.6) pins the path:

- `AppleKeyStore::_create_d_key_internal` makes a **random 32-byte D-key** and
  wraps it with `_wrap_data(…, _hw_crypt, …)`; `_hw_crypt` drives
  `AppleS8000AESAccelerator::performAES` (it panics, not returns, on failure).
- `AppleKeyStore::_get_domain_key` (class 4) lazily calls `_xart_load_dkey(1)`;
  `_oik_init` does `_xart_blob_read(8, …)` — `0` loads, `-3` ("creating new oik
  data") creates, anything else fails.
- The persistent state is the **xART seeds** blob: `AppleVirtualPlatformXART::load`
  is `eanGetSize` + `eanRead("xrtC"/"xrtP")` + parse; `save` serializes the
  seeds and `eanWrite`s them (≤0x23000 bytes), through `AppleNVMeEAN` (the
  `com.apple.iokit.AppleVirtIOStorage` EAN, normally SEP-protected).

Today `gatehouse/src/patch.c` (`patch_sep_xart_load_skip`) replaces
`AppleVirtualPlatformXART::load`/`save` with `mov w0,#0; ret` — a no-op
"success" — because `ean()` blocks without a SEP. So the seeds blob is never
read or written, the D-key is recreated in RAM each boot, and `__d_key_set`
never persists.

Implemented design (works on metal and on QEMU): the seeds blob persists in a
**fixed reserved RAM window** owned by the co-located **lantern-service** (the
second EL1 guest that also owns the GPU). Gatehouse services an HVC from a
patched `AppleVirtualPlatformXART` (VA→PA via `gh_guest_va_to_pa`) that copies
the blob to/from the window; the service mirrors the window to durable storage.
EL2 cannot do it: after `ExitBootServices` Gatehouse has no block path, and the
keystore touches the window before the guest could use VFS. On QEMU the
service maps the window through `/dev/mem`, seeds it from its baked state, and
persists changes to the raw virtio-blk device `/dev/vda` (the harness's
`build/xart.img`), never to tmpfs. The standalone `lantern-host` path uses the
same window and a host file, so the guest-side window, DT node and patch are
identical on both — only the durable medium differs.

The account and its keybag are already on disk, so this needs no reinstall; the
image is preserved rather than rebuilt.

Caveat: this makes the *local* keystore correct. What `mobileactivationd` calls
`UIK/UCRT` is a separate device-attestation chain (`signing.c`
DAK→DCRT→UCRT/SCRT, `sw_pka.c` device-id/chip/board/fuse checks) rooted in
Apple's PKI; a local D-key is necessary but may not make Apple's servers accept
a fabricated identity (genuine Apple-silicon VMs also cannot use iCloud/iMessage).

- `AppleKeyStoreUserClient` opens from `contextstored` (and briefly
  `audiomxd`) are denied by MACF; the key-store daemon itself is not denied.
- `AppleVPKeyStore` rejects system-daemon operations with
  `unexpected session uid: -1` → `kIOReturnNotPermitted`:
  `AppleKeyStore::getSessionUID` reads the caller's audit-session uid and
  rejects uids below 10 or -1, which those daemons have before a console/user
  session exists. The OOBE (`loginwindow`) is not among the denied clients.
- `pkd` is healthy in the current image. Nov 30–Dec 3 logs showed a crash loop
  from the image's dyld shared cache missing `PlugInKitDaemon` (and a DriverKit
  dext missing `DriverKit`), but the rebuilt image no longer reproduces it:
  `build/run/serial-relogin2.log` has a single benign dyld shared-region unnest
  line and zero `pkd` crashes.

The black-frame investigation below is retained as historical diagnostics;
the display, OOBE and login issues it describes are resolved by the fixes
above.

### Historical investigation: black-frame diagnosis

#### What has been tried

- **Safe mode (`-x`).** `WindowServer[158]` and `loginwindow[147]` start, but
  the presents are again three and black (`guest=3`). The paravirtual GPU still
  accelerates in safe mode, so there is no software-render fallback to compare.
- **Bypass Setup Assistant (`.AppleSetupDone`).** Blocked: the System volume is
  sealed, so `mount -uw /` fails ("Updating mount to read/write mode is not
  allowed"), and the Data volume cannot be mounted at all in single-user
  (`mount_apfs: ... Operation not permitted`, even `-o ro`), so nothing can be
  written there. Doing this needs an image rebuild with
  `mkcombined -data-inject`.

The symptom is a known macOS 26 (Tahoe) OOBE class — see `nullmoth/1401` #56
and #60 and `lzhoang2801/OpCore-Simplify` #638 ("black screen with a movable
cursor before Setup Assistant completes"). Those reports are unsupported or
misrouted *GPUs* (NVIDIA RTX with no Metal driver, Intel UHD sending video to a
dead port). Ours is not that: the paravirtual display links, sets 1920x1080 and
completes three presents, so the cause is different.

#### First boot and the console session

The guest's own unified log (read host-side from the Data volume's
`Persist/*.tracev3` + `uuidtext`) shows the system in a first-boot
erase-install: ACM logs `eraseInstall=YES`, `deviceLockState=LOCKED`,
`consoleState=0x0`, and `consoleUsersPropertyObject = 0x0`.  `Installer
Progress` becomes the front app but never creates a CoreAnimation window, and
`loginwindow` is alive but sleeping (`Ss`) and creates no window either.
WindowServer is alive and idle (0% CPU).  No console/graphics session is ever
created, and WindowServer's IOMFB `relbuf`/ICC calls (and ACM client
notifications) return `kIOReturnUnsupported` (`0xE00002C7`).

Tried, with no change:

- killing `Installer Progress` (it does not hand the display to `loginwindow`);
- overlaying the SystemOS cryptex (`mkcombined -cryptex`, 8093 entries);
- `.AppleSetupDone` (`mkcombined -data-inject`; that boot stalled before the
  display was initialised).

In-guest stack capture is unreliable here: `sample`, `top` and `spindump`
intermittently hang (`spindump` reaches "processing symbols..." and stalls),
and while a raw kcdata stackshot `.buf` is written, there is no in-tree
host-side parser for it.

#### What `loginwindow` was waiting on (stackshot)

A kcdata stackshot (`spindump -noTarget -noIPC`, parsed host-side by
`tools/parse_stackshot.py`) shows `loginwindow` is **not idle**. Its main
thread is blocked in `libLaunchServicesSupport.dylib`:

```
mach_msg <- <dyld cache> <-
  -[LSApplication doesApplicationStillHaveRunningCoalitionProcesses]
  <- forceQuitApplicationQueue <- CFRunLoop
```

and in `-[LSApplication
askBTMIfApplicationIsAllowedToRunInTheBackground:...]` — a synchronous
LaunchServices call to `backgroundtaskmanagementd` (BTM).  launchd only spawns
BTM on demand (57 s after the capture in that boot), and BTM then logs
`Sandbox restriction` and a missing
`com.apple.backgroundtaskmanagement.notifications` lookup.  `WindowServer` and
`runningboardd` are idle in their event loops, not stuck.

So `loginwindow` blocks in LaunchServices/BTM before it creates any window;
that is why no setup/login UI ever appears.

#### The deadlock that stopped the UI

A later stackshot (captured after BTM was up, with the full symbolized
`spindump`) shows the real chain — every thread blocked for 400+ seconds:

- `loginwindow` main thread: `SLSSetLoginwindowConnection` (SkyLight) →
  `create_session_owner_by_setting_loginwindow_connection` →
  `SLSUpdateSystemActivityWithLocation` → `IOHIDPostEvent` →
  `io_pm_hid_event_report_activity` → `mach_msg` to
  `com.apple.PowerManagement.control` (owned by `powerd`) → blocked on a
  turnstile waiting for `powerd`.
- `powerd` "aks-client-queue": `MKBDeviceUnlockedSinceBoot` →
  `aks_get_lock_state` → `IOServiceOpen` → `AppleVPKeyStore::newUserClient` →
  `IOCommandGate::runAction` → `IOWorkLoop::closeGate` → blocked.
- `kernel_task` "thread call kernel #1": AMFI →
  `IOPlatformExpert::callPlatformFunction("AKSKernelServices")` →
  `AppleVPKeyStore` (holds the command gate) → `AppleARMPlatform` →
  `lck_mtx_sleep` → stuck.

So an AMFI thread call into `AppleVPKeyStore` holds the key-store work-loop
gate while sleeping on an `AppleARMPlatform` mutex; `powerd` cannot open the
key store, so it never services `com.apple.PowerManagement.control`;
`loginwindow` blocks reporting activity, so `SLSSetLoginwindowConnection`
never returns and no session/UI is created.  (The earlier BTM wait was a
separate, transient query.)

#### Historical next steps (resolved)

1. Rebuild with `mkcombined -data-inject` to install `/var/db/.AppleSetupDone`
   (and a small startup script), then see whether a login window renders. If it
   does, the wall is Setup Assistant and the fix is to skip/finish it; if it
   stays black, the compositor/Metal path is the problem.
2. Capture the previous boot's unified log with the same injected daemon
   (`log show --last 1h --predicate 'process == "loginwindow" OR
   process == "Setup Assistant" OR subsystem == "com.apple.SkyLight"'`).
3. Click into the window (it captures pointer/key input) and see whether a click
   causes another present.

#### How to see inside the guest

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
macOS 14/15/26. macOS 27 under TCG on x86-64 was new ground; the pipeline below
the WindowServer is proven and the QEMU reference target now reaches the
desktop. Board-specific porting is covered in
[`baremetal.md`](baremetal.md).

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