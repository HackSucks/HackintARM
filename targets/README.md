# Per-target service configuration

Each directory is one bare-metal target for the co-located GPU service
(mini Linux + musl + Mesa + reims-vgpu). The service is built from
`tinyconfig` plus the target's `kernel.fragment`; nothing accumulates in a
shared defconfig.

```
targets/<target>/
  kernel.fragment   # merged onto tinyconfig with merge_config.sh
  mesa.json         # exactly one Vulkan driver; all other ICDs removed
  budget.json       # size and runtime gates checked by CI
```

Build:

```sh
make tinyconfig
scripts/kconfig/merge_config.sh -m .config targets/$TARGET/kernel.fragment
make olddefconfig
make -j"$(nproc)"
```

`budget.json` is authoritative. `ci/check-sizes.py` enforces the on-disk size
gates; the runtime gates (idle wakeups, RSS, frame-submit p99) are measured by
the service's counter page and checked by the boot harness. The four-core rule
is part of the design: the service is one vCPU, not pinned, woken by a doorbell
and asleep in `WFI` otherwise.