#!/usr/bin/env python3
"""Enforce the on-disk size gates in machines/<target>/budget.json.

Usage:
  ci/check-sizes.py --target rk3588 \
      --kernel build/Image --rootfs build/initramfs.cpio.gz \
      --icd build/libvulkan_panvk.so --total build/service.img

A size over the "hard" value fails the build. A size over the "target" value
warns, so creep is visible before it becomes a failure. Missing paths are
skipped, which lets CI run the check as soon as each artifact exists.
"""

import argparse
import json
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def mib(path: str) -> float:
    return os.path.getsize(path) / (1024.0 * 1024.0)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--target", required=True)
    ap.add_argument("--kernel")
    ap.add_argument("--rootfs")
    ap.add_argument("--icd")
    ap.add_argument("--total")
    args = ap.parse_args()

    budget_path = os.path.join(ROOT, "machines", args.target, "budget.json")
    with open(budget_path, "r", encoding="utf-8") as f:
        budget = json.load(f)["sizes_mib"]

    artifacts = {
        "kernel": args.kernel,
        "rootfs": args.rootfs,
        "vulkan_icd": args.icd,
        "total_disk": args.total,
    }

    failed = warned = checked = 0
    for name, path in artifacts.items():
        if not path or not os.path.exists(path):
            continue
        checked += 1
        size = mib(path)
        gate = budget[name]
        hard = float(gate["hard"])
        target = float(gate["target"])
        state = "ok"
        if size > hard:
            state = "FAIL"
            failed += 1
        elif size > target:
            state = "warn"
            warned += 1
        print(f"{state:4} {args.target}/{name}: {size:.2f} MiB "
              f"(target {target:g}, hard {hard:g})  {path}")

    if checked == 0:
        print(f"{args.target}: no artifacts supplied; nothing checked", file=sys.stderr)
    if failed:
        print(f"{args.target}: {failed} hard size gate(s) exceeded", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())