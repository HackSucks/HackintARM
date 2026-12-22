#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Resolve a VirtualMac2,1 IPSW URL from the ipsw.me API.

ipsw.me reports VirtualMac firmware as unsigned even for the current release
(the VM platform does not use the normal signing window), so this deliberately
does not filter on `signed`.  Pinning --build selects the known-good build
instead.
"""

import argparse
import json
import sys
import time
import urllib.request

API = "https://api.ipsw.me/v4/device/%s?type=ipsw"


def firmware(device):
    last = None
    for attempt in range(5):
        try:
            with urllib.request.urlopen(API % device, timeout=60) as r:
                data = json.load(r)
            return data.get("firmwares", [])
        except Exception as e:  # noqa: BLE001
            last = e
            time.sleep(min(2 ** attempt, 10))
    sys.exit("%s: could not reach ipsw.me: %s" % (device, last))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--device", default="VirtualMac2,1")
    ap.add_argument("--build", default=None,
                    help="build id to select (e.g. 26C62); default newest")
    ap.add_argument("--list", action="store_true",
                    help="print every firmware, newest first")
    ap.add_argument("--out", default=None,
                    help="write the selected URL to this file")
    args = ap.parse_args()

    items = firmware(args.device)
    if not items:
        sys.exit("%s: ipsw.me returned no firmware" % args.device)

    if args.list:
        for f in items:
            print("%-10s %-10s %-8s %s" % (
                f.get("version", "?"), f.get("buildid", "?"),
                "signed" if f.get("signed") else "unsigned", f.get("url")))
        return

    pick = None
    if args.build:
        pick = next((f for f in items if f.get("buildid") == args.build), None)
        if pick is None:
            have = ", ".join(f.get("buildid", "?") for f in items[:8])
            sys.exit("%s: no firmware with build %s (have: %s)"
                     % (args.device, args.build, have))
    else:
        pick = items[0]

    url = pick.get("url")
    if not url:
        sys.exit("%s: selected firmware has no URL" % args.device)
    if args.out:
        with open(args.out, "w") as f:
            f.write(url + "\n")
    print(url)


if __name__ == "__main__":
    main()