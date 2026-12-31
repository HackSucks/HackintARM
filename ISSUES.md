# Open issue: Pi 5 secondary CPU bring-up corrupts `x25`/`x26`, panics in `processor_boot()`

## Status

**Open.** The failure is specific to Raspberry Pi 5 hardware (BCM2712 / Cortex-A76
r4p1). The same macOS 27.3 kernel reaches userspace and later boot stages under
QEMU with `-cpu cortex-a76`. On Pi 5, bring-up of a secondary CPU dies in
`processor_boot()` with:

```
Mutex <lock> is unexpectedly not owned by thread <thread>
```

The panic is a **symptom**, not a genuine mutex ownership bug: the caller's
callee-saved `x25`/`x26` registers have been replaced with a pair of stale stack
values.

## Environment

- Target: Raspberry Pi 5 Model B Rev 1.1 (4 x Cortex-A76 r4p1, MIDR
  `0x414fd0b1`, 16 GB).
- Firmware: `eotics-com/rpi5-uefi` (`rpi5-20260730.1`), preserved in place on
  the boot USB (`RPI_EFI.fd`).
- OS: macOS 27.3 (`26C62`) inputs from
  `/mnt/windows2/hackintarm-27.3/` and
  `/mnt/windows2/combined_27.3.img`.
- Hypervisor shell: Gatehouse/Trestle (`gatehouse/`).
- Reference-only comparison: `https://github.com/Cosmo/pectin` (inspection only;
  its code is not vendored here).
- Last known commit before the trace instrumentation:
  `0235058 gatehouse: generic cache/TLBI/SMP fixes for Pi 5 bring-up`.

## Observable failure

From the Pi 5 panic capture:

- Panic format:
  `Mutex %p is unexpectedly not owned by thread %p @%s:%d`
- Panic backtrace: `0x9f79354`, `0x9f8c394`, `0xa8381f4`.
- Panic `sp = 0xfffffe96fc02bd40`.
- Panic `x19 = 0xfffffe29e6041670` (current thread).
- Panic `x24 = 0xfffffe000ac1a428` (second lock pointer).
- Panic `x25 = 0xfffffe000a0d5c44` (corrupted).
- Panic `x26 = 0xfffffe96fc02bd10` (corrupted).
- Thread `ctid = 0x00000000000d182b`, matching the inline unlock comparison and
  the real lock owner, so the lock was genuinely held by the current thread.

At the CPU_ON PSCI HVC on the same path, the release snapshot still had the
correct values:

- `rel sp = 0xfffffe96fc02bcf0`
- `rel x25 = 0xfffffe000ac4d000`
- `rel x26 = 0xfffffe000ac1a3c8`
- `rel bt = 0x9f8bf5c, 0x9f8c21c, 0xa8381f4`

`processor_boot()` expects:

- `x25 = 0xfffffe000ac4d000` (base for `[x25, #0x3a0]`,
  `lck_debug_state.lds_value`)
- `x26 = 0xfffffe000ac1a3c8` (mutex owner/data field for lock base
  `0xfffffe000ac1a3c0`)
- `x24 = 0xfffffe000ac1a428` (second lock's data field)

Instead, the panic sees:

- `x26 = 0xfffffe96fc02bd10`
- `x25 = 0xfffffe000a0d5c44`

Those exact two values are the stale callee-saved `(x29, x30)` pair left on the
boot CPU's kernel stack by `cpu_start()`'s call at `0xa0d5c40` to helper
`0xa0c0cdc`:

- callee `0xa0c0cdc` has frame SP `0xbcb0` and saves `x29`/`x30` at
  `[0xbcd0]`/`[0xbcd8]`
- `[0xbcd0] = 0xfffffe96fc02bd10` (the frame pointer value `0xbd10`)
- `[0xbcd8] = 0xfffffe000a0d5c44` (return address after the `bl`)
- the corrupted `x26`/`x25` match those slots in the reversed `(x29, x30)` order

The same pair is visible directly in registers at `0xa0d5c44` immediately after
the helper returns: `x29 = ...bd10`, `x30 = ...a0d5c44`.

## Why the panic happens

`processor_boot()` at `0x9f8c170` sets its own expected `x25`/`x26` values
(`0x9f8c1a4` and `0x9f8c1c4`) and then calls `processor_dostartup()` at
`0x9f8c218`. On return at `0x9f8c21c`, it continues to the inline unlock path at
`0x9f8c324`:

- `0x9f8c32c`: `ldr w8, [x25, #0x3a0]`
- `0x9f8c334`: `casl w2, wzr, [x26]` (inline owner release)

With `x25`/`x26` corrupted, the CAS compares against stack memory instead of the
lock owner field. It fails, falls into `lck_mtx_unlock` slow path at
`0x9f8c390`, and the slow path panics at `0x9f79354` because the real lock is
still owned by the current thread.

## Call path and timing facts

The boot CPU path is:

```
processor_boot()                  [frame SP 0xbd80, saves x26/x25 at 0xbdb0/0xbdb8]
  -> processor_dostartup()        [frame SP 0xbd20]
       -> cpu_start()             [frame SP 0xbce0]
            -> 0xa0c0cdc          [frame SP 0xbcb0; leaves (0xbd10,0xa0d5c44) at bcd0/bcd8]
            -> gPMGR->enableCPUCore via authenticated virtual dispatch
                 -> ApplePSCI::enableCPUCoreEjy()  [frame SP 0xbcf0]
                      -> PSCI CPU_ON hvc #0 at 0x8ad3980
                      -> returns to 0x8ad3274
       -> simple_lock / assert / simple_unlock / splx
       -> ml_cpu_end_state_transition()    [frame SP 0xbce0]
            -> _lck_rw_lock_exclusive()    [frame SP 0xbcb0; overwrites bcd0/bcd8]
            -> _lck_rw_done()
       -> CPU_ACTIVE callback loop
  -> return to processor_boot(), inline unlock at 0x9f8c324
```

Confirmed details:

- `cpu_start()` ends by restoring its frame and tail-calling
  `gPMGR->enableCPUCore` through `braa x4, x16` at `0xa0d5ca4`.
  `enableCPUCoreEjy()` therefore returns directly to `processor_dostartup()` at
  `0x9f8bf5c`, not to `cpu_start()`.
- `enableCPUCoreEjy()` uses frame SP `0xbcf0` (`x29 = 0xbd10`), saves only
  `x20/x19` and `x29/x30`, calls helper `0x8ad7cd0`, then the `hvc #0` stub at
  `0x8ad3980`, and restores only `x20/x19/x29/x30`. It does not access
  `x25/x26`.
- At the CPU_ON HVC, `x25`/`x26` are still correct. The release backtrace
  `0x9f8bf5c, 0x9f8c21c, 0xa8381f4` is `enableCPUCoreEjy`'s guest frame chain
  and proves the HVC executed with the right registers.
- `processor_dostartup()` masks interrupts around the lock/assert/unlock
  sequence and calls `splx()` at `0x9f8bfe4`, before the call to
  `ml_cpu_end_state_transition()` at `0x9f8bfec`. Depending on the saved DAIF
  state, an EL1 interrupt can become deliverable in that window.
- `processor_dostartup()` itself only touches callee-saved `x19..x24`; it does
  not touch `x25/x26`.
- The static post-`cpu_start` path through `enableCPUCoreEjy`'s epilogue,
  `processor_dostartup`'s lock/unlock/`splx`, and
  `ml_cpu_end_state_transition`'s prologue does not write `x25/x26`.
- `_lck_rw_lock_exclusive()` at `0x9f7a37c` (frame SP `0xbcb0`) writes its own
  `x29/x30` into `[0xbcd0]`/`[0xbcd8]` at `0x9f7a388`, destroying the stale
  `(0xbd10, 0xa0d5c44)` pair. Therefore, unless the stale pair was copied
  elsewhere earlier, the corruption happens after the CPU_ON HVC returns and
  before `0x9f7a388`.
- `_lck_rw_lock_exclusive()`'s slow path at `0x9f7a44c`, `_lck_rw_done()`,
  `simple_lock`, `simple_unlock`, `splx`, and `lck_mtx_unlock()` save/restore
  paired registers symmetrically and do not write `x25/x26`.
- The kernel is compiled with `HAS_APPLE_PAC`; Cortex-A76 and QEMU
  `cortex-a76` both lack `FEAT_PAuth`, so Gatehouse rewrites/emulates PAC
  instructions and JOP signing on both targets.
- `AUTH_THREAD_STATE_IN_X0` uses `x22..x25` as temporary registers while
  calling `ml_check_signed_state`; it saves and restores `x3..x6` around the
  call, and `ml_check_signed_state` promises to preserve all registers except
  `x1,x2,x16,x17`.
- EL2 trap/IRQ/FIQ frames in `gatehouse/src/el2.S` save/restore `x24,x25` and
  `x26,x27` symmetrically. `.Lgh_sync_call` only calls `gh_vcpu_switch()` if
  `gh_switch_next[core]` is non-NULL.

## QEMU comparison

Validated with:

```sh
MACHINE=qemu-virt-gicv2 QEMU_CPU=cortex-a76 SVC=1 OCC=1 HOST=0 \
DISPLAY_MODE=none ROOTIMG=/mnt/windows2/combined_27.3.img \
CPUS=4 MEM=4G TB_SIZE=1024 TAG=a76nowork timeout 240 ./boot_lantern.sh
```

QEMU reaches `guest_presents=700 host=667 linked=1` with no fatal DABT/IABT, and
the no-workaround run (`TAG=a76nowork`) passes after removal of the old
`procstart_regs` probe and `id == 0x45` `x25`/`x26` restore workaround.

The trace build under QEMU (`TRACE_PROBES=1`) logs all probes 80..97 with the
expected `x25=0xfffffe000ac4d000`, `x26=0xfffffe000ac1a3c8` and no
`TRHVC changed` report. QEMU does not reproduce the corruption.

## Current instrumentation

The existing instrumentation in the working tree adds temporary scan traces for
the exact interval:

- Probes 80..97 replace selected guest instructions with HVCs on board builds
  (`GH_MACHINE_BOARD`) and on QEMU when `TRACE_PROBES=1`.
- Each probe emits `TRHIT <id> x25=... x26=... x29=... x30=...` on first hit and
  records the first divergence from the expected `x25/x26` pair.
- The CPU_ON HVC handler snapshots `x25/x26` before and after the PSCI call and
  prints `TRHVC changed ...` if the C handler changes them.
- The panic hook prints `TR st/seen/last/div/prev/d25/d26/hvc/pre25/pre26/post25/post26`.

Probe addresses:

| Probe | Address | Meaning |
|---|---|---|
| 80 | `0x8ad3274` | `enableCPUCoreEjy` after CPU_ON HVC returns |
| 81 | `0x9f8bd50` | `processor_dostartup` entry |
| 82 | `0x9f8bf5c` | after `cpu_start` returns |
| 83 | `0x9f8bf7c` | before `simple_lock` |
| 84 | `0x9f8bfa0` | assert branch |
| 85 | `0x9f8bfd4` | before `simple_unlock` |
| 86 | `0x9f8bfe0` | before `splx` |
| 87 | `0x9f8bfec` | before `ml_cpu_end_state_transition` |
| 88 | `0x9f8bff8` | before CPU_ACTIVE callback loop |
| 89 | `0x9f8c00c` | before callback call |
| 90 | `0x9f8c014` | after callback call |
| 91 | `0x9f8c21c` | return to `processor_boot` |
| 92 | `0x9f8c324` | inline unlock |
| 93 | `0xa0d6d68` | before `_lck_rw_lock_exclusive` |
| 94 | `0xa0d6d70` | after `_lck_rw_lock_exclusive` |
| 95 | `0xa0d6da0` | before `_lck_rw_done` |
| 96 | `0xa0d6dac` | after `_lck_rw_done` |
| 97 | `0xa0d5c44` | after helper call in `cpu_start` |

A Pi 5 trace image was built at `build/BOOTAA64-pi5-trace2.efi`
(SHA-256 `0f55101fab6a2a52a1695d9d6e1cf4b10f0e466b92a50c2e0d2344a1e27a9b96`)
and installed in place at `/EFI/BOOT/BOOTAA64.EFI` and
`/gatehouse/BOOTAA64.EFI` on the 64 GB USB while preserving `RPI_EFI.fd`
(SHA-256 `272807a875d81e651f5cb596be1455c0c6108d9d287e9ccd833a27cef5c87df4`).

**The Pi 5 trace image has not been booted yet**: the 64 GB USB is currently not
attached to the host or the Pi (`lsblk` shows only the 931.5 GB Extreme 55AE and
`nvme0n1` on the host; the Pi shows only `mmcblk0`). No `TRHIT`/`TRHVC` hardware
log has been captured.

## Hypotheses still under investigation

The static path is clean, so the corruption must come from a target-dependent
path that differs between Pi 5 and QEMU:

1. **EL1 interrupt/exception path after `splx`.** If an IRQ becomes deliverable
   after `splx`, the guest enters its exception vectors / `fleh_irq` /
   `exception_return` path. This path is sensitive to PAC rewriting, JOP
   signing, saved-state layout, and stack-frame interaction. An IRQ in the
   `0x9f8bf5c..0x9f7a388` window would be the first thing to verify with the
   probes (especially 87..93).
2. **EL2 IRQ/trap frame or guest-switch path.** Verify whether
   `gh_el2_irq_c`/`gh_vcpu_switch` can run during secondary bring-up and whether
   any path fails to preserve the guest frame. In particular, confirm
   `gh_switch_next[core]` cannot be set at this point and that per-core EL2
   stacks/MPIDR indexing are correct on Pi.
3. **PAC rewriting/emulation in the affected pages or exception code.** Audit
   `gatehouse/src/pac.c` for rewritten/emulated instruction forms on the pages
   containing `0x8ad3000`, `0x9f8b000`, `0xa0d5000`, `0xa0e4000`, and the
   exception vectors, including `LDRA`, `PACGA`, `LSE`, and `TLBI` forms, to
   ensure no HVC handler writes `x25/x26` or mis-decodes a pair load/store.
4. **External/stack copy of the stale pair.** Rule out an earlier copy of the
   stale `(x29,x30)` pair being restored into `x25/x26` by a compiler-generated
   `ldp x26,x25` or exception state restore.
5. **Secondary-core side effects.** Confirm the newly released secondary CPU
   cannot corrupt the boot CPU's EL2 frame, stack, or shared state (including
   cache/TLBI interactions and the secondary EL2 park entry).

## Next steps

1. Attach the 64 GB USB, boot the Pi 5 trace image, and capture the
   `TRHIT`/`TRHVC`/`TR` serial or HDMI output.
2. Identify the first probe whose `x25`/`x26` differ from the expected pair.
   Probing 87/88/92/93 distinguishes the window before and after `splx` and
   `_lck_rw_lock_exclusive`.
3. If the trace shows divergence across an IRQ window, instrument or trace the
   guest exception entry/return path and Gatehouse's EL2 IRQ path; verify
   `fleh_dispatch64`, `SPILL_REGISTERS`, `AUTH_THREAD_STATE_IN_X0`, and
   `exception_return` save/restore offsets and any rewritten instructions on
   those pages.
4. Once the mechanism is proven, remove the temporary probes and implement a
   generic fix (no Pi-specific stale-register workaround), re-validate QEMU to
   `linked=1`, rebuild `MACHINE=pi5`, update the USB ESP in place preserving
   `RPI_EFI.fd`, and validate on Pi 5 before committing.
5. Keep the existing diagnostic markers/HDMI overlay until Pi 5 hardware boot
   succeeds.

## Relevant files

- `gatehouse/src/lib.c`: probe dispatch/emulation, panic report, HVC snapshots,
  PSCI CPU_ON, `gh_record_release`, EL2 trap handler.
- `gatehouse/src/el2.S`: EL2 trap/IRQ/FIQ frame save/restore, secondary park,
  guest entry.
- `gatehouse/src/pac.c`: page-rewriting and HVC-emulated PAC/undefined
  instruction handling.
- `gatehouse/src/patch.c`: probe installation and kernel patch logic.
- `gatehouse/src/sched.c`: `gh_vcpu_switch`, EL2 IRQ common path.
- `gatehouse/include/gh.h`, `gatehouse/Makefile`, `gatehouse/src/main.c`:
  trace build flags/reset wiring.
- `build/xnu/xnu-xnu-12377.121.6/osfmk/kern/processor.c`: source for
  `processor_boot()`/`processor_dostartup()`.
- `build/xnu/xnu-xnu-12377.121.6/osfmk/arm64/locore.s`: exception vectors,
  `fleh_dispatch64`, `fleh_irq`, `exception_return`.
- `build/xnu/xnu-xnu-12377.121.6/osfmk/arm64/exception_asm.h`: `SPILL_REGISTERS`
  layout and PAC signing path.
- `build/xnu/xnu-xnu-12377.121.6/osfmk/arm64/machine_routines_asm.h`:
  `AUTH_THREAD_STATE_IN_X0` and `ml_check_signed_state` contract.
- `build/xnu/xnu-xnu-12377.121.6/osfmk/mach/arm/thread_status.h`:
  `arm_saved_state`/`arm_saved_state64`/`arm_context` layout.
