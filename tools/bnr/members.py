#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Emit the VMApple IPSW member map from BuildManifest.plist.

The build identity is selected by DeviceClass == vma2macosap (VirtualMac2,1).
The output is a shell fragment of NAME=value lines, sourced by prepare.sh.
"""

import plistlib
import sys

# BuildManifest key -> shell variable.  Missing keys are simply skipped.
WANT = [
    ("OS", "OS"),
    ("StaticTrustCache", "STATIC_TRUSTCACHE"),
    ("SystemVolume", "SYSTEM_VOLUME"),
    ("KernelCache", "KERNELCACHE"),
    ("Ap,SystemVolumeCanonicalMetadata", "MTREE"),
    ("BaseSystem", "BASESYSTEM"),
    ("Ap,BaseSystemTrustCache", "BASESYSTEM_TRUSTCACHE"),
    ("BaseSystemVolume", "BASESYSTEM_VOLUME"),
    ("Cryptex1,SystemOS", "SYSTEMOS"),
    ("Cryptex1,SystemTrustCache", "SYSTEMOS_TRUSTCACHE"),
    ("Cryptex1,SystemVolume", "SYSTEMOS_VOLUME"),
    ("Cryptex1,AppOS", "APPOS"),
    ("Cryptex1,AppTrustCache", "APP_TRUSTCACHE"),
    ("Cryptex1,AppVolume", "APP_VOLUME"),
    ("Cryptex1,RosettaOS", "ROSETTAOS"),
    ("Cryptex1,RosettaTrustCache", "ROSETTA_TRUSTCACHE"),
    ("Cryptex1,RosettaVolume", "ROSETTA_VOLUME"),
    ("Ap,ExclaveOS", "EXCLAVEOS"),
    ("Ap,ExclaveOSTrustCache", "EXCLAVEOS_TRUSTCACHE"),
    ("Ap,ExclaveOSVolume", "EXCLAVEOS_VOLUME"),
]


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: members.py BuildManifest.plist")
    with open(sys.argv[1], "rb") as f:
        m = plistlib.load(f)

    ident = None
    for bi in m.get("BuildIdentities", []):
        if bi.get("Info", {}).get("DeviceClass") == "vma2macosap":
            ident = bi
            break
    if ident is None:
        sys.exit("BuildManifest.plist: no vma2macosap (VirtualMac2,1) identity")

    man = ident.get("Manifest", {})
    for key, var in WANT:
        entry = man.get(key)
        if not entry:
            continue
        path = entry.get("Info", {}).get("Path")
        if path:
            print("%s=%s" % (var, path))

    print("BUILD=%s" % (m.get("ProductBuildVersion") or ""))
    print("VERSION=%s" % (m.get("ProductVersion") or ""))
    print("DEVICECLASS=vma2macosap")


if __name__ == "__main__":
    main()