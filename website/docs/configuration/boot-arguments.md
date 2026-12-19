# Boot Arguments

HackintARM does not make you hand-write a giant boot-argument string. Gatehouse
composes the XNU command line from a small set of platform essentials, the
values in `config.txt`, and the machine description. This page explains the
pieces and how to extend them safely.

## The composed command line

Gatehouse starts with the VMApple essentials:

```text
keepsyms=1 exe_boothash_salt=0 -ignore_dpa
```

It then adds, in order:

1. **`debug=`** — when `boot-log=1` or `debug=` is explicitly set:
   `debug=0x14e` by default (or your `debug` value).
2. **Verbose logging** — when `boot-log=1`: `-v kextlog=0xfff`.
3. **Boot graphics** — when `boot-logo=0`: `-noprogress`. When `boot-logo=1`
   and a GOP framebuffer exists, `-noprogress` is dropped so the Apple logo and
   progress bar can draw.
4. **Serial console** — `serial=3` by default (`0`–`3` from `config.txt`).
5. **CPU count** — `cpus=N`, matching the machine's `/cpus` count / QEMU
   `-smp`.
6. **FIPS mode** — `fips_mode=4`, unless your `bootargs` already mentions
   `fips_mode=`.
7. **Your `bootargs`** — appended verbatim from `config.txt`.
8. **The legacy `\gatehouse\bootargs` file** — appended after that if present.

So a default boot produces something close to:

```text
keepsyms=1 exe_boothash_salt=0 -ignore_dpa debug=0x14e -v kextlog=0xfff serial=3 cpus=6 fips_mode=4
```

(plus `-noprogress` when the boot logo is off or no GOP exists).

The serial log prints the effective config near the start, and launchd logs
the final `boot-args` value later. Search `build/run/serial-latest.log` for
`config.txt` and `boot-args =`.

## Common flags

| Flag | Where it comes from | Purpose |
|---|---|---|
| `keepsyms=1` | Gatehouse base | Keep kernel symbols for debugging |
| `exe_boothash_salt=0` | Gatehouse base | VMApple boot hash salt |
| `-ignore_dpa` | Gatehouse base | Ignore the DPA requirement |
| `debug=0x14e` | `debug` / `boot-log` | Enable early kernel print log + KDP bits |
| `-v` | `boot-log=1` | Verbose kernel output |
| `kextlog=0xfff` | `boot-log=1` | Per-kext verbose logging |
| `-noprogress` | `boot-logo=0` or no GOP | Disable XNU boot progress graphics |
| `serial=0..3` | `serial` | XNU serial console: 0 none, 1 out, 2 in, 3 out+in |
| `cpus=N` | ADT / QEMU vCPU count | Number of CPUs XNU publishes |
| `fips_mode=4` | Gatehouse default | VMApple platform requirement |

!!! note "`serial=3` and launchd"

    `serial=3` is output+input and is what makes `hw.serialdebugmode` available
    to launchd. If you set `serial=0`, the serial console is quieter and serial
    debugging tools are not exposed.

## Adding custom arguments

Put extra arguments on the `bootargs=` line in `config.txt`:

```ini
bootargs=launchd_log_serial=1
```

They are appended verbatim after Gatehouse's own arguments. Keep the line
under the 255-character limit.

To disable verbose logging and boot quietly:

```ini
boot-log=0
debug=0
serial=0
```

To show the Apple logo and progress bar:

```ini
boot-logo=1
```

!!! tip "Boot logo needs a GOP"

    If the firmware exposes no GOP framebuffer (for example QEMU `-display
    none` without a display device), Gatehouse logs:

    ```text
    boot-logo: no GOP framebuffer; keeping -noprogress
    ```

    and continues safely. Add `QEMU_EXTRA="-device ramfb"` when you want a
    framebuffer in a headless test.

## Service guest arguments

The co-located `lantern-service` is a separate Linux guest. Gatehouse builds
its command line from the machine description and the harness, for example:

```text
console=ttyAMA0,115200 earlycon=pl011,0x09000000 rdinit=/init loglevel=7 lantern_mailbox=1
```

Those arguments belong to the service guest and are not configured through
XNU's `bootargs`. `boot_lantern.sh` stages the service kernel, initramfs and
device tree and adds `service=1` / `overcommit=1` to the ESP config for the
boot.

## Legacy bootargs file

The older one-line file `\gatehouse\bootargs` on the ESP is still read and
appended after `bootargs=`. It exists for compatibility with earlier
diagnostic workflows; prefer `bootargs=` in `config.txt`.

## Troubleshooting the command line

- **Log says `boot-logo: no GOP framebuffer`** — no display device/GOP; use a
  display or `QEMU_EXTRA="-device ramfb"`.
- **Serial log is empty/quiet** — check `serial`, `boot-log` and `debug` in the
  config and verify the ESP copy with `mcopy`.
- **Wrong CPU count / panic about redistributors** — the ADT `/cpus` count must
  match QEMU's `-smp`. Use `run.cpus` or `CPUS=` rather than editing `cpus`
  separately.
- **`-v` not visible** — make sure you are looking at the serial log, not only
  the QEMU window: `tail -f build/run/serial-latest.log`.
