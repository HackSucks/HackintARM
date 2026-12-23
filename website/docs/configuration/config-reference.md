# config.txt Reference

Gatehouse reads an optional plain-text configuration file from the EFI System
Partition, next to the kernel:

```text
\gatehouse\config.txt
```

It lets you tune a boot without rebuilding the loader or the disk image. An
absent file, a commented-out key or an invalid value falls back to the shipped
default, so a machine with no `config.txt` boots with the standard settings.

The template in the repository is
[`gatehouse/config.txt`](https://github.com/HackSucks/HackintARM/blob/experimental/gatehouse/config.txt).

!!! info "Two readers, one file"

    Most keys are parsed by **Gatehouse** from `\gatehouse\config.txt` on the
    ESP. The identity keys (`model`, `chip`, `serial-number`) are additionally
    read by `boot_lantern.sh` to generate the ADT before boot. The wizard's
    **Run** stage copies `gatehouse/config.txt` (or `CONFIG=`) onto the ESP and
    rebuilds the ADT with those identity values.

## Format

- One `key=value` per line.
- Lines starting with `#` are comments. Put comments on their own line; a
  `#` later on a value line is part of the value.
- Leading and trailing whitespace around keys and values is trimmed.
- Keys are case-insensitive.
- Booleans accept `1`/`0`, `true`/`false`, `yes`/`no`, `on`/`off` and `y`
  (case-insensitive for the words).
- Unknown keys and bad values are ignored rather than aborting the boot.
- Hex values such as `debug` use `0x` or plain hex digits.

## Gatehouse keys

| Key | Default | Type | Meaning |
|---|---|---|---|
| `bootargs` | *(empty)* | string | Extra kernel boot arguments appended verbatim to Gatehouse's own command line. Maximum 255 characters. |
| `boot-log` | `1` | bool | Show the kernel's early and regular boot log: adds `-v kextlog=0xfff` and keeps the early `debug=` printing. `0` boots quiet. Aliases: `verbose`, `boot_log`. |
| `boot-logo` | `0` (template sets `1`) | bool | Ask for the Apple logo and progress bar by dropping `-noprogress`. Aliases: `logo`, `boot_logo`. See the GOP note below. |
| `picker` | `1` | bool | Show Gatehouse's graphical boot picker. `off` boots macOS directly. |
| `picker-timeout` | `10` | int 0–600 | Auto-boot countdown in seconds; `0` waits for a choice. Any input cancels it. Alias: `picker_timeout`. |
| `picker-icon` | `generic` | string | `generic` uses the hard-drive/removable icon; `version` uses the auto-detected macOS version icon. Saved from the picker's Settings panel to `\gatehouse\picker.txt`. Alias: `picker_icon`. |
| `boot-chime` | `1` | bool | Play `startup.wav` or `startup.mp3` from the ESP before booting macOS. Aliases: `boot_chime`, `chime`. |
| `chime-max` | `30` | int 0–600 | Maximum startup-sound length in seconds (also capped by the decoder buffer). Alias: `chime_max`. |
| `audio` | `auto` | string | Startup-sound backend: `auto`, `hda`, `i2s`, `tdm` or `none`. `auto` picks the machine's I2S/TDM controller when configured, otherwise PCI HDA. |
| `serial` | `3` | int 0–3 | XNU `serial=` console mode: `0` none, `1` output, `2` input, `3` output+input. Only `3` exposes `hw.serialdebugmode` to launchd. |
| `debug` | `0x14e` | hex | XNU `debug=` flags. `0x14e` enables the early kernel print log plus the KDP bits; `0` silences it. Used when set, or when `boot-log=1` uses the default. |
| `cpus` | machine description | int 1–256 | Override the number of CPUs published in the device tree and command line. On QEMU this must match the actual vCPU count (`-smp`); prefer the wizard's `run.cpus` option (1–8) or `boot_lantern.sh` `CPUS=`. On a board Gatehouse otherwise discovers the count/topology from the firmware device tree at boot and clamps the result to 1–16. |
| `service` | `0` | bool | `1` boots the co-located `lantern-service` as a second EL1 guest beside XNU. The boot harness sets this automatically when `SVC=1`. |
| `overcommit` | `0` | bool | With `service=1`, `1` time-shares the service on XNU's core 0 instead of reserving a dedicated core. The boot harness sets this when `OCC=1`. |
| `svc-quantum` | `2` | int 0–1000 | Maximum service slice in milliseconds before Gatehouse returns the core to XNU. `0` disables the service-only timer once XNU is up, so the service yields only at its own WFI. Alias: `svc_quantum`. |
| `shadow` | `auto` | string | Incremental 16 KiB→4 KiB shadow page tables for XNU. `auto` enables them only on CPUs without 16 KiB stage-1 support (`ID_AA64MMFR0_EL1.TGran16 == 0`) and skips them entirely on 16K-capable CPUs. `force` enables them on a 16K-capable CPU for QEMU/testing; `off` disables them even on 4K-only hardware. Booleans `true`/`on` and `false`/`off` map to `force`/`off`. Shadow traps apply only to XNU, never to the service guest. |

## Identity keys

These keys set the computer identity shown in macOS (About This Mac,
`IOPlatformSerialNumber`, etc.). They are read by `boot_lantern.sh` from
`gatehouse/config.txt` (or the `CONFIG=` file) and passed to
`gatehouse/dt/build_adt.py` to rebuild `gatehouse.adt` on each boot.

| Key | Default | Meaning |
|---|---|---|
| `model` | `HackintARM` | User-facing computer model name (`/product` model-config and description). |
| `chip` | *(empty)* | Processor name shown in About This Mac. Empty uses the host CPU's model name. |
| `serial-number` | *(empty)* | Serial number stored as the platform serial. Empty keeps the machine description's built-in value (`HACKINTARM0001` in the current QEMU machine). |

To generate a plausible Apple Silicon identity and write it into
`gatehouse/config.txt`:

```bash
tools/gensmbios-silicon --model MacBookPro18,3 --out gatehouse/config.txt
```

See [Identity & Serial](identity.md) for the full generator workflow and its
limitations.

!!! note "Editing identity on the ESP alone is not enough for the harness"

    `boot_lantern.sh` regenerates the ADT from `gatehouse/config.txt` (or the
    file named by `CONFIG=`) before every boot, then copies the result to the
    ESP. To change `model`, `chip` or `serial-number` for a `boot_lantern.sh`
    boot, edit `gatehouse/config.txt` in the repo or use a per-boot `CONFIG=`
    file. Editing only `\gatehouse\config.txt` inside `build/esp.img` changes
    the Gatehouse keys, but the harness may overwrite the ADT on the next run.

## Editing the configuration

### Edit the in-tree template

Change `gatehouse/config.txt`. The next **Build** or **Run** stage copies it
onto the ESP:

```bash
./buildnrun -s run.cpus=4
```

### Edit the ESP directly (no rebuild)

To change Gatehouse keys on an existing ESP without rebuilding:

```bash
mcopy -o -i build/esp.img gatehouse/config.txt ::/gatehouse/config.txt
```

Gatehouse reads the file at boot, so no rebuild is needed — just restart QEMU
or reboot the guest.

### Per-boot override

`boot_lantern.sh` accepts a temporary config file with `CONFIG=`:

```bash
CONFIG=/path/to/my-config.txt CPUS=4 ./boot_lantern.sh
```

!!! note "The harness owns `service` and `overcommit` when `SVC=1`"

    With the default `SVC=1`, `boot_lantern.sh` takes `CONFIG` (or
    `gatehouse/config.txt`), strips any existing `service=` / `overcommit=`
    lines, and appends `service=1` plus `overcommit=1` (when `OCC=1`). To
    actually disable the service use `SVC=0`, or to use the dedicated-core
    path use `OCC=0`.

## Boot log, serial and debug

The default configuration is verbose:

```ini
boot-log=1
serial=3
debug=0x14e
```

Gatehouse's base command line already includes the VMApple essentials
(`keepsyms=1 exe_boothash_salt=0 -ignore_dpa`). With the defaults it adds
`debug=0x14e`, `-v kextlog=0xfff` and `serial=3`; `boot-logo` controls
`-noprogress`.

For a quiet boot:

```ini
boot-log=0
debug=0
serial=0
```

??? tip "Seeing the boot log"

    The log is on the serial port, not just the QEMU window. Check the newest
    file in `build/run/`:

    ```bash
    tail -f build/run/serial-latest.log
    ```

    `boot-log=1` is the equivalent of OpenCore's `-v`; it is very useful for
    the first boot and for troubleshooting.

## Boot picker, EFI chainloading and startup sound

The picker appears before XNU is loaded when `picker=1` and a GOP exists. It
shows every `\gatehouse\kernel` volume as a macOS entry and every `*.efi` file
under `\EFI` as a chainload target. Use the arrow keys or pointer to select,
**Enter** to boot, **Tab** for Settings / Restart / Shut Down, and hold **E**
when pressing a macOS entry (E then Enter/click) to edit that boot's extra
arguments. Chainloaded EFI images are loaded with `LoadImage`/`StartImage`
before `ExitBootServices`; returning images reopen the picker.

The Settings panel toggles the version icon and startup sound and saves them
in `\gatehouse\picker.txt`, which is read after `config.txt` and therefore
wins on the next boot. The version icon uses the version auto-detected from
`SystemVersion.plist` or the kernel's `Darwin Kernel Version` string; when
off, a generic hard-drive or removable-drive icon is used.

`boot-chime=1` searches for `\startup.wav` / `\startup.mp3` (and under
`\gatehouse`) and plays it after macOS is selected. WAV supports PCM
8/16/24/32 and float; MP3 is decoded with minimp3. Playback is best-effort
through PCI HDA, or through a machine's `[audio]` DesignWare I2S/TDM
controller. The boot logo is still macOS-only and never appears for a
chainloaded EFI image.

## Apple logo and progress bar

`boot-logo=1` asks XNU to draw its boot progress graphics. Gatehouse publishes
the firmware's Graphics Output Protocol (GOP) framebuffer in `boot_args.Video`
and drops `-noprogress`, so `PE_init_iokit()` has a real display size instead of
asserting on zero.

- On normal QEMU runs the virtio-gpu display provides a GOP; the logo and
  progress bar can draw.
- If the firmware exposes no GOP (for example QEMU `-display none` without a
  display device), Gatehouse logs
  `boot-logo: no GOP framebuffer; keeping -noprogress` and continues safely.
- To test the logo with a headless display, add a ramfb GOP:

  ```bash
  QEMU_EXTRA="-device ramfb" CPUS=2 ./boot_lantern.sh
  ```

`boot-logo` is independent of `boot-log`; both can be on.

## Extra boot arguments

`bootargs` is appended verbatim after Gatehouse's own arguments. Common useful
arguments include:

| Argument | Effect |
|---|---|
| `-v` | Verbose kernel output (already added by `boot-log=1`) |
| `keepsyms=1` | Keep kernel symbols for debugging (already in the base command line) |
| `debug=0x14e` | Early kernel print log + KDP bits (see `debug`) |

Example:

```ini
bootargs=keepsyms=1 debug=0x100
```

The older one-line `\gatehouse\bootargs` file is still read after the
`bootargs=` key, so old diagnostic workflows keep working.

See [Boot Arguments](boot-arguments.md) for the full explanation of the
command line Gatehouse composes.

## Service tuning

The co-located service defaults are managed by the boot harness:

| Harness variable | Config effect | Default |
|---|---|---|
| `SVC=1` | Adds `service=1` | on |
| `OCC=1` | Adds `overcommit=1` | on (time-share on core 0) |
| `SVC=0` | Does not add `service=1` | XNU-only boot |
| `OCC=0` | Does not add `overcommit=1`; service needs an extra vCPU | dedicated core |

`svc-quantum` (default 2 ms) bounds how long the service may hold a borrowed
core before Gatehouse returns it to XNU. `0` makes the service yield only at
its own WFI after XNU is up; this is an advanced tuning knob.

## Shadow page tables (testing)

On a 4K-only CPU (`ID_AA64MMFR0_EL1.TGran16 == 0`), `shadow=auto` (the default)
enables Gatehouse's incremental 16K→4K shadow page tables for XNU. On a
16K-capable CPU, including the QEMU reference target, the shadow path is
skipped completely and no MMU traps are armed. To exercise the same path on
QEMU/16K hardware for testing:

```ini
shadow=force
```

`shadow=off` disables the path even on 4K-only hardware. The traps are armed
only while XNU runs; the `lantern-service` guest never uses shadow mode.

## Complete example files

### Default reference configuration

```ini
model=HackintARM
chip=
serial-number=

bootargs=
boot-log=1
boot-logo=1
serial=3
debug=0x14e
shadow=auto
```

### Quiet boot with logo

```ini
boot-log=0
boot-logo=1
serial=0
debug=0
```

### Custom identity

```ini
model=MacBookPro18,3
chip=Apple M1 Pro
serial-number=HACKINTARM0001

boot-log=1
boot-logo=1
serial=3
```

### XNU-only boot for diagnostics

Run with `SVC=0 ./boot_lantern.sh` (do not rely on a `service=0` line in
`config.txt`, because the harness manages it when `SVC=1`).
