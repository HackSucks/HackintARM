# CI scripts

These are the gates the branch ladder runs (see
[`../docs/branches.md`](../docs/branches.md)).  They are plain shell so they run
the same way locally and in GitHub Actions; the workflows in
`.github/workflows/` are thin wrappers.

| Script | Gate | Used by |
|---|---|---|
| `build.sh` | compile: Python/shell parse, Trestle, Gatehouse, the reims-vgpu fork | every change before `testing` |
| `test.sh` | works: service kernel + initramfs build and on-disk size gates | before `main` |
| `boot-check.sh` | boots a headless QEMU and checks the display path | optional self-hosted job |
| `promote.sh` | fast-forwards one branch to another | the promotion jobs |
| `release.sh` | publishes CI artifacts as a GitHub pre-release with generated notes | `Publish pre-release` job |
| `merge-window.sh` | marks a merge window open or closed | `.github/workflows/merge-window.yml` |
| `check-sizes.py` | the on-disk budgets in `machines/<target>/budget.json` | `make -C service check-sizes` |

## Running locally

```sh
ci/build.sh                  # after `sudo apt install clang lld llvm make ...`
ci/build.sh && ci/test.sh    # the two gates, in order
```

`build.sh` fetches the service's Linux and musl inputs on first use
(`service/fetch-deps.sh`) and cross-builds the reims fork.  `test.sh` then
builds the service's mini Linux and initramfs and checks the size gates.

The third gate is a guest boot, which needs the (non-distributable) Apple root
image.  On a machine that has one and a prepared `build/esp.img`:

```sh
ROOTIMG=/path/to/root.qcow2 ROOTFMT=qcow2 ci/boot-check.sh
```

## Release artifacts

The `Compile` and `Test` jobs upload everything the build produces as
workflow artifacts:

- Gatehouse: `BOOTAA64.EFI`
- Trestle: `libtrestle.a`, `libtrestle-coff.a`, `trestle.adt`,
  `gh-template.adt`
- Lantern service build: `libreims_vgpu_c.a`, `reims_vgpu.h`
- Service: bootable `qemu-virt` kernel, initramfs and `service.img`, plus the
  size-gated shipping initramfs and `service.img`

When a successful CI run reaches `main` (including the automatic
`testing` → `main` promotion), the `Publish pre-release` job downloads those
artifacts, writes `SHA256SUMS`, and calls `ci/release.sh`.  That creates a
GitHub pre-release tagged `pre-<first-12-chars-of-sha>` with GitHub-generated
notes from the commits since the previous release.  Re-running the same commit
keeps the existing release instead of creating a duplicate.