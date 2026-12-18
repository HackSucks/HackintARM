# Branches, gates and merge windows

The tree moves along a ladder.  Every branch is the same linear history at a
different point, so a promotion is always a fast-forward and `main` is always
an ancestor of `testing`, which is always an ancestor of `experimental`.

```
feature branch ──PR──▶ experimental ──compile──▶ testing ──works──▶ main ──CI──▶ pre-release
```

| Branch | What lands there | Gate |
|---|---|---|
| `experimental` | pull requests, merged during a merge window | `ci/build.sh` |
| `testing` | promotions from `experimental` | `ci/build.sh` + `ci/test.sh` |
| `main` | promotions from `testing` | the same, plus the optional boot gate; publishes a pre-release |

You never push to `testing` or `main` by hand: CI fast-forwards them.

## The gates

- **Compile** (`ci/build.sh`, workflow job `Compile`): the Python and shell
  trees parse, Trestle and Gatehouse build for their freestanding targets, and
  Lantern's reims-vgpu fork cross-builds for the service's `aarch64-musl`
  target.  This is what lets a change leave `experimental`.
- **Works** (`ci/test.sh`, job `Test`): the service's mini Linux, `/init` and
  initramfs build, and the on-disk size gates in `machines/<target>/budget.json`
  pass.  This is what lets a change reach `main`.
- **Boot** (`ci/boot-check.sh`, job `Boot (self-hosted)`, optional): a headless
  QEMU boot on a self-hosted runner checks that Gatehouse hands over, the
  guest's GPU device links and reims presents a frame to the KMS scanout.  The
  Apple root image is not distributable, so this cannot run on a hosted
  runner.

Run the gates locally with

```sh
ci/build.sh          # compile
ci/build.sh && ci/test.sh   # compile + works
```

## Merge windows

Merge windows open three times a month and last two days: the scheduled
workflow (`.github/workflows/merge-window.yml`) opens one at 09:00 UTC on the
1st, 11th and 21st and closes it on the 3rd, 13th and 23rd.  Opening records an
issue titled `Merge window <date>`, lists the pull requests into `experimental`
that are mergeable and green, and labels them `merge-window`; closing removes
the label and closes the issue.

Outside a window, pull requests are reviewed but stay open.  During a window a
maintainer merges the ready ones into `experimental`; the promotion workflow
then takes over.  Only pull requests whose checks pass are listed, so a red
pull request does not join the window until it is fixed.

## Promotion

`.github/workflows/ci.yml` promotes automatically:

1. A push to `experimental` that passes `Compile` fast-forwards `testing`
   (`ci/promote.sh experimental testing`).
2. That push does not itself start a workflow (GitHub suppresses runs started
   by `GITHUB_TOKEN`), so the job re-dispatches `CI` on `testing`.
3. The `testing` run passes `Test` (and `Boot`, if enabled) and fast-forwards
   `main` (`ci/promote.sh testing main`).

Set a repository secret `PROMOTE_TOKEN` (a token with `repo` scope) to have the
promotion push start the next run directly instead of re-dispatching it.  It is
optional.

To promote by hand, run the same script from a checkout with push access:

```sh
ci/promote.sh experimental testing
ci/promote.sh testing main
```

`ci/promote.sh` refuses a non-fast-forward: if `testing` or `main` somehow has
a commit the source does not, the promotion fails loudly.  Rebase or merge the
target back into the source and push that first; never force-push the ladder.

## Pre-releases

Every successful CI run that reaches `main` publishes a GitHub **pre-release**
for that commit.  This happens after the `testing` → `main` promotion, and also
on a direct `main` push.  The `Publish pre-release` job:

1. downloads the `gatehouse-trestle-reims` and `hackintarm-service` artifacts
   uploaded by the `Compile` and `Test` jobs;
2. writes `SHA256SUMS`;
3. calls `ci/release.sh`, which tags the commit `pre-<first-12-sha>` and runs
   `gh release create --prerelease --generate-notes`.

The release notes are GitHub's generated changelog for the commits since the
previous release.  The release is idempotent: re-running the same commit keeps
the existing pre-release rather than publishing a duplicate.

## Repository settings

The workflows assume these settings (a maintainer sets them once, in
**Settings**):

- `experimental` is the default branch, so pull requests open there.
- Branch protection on `testing` and `main` allows the Actions token to push
  (or lists the promotion bot as a bypass actor) and requires the `Compile`
  and `Test` checks.
- Actions may create releases: the `Publish pre-release` job requests
  `contents: write`; use `PROMOTE_TOKEN` if the repository's token policy
  restricts the default `GITHUB_TOKEN`.
- For the boot gate: a self-hosted runner labelled `lantern` with a prepared
  `build/esp.img`, QEMU, EDK2 and the guest root image; repository variables
  `LANTERN_BOOT=true`, `LANTERN_ROOTIMG=<image>`, and optionally
  `LANTERN_ROOTFMT=qcow2`.