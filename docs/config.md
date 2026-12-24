# Boot configuration (`config.txt`)

Gatehouse reads an optional plain-text file from the EFI System Partition,
next to the kernel:

```
\gatehouse\config.txt
```

It lets a boot be tuned without rebuilding the loader. An absent file, or a
key left commented out, uses the shipped default, so a machine without one
boots exactly as before.

## Format

One `key=value` per line. `#` starts a comment when it is the first
non-space character on the line or follows whitespace; a `#` inside a value
(such as `bootargs=foo#bar`) is kept as part of the value. Keys and the
`true/false`, `yes/no`, `on/off` and `1/0` forms of booleans are
case-insensitive. Unknown keys are ignored.

| Key | Default | Meaning |
|---|---|---|
| `bootargs` | *(empty)* | Extra kernel boot arguments, appended to Gatehouse's own. |
| `boot-log` | `1` | Show the kernel's early and regular boot log. `1` adds `-v kextlog=0xfff` and keeps the early `debug=` printing; `0` boots quiet. This is the OpenCore `-v` equivalent. Aliases: `verbose`, `boot_log`. |
| `boot-logo` | `0` | Ask for the Apple logo and progress bar by dropping `-noprogress`. See the note below. Aliases: `logo`, `boot_logo`. |
| `picker` | `1` | Show the graphical boot picker before booting macOS. `off` restores the direct-to-macOS boot. |
| `picker-timeout` | `10` | Auto-boot countdown in seconds. `0` waits for a choice. Any keyboard/pointer input cancels the countdown. Alias: `picker_timeout`. |
| `picker-icon` | `generic` | macOS entry artwork: `generic` (hard-drive or removable icon) or `version` (the auto-detected macOS version icon). The picker's Settings panel also changes this and saves it in `\gatehouse\picker.txt`. Alias: `picker_icon`. |
| `boot-chime` | `1` | Play `startup.wav` or `startup.mp3` from the ESP before booting macOS. Aliases: `boot_chime`, `chime`. |
| `chime-max` | `30` | Maximum startup-sound duration in seconds (also bounded by the decoder's buffer). Alias: `chime_max`. |
| `audio` | `auto` | Audio backend for the startup sound: `auto`, `hda`, `i2s`, `tdm` or `none`. `auto` uses the machine's I2S/TDM controller when it has one, otherwise PCI HDA. |
| `serial` | `3` | XNU `serial=` console mode: `0` none, `1` output, `2` input, `3` output+input. Only `3` exposes `hw.serialdebugmode` to launchd, so only `3` allows a serial shell. |
| `debug` | `0x14e` | `debug=` flags in hex. `0x14e` enables the early kernel print log plus the KDP bits; `0` silences it. |
| `service` | `0` | `1` boots the co-located lantern-service as a second EL1 guest beside XNU (see [`two-guest.md`](two-guest.md)). `boot_lantern.sh` stages the service files and turns this on by default (`SVC=1`). |
| `overcommit` | `0` | With `service=1`, `1` time-shares the service onto XNU's core 0 instead of reserving a dedicated core, so QEMU needs no extra vCPU and the service tree names `cpu@0`. `boot_lantern.sh` sets this by default (`OCC=1`). |
| `svc-quantum` | `2` | Maximum service slice in milliseconds before Gatehouse hands the core back to XNU. `0` disables the service-only timer once XNU is up, so the service yields only at its own WFI. Alias: `svc_quantum`. |
| `shadow` | `auto` | Incremental 16 KiB→4 KiB shadow page tables for XNU. `auto` enables them only on CPUs without 16 KiB stage-1 support (`ID_AA64MMFR0_EL1.TGran16 == 0`) and skips them entirely on 16K-capable CPUs. `force` enables them on a 16K-capable CPU for QEMU/testing; `off` disables them even on 4K-only hardware. `true`/`on` and `false`/`off` are accepted as `force`/`off`. Shadow traps apply only to XNU, never to the service guest. |

The template in [`gatehouse/config.txt`](../gatehouse/config.txt) documents each
key inline.

## Installing a config

`qemu/run.sh` stages a fresh ESP and installs `gatehouse/config.txt` as the
default. To change the config on an existing ESP without rebuilding it:

```sh
mcopy -o -i build/esp.img config.txt ::/gatehouse/config.txt
```

`boot_lantern.sh` accepts a per-boot override:

```sh
CONFIG=/path/to/config.txt CPUS=2 ./boot_lantern.sh
```

It copies that file to `\gatehouse\config.txt` before starting QEMU. With the
default `SVC=1`, it derives that copy from `CONFIG` (or the in-tree
`gatehouse/config.txt`) and adds `service=1` and, with `OCC=1`, `overcommit=1`.
With `SVC=0` and no `CONFIG`, the ESP keeps whatever config it already carries.

The older one-line `\gatehouse\bootargs` file is still read (after
`bootargs=`), so existing diagnostic workflows keep working.

## Boot picker and EFI chainloading

With `picker=1`, Gatehouse draws a macOS-style picker on the firmware's GOP
framebuffer. It lists every `\gatehouse\kernel` volume as a macOS entry and
every `*.efi` file under `\EFI` on the SimpleFileSystem volumes UEFI exposes as
a chainload target.

- Arrow keys / pointer select, **Enter** boots.
- **Hold E** while pressing a macOS entry (E then Enter/click) opens the
  one-shot boot-argument editor. The edited arguments apply to this boot only;
  `config.txt` is not rewritten.
- **Tab** moves to the Settings / Restart / Shut Down buttons.
- The Settings panel toggles the macOS version icon and the startup sound, and
  writes those two choices to `\gatehouse\picker.txt` (loaded after
  `config.txt`, so a saved choice wins).
- Chainloaded EFI images are loaded with `LoadImage`/`StartImage` before
  `ExitBootServices`; when an image returns, the picker reappears.

The picker uses `picker-icon=version` only after auto-detecting the macOS
version from `SystemVersion.plist` or the kernel collection's
`Darwin Kernel Version` string. The generic hard-drive/removable icon is the
default.

## Startup sound

`boot-chime=1` makes Gatehouse look for `\startup.wav` or `\startup.mp3`
(also under `\gatehouse`) on the selected ESP and play it after macOS is
selected, before the kernel load. Both formats are decoded to 48 kHz stereo
16-bit:

- WAV: PCM 8/16/24/32-bit and IEEE float 32/64-bit; mono or multichannel.
- MP3: decoded by minimp3 (vendored under `third_party/minimp3`, CC0).

Audio output is best-effort. `audio=auto` probes the machine's I2S/TDM
controller first when `machine.toml` has an `[audio]` block, then a PCI Intel
HDA controller. On QEMU/AAVMF add an HDA device and an audio backend:

```sh
QEMU_EXTRA="-audiodev wav,id=snd,path=/tmp/chime.wav \
  -device intel-hda -device hda-duplex,audiodev=snd" ./boot_lantern.sh
```

A machine without audio hardware logs `audio: no usable ...` and continues.
Startup sound is independent of the boot logo: the logo is still shown only
when macOS is the selection, and chainloaded EFI images never get it.

## Apple logo and progress bar

`boot-logo=1` asks XNU to draw its boot progress graphics. Gatehouse publishes
the firmware's Graphics Output Protocol (GOP) framebuffer in `boot_args.Video`
and drops `-noprogress`, so `PE_init_iokit()` has a real display size and
framebuffer instead of asserting on a zero one. If the firmware exposes no GOP,
Gatehouse logs `boot-logo: no GOP framebuffer; keeping -noprogress` and the
boot is unchanged.

`-display none` has no display device, so QEMU's EDK2 provides no GOP. Give it
one explicitly when you want the logo:

```sh
QEMU_EXTRA="-device ramfb" CPUS=2 ./boot_lantern.sh
```

(With `-display none` the framebuffer is still drawn but not shown; add a QEMU
display, or run on real hardware, to see it.) The switch is independent of
`boot-log`: both can be on at once.