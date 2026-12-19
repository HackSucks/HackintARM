# Releases & Versions

## Supported macOS releases

| Release | Build | Darwin / XNU | Status |
|---|---|---|---|
| **macOS 27.3** | `26C62` | Darwin 27.3.0, `xnu-13432.61.2~6` | <span class="status-ok">Supported</span> — newest tested |
| **macOS 27.0** | `26A428` | Darwin 27.0.0, `xnu-13432.1.9~1` | <span class="status-ok">Supported</span> — known-good reference |

Both use the **`VirtualMac2,1`** device class (`vma2macosap`, "Apple Virtual
Machine 1") restore image from Apple.

### Version-independent boot

HackintARM is designed to move to a new VMApple release without hardcoded
kernel addresses:

- **BNR** resolves the newest VirtualMac2,1 firmware on ipsw.me by default;
  pin a build with `-s prepare.build=26C62`.
- **Member names** come from the release's `BuildManifest.plist`; `043-...` /
  `141-...` archive names are not hardcoded.
- **Gatehouse fixups** resolve targets from the kernel collection's per-slice
  `LC_SYMTAB` symbols and validate the instruction shape (or use code/string
  patterns where no symbol exists). Each fixup logs a count; a zero count means
  a locator needs updating, not a hardcoded address bump.
- **The QEMU AMX/impl-state `mrs` patch** (`tools/patch_kernel.py`) finds the
  six-instruction sequence by encoding, not by virtual address.
- **Kexts** are rebuilt against the fetched `kernel.kc` during the **Build**
  stage, so they sample symbols from the collection you are booting.

If a new macOS build does not boot, check the Gatehouse patch counts and the
serial log first. See the repository's `docs/ipsw.md` for the full release
notes and diagnostics.

## Release artifacts (CI pre-releases)

CI publishes all build artifacts automatically as a **GitHub pre-release** when
a successful CI run reaches `main`.

### Branch ladder

```text
feature branch ──PR──▶ experimental ──compile──▶ testing ──works──▶ main ──CI──▶ pre-release
```

| Branch | Gate |
|---|---|
| `experimental` | Compile (`ci/build.sh`) |
| `testing` | Compile + works gate (`ci/build.sh` + `ci/test.sh`) |
| `main` | Same, plus optional boot gate; publishes a pre-release |

The `testing → main` promotion happens automatically when the testing run
passes. The release job runs on the `main` push or on the `testing` run that
promoted `main`, so a `GITHUB_TOKEN`-suppressed push does not skip publishing.

### Tag and notes

- Tag format: **`pre-<first-12-hex-of-commit>`**.
- Every release is created with `gh release create --prerelease --generate-notes`.
- Release notes are GitHub's generated changelog from commits since the
  previous release.
- Re-running the same commit is idempotent: if the pre-release already exists,
  it is kept rather than duplicated.
- Each release includes a **`SHA256SUMS`** file for every attached artifact.

### Attached artifacts

From the Compile job (`gatehouse-trestle-reims`):

- `BOOTAA64.EFI` — Gatehouse UEFI loader
- `libtrestle.a`, `libtrestle-coff.a` — Trestle static libraries
- `trestle.adt`, `gh-template.adt` — generated ADTs
- `libreims_vgpu_c.a`, `reims_vgpu.h` — Lantern's reims-vgpu C library

From the Test job (`hackintarm-service`):

- `service-qemu-virt.img`, `service-qemu-virt-initramfs.cpio.gz`
- `service-qemu-virt-kernel.Image`
- `service-qemu-virt-ship.img`,
  `service-qemu-virt-ship-initramfs.cpio.gz`
  (the shipping size-gated shape, without the software ICD)

!!! warning "Pre-releases do not contain macOS"

    Apple binaries, decrypted IPSW images, kernel collections and trust caches
    are **never** published. Use your own IPSW with `buildnrun` to create the
    bootable macOS disk and ESP.

Find releases at
[github.com/HackSucks/HackintARM/releases](https://github.com/HackSucks/HackintARM/releases).

## Project versioning

HackintARM is currently an experimental project and does not make compatibility
promises across arbitrary revisions. The pre-release tag pins the exact commit
that produced the artifacts; use the matching checkout when reproducing a
build.

## Development gates

| Command | What it checks |
|---|---|
| `ci/build.sh` | Python/shell syntax, Trestle + Gatehouse builds, machine descriptions and ADT agreement, service/reims cross-build |
| `ci/test.sh` | Trestle unit tests, service works gate, shipping size gates |
| `make -C trestle test` | Trestle host unit tests |
| `ci/boot-check.sh` | Optional self-hosted QEMU display-path boot gate |
