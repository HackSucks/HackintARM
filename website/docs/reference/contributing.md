# Contributing

Issues and pull requests are welcome. Before sending a change, run the project
gates locally:

```bash
ci/build.sh
ci/test.sh
make -C trestle test
```

## Branch workflow

HackintARM uses a branch ladder:

```text
feature branch ──PR──▶ experimental ──compile──▶ testing ──works──▶ main
```

| Branch | What lands there | Gate |
|---|---|---|
| `experimental` | Pull requests, merged during a merge window | `ci/build.sh` |
| `testing` | Promotions from `experimental` | `ci/build.sh` + `ci/test.sh` |
| `main` | Promotions from `testing` | Same, plus optional boot gate; publishes a pre-release and deploys this wiki |

Open pull requests against `experimental`. Merges into `experimental` happen
during a merge window; see the repository's
[`docs/branches.md`](https://github.com/HackSucks/HackintARM/blob/experimental/docs/branches.md).

## Repository layout

| Path | Contents |
|---|---|
| `gatehouse/` | UEFI bootloader and EL2 loader |
| `trestle/` | EL2 platform library, PCIe/virtio/device models |
| `lantern/` | Lantern host transport and reims-vgpu build glue |
| `service/` | Co-located Linux service (`lantern-service`) |
| `kexts/` | Freestanding injected macOS kexts |
| `machines/` | Per-board machine descriptions |
| `bnr/`, `buildnrun` | Build'n Run wizard plugins |
| `tools/` | IPSW, APFS, trust-cache and helper tools |
| `ci/` | Build/test/promotion/release scripts |
| `docs/` | Developer documentation |
| `website/` | Source for this wiki (MkDocs Material) |
| `third_party/` | Vendored third-party sources |

## Coding and review guidelines

- Keep changes consistent with the surrounding code and style.
- Gatehouse/Trestle must keep `-mstrict-align`: the EL2 runtime runs with the
  MMU and caches off, so unaligned accesses fault.
- Do not add a second trap layer; put new devices behind Trestle classes and
  board backends (see the repository's `docs/backends.md`).
- Kernel fixups should resolve symbols/shapes and fail closed when a pattern
  does not match; do not hardcode addresses.
- Kexts must be position independent and use sampled kernel symbols with the
  correct PAC signing (see `docs/kexts.md`).
- Update docs and machine descriptions when you change behaviour.
- **Never commit Apple binaries, decrypted images, kernel collections or trust
  caches.** They are copyrighted and excluded by `.gitignore`.

## Editing this wiki

The wiki is a MkDocs Material site in `website/` and is deployed to GitHub
Pages when CI reaches `main`.

```bash
python3 -m venv build/wiki-venv
build/wiki-venv/bin/pip install -r website/requirements.txt

# Live preview at http://127.0.0.1:8000/HackintARM/
build/wiki-venv/bin/mkdocs serve -f website/mkdocs.yml

# Strict production build
build/wiki-venv/bin/mkdocs build --strict -f website/mkdocs.yml
```

Page sources live in `website/docs/`; navigation is defined in
`website/mkdocs.yml`; custom styling is in
`website/docs/stylesheets/extra.css`.

## Developer documentation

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
