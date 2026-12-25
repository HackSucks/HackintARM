# Bare-metal AArch64

This is the design and porting guide for taking HackintARM off QEMU `virt` and
onto real AArch64 hardware. It records the decisions we settled on, the
hardware floor they imply, what a board has to supply, and the one intentionally
excluded technique.

Target: stock macOS 27.x VMApple XNU (27.0 and 27.3 tested; 27.3 is the
newest), booted at EL1 by Gatehouse/Trestle at EL2, with Lantern (reims-vgpu)
as the paravirtual GPU.

The core architecture and QEMU reference target are complete and
QEMU-validated: PAC/code-signing, GICv2/v3, stage 2, the virtual PCIe root
complex and virtio-blk. A board port adds board bring-up, physical device
backends and macOS-side kexts — not another hypervisor layer.

---

## Hardware floor (what a board must have)

| Requirement | Why | Notes |
|---|---|---|
| AArch64 with EL2 | XNU runs at EL1; Gatehouse/Trestle need EL2 | essentially all AArch64 SoCs |
| **16 KB stage-1 granule, or 4K shadow support** | XNU arm64 is 16K-only; no 4K build exists for macOS userspace | Direct on 16K cores (check `ID_AA64MMFR0_EL1.TGran16`, not the vendor's Linux default); 4K-only cores use Gatehouse's incremental 16K→4K shadow page tables automatically |
| **PAC, or a PAC plan** | modern system binaries are arm64e-only | PAC is *optional* in Armv8.3, *mandatory* only in Armv9 |
| **LSE atomics, or the LSE compatibility path** | XNU and arm64e userland use Armv8.1 atomic instructions unconditionally | Gatehouse detects `ID_AA64ISAR0_EL1.Atomic` and emulates them on Armv8.0 cores such as Cortex-A72 (Pi 4) |
| GICv2/v3 | the VMApple XNU binds **GIC** (AppleARMGICv2/v3); the AVP tree is `gic,vmappl1` + `ARM,gicv3` | the machine file states `[gic] version` and the tree carries the matching compatible/regions; no AIC shim is needed for the VMApple kernel (that is only true of native Apple Silicon macOS) |
| UEFI / unlockable boot | Trestle/Gatehouse loader + ADT | locked secure-boot SoCs are out |
| Storage controller + xHCI + display/GPU | usable desktop | storage and xHCI can be Trestle-backed or native; GPU needs an open Vulkan driver |

### Test hardware

| Board | 16K | PAC | Verdict |
|---|---|---|---|
| Raspberry Pi 5 (Cortex-A76) | yes | **no** | cheap bring-up; PAC patching; V3DV Vulkan |
| Raspberry Pi 4 (Cortex-A72) | **no** | **no** | cheap bring-up; 4K shadow tables, LSE emulation; V3DV Vulkan |
| RK3588 SBC (4×A76 + 4×A55) | yes (A76) | **no** | general box; PAC patching; PanVK; dedicate an A55 to the GPU service |
| Snapdragon X Elite (Oryon) | yes | **yes** | clean path, no PAC work; Turnip |
| Armv9 SBC/laptop (X2/A7xx) | yes | yes | ideal if purchasable |
| Kirin 710A tablet (A73/A53) | **no** | no | 4K-only shadow path (planned; no physical board yet) |

Agreed: a first real target is an **A76-class board (Pi 5 or RK3588)** because it
is cheap and available; the PAC patcher is what makes it viable. The Pi 4
(Cortex-A72) is also a bring-up target, exercising the 4K shadow-table and LSE
emulation compatibility paths.

---

## The virtual root complex: what a board supplies

macOS does not see the board's physical PCIe topology. Trestle owns a
DesignWare/GPEX-shaped virtual root complex:

- bus 0 device 0 function 0 is a host bridge with the IDs macOS expects
  (`1b36:0008`, subsystem `1af4:1100`);
- endpoints are Trestle `trestle_pci_dev` models, normally modern virtio
  functions;
- Trestle handles ECAM decoding, config space, BAR sizing/assignment, MSI-X
  tables/PBA and INTx folding;
- Gatehouse leaves the ECAM and every assigned BAR out of stage 2, routes the
  resulting data aborts into Trestle, and turns MSI/INTx callbacks into GIC
  operations.

That boundary is deliberate. A board with an NVMe controller, a USB host, a NIC
and an audio codec does not need to reproduce that topology for the guest. The
boot-critical devices become Trestle virtio functions backed by real hardware;
optional devices can be native kexts or service-backed.

### Boot-critical and optional devices

| Device | Recommended shape | Why |
|---|---|---|
| Root storage (NVMe/SATA/USB/SD) | Trestle virtio-blk + `trestle_block_ops` backend | macOS needs it before userland; the KC already has `AppleVirtIOBlockStorageDevice` |
| xHCI / USB HID | Native xHCI + HID stack | Standard controller; no virtio class needed on SBCs/MiniPCs |
| Laptop PS/2 keyboard | Native VoodooPS2-family kext | No PS/2 virtio transport; 8042/ACPI glue |
| Laptop I2C trackpad | Native VoodooI2C/VoodooInput-family kext | I2C HID, GPIO/pinctrl and multitouch need a real driver |
| Audio, WiFi, Ethernet | Native kext or service-backed | Not required to boot; either is cleaner than a boot-critical shim |
| GPU | Lantern / co-located service | XNU keeps the SoC; see [`lantern-service.md`](lantern-service.md) |

The backend contract and examples are in [`backends.md`](backends.md); the
macOS-side driver contract is in [`kexts.md`](kexts.md).

### QEMU bring-up passthrough

QEMU's machine file sets `[pcie] passthrough = true`. Config accesses for slots
the virtual root complex does not own are forwarded to QEMU's GPEX at the same
ECAM address, so the bring-up keeps QEMU's root disk, xHCI and NIC while the
virtual bridge owns the config window. A real board must leave this **false**:
its hardware is exposed through Trestle functions and backends, not forwarded
from a host bridge that happens to share an address.

### Alignment

Trestle and Gatehouse both build with `-mstrict-align`. The EL2 runtime runs
with its MMU and caches off, so accesses are Device-nGnRnE; an unaligned access
is an alignment fault. The optimiser will otherwise merge adjacent stores into
a wider unaligned store. Do not remove the flag from `trestle/Makefile` or
`gatehouse/Makefile`; a new backend must not introduce vector or unaligned
accesses either.

---

## Decision 1 — PAC: patch to identity, do not emulate

Trapping every `PAC*`/`AUT*` at EL2 is rejected: two traps per function call is
the slowdown we do not want.

Instead, rewrite PAC away, once per 4 KiB page, the first time the page is
executed:

- `PAC*` / `AUT*` / `XPAC*` → NOP (including the Z-alias forms such as
  `PACIZA`, where the discriminator register is `XZR`).
- Authenticated branches and returns to their plain forms:
  `RETAA→RET`, `BRAA→BR`, `BLRAA→BLR`, `LDRA*`→plain loads, etc.
  (NOP-ing these would be wrong.  `LDRA` forms that cannot be re-expressed as
  a single plain load fall back to an `hvc` side table at EL2 — kernel text
  only, because `hvc` is UNDEFINED at EL0.)
- `PACGA` → deterministic `EOR`.
- Nothing at all on a CPU with native `FEAT_PAuth`: the instructions run, so
  the page is not touched and code signing stays fully enforced.
  `GH_PAC_MODE=0` (default) is this auto rule; 1 forces all text, 2 user only,
  3 kernel only, 4 none.  The forced modes exist for isolation experiments —
  patching the kernel while userland stays native (or the reverse) is
  *incoherent*: signed pointers handed across the boundary no longer
  authenticate, and the boot fails in dyld ("namespace 2") or in `fsck`.
  Either everything in a boot is identity or nothing is.

### How a page is patched (no per-instruction cost)

RAM starts execute-never in stage 2 at 4 KiB granularity.  The first fetch of a
page faults to EL2, which rewrites the page once, marks it read-only and
executable, and returns to the faulting instruction.  From then on the page
runs native code; there is no per-instruction trap and no dedicated core.

Which privilege level may reach the page comes from `SPSR_EL2.M` (EL0t = user),
*not* from the address: XNU executes its early text at a low VA before it
installs the high kernel mapping, and an address-range test rewrites the kernel
by mistake.

Self-modifying text and JIT work the other way round: a store to an executable
page faults, the page is made writable and execute-never (with one hardware
step when the writer is in the page itself), and the next fetch re-patches the
new contents.  So JIT output is patched exactly like static text, and a page
that never executes is never scanned.

### Code signing (the part that has to be handled explicitly)

The patch is in memory, on the resident page, because that is where the
instructions are when they first run.  XNU hashes resident pages on every exec
(`load_machfile` → `cs_validate_range`) and on every page-in
(`cs_validate_page`), so a rewritten page stops matching its CodeDirectory and
the system refuses to start anything:

```
CODE SIGNING: cs_validate_page: mobj 0 off 0x120000: actual [..] != [..]
CODE SIGNING: dyld[2]: invalid initial page ... tainted:1
posix_spawn(): 85: Bad executable (or shared library)
```

The development-kernel exemptions for exactly this (`cs_integrity_skip`,
`amfi_get_out_of_my_way`, `cs_enforcement_disable`, …) are compiled out of a
release kernel, so Gatehouse answers the two decisions itself, only when it is
rewriting text:

- the exec-time "invalid initial page" branch, rewritten to keep
  `ret = LOAD_SUCCESS` and `CS_VALID` set;
- `cs_invalid_page()`, made to answer "not invalid", so a tainted page is
  mapped and the process is neither killed nor de-validated.

This is the intended trust model: the in-memory copy is trusted because we are
the ones who changed it.  Trust-cache/cdhash checks are untouched — only page
integrity is answered — so normal signed-app launch policy still applies.

Known risk surface (bounded, audit if something misbehaves): code that relies on
authentication *failure* for integrity, or `PACGA` used as a hash. WebKit/JSC
pointer signing becoming identity is fine.  A page can also contain data that
decodes as a PAC instruction (jump tables or constants sharing a text page);
first-execution patching keeps that risk to pages that really execute, but a
false positive inside an executed page is still possible.  `unsupported=` in
the `pac:` log counts instructions that could not be rewritten (rare EL0
`LDRA` forms); a nonzero count in executed code is a bug to chase.

### EL0 (userland): the kernel's own undefined-instruction path

`hvc` is UNDEFINED at EL0, so userland cannot be trapped to EL2 directly.
Instead the kernel's handler for undefined instructions is used as the entry
point: `sleh_synchronous` has exactly one `bl handle_uncategorized`, and
`patch.c` replaces it with `hvc #GH_UNDEF_HVC`.  On the HVC:

1. `regs[0]` is the `arm_saved_state_t *` the kernel was about to pass;
   `elr` is the instruction after the HVC (where the call would return).
2. The saved state is checked for the internal flavor `ARM_SAVED_STATE64`
   (21, *not* the user thread-state flavor 6) and EL0t mode, and the
   faulting instruction is read through the process's own stage-1 mapping.
3. `EOR3`/`BCAX`/`RAX1`/`XAR` are evaluated from the EL2 frame's `q0..q31`;
   an emulated `LDRA` form is executed against the saved `x[]`/`sp`; and
   `PACGA` with `Rm=SP` becomes the identity-model `EOR` (the three PAC
   forms the in-place rewriter deliberately leaves alone).
4. The saved PC (and any destination register) is written back, and the
   saved state is re-signed by entering EL1 at `ml_sign_thread_state(...)`
   with LR set to the continuation.  This is required: XNU's JOP hash covers
   PC, CPSR, LR, x16 and x17, so advancing the PC without it panics with
   "JOP Hash Mismatch Detected".  `ml_sign_thread_state` is a tiny asm
   function with no symbol; `patch.c` finds it through the panic string in
   the adjacent `ml_check_signed_state` and the `str x1, [x0, #SS64_JOPHASH]`
   store.  Its `pacga` sequence is rewritten to `EOR` by the same page
   rewriter, so it stays consistent with `ml_check_signed_state`.
5. Anything else falls back by entering `handle_uncategorized` with LR set
   to the return address, which preserves XNU's SIGILL path byte for byte.

The hook is installed only when something can actually fault
(`gh_pac_needs_undef_hook()`), so a CPU with PAuth and SHA3 keeps the kernel
completely untouched.

### Armv8.5 speculation barriers (SB, SSBB, PSSBB)

macOS userland (and some kernel paths) execute `sb`, which is UNDEFINED
before Armv8.5.  All three are speculation-control only and architecturally
no-ops, so `pac_compat_rewrite()` turns them into NOPs when
`ID_AA64ISAR1.SB[39:36]` is zero.  This was the other instruction that killed
userland on a Cortex-A76-class model, alongside SHA3.

### Compatibility scope

- **SM3/SM4** are absent from Cortex-A76-class cores too, but macOS does not
  use them in practice; no emulation is planned.  An `LDRA` form that reaches
  the hook is emulated; anything undecodable falls back to XNU's SIGILL.
- **DIT/SSBS/TCO** and **range `TLBI`** are rewritten to NOP / mov-zero /
  `hvc` when the CPU lacks them, with runtime ID-register checks.
- **PAN (Armv8.1), UAO (Armv8.2)** are rewritten to NOP when
  `ID_AA64MMFR1_EL1.PAN` / `ID_AA64MMFR2_EL1.UAO` are zero.  Without PAN,
  privileged user accesses are always allowed, so writes have no architectural
  effect.  `mrs uao` reports zero, while `mrs pan` reports one because XNU's
  context-switch path asserts that PAN is enabled on entry; the CPU has no
  PAN permission checks to conflict with that answer either way.
- **LRCPC `LDAPR` (Armv8.3)** is rewritten to the stronger `LDAR` form when
  `ID_AA64ISAR1_EL1.LRCPC` is zero; Armv8.0 already has `LDAR`.
- **Armv8.1 LSE atomics** (`LDADD`/`LDCLR`/`LDEOR`/`LDSET`/`LDSMAX`/`LDSMIN`/
  `LDUMAX`/`LDUMIN`, `SWP`, `CAS`, `CASP`, and the `ST*` aliases) are
  UNDEFINED on Armv8.0 cores such as Cortex-A72.  Gatehouse checks
  `ID_AA64ISAR0_EL1.Atomic`; when it is zero, kernel text is rewritten to an
  `hvc` side-table entry and user text is left in place for the EL0
  undefined-instruction hook.  Both paths decode the instruction and run an
  `LDXR`/`STXR` (or `LDXP`/`STXP` for `CASP`) loop.  EL2 normally runs with
  its MMU and caches off (Device memory, where exclusives are not guaranteed),
  so around the loop it briefly enables a small identity-mapped EL2 stage-1
  view of guest RAM as Normal write-back inner-shareable and turns on EL2's
  data cache; the EL2 image itself stays Device.  The touched line is cleaned
  and invalidated before the uncached view is restored, so the operation is
  atomic and coherent with guest cacheable mappings.  Because the EL2 write
  bypasses the stage-2 read-only protection on guest page-table pages, the
  kernel path reports the written bytes to the shadow layer, which mirrors
  any changed 16 KiB PTE into the active 4 KiB shadow roots (XNU's pmap uses
  LSE atomics for some PTE updates).  The module is `gatehouse/src/lse.c` with
  a host-tested decode/ALU core in `lse_core.c`.
- **Armv8.2 dot product** (`SDOT`/`UDOT`/`USDOT` three-same and the
  `SDOT`/`UDOT`/`USDOT`/`SUDOT` indexed-element forms) is absent on
  Cortex-A72.  macOS executes it unconditionally (for example in
  `com.apple.iokit.EndpointSecurity`).  When `ID_AA64ISAR0_EL1.DP` is zero,
  kernel text is replaced with an `hvc` whose handler emulates the byte
  multiply-accumulate using the saved SIMD `Q` registers; user sites are
  emulated from the EL0 undefined-instruction hook.

Fallback (debugging only, not production): trap and return the pointer unchanged
("always authenticates").

## Decision 2 — 16 KB granule: native on 16K hardware, shadowed on 4K-only cores

No way to make a 4K-only core present a 16K stage-1 to XNU without either
rebuilding the world (impossible: signed 16K-aligned userspace) or shadowing.
Gatehouse therefore implements **incremental shadow page tables** in EL2 and
selects them automatically from `ID_AA64MMFR0_EL1.TGran16`:

- On 16K-capable cores (`TGran16 != 0`), shadow mode is skipped completely
  (unless `shadow=force` explicitly requests it for testing):
  `HCR_EL2.TVM`/`TRVM`/`TTLB`/`TID3` stay clear, hardware uses XNU's 16K
  `TTBR`/`TCR` directly, and there is no per-access or per-PTE cost.
- On 4K-only cores (`TGran16 == 0`), XNU still sees and writes its own 16K
  `TTBR0`/`TTBR1`/`TCR`/`SCTLR`. Gatehouse traps those register writes
  (`HCR_EL2.TVM`/`TRVM`) and TLB maintenance (`HCR_EL2.TTLB`), gives hardware a
  4K-translated TCR, 4K shadow roots and the guest SCTLR, and marks XNU's 16K
  page-table pages read-only in stage 2.
- A PTE write faults to EL2, updates guest memory, and mirrors only the
  affected 4K shadow descriptors incrementally. Common stores and the atomic
  LSE `CAS` commit are emulated directly; rarer unemulatable writes fall back
  to one hardware single-step over that single 16K page (without touching
  `PSTATE.D`, so guest exceptions cannot capture a modified DAIF state).
  When the LSE lowering has already replaced a kernel `CAS`/`SWP` with an
  `hvc`, the EL2 emulator forwards the changed words to this layer so the
  shadow is updated even though the store bypassed stage-2 permissions.
- Trapped guest 16K VA/range TLBIs widen to four 4K hardware TLBIs per 16K
  page; whole-ASID and all flushes use the corresponding 4K forms.
- The traps are armed only for XNU. The service guest never runs with shadow
  traps, and 16K-capable hardware never enters shadow mode at all.

Cost is per page-table update and per trapped TLB op, not per memory access.
`shadow=auto` (the default) follows `TGran16`; `shadow=force` exists only to
exercise the shadow path on QEMU's 16K-capable CPU; `shadow=off` disables it
even on a 4K-only core. The shadow path is validated under QEMU with
`shadow=force`; a physical 4K-only board has not been brought up yet, and 16K
boards are unaffected.

## Decision 3 — GPU: a tiny Linux service, not LDCL

Porting Linux DRM/Freedreno/Panfrost into XNU (a LinuxKPI/LDCL) is the "pure"
path and is *not* the plan: the kernel driver (GEM, dma-buf, fences, VM_BIND,
scheduler, clk/regulator/IOMMU) is the mountain, not the Vulkan ICD.

Instead, run the GPU stack in a firmware-class Linux service co-located on the
SoC:

- **CPU:** no permanently pinned core. The service domain sleeps in `WFI`;
  Trestle schedules its vCPU only when the guest rings the doorbell (an MMIO
  write to the shared page, turned into an `eventfd`/`ioeventfd` wakeup), and
  runs that vCPU at high priority while frames are in flight. On a homogeneous
  4-core target XNU keeps all four cores; at idle the service is invisible, and
  while rendering it borrows capacity rather than reserving it. No core is
  pinned on any target, including heterogeneous SoCs. The service is a second
  EL1 guest with a single vCPU; Trestle owns placement, so the guest never sees
  or reserves a physical CPU. XNU gets the core whenever the Linux vCPU is not
  runnable. See [`lantern-service.md`](lantern-service.md) for the WFI trap,
  scheduler and stolen-time contract.
- **RAM:** two pools. The service's CPU-side resident set is budgeted at
  ≤32 MiB (hard 48). GPU buffers, framebuffers and shader caches live in a
  per-target carve-out (typically 256–512 MiB at 1280×720), sized by the target
  rather than by the service binary.
- **Contents:** minimal kernel + per-SoC DT + *only* the GPU driver
  (panthor/PanVK, msm/Turnip, or v3d/V3DV) + Mesa + the reims-vgpu backend +
  KMS scanout to the physical panel (replacing the Wayland/SDL window).
- **Transport:** the existing Lantern shared-memory mailbox + IRQ.
- **Per-SoC tailoring = device tree + module selection**, not per-device kernel
  source.

This gives "no host OS" in spirit and reuses mature drivers. LDCL remains a
long-term option only. The service's own decisions, per-target fragments and
budgets are in [`lantern-service.md`](lantern-service.md).

---

## Service footprint: budgets and CI gates

"Near invisible" is defined as numbers and checked on every target build. The
measurement window is 60 s of steady state at 1280x720, once with no frames and
once with a 60 fps synthetic submit stream. p99 comes from at least 10,000
submits; nothing in the fast path may arm a periodic timer.

| Metric | Target | Hard gate | Measured by |
|---|---:|---:|---|
| Idle wakeups | ≤ 1/s | > 3/s | service counter page |
| Idle host CPU | ≤ 0.1% of one core | > 0.3% | host, 60 s average |
| Resident memory | ≤ 32 MiB | > 48 MiB | `smaps_rollup` |
| Frame-submit p99 | ≤ 4 ms | > 8 ms | submit timestamps |
| Frame-submit p99.9 | ≤ 8 ms | > 16.7 ms | submit timestamps |
| Doorbell wakeups/frame | ≤ 2 | > 4 | counter page |
| Kernel image | ≤ 3 MiB | > 4 MiB | `size`/file size |
| Root filesystem | ≤ 8 MiB | > 12 MiB | initramfs size |
| Vulkan ICD | ≤ 2 MiB | > 3 MiB | stripped `.so` |
| Total on-disk | ≤ 12 MiB | > 16 MiB | sum of the above |

The four-core rule is part of the gate: the service runs as **one** vCPU that is
not permanently pinned. It sleeps in `WFI`; a doorbell write from the XNU side
(shared page → Trestle `eventfd`) makes the vCPU runnable, and Trestle runs it
at high priority only while it is runnable. Idle cost must be indistinguishable
from an unused core in the host CPU accounting.

### Per-target fragments

The kernel is built from `tinyconfig` plus a target fragment, never from a
growing defconfig:

```sh
make tinyconfig
scripts/kconfig/merge_config.sh -m .config machines/$TARGET/kernel.fragment
make olddefconfig
```

`machines/$TARGET/kernel.fragment` contains only what that board needs: one DRM
driver, one display path, one GPU driver, one transport, and no modules,
networking, block layer, sound, or debugfs. `machines/$TARGET/budget.json` holds
the table above and `machines/$TARGET/mesa.json` names the single Vulkan driver
(e.g. `panvk`, `turnip`, `v3dv`) and disables `llvmpipe` and every other ICD.
The service is one statically linked musl binary used as `/init`; there is no
init system, no shell, and no dynamic loader.

CI builds the fragment, checks the size budgets, boots the result, and runs the
idle and 60 fps measurements. Any hard-gate miss fails the target, even if the
image boots.

big.LITTLE (2×6 or 2×4) and PAuth are board-specific extensions: the doorbell
model already lets Trestle place the service vCPU on a big core, and p99 should
be measured under migration before adding any capacity-aware policy.

## Board porting sequence

The QEMU reference target is complete. A physical-board port follows this
sequence:

1. ~~Finish QEMU bring-up: GICv2/v3, PAC, EL0 handling, input and the display
   path.~~ Done.
2. ~~Virtual PCIe root complex, virtio-pci transport and virtio-blk backend
   contract.~~ Done; macOS drives a virtual endpoint and completes requests.
3. First real board: Gatehouse/Trestle + ADT + 16K (or 4K shadow) to a serial console.
   Validate the PAC story on A76 (patch) or Armv9 (native) and the board's GIC.
4. Root storage: a physical NVMe/SATA/USB/SD backend behind
   `trestle_block_ops`, registered as virtual virtio-blk, and a cold boot from
   it. Add xHCI/USB HID; port PS/2 or I2C input for laptops.
5. GPU: tiny Linux guest + doorbell scheduling + KMS presentation on the
   board's panel; land the per-target size and runtime budget gates.
6. Audio, WiFi and Ethernet as native kexts or service-backed devices.
7. ~~Shadow page tables for 4K-only cores (validated under QEMU with
   `shadow=force`).~~ Done; physical 4K-only board validation remains for
   bring-up.

## References

- `darwin-lisa`: iOS/arm64e brought up under `qemu-system-aarch64 -cpu
  cortex-a76` (Armv8.2, no PAC) with CS enforcement off — the closest precedent
  for the PAC-patching path.
- Mesa: Panthor/PanVK (Mali), msm/Turnip (Adreno), V3DV (VideoCore).