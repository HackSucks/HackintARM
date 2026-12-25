# Post-Installation

You made it to the desktop. Nice. This page is the "now what?" list: first
login, keeping your stuff, and changing things without rebuilding the world.

## First login checklist

1. Finish Setup Assistant (language, region, accessibility, account, terms).
   Choose your own username and password during account setup.
2. Sign in at the login screen with the account you just created.
3. Let the first login finish building the user session. Under TCG this can
   take tens of minutes — the spinner is working, not stuck.
4. Make sure the Dock, menu bar, Finder and System Settings open and react to
   mouse and keyboard.

![macOS desktop under HackintARM](../assets/img/desktop.png){ .hackintarm-shot }

!!! warning "Don't judge speed under TCG"

    QEMU emulates the Arm CPU in software. First boot and first login are slow
    on purpose; later boots are faster because the account and caches exist.
    Don't compare it to a real Apple Silicon Mac.

## Saving your boot settings

`gatehouse/config.txt` is the file you'll edit most. Gatehouse reads it from
`\gatehouse\config.txt` on the ESP. To change it on the current ESP without a
rebuild:

```bash
mcopy -o -i build/esp.img gatehouse/config.txt ::/gatehouse/config.txt
```

Or edit `gatehouse/config.txt` in the repo and re-run **Run**; the harness
re-applies config and identity at boot. Every key is documented in the
[config.txt Reference](../configuration/config-reference.md).

!!! note "Identity keys are applied by the boot harness"

    `model`, `chip` and `serial-number` are read by `boot_lantern.sh` and
    passed to the ADT builder at boot. Edit `gatehouse/config.txt` or pass
    `CONFIG=/path/to/config.txt`. See
    [Identity & Serial](../configuration/identity.md).

## Rebuilding later

### After changing source code

Re-run the wizard (or a specific plugin). Dependencies and IPSW files are
cached; only changed parts rebuild.

```bash
./buildnrun
# or:
./buildnrun run build -y
```

### Keeping your account and home folder

By default a rebuilt `combined.img` starts from the installer Data template.
To carry over your account, home folder and first-login state:

```bash
./buildnrun -s build.data_src=/path/to/old-combined.img
```

The old image is the Data-volume source; the new image is written to the
configured `out`. Back up first if you care about it.

### Preserving the keystore seed

The guest's xART seed lives in `build/xart.img` and is mirrored by the service.
Lose it and the root volume won't unlock until the guest mints a new one on a
boot that reaches the save path. Don't delete `build/xart.img`; copy it with
your disk image if you move installations.

### Updating the IPSW / macOS build

- Known-good releases: **macOS 27.0 (26A428)** and **macOS 27.3 (26C62)**.
- `buildnrun` picks the newest VirtualMac2,1 firmware by default. Pin one with
  `-s prepare.build=26C62`.
- Kexts are rebuilt against the fetched `kernel.kc` during **Build**. Testing
  a new macOS build? Rebuild the image/ESP instead of reusing old kexts.
- Keep `build/bnr/ipsw/` when switching builds to avoid re-downloading
  unchanged members.

See [Releases & Versions](../reference/releases.md).

## The co-located service

By default `boot_lantern.sh` runs the Linux service beside XNU
(`SVC=1`, `OCC=1`, `HOST=0`). It time-shares a core with XNU and owns the GPU
and scanout.

- XNU only (no GPU desktop): `SVC=0 ./boot_lantern.sh`.
- Dedicated core instead of overcommit: `OCC=0 ./boot_lantern.sh` (needs one
  extra vCPU).
- The old standalone host consumer (`HOST=1`) is legacy/diagnostic only; the
  service is the supported path.

Service display options like `lantern_scale=fit|stretch` and `lantern_bg=RRGGBB`
are described in the [config.txt Reference](../configuration/config-reference.md#service-tuning).

## Backing up

The files worth keeping:

| Path | Contents |
|---|---|
| `build/bnr/combined.img` | Your macOS disk (System/Data/Preboot + iSC) |
| `build/esp.img` | UEFI ESP (recreatable by **Build**) |
| `build/xart.img` | Durable xART keystore seed |
| `build/bnr/ipsw/` | Cached decrypted IPSW pieces (recreatable, slowly) |
| `gatehouse/config.txt` | Boot settings and identity |

Copy `combined.img` and `xart.img` together when moving to another host.

## Known limitations

These aren't bugs you can configure away right now:

- **SEP-gated stuff doesn't work.** No Apple device key/activation chain, so
  `mobileactivationd` complains and App Store/iCloud/iMessage activation won't
  work. Local login and the desktop are fine. See
  [What Works](../reference/what-works.md).
- **No audio, WiFi or Ethernet yet.**
- **No laptop PS/2 or I2C trackpad drivers yet.**
- **Physical boards aren't bootable yet.** QEMU is the only complete target;
  Pi 4 and Pi 5 are bring-up code waiting for their first real boot.

## Where next?

- [config.txt Reference](../configuration/config-reference.md)
- [What Works](../reference/what-works.md)
- [Troubleshooting](../reference/troubleshooting.md)
- [FAQ](../reference/faq.md)
