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