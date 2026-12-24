# Identity & Serial

macOS gets its machine identity from the device tree (`/product`), not SMBIOS
like on x86. HackintARM's machine description ships a default VMApple identity;
you can change the model name, chip name and serial in `config.txt`.

## The keys

In `gatehouse/config.txt`:

```ini
model=HackintARM
chip=
serial-number=
```

| Key | Template default | What it changes |
|---|---|---|
| `model` | `HackintARM` | Computer name in About This Mac and related UI (`/product` model config) |
| `chip` | *(empty)* | Processor name in About This Mac. Empty uses the host CPU model name |
| `serial-number` | *(empty)* | Platform serial. Empty keeps the machine description default (`HACKINTARM0001` on `qemu-virt`) |

`boot_lantern.sh` reads these from `gatehouse/config.txt` (or `CONFIG=`) and
rebuilds `gatehouse.adt` with `gatehouse/dt/build_adt.py` before booting. The
wizard's **Run** stage does this for you.

## Generate an Apple Silicon identity

There's a GenSMBIOS-style helper in the repo:

```bash
# List supported model identifiers
tools/gensmbios-silicon --list

# Print one generated identity
tools/gensmbios-silicon --model MacBookPro18,3

# Pick a model and its chip, and write the keys into gatehouse/config.txt
tools/gensmbios-silicon --model MacBookPro18,3 --chip auto \
  --out gatehouse/config.txt
```

Supported IDs include M1, M1 Pro/Max, M2/M2 Pro/Max and Mac Studio/Mac Pro
examples: `MacBookAir10,1`, `MacBookPro18,3`, `Macmini9,1`, `Mac13,1`,
`Mac14,2`, `Mac14,8` and friends.

It generates a plausible serial:

- **Random 10-character serials** for Apple Silicon Macs launched from April
  2021 onward;
- **Legacy 12-character serials** for the November 2020 M1 trio
  (`MacBookAir10,1`, `MacBookPro17,1`, `Macmini9,1`).

Without `--out`, it prints the `model=`, `chip=` and `serial-number=` keys (or
JSON with `--json`, or multiple candidates with `--count`). With `--out` it
rewrites those keys in an existing file (point it at `gatehouse/config.txt`).

## Applying an identity

1. Edit `gatehouse/config.txt` or run `tools/gensmbios-silicon --out ...`.
2. Boot with `./buildnrun` → **Run**, or run `./boot_lantern.sh` directly.
3. Check **About This Mac** and the serial in System Settings.

One-off boot without editing the repo file:

```bash
tools/gensmbios-silicon --model Mac14,2 > /tmp/hackintarm-config.txt
# append your other config.txt keys to /tmp/hackintarm-config.txt
CONFIG=/tmp/hackintarm-config.txt ./boot_lantern.sh
```

!!! warning "Cosmetic, not activation"

    The serial/model make the UI look consistent. They do **not** create a real
    Apple identity or SEP-backed attestation. `mobileactivationd` and SEP-gated
    services fail with `Invalid UIK/UCRT`, so iCloud, iMessage and App Store
    activation aren't expected to work. (Real Apple Silicon VMs can't do
    iCloud/iMessage either.)

## Keeping the default

Leave `serial-number=` and `chip=` empty and Gatehouse uses
`machines/qemu-virt/machine.toml`:

```text
model=HackintARM
serial=HACKINTARM0001
MLB=HACKINTARM0001MLB
```

That's the reference identity used by the documented boot. Changing it is
optional.
