# Post-Installation

Once the desktop appears, the hard part is done. This page covers what to do
next, how to keep your installation and how to make changes without rebuilding
everything.

## First login checklist

1. Complete Setup Assistant (language, region, accessibility, account, terms).
2. At the login screen, sign in with the account you created (the documented
   reference credentials are `nvme` / `nvme`).
3. Wait for the first login to finish building the per-user session. Under TCG
   this can take tens of minutes — the spinner is progress, not a hang.
4. Confirm the Dock, menu bar, Finder and System Settings open and respond to
   the mouse and keyboard.

![macOS desktop under HackintARM](../assets/img/desktop.png){ .hackintarm-shot }

!!! warning "Do not judge performance under TCG"

    The QEMU reference target runs on an x86-64 host through software CPU
    emulation. The first boot and first login are deliberately slow; later
    boots are faster because the account and caches already exist. Do not
    compare this to native Apple Silicon performance.

## Saving the boot configuration

`gatehouse/config.txt` is the human-editable boot configuration. The settings
are read by Gatehouse from `\gatehouse\config.txt` on the ESP. To change them
on the current ESP without rebuilding:

```bash
mcopy -o -i build/esp.img gatehouse/config.txt ::/gatehouse/config.txt
```

Or edit `gatehouse/config.txt` in the repo and re-run the **Run** stage; the
harness re-applies the config and identity at boot. See the
[config.txt Reference](../configuration/config-reference.md) for every key.

!!! note "Identity settings are applied by the boot harness"

    `model`, `chip` and `serial-number` are read by `boot_lantern.sh` and
    passed to the ADT builder at boot. If you change them, edit
    `gatehouse/config.txt` or pass `CONFIG=/path/to/config.txt` when booting.
    See [Identity & Serial](../configuration/identity.md).

## Rebuilding later

### After changing source code

Re-run the wizard (or the relevant plugin). The dependency and IPSW stages are
incremental; only changed components rebuild.

```bash
./buildnrun
```

Or from the command line:

```bash
./buildnrun run build -y
```

### Keeping your account and data

When you rebuild `combined.img`, the default Data volume is the installer
template. To carry over your existing account, home directory and first-login
state, use `data_src`:

```bash
./buildnrun -s build.data_src=/path/to/old-combined.img
```

The old image is used as the Data-volume source; the new image is written to
the configured `out` path. Keep a backup copy before overwriting anything.

### Preserving the keystore seed

The guest's xART seed is persisted in `build/xart.img` and mirrored by the
service guest. Losing it means the root volume cannot unlock until the guest
mints a new one on a boot that reaches the save path. Do not delete
`build/xart.img` when cleaning build outputs; if you move the installation to
another directory or host, copy it along with your disk image.

### Updating the IPSW / macOS build

- The known-good releases are **macOS 27.0 (26A428)** and **macOS 27.3
  (26C62)**.
- `buildnrun` resolves the newest VirtualMac2,1 firmware by default. Pin a
  specific build with `-s prepare.build=26C62`.
- Kexts are rebuilt against the fetched `kernel.kc` during the **Build** stage.
  If you test a new macOS build, rebuild the image/ESP rather than reusing old
  kexts.
- Keep the `build/bnr/ipsw` directory when switching builds if you want to
  avoid re-downloading unchanged members.

See [Releases & Versions](../reference/releases.md) for the release/version
policy.

## Using the co-located service

By default, `boot_lantern.sh` boots the co-located Linux service beside XNU
(`SVC=1`, `OCC=1`, `HOST=0`). The service time-shares a core with XNU and owns
the GPU and scanout.

- To boot XNU only (no GPU service): `SVC=0 ./boot_lantern.sh` — expect no
  graphical output/desktop.
- To use the standalone host consumer instead of the co-located service:
  `HOST=1 ./boot_lantern.sh` after building the host library/probe (see the
  repository's `lantern/host/README.md`).
- To use the dedicated-core bring-up path instead of overcommit:
  `OCC=0 ./boot_lantern.sh` — needs one extra vCPU for the service.

Service-related config keys (`service`, `overcommit`, `svc-quantum`) are
documented in the [config.txt Reference](../configuration/config-reference.md).

## Backing up

The important state is:

| Path | Contents |
|---|---|
| `build/bnr/combined.img` | The macOS disk (System/Data/Preboot + iSC) |
| `build/esp.img` | The UEFI ESP (can be recreated by **Build**) |
| `build/xart.img` | Durable xART keystore seed |
| `build/bnr/ipsw/` | Cached decrypted IPSW members (can be recreated, slowly) |
| `gatehouse/config.txt` | Boot configuration and identity |

Copy `combined.img` and `xart.img` together when moving an installation to
another host.

## Known limitations

These are not post-install bugs; they are current project limits:

- **SEP-gated services and Apple account features.** The SEP-backed device key
  (D-key/UIK) and activation chain are not present. `mobileactivationd` and
  similar services fail with `Invalid UIK/UCRT`. Do not expect App Store,
  iCloud or iMessage activation to work. See [What Works](../reference/what-works.md).
- **Audio, WiFi and Ethernet** are not supported yet.
- **Laptop PS/2 and I2C trackpad** drivers are not implemented.
- **Physical AArch64 boards** are not bootable yet; the QEMU reference target
  is the only complete target.

## Where to go next

- [config.txt Reference](../configuration/config-reference.md)
- [What Works](../reference/what-works.md)
- [Troubleshooting](../reference/troubleshooting.md)
- [FAQ](../reference/faq.md)
