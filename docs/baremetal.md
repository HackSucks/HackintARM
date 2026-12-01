# Bare-metal AArch64 plan

This is the agreed design for taking HackintARM off QEMU `virt` and onto real
AArch64 hardware. It records the decisions we settled on, the hardware floor
they imply, and the one deliberately deferred technique.

Target: stock macOS 27 "Golden Gate" VMApple XNU, booted at EL1 by
Gatehouse/Trestle at EL2, with Lantern (reims-vgpu) as the paravirtual GPU.

---

## Hardware floor (what a board must have)

| Requirement | Why | Notes |
|---|---|---|
| AArch64 with EL2 | XNU runs at EL1; Gatehouse/Trestle need EL2 | essentially all AArch64 SoCs |
| **16 KB stage-1 granule** | XNU arm64 is 16K-only; no 4K build exists for macOS userspace | **hard filter** — check `ID_AA64MMFR0_EL1.TGran16`, not the vendor's Linux default |
| **PAC, or a PAC plan** | modern system binaries are arm64e-only | PAC is *optional* in Armv8.3, *mandatory* only in Armv9 |
| GICv2/v3 | XNU expects Apple's **AIC**, not GIC | needs an AIC-over-GIC shim at EL2 (or an XNU port) |
| UEFI / unlockable boot | Trestle/Gatehouse loader + ADT | locked secure-boot SoCs are out |
| NVMe + xHCI + NIC + GPU | usable desktop | GPU needs an open Vulkan driver |

### Test hardware

| Board | 16K | PAC | Verdict |
|---|---|---|---|
| Raspberry Pi 5 (Cortex-A76) | yes | **no** | cheap bring-up; PAC patching; V3DV Vulkan |
| RK3588 SBC (4×A76 + 4×A55) | yes (A76) | **no** | general box; PAC patching; PanVK; dedicate an A55 to the GPU service |
| Snapdragon X Elite (Oryon) | yes | **yes** | clean path, no PAC work; Turnip |
| Armv9 SBC/laptop (X2/A7xx) | yes | yes | ideal if purchasable |
| Kirin 710A tablet (A73/A53) | **no** | no | **excluded from XNU**; service node at best |

Agreed: a first real target is an **A76-class board (Pi 5 or RK3588)** because it
is cheap and available; the PAC patcher is what makes it viable.

---

## Decision 1 — PAC: patch to identity, do not emulate

Trapping every `PAC*`/`AUT*` at EL2 is rejected: two traps per function call is
the slowdown we do not want.

Instead, rewrite PAC away, once, at load:

- `PAC*` / `AUT*` → NOP.
- Authenticated branches and returns to their plain forms:
  `RETAA→RET`, `BRAA→BR`, `BLRAA→BLR`, `LDRA*`→plain loads, etc.
  (NOP-ing these would be wrong.)
- Mark patched pages as not code-signed (AMFI/CS enforcement off for system
  text). This is the same in-memory trust model Gatehouse already uses for the
  kernel.
- Scope: kernel + dyld shared cache (+ any arm64e app we run). Plain arm64 apps
  are untouched, and the arm64 slices are no longer an escape hatch: modern
  iOS/macOS system binaries are arm64e-only.

Known risk surface (bounded, audit if something misbehaves): code that relies on
authentication *failure* for integrity, or `PACGA` used as a hash. WebKit/JSC
pointer signing becoming identity is fine.

Fallback (debugging only, not production): trap and return the pointer unchanged
("always authenticates").

## Decision 2 — 16 KB granule: require it; shadow page tables are last

No way to make a 4K-only core present a 16K stage-1 to XNU without either
rebuilding the world (impossible: signed 16K-aligned userspace) or shadowing.

The only non-interpreter technique is **shadow page tables** (nested-paging
style), which is feasible but a large hypervisor feature:

- trap `TTBR`/`TCR`/`SCTLR` writes (`HCR_EL2.TVM`) so XNU's 16K config never
  reaches hardware;
- mark XNU's page-table pages read-only in stage-2 so every PTE store faults to
  EL2, which updates a 4K mirror and clears the fault;
- trap `TLBI*` and flush the mirror.

Cost is per page-table update and per TLB op, not per memory access. It only
buys 4K-only cores (A73/A53 class).

**Verdict: deferred to the very end of the project.** Prerequisite: working on
QEMU *and* at least two pieces of real hardware. Until then, require 16K
hardware and treat the tablet as out of scope for XNU.

## Decision 3 — GPU: a tiny Linux service, not LDCL

Porting Linux DRM/Freedreno/Panfrost into XNU (a LinuxKPI/LDCL) is the "pure"
path and is *not* the plan: the kernel driver (GEM, dma-buf, fences, VM_BIND,
scheduler, clk/regulator/IOMMU) is the mountain, not the Vulkan ICD.

Instead, run the GPU stack in a firmware-class Linux service co-located on the
SoC:

- **CPU:** dedicate one **little core** (e.g. an A55 on RK3588) so XNU keeps all
  big cores. On homogeneous 4-core boards, either accept 3/4 (fine for a macOS
  desktop), or time-share the service on XNU's idle `WFI` traps (which Trestle
  already handles) with precompiled/cached shaders.
- **RAM:** ~512 MB–1 GB carve-out.
- **Contents:** minimal kernel + per-SoC DT + *only* the GPU driver
  (panthor/PanVK, msm/Turnip, or v3d/V3DV) + Mesa + the reims-vgpu backend +
  KMS scanout to the physical panel (replacing the Wayland/SDL window).
- **Transport:** the existing Lantern shared-memory mailbox + IRQ.
- **Per-SoC tailoring = device tree + module selection**, not per-device kernel
  source.

This gives "no host OS" in spirit and reuses mature drivers. LDCL remains a
long-term option only.

---

## Milestones

1. Finish QEMU bring-up: input (QMP JSON fix) and the deterministic
   no-link/no-OOBE stall.
2. Boot XNU to a serial console on real metal: Gatehouse/Trestle + ADT +
   AIC-over-GIC + 16K. (Validate PAC story: native on Armv9, patch on A76.)
3. Storage / USB / input.
4. GPU: tiny Linux service + KMS presentation.
5. (Last) Shadow page tables for 4K-only cores.

## References

- `darwin-lisa`: iOS/arm64e brought up under `qemu-system-aarch64 -cpu
  cortex-a76` (Armv8.2, no PAC) with CS enforcement off — the closest precedent
  for the PAC-patching path.
- Mesa: Panthor/PanVK (Mali), msm/Turnip (Adreno), V3DV (VideoCore).