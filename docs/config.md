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

One `key=value` per line. `#` starts a comment. Keys and the `true/false`,
`yes/no`, `on/off` and `1/0` forms of booleans are case-insensitive.
Unknown keys are ignored.

| Key | Default | Meaning |
|---|---|---|
| `bootargs` | *(empty)* | Extra kernel boot arguments, appended to Gatehouse's own. |
| `boot-log` | `1` | Show the kernel's early and regular boot log. `1` adds `-v kextlog=0xfff` and keeps the early `debug=` printing; `0` boots quiet. This is the OpenCore `-v` equivalent. Aliases: `verbose`, `boot_log`. |
| `boot-logo` | `0` | Ask for the Apple logo and progress bar by dropping `-noprogress`. See the note below. Aliases: `logo`, `boot_logo`. |
| `serial` | `3` | XNU `serial=` console mode: `0` none, `1` output, `2` input, `3` output+input. Only `3` exposes `hw.serialdebugmode` to launchd, so only `3` allows a serial shell. |
| `debug` | `0x14e` | `debug=` flags in hex. `0x14e` enables the early kernel print log plus the KDP bits; `0` silences it. |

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

It copies that file to `\gatehouse\config.txt` before starting QEMU. Without
`CONFIG` the ESP keeps whatever config it already carries.

The older one-line `\gatehouse\bootargs` file is still read (after
`bootargs=`), so existing diagnostic workflows keep working.

## Apple logo and progress bar

`boot-logo=1` removes `-noprogress`, which `PE_init_iokit()` uses to decide
whether to draw the boot progress bar. Drawing it also needs a Video geometry
in `boot_args`; Gatehouse does not publish one yet (the bring-up machine has no
boot framebuffer), so with `boot-logo=1` the kernel can take the
`assert(*delta >= 0)` trap in `PE_init_iokit()`. The default of `0` avoids it.

The knob is wired and ready: once a boot framebuffer (Video geometry / a
`AAPL,boot-display` node) is published, `boot-logo=1` is the switch that turns
the logo and progress bar on, independently of the boot log above it. Both can
be on at once.