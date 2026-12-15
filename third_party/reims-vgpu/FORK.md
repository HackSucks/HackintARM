# This is Lantern's reims-vgpu fork

`third_party/reims-vgpu` is vendored as a **fork**, not a pristine upstream
copy, so the co-located lantern-service can diverge from upstream where a
target requires it. It still builds for the host (`lantern-host`) and for the
service.

Divergences from upstream:

- **`sdl-no-link` feature** (`crates/reims-vgpu-c`, `crates/reims-vgpu`): the
  Linux window crate builds SDL3 unconditionally; the service has no window and
  scans out through KMS, so the feature leaves SDL3 unbuilt and unlinked.
- **Base ARMv8.0 atomics**
  (`crates/reims-vgpu-core/src/guest/ptr/raw/aarch64.rs`): the raw
  guest-pointer helpers used LSE/LSE2/LRCPC (`ldsetal`, `ldapr`, `ldar`,
  `stlr`). LSE2 is not a floor on the real targets (Cortex-A76/A55 lack it), so
  they are barriered `ldr`/`str` and the aligned atomics use base LL/SC. The
  cross-granule single-copy atomicity LSE2 gave is dropped; that only affects
  misaligned guest atomics, which the architecture does not guarantee without
  LSE2.

Build the service copy with `lantern/build-reims-aarch64.sh`.

## metal2vulkan: the AIR translator's attempt deadline

`metal2vulkan` is a git dependency, not vendored, so Lantern's one divergence
there is a `service/patches/` patch the build script applies to the checkout
`cargo fetch` makes (`lantern/build-reims-aarch64.sh`), as the service Makefile
patches its fetched kernel tree:

- **`0002-metal2vulkan-air-attempt-deadline.patch`**:
  `Budget::standard()` gives every Metal(AIR) to SPIR-V translation a fixed 20 s
  wall-clock deadline.  On the co-located service the translator runs under
  emulation with a share of a core, where a WindowServer shader takes longer
  than that; the deadline passes, `Budget(Time)` comes back, and reims-vgpu
  treats the failed `newRenderPipelineStateWithDescriptor…` on its FIFO thread
  as fatal: the process aborts, `/init` dies, the service's Linux panics and the
  display goes quiet.  The patch makes the deadline follow
  `METAL2VULKAN_STANDARD_DEADLINE_SECS` (unset: the 20 s default), which
  `service/init.c` sets to 120 s.