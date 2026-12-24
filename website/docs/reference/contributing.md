# Contributing

Issues and PRs are welcome! Before sending a change, run the local gates:

```bash
ci/build.sh
ci/test.sh
make -C trestle test
make -C service test-scale
```

## Branch flow

HackintARM uses a small branch ladder:

```text
feature branch ──PR──▶ experimental ──compile──▶ testing ──works──▶ main
```

| Branch | What lands there | Gate |
|---|---|---|
| `experimental` | PRs, merged during a merge window | `ci/build.sh` |
| `testing` | Promotions from `experimental` | `ci/build.sh` + `ci/test.sh` |
| `main` | Promotions from `testing` | Same, plus optional boot gate; publishes a pre-release and deploys this wiki |

Open PRs against `experimental`. See `docs/branches.md` for merge windows.

## Repo map

| Path | Contents |
|---|---|
| `gatehouse/` | UEFI bootloader and EL2 loader |
| `trestle/` | EL2 platform library, PCIe/virtio/device models |
| `lantern/` | Reims-vgpu build glue and the legacy host transport/probe |
| `service/` | Co-located Linux service (`lantern-service`) |
| `kexts/` | Freestanding injected macOS kexts |
| `machines/` | Per-board machine descriptions |
| `bnr/`, `buildnrun` | Build'n Run wizard plugins |
| `tools/` | IPSW, APFS, trust-cache and helper tools |
| `ci/` | Build/test/promotion/release scripts |
| `docs/` | Developer documentation |
| `website/` | Source for this wiki (MkDocs Material) |
| `third_party/` | Vendored third-party sources |

## Style and review notes

- Match the surrounding code style.
- Gatehouse/Trestle keep `-mstrict-align`: the EL2 runtime runs with MMU and
  caches off, so unaligned accesses fault.
- Don't add a second trap layer; put devices behind Trestle classes and board
  backends (see `docs/backends.md`).
- Kernel fixups should resolve symbols/shapes and fail closed when a pattern
  doesn't match — no hardcoded addresses.
- Kexts must be position independent and use sampled kernel symbols with the
  right PAC signing (see `docs/kexts.md`).
- Update docs and machine descriptions when behaviour changes.
- **Never commit Apple binaries, decrypted images, kernel collections or trust
  caches.** They're copyrighted and excluded by `.gitignore`.

## Editing the wiki

The wiki is MkDocs Material in `website/` and deploys to GitHub Pages when CI
reaches `main`.

```bash
python3 -m venv build/wiki-venv
build/wiki-venv/bin/pip install -r website/requirements.txt

# Live preview at http://127.0.0.1:8000/HackintARM/
build/wiki-venv/bin/mkdocs serve -f website/mkdocs.yml

# Strict production build
build/wiki-venv/bin/mkdocs build --strict -f website/mkdocs.yml
```

Sources live in `website/docs/`; navigation is in `website/mkdocs.yml`; styling
is in `website/docs/stylesheets/extra.css`.

## Developer docs

- [Boot and bring-up record](https://github.com/HackSucks/HackintARM/blob/experimental/docs/bringup.md)
- [The macOS VMApple restore image](https://github.com/HackSucks/HackintARM/blob/experimental/docs/ipsw.md)
- [config.txt](https://github.com/HackSucks/HackintARM/blob/experimental/docs/config.md)
- [Bare-metal AArch64](https://github.com/HackSucks/HackintARM/blob/experimental/docs/baremetal.md)
- [Adding devices and backends](https://github.com/HackSucks/HackintARM/blob/experimental/docs/backends.md)
- [Writing an injected kext](https://github.com/HackSucks/HackintARM/blob/experimental/docs/kexts.md)
- [Two EL1 guests under Gatehouse/Trestle](https://github.com/HackSucks/HackintARM/blob/experimental/docs/two-guest.md)
- [Lantern](https://github.com/HackSucks/HackintARM/blob/experimental/docs/lantern.md)
- [lantern-service](https://github.com/HackSucks/HackintARM/blob/experimental/docs/lantern-service.md)
- [Branches, CI and pre-releases](https://github.com/HackSucks/HackintARM/blob/experimental/docs/branches.md)
