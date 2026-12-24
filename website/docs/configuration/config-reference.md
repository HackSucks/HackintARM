# config.txt Reference

Gatehouse reads an optional plain-text file from the EFI System Partition,
right next to the kernel:

```text
\gatehouse\config.txt
```

It's the "don't rebuild the loader just to change a boot option" file. If the
file is missing, a key is commented out, or a value is invalid, you get the
default. So a machine with no `config.txt` still boots normally.

The template lives at
[`gatehouse/config.txt`](https://github.com/HackSucks/HackintARM/blob/experimental/gatehouse/config.txt).

!!! info "Two readers, one file"

    Most keys are read by **Gatehouse** from `\gatehouse\config.txt` on the
    ESP. The identity keys (`model`, `chip`, `serial-number`) are also read by
    `boot_lantern.sh` to rebuild the ADT before boot. The wizard's **Run**
    stage copies `gatehouse/config.txt` (or `CONFIG=`) onto the ESP and
    regenerates the ADT with those identity values.

## Format

- One `key=value` per line.
- `#` starts a comment when it is the first non-space character on the line or
  follows whitespace. A `#` inside a value (`bootargs=foo#bar`) stays part of
  the value.
- Leading/trailing whitespace around keys and values is trimmed.
- Keys are case-insensitive.
- Booleans accept `1`/`0`, `true`/`false`, `yes`/`no`, `on`/`off` and `y`
  (words are case-insensitive).
- Unknown keys and bad values are ignored; they never abort the boot.
- Hex values like `debug` accept `0x` or plain hex digits.

## Gatehouse keys

| Key | Default | Type | Meaning |
|---|---|---|---|
| `bootargs` | *(empty)* | string | Extra kernel boot args, appended verbatim. Max 255 chars. |
| `boot-log` | `1` | bool | Verbose kernel log: adds `-v kextlog=0xfff` and keeps early `debug=` printing. `0` boots quiet. Aliases: `verbose`, `boot_log`. |
| `boot-logo` | `0` (template sets `1`) | bool | Ask for the Apple logo/progress bar by dropping `-noprogress`. Aliases: `logo`, `boot_logo`. |
| `picker` | `1` | bool | Show Gatehouse's graphical boot picker. `off` boots macOS directly. |
| `picker-timeout` | `10` | int 0–600 | Auto-boot countdown in seconds; `0` waits forever. Any input cancels it. Alias: `picker_timeout`. |
| `picker-icon` | `generic` | string | `generic` hard-drive/removable icon, or `version` auto-detected macOS icon. The picker's Settings panel also saves this to `\gatehouse\picker.txt`. Alias: `picker_icon`. |
| `boot-chime` | `1` | bool | Play `startup.wav` or `startup.mp3` from the ESP before booting macOS. Aliases: `boot_chime`, `chime`. |
| `chime-max` | `30` | int 0–600 | Maximum startup sound length in seconds. Alias: `chime_max`. |
| `audio` | `auto` | string | Startup-sound backend: `auto`, `hda`, `i2s`, `tdm` or `none`. |
| `serial` | `3` | int 0–3 | XNU `serial=` console mode: `0` none, `1` out, `2` in, `3` out+in. Only `3` exposes `hw.serialdebugmode`. |
| `debug` | `0x14e` | hex | XNU `debug=` flags. `0x14e` enables early print log + KDP bits; `0` silences it. |
| `cpus` | machine description | int 1–256 | Override CPU count in the ADT and command line. On QEMU it must match `-smp`; prefer `run.cpus` or `CPUS=`. On boards Gatehouse otherwise discovers topology from firmware. |
| `service` | `0` | bool | `1` boots the co-located `lantern-service` as a second EL1 guest beside XNU. The harness sets this when `SVC=1`. |
| `overcommit` | `0` | bool | With `service=1`, time-share the service on XNU's core 0 instead of reserving a core. The harness sets this when `OCC=1`. |
| `svc-quantum` | `2` | int 0–1000 | Maximum service slice in milliseconds before returning the core to XNU. `0` disables the service timer once XNU is up. Alias: `svc_quantum`. |
| `shadow` | `auto` | string | Incremental 16 KiB→4 KiB shadow page tables. `auto` only on CPUs without 16K stage-1 support; `force` tests it on 16K CPUs; `off` disables it. `true`/`on` → `force`, `false`/`off` → `off`. |

## Identity keys

These set what macOS shows in About This Mac and what `IOPlatformSerialNumber`
reports. `boot_lantern.sh` reads them from `gatehouse/config.txt` (or
`CONFIG=`) and passes them to `gatehouse/dt/build_adt.py` to rebuild the ADT on
every boot.

| Key | Default | Meaning |
|---|---|---|
| `model` | `HackintARM` | Computer model name (`/product` model config/description). |
| `chip` | *(empty)* | Processor name in About This Mac. Empty uses the host CPU model name. |
| `serial-number` | *(empty)* | Platform serial. Empty keeps the machine description default (`HACKINTARM0001` on `qemu-virt`). |

Generate a plausible Apple Silicon identity and write it into the template:

```bash
tools/gensmbios-silicon --model MacBookPro18,3 --out gatehouse/config.txt
```

See [Identity & Serial](identity.md) for the generator and its limits.

!!! note "Editing identity on the ESP alone isn't enough"

    `boot_lantern.sh` regenerates the ADT from `gatehouse/config.txt` (or
    `CONFIG=`) before every boot. To change `model`, `chip` or
    `serial-number`, edit the repo file or use a per-boot `CONFIG=` file.
    Editing only `\gatehouse\config.txt` inside the ESP changes Gatehouse keys,
    but the harness may overwrite the ADT on the next run.

## Editing the config

### Edit the in-tree template

Change `gatehouse/config.txt`, then run **Build** or **Run**:

```bash
./buildnrun -s run.cpus=4
```

### Edit the ESP directly (no rebuild)

```bash
mcopy -o -i build/esp.img gatehouse/config.txt ::/gatehouse/config.txt
```

Gatehouse reads it at boot, so just restart QEMU or reboot the guest.

### Per-boot override

```bash
CONFIG=/path/to/my-config.txt CPUS=4 ./boot_lantern.sh
```

!!! note "The harness owns `service` and `overcommit` when `SVC=1`"

    With the default `SVC=1`, `boot_lantern.sh` strips any `service=` /
    `overcommit=` lines from the config and appends `service=1` plus
    `overcommit=1` (when `OCC=1`). Use `SVC=0` to disable the service or
    `OCC=0` for the dedicated-core path.

## Boot log, serial and debug

The default is chatty:

```ini
boot-log=1
serial=3
debug=0x14e
```

Gatehouse's base command line already has the VMApple essentials
(`keepsyms=1 exe_boothash_salt=0 -ignore_dpa`). With defaults it adds
`debug=0x14e`, `-v kextlog=0xfff` and `serial=3`; `boot-logo` controls
`-noprogress`.

Quiet boot:

```ini
boot-log=0
debug=0
serial=0
```

??? tip "Where's the boot log?"

    On the serial port, not just the QEMU window:

    ```bash
    tail -f build/run/serial-latest.log
    ```

    `boot-log=1` is the OpenCore `-v` equivalent. Keep it on for first boots
    and troubleshooting.

## Boot picker, EFI chainloading and startup sound

With `picker=1` and a GOP framebuffer, Gatehouse draws a macOS-style picker.
It lists every `\gatehouse\kernel` volume as a macOS entry and every `*.efi`
under `\EFI` as a chainload target. Arrow keys/pointer select, **Enter**
boots, **Tab** moves to Settings / Restart / Shut Down, and holding **E** while
pressing a macOS entry opens a one-shot boot-arg editor. Chainloaded images
use `LoadImage`/`StartImage`; when they return, the picker comes back.

The Settings panel toggles the version icon and startup sound and saves both
to `\gatehouse\picker.txt`, which is read after `config.txt` and wins next
boot. `version` icons are auto-detected from `SystemVersion.plist` or the
kernel's `Darwin Kernel Version` string; `generic` uses a hard-drive or
removable-drive icon.

`boot-chime=1` looks for `\startup.wav` / `\startup.mp3` (and under
`\gatehouse`) and plays it after macOS is selected. WAV supports PCM
8/16/24/32 and float; MP3 uses minimp3. Playback is best-effort through PCI
HDA, or through a machine's `[audio]` DesignWare I2S/TDM controller. The boot
logo is still macOS-only and never appears for a chainloaded EFI image.

## Apple logo and progress bar

`boot-logo=1` asks XNU to draw its boot graphics. Gatehouse publishes the GOP
framebuffer in `boot_args.Video` and drops `-noprogress`, so
`PE_init_iokit()` sees a real display instead of asserting on a zero one.

- Normal QEMU runs: virtio-gpu provides a GOP; logo/progress can draw.
- No GOP (for example `-display none` without a display device): Gatehouse
  logs `boot-logo: no GOP framebuffer; keeping -noprogress` and continues.
- Want a logo while headless? Add a ramfb GOP:

  ```bash
  QEMU_EXTRA="-device ramfb" CPUS=2 ./boot_lantern.sh
  ```

`boot-logo` is independent of `boot-log`; both can be on.

## Extra boot arguments

`bootargs` is appended verbatim after Gatehouse's own arguments. Handy ones:

| Argument | Effect |
|---|---|
| `-v` | Verbose kernel output (already added by `boot-log=1`) |
| `keepsyms=1` | Keep kernel symbols (already in the base command line) |
| `debug=0x14e` | Early kernel print log + KDP bits (see `debug`) |

Example:

```ini
bootargs=launchd_log_serial=1
```

The older one-line `\gatehouse\bootargs` file is still read after the
`bootargs=` key. See [Boot Arguments](boot-arguments.md) for the full story.

## Service tuning

The co-located service is a separate Linux guest. The harness sets it up for
you, but these options are useful:

| Harness variable | Effect | Default |
|---|---|---|
| `SVC=1` | Adds `service=1` | on |
| `OCC=1` | Adds `overcommit=1` | on (time-share on core 0) |
| `SVC=0` | No `service=1` | XNU-only boot |
| `OCC=0` | No `overcommit=1`; service needs an extra vCPU | dedicated core |
| `SVCBOOTARGS="..."` | Extra kernel command-line options for the service guest | *(empty)* |

Service display and diagnostics options (put them in `SVCBOOTARGS`):

| Service option | Default | Meaning |
|---|---|---|
| `lantern_mode=WxH` | panel preferred mode | Pick this connector mode if available |
| `lantern_scale=fit\|stretch` | `fit` | Preserve aspect ratio with bars, or stretch to fill the scanout |
| `lantern_bg=RRGGBB` | `000000` | Colour of the letterbox/pillarbox bars |
| `service_counters=1` | off | Print the runtime counters in the background while the GPU consumer keeps running |
| `service_exact=...` | `pipeline_waits` | Override `REIMS_VGPU_EXACT` for software-rendering diagnostics (e.g. `all`) |

`svc-quantum` (default 2 ms) bounds how long the service can hold a borrowed
core. `0` makes it yield only at its own WFI after XNU is up — an advanced
knob.

!!! note "The old host process is legacy"

    `HOST=1` still starts the standalone `lantern-host` diagnostic path if you
    build it yourself, but `buildnrun` and the default harness use the
    co-located service.

## Shadow page tables (testing)

On a 4K-only CPU (`ID_AA64MMFR0_EL1.TGran16 == 0`), `shadow=auto` enables
Gatehouse's incremental 16K→4K shadow page tables for XNU. On a 16K-capable
CPU (including the QEMU reference target) the shadow path is skipped and no
MMU traps are armed. To exercise it on QEMU:

```ini
shadow=force
```

`shadow=off` disables it even on 4K-only hardware. Shadow traps apply only to
XNU, never to `lantern-service`.

## Complete example files

### Default reference config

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

### XNU-only diagnostic boot

Run `SVC=0 ./boot_lantern.sh` rather than putting `service=0` in
`config.txt`, because the harness manages that key when `SVC=1`.
