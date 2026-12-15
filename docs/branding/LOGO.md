# The HackintARM logo

A **pomegranate with a suspension bridge cut into it**.

- **The fruit** is the Hackintosh joke: the place where an apple would be,
  filled by a different fruit.
- **The bridge** is the project: HackintARM carries macOS across to hardware it
  was never meant to run on. It nods to macOS 27 "Golden Gate" and to the
  Gatehouse and Trestle layers.

There is one logo. The "small cut" is the same drawing with heavier lines, not
a different design.

## Which file to use

| Use | File |
|---|---|
| Anywhere, flat | `svg/mark-{black,white,cream}.svg` |
| 64 px and below | `svg/mark-small-{black,white,cream}.svg` |
| README header, docs | `svg/lockup-horizontal-*.svg` |
| Posters, narrow spaces | `svg/lockup-stacked-*.svg` |
| Avatar, project art | `glass/badge-{256,512,1024,2048}.png` |
| GitHub social preview | `glass/social-preview-1280x640.png` |
| Favicon, app icon | `icons/favicon.{svg,ico}`, `icons/icon-*.png` |
| Boot logo | `boot/boot-logo-{128,256,512}.png` (transparent, white) |
| Boot screen mock-ups | `boot/boot-screen-*.png` |
| Gatehouse | `bootloader/` |

All flat SVGs have transparent backgrounds.
`icons/icon-16.png` is drawn pixel by pixel; do not regenerate it by scaling.
`favicon.svg` uses the small cut, so browsers that prefer SVG will scale that
instead of the hand-drawn 16 px version in `favicon.ico`.

## Colours

| Name | Hex | Use |
|---|---|---|
| Ink | `#1C1512` | mark on light backgrounds |
| Husk | `#2B201B` | dark brand background, icon tile |
| Cream | `#FFF3DE` | mark on Husk |
| White / black | `#FFFFFF` / `#000000` | boot and firmware only |

## Rules

- Keep clear space around the mark of at least the height of the crown.
- The bridge is a cut-out: the background shows through. Do not fill it with a
  second colour.
- Do not rotate, stretch, outline or recolour parts of the mark.
- Use the glass badge only at 256 px or larger. Below that, use the flat mark.
- The wordmark is **HackintARM**, set in Inter Bold (SIL OFL) and converted to
  outlines, so no font is needed to display it.

## Bootloader variant

### Framebuffer

`gh_logo.c` and `gh_logo_data.h` draw the mark white on black, centred, on the
32-bit GOP framebuffer. The function clears the whole screen first.

1. Copy `gh_logo.c` and `gh_logo_data.h` into `gatehouse/src/`.
2. Add `src/gh_logo.c` to `SRCS` in `gatehouse/Makefile`.
3. Declare it in `gatehouse/include/gh.h`, after `struct gh_video`:

   ```c
   void gh_logo_draw(const struct gh_video *v);
   ```

4. In `gatehouse/src/main.c`, call it where `gop_video(&video)` succeeds
   (inside `if (cfg.boot_logo)`):

   ```c
   gh_logo_draw(&video);
   ```

With these steps and the serial banner below applied to a copy of the repository
at commit `3114e7f`, `make` in `gatehouse/` built `BOOTAA64.EFI`. The drawing
function was also run against a simulated framebuffer. The result has **not**
been booted in QEMU or on hardware.

### Serial console

`gh_logo_ascii.h` holds the mark as 7-bit ASCII (`banner.txt` is the plain-text
copy). To print it from `banner()` in `main.c`, include the header and add
`puts_(gh_logo_ascii);`.

### What this does not replace

With `boot-logo=1`, XNU draws its own Apple logo and progress bar after the
handoff. Gatehouse's logo shows only until then. Replacing XNU's logo needs a
separate kernel patch, which is not part of this set.

## Provenance

The mark and wordmark layouts were drawn for HackintARM. The glass badge and
social preview use a background rebuilt from a macOS 27 style image, which
appears to be Apple's artwork. Check that you are happy to publish it; the flat
files do not use it.
