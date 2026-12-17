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