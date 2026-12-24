# Boot Arguments

You don't have to hand-write XNU's command line. Gatehouse assembles it from a
few platform essentials, your `config.txt`, and the machine description. This
page shows what goes in and how to add your own bits safely.

## What Gatehouse builds

It starts with the VMApple essentials:

```text
keepsyms=1 exe_boothash_salt=0 -ignore_dpa
```

Then adds, in order:

1. **`debug=`** when `boot-log=1` or `debug=` is set (`debug=0x14e` by default).
2. **Verbose logging** when `boot-log=1`: `-v kextlog=0xfff`.
3. **Boot graphics**: `-noprogress` when `boot-logo=0`; with `boot-logo=1`
   and a GOP framebuffer, `-noprogress` is dropped so the Apple logo/progress
   bar can draw.
4. **Serial console**: `serial=3` by default (`0`–`3` in `config.txt`).
5. **CPU count**: `cpus=N`, matching the ADT and QEMU `-smp`.
6. **FIPS mode**: `fips_mode=4`, unless your `bootargs` already has one.
7. **Your `bootargs`** from `config.txt`, verbatim.
8. **The legacy `\gatehouse\bootargs` file**, if present.

A default boot looks roughly like:

```text
keepsyms=1 exe_boothash_salt=0 -ignore_dpa debug=0x14e -v kextlog=0xfff serial=3 cpus=6 fips_mode=4
```

(plus `-noprogress` when the boot logo is off or there's no GOP).

The serial log prints the effective config near the start, and launchd logs
the final `boot-args` later. Search `build/run/serial-latest.log` for
`config.txt` and `boot-args =`.

## Common flags

| Flag | Comes from | Why |
|---|---|---|
| `keepsyms=1` | Gatehouse base | Keep kernel symbols for debugging |
| `exe_boothash_salt=0` | Gatehouse base | VMApple boot hash salt |
| `-ignore_dpa` | Gatehouse base | Ignore the DPA requirement |
| `debug=0x14e` | `debug` / `boot-log` | Early kernel print log + KDP bits |
| `-v` | `boot-log=1` | Verbose kernel output |
| `kextlog=0xfff` | `boot-log=1` | Per-kext verbose logging |
| `-noprogress` | `boot-logo=0` or no GOP | Disable XNU boot progress graphics |
| `serial=0..3` | `serial` | XNU serial console: 0 none, 1 out, 2 in, 3 out+in |
| `cpus=N` | ADT / QEMU vCPU count | CPUs XNU publishes |
| `fips_mode=4` | Gatehouse default | VMApple platform requirement |

!!! note "`serial=3` and launchd"

    `serial=3` is output+input and exposes `hw.serialdebugmode` to launchd.
    With `serial=0` the console is quieter and serial debugging tools aren't
    exposed.

## Adding custom arguments

Put extra arguments on `bootargs=` in `config.txt`:

```ini
bootargs=launchd_log_serial=1
```

They're appended verbatim after Gatehouse's own args. Keep the line under the
255-character limit.

Quiet boot:

```ini
boot-log=0
debug=0
serial=0
```

Logo on:

```ini
boot-logo=1
```

!!! tip "Boot logo needs a GOP"

    No GOP framebuffer (e.g. `-display none` without a display device)? The
    log says:

    ```text
    boot-logo: no GOP framebuffer; keeping -noprogress
    ```

    and boot continues. Add `QEMU_EXTRA="-device ramfb"` if you want a
    framebuffer in a headless test.

## Service guest arguments

`lantern-service` is its own Linux guest. Gatehouse builds its command line
from the machine description and harness, e.g.:

```text
console=ttyAMA0,115200 earlycon=pl011,0x09000000 rdinit=/init loglevel=7 lantern_mailbox=1 lantern_mode=1280x720
```

Those are service arguments, not XNU's `bootargs`. `boot_lantern.sh` stages the
service files and adds `service=1` / `overcommit=1` to the ESP config.

Useful extra service options (`SVCBOOTARGS="..."`):

```bash
SVCBOOTARGS="lantern_scale=stretch lantern_bg=202020 service_counters=1" ./boot_lantern.sh
```

`lantern_scale=fit` (default) keeps the aspect ratio with letterbox bars;
`stretch` fills the scanout. `lantern_bg=RRGGBB` colours the bars.

## Legacy bootargs file

The old one-line `\gatehouse\bootargs` file is still read after `bootargs=`.
It exists for old diagnostic workflows; prefer `bootargs=` in `config.txt`.

## Quick fixes

- **`boot-logo: no GOP framebuffer`** — no display/GOP; use a display or
  `QEMU_EXTRA="-device ramfb"`.
- **Serial log quiet** — check `serial`, `boot-log`, `debug`, and verify the
  ESP copy with `mcopy`.
- **CPU count panic / redistributor mismatch** — ADT `/cpus` must match QEMU
  `-smp`. Use `run.cpus` or `CPUS=`, don't edit `cpus=` separately.
- **Can't see `-v` output** — look at the serial log, not just the QEMU window:
  `tail -f build/run/serial-latest.log`.
