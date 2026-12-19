# Identity & Serial

macOS reads its machine identity from the device tree (`/product`), not from
SMBIOS as on x86. HackintARM's machine description supplies a default VMApple
identity; you can override the user-visible model, chip and serial in
`config.txt`.

## The identity keys

In `gatehouse/config.txt`:

```ini
model=HackintARM
chip=
serial-number=
```

| Key | Default in template | What it changes |
|---|---|---|
| `model` | `HackintARM` | The computer name shown in About This Mac and related UI (`/product` model config) |
| `chip` | *(empty)* | Processor name shown in About This Mac. Empty uses the host CPU model name |
| `serial-number` | *(empty)* | `IOPlatformSerialNumber`-style platform serial. Empty keeps the machine description's default (`HACKINTARM0001` for `qemu-virt`) |

`boot_lantern.sh` reads these keys from `gatehouse/config.txt` (or from
`CONFIG=/path/to/config.txt`) and rebuilds `gatehouse.adt` with
`gatehouse/dt/build_adt.py` before booting. The **Run** stage in `buildnrun`
does this automatically.

## Generating an Apple Silicon identity

The repository includes a GenSMBIOS-style helper for Apple Silicon:

```bash
# List supported model identifiers
tools/gensmbios-silicon --list

# Print one generated identity
tools/gensmbios-silicon --model MacBookPro18,3

# Pick a model and its chip, and write the keys into gatehouse/config.txt
tools/gensmbios-silicon --model MacBookPro18,3 --chip auto \
  --out gatehouse/config.txt
```

Supported model identifiers include M1, M1 Pro/Max, M2/M2 Pro/Max and Mac
Studio/Mac Pro examples, such as `MacBookAir10,1`, `MacBookPro18,3`,
`Macmini9,1`, `Mac13,1`, `Mac14,2` and `Mac14,8`.

The tool generates a plausible serial in the appropriate format:

- **Randomized 10-character serials** for Apple Silicon Macs launched from
  April 2021 onward;
- **Legacy 12-character serials** for the November 2020 M1 trio
  (`MacBookAir10,1`, `MacBookPro17,1`, `Macmini9,1`).

Without `--out`, it prints the `model=`, `chip=` and `serial-number=` keys (or
JSON with `--json`, or multiple candidates with `--count`). With `--out` it
rewrites those keys in place in an existing file (it must already exist — point
it at `gatehouse/config.txt`).

## Applying an identity

1. Edit `gatehouse/config.txt` or run `tools/gensmbios-silicon --out ...`.
2. Boot with `./buildnrun` → **Run**, or run `./boot_lantern.sh` directly.
3. Check **About This Mac** and the serial in System Settings.

For a one-off boot without editing the in-tree file:

```bash
tools/gensmbios-silicon --model Mac14,2 > /tmp/hackintarm-config.txt
# append the rest of your config.txt keys to /tmp/hackintarm-config.txt
CONFIG=/tmp/hackintarm-config.txt ./boot_lantern.sh
```

!!! warning "A generated identity is cosmetic, not activation"

    The serial and model make the desktop and System Information look
    consistent. They do **not** create a real Apple device identity or a
    SEP-backed device attestation chain. `mobileactivationd` and SEP-gated
    services fail with `Invalid UIK/UCRT`, so iCloud, iMessage and App Store
    activation are not expected to work. Genuine Apple Silicon VMs also cannot
    use iCloud/iMessage.

## Keeping the default identity

If you leave `serial-number=` and `chip=` empty, Gatehouse uses the identity
from `machines/qemu-virt/machine.toml`:

```text
model=HackintARM
serial=HACKINTARM0001
MLB=HACKINTARM0001MLB
```

That is the reference identity used by the documented boot. Changing it is
optional and mainly useful if you want About This Mac to display a specific
Apple model.
