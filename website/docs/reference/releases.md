# Releases & Versions

## macOS releases

| Release | Build | Darwin / XNU | Status |
|---|---|---|---|
| **macOS 27.3** | `26C62` | Darwin 27.3.0, `xnu-13432.61.2~6` | <span class="status-ok">Supported</span> — newest tested |
| **macOS 27.0** | `26A428` | Darwin 27.0.0, `xnu-13432.1.9~1` | <span class="status-ok">Supported</span> — known-good reference |

Both come from the **`VirtualMac2,1`** (`vma2macosap`, "Apple Virtual Machine
1") restore image.

### Why new builds usually just work

HackintARM avoids hardcoded kernel addresses:

- **BNR** resolves the newest VirtualMac2,1 firmware on ipsw.me by default;
  pin one with `-s prepare.build=26C62`.
- **Member names** come from `BuildManifest.plist`; archive names aren't
  hardcoded.
- **Gatehouse fixups** resolve targets from per-slice `LC_SYMTAB` symbols and
  validate instruction shapes (or use code/string patterns where no symbol
  exists). Each fixup logs a count; zero means a locator needs updating.
- **The QEMU AMX/impl-state `mrs` patch** (`tools/patch_kernel.py`) finds the
  six-instruction sequence by encoding, not address.
- **Kexts** rebuild against the fetched `kernel.kc` during **Build**, so they
  sample symbols from the collection you're actually booting.

If a new build doesn't boot, check Gatehouse patch counts and the serial log
first. `docs/ipsw.md` has the release notes and diagnostics.

## CI pre-releases

CI publishes build artifacts as a **GitHub pre-release** when a successful run
reaches `main`.

```text
feature branch ──PR──▶ experimental ──compile──▶ testing ──works──▶ main ──CI──▶ pre-release
```

| Branch | Gate |
|---|---|
| `experimental` | Compile (`ci/build.sh`) |
| `testing` | Compile + works gate (`ci/build.sh` + `ci/test.sh`) |
| `main` | Same + optional boot gate; publishes a pre-release |

The `testing → main` promotion happens automatically when the testing run
passes. The release job runs on the `main` push or on the `testing` run that
promoted it, so a `GITHUB_TOKEN`-suppressed push doesn't skip publishing.

### Tags and notes

- Tag format: **`pre-<first-12-hex-of-commit>`**.
- Releases use `gh release create --prerelease --generate-notes`.
- Notes are GitHub's generated changelog since the previous release.
- Re-running the same commit is idempotent: an existing pre-release is kept.
- Each release includes **`SHA256SUMS`** for every artifact.

### What gets attached

From the Compile job (`gatehouse-trestle-reims`):

- `BOOTAA64.EFI` — Gatehouse UEFI loader
- `libtrestle.a`, `libtrestle-coff.a` — Trestle static libraries
- `trestle.adt`, `gh-template.adt` — generated ADTs
- `libreims_vgpu_c.a`, `reims_vgpu.h` — Lantern's reims-vgpu C library

From the Test job (`hackintarm-service`):

- `service-qemu-virt.img`, `service-qemu-virt-initramfs.cpio.gz`
- `service-qemu-virt-kernel.Image`
- `service-qemu-virt-ship.img`, `service-qemu-virt-ship-initramfs.cpio.gz`
  (shipping size-gated shape, no software ICD)

!!! warning "No macOS in pre-releases"

    Apple binaries, decrypted IPSW images, kernel collections and trust caches
    are **never** published. Use your own IPSW with `buildnrun` to make the
    bootable disk and ESP.

Find releases at
[github.com/HackSucks/HackintARM/releases](https://github.com/HackSucks/HackintARM/releases).

## Versioning

HackintARM is experimental and doesn't promise compatibility across arbitrary
revisions. The pre-release tag pins the exact commit that produced the
artifacts; use the matching checkout to reproduce a build.

## Local gates

| Command | What it checks |
|---|---|
| `ci/build.sh` | Python/shell syntax, tool/scaler/parser tests, Trestle + Gatehouse builds, machine/ADT agreement, reims-vgpu cross-build |
| `ci/test.sh` | Trestle unit tests, service works gate, shipping size gates |
| `make -C trestle test` | Trestle host unit tests |
| `make -C service test-scale` | Service display geometry/scaling tests |
| `ci/boot-check.sh` | Optional self-hosted QEMU display-path boot gate |
