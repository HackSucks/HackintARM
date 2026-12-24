# Lantern host transport (legacy)

> **Legacy/diagnostic only.** The supported path is the co-located Linux
> `lantern-service` (`service/`), which owns the GPU and KMS scanout inside the
> same QEMU machine. `lantern/host` is kept for old bring-up experiments and
> for `lantern-probe`; `buildnrun` does not build or use it.

`lantern/host/consumer.c` is the optional host-process transport (`HOST=1` in
`boot_lantern.sh`). It maps the guest's file-backed RAM, forwards the two
Lantern MMIO windows into reims-vgpu, and presents the resulting display. The
default boot path is the co-located Linux service (`HOST=0`); both transports
share the same guest contract and reims-vgpu core.

`lantern-probe` is a smaller smoke test for the pinned reims-vgpu C API. It
creates the GPU and IOSurface devices over a file-backed RAM range, prints their
initial register values, and releases them cleanly. It does not connect to
QEMU.

Build the host reims-vgpu library from the vendored fork:

```sh
cd third_party/reims-vgpu
cargo xtask dist --platform vulkan --out ../../build/reims-dist-2
```

Then build the host transport and probe:

```sh
make -C lantern/host \
  PKG_CONFIG_PATH="$PWD/build/reims-dist-2/lib/pkgconfig"
LD_LIBRARY_PATH="$PWD/build/reims-dist-2/lib" \
  ./lantern/host/lantern-probe
```

By default the probe creates and removes a 64 MiB temporary RAM file. To use an
existing file-backed guest RAM image, pass its path and mapped size:

```sh
LD_LIBRARY_PATH="$PWD/build/reims-dist-2/lib" \
  ./lantern/host/lantern-probe \
  --ram-file /path/to/guest-ram --ram-size 8589934592
```

The caller must ensure the file represents the same physical range and offset as
the guest's RAM. The probe does not initialize or clear an existing file.