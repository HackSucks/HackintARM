# The macOS VMApple restore image

Everything Gatehouse loads comes out of Apple's restore image (IPSW). This file
records which releases we use, why, and what is inside them, so the mapping does
not have to be re-derived.

## Identity

The known-good boot releases are **macOS 27.0**, build **26A428** (Darwin
27.0.0, `xnu-13432.1.9~1`), and **macOS 27.3**, build **26C62** (Darwin 27.3.0,
`xnu-13432.61.2~6`):

| | |
|---|---|
| release | macOS 27.3 (current newest tested) |
| build | 26C62 (Darwin 27.3.0, `xnu-13432.61.2~6/RELEASE_ARM64_VMAPPLE`) |
| device class | `vma2macosap` (`VirtualMac2,1`, "Apple Virtual Machine 1") |
| URL | `https://updates.cdn-apple.com/2026FallFCS/4686dae0-e307-41d0-91de-505318423d84/UniversalMac_27.3_26C62_Restore.ipsw` |
| size | 25,967,679,363 bytes, 1801 members |

The 27.3 IPSW has been extracted and assembled with the version-independent
path below and boots on QEMU through `launchd` and early multi-user boot. The
loader resolves kernel fixups from the collection's per-slice `LC_SYMTAB`
tables (with instruction-shape and pattern validation) and the QEMU kernel
patch is located by instruction encoding, so neither release needs hardcoded
kernel offsets.

`BuildManifest.plist` (extracted with `tools/ipsw_extract.py`) carries the
`vma2macosap` identity for the release. `tools/bnr/members.py` turns it into the
member list the BNR prepare step uses; `tools/bnr/ipsw_resolve.py` can list
firmware and pick the newest by default.

## New macOS releases

Gatehouse and the build tools are meant to move to a new VMApple release
without editing kernel-specific addresses:

- **BNR** resolves the newest `VirtualMac2,1` firmware on ipsw.me by default;
  leave the build field empty, or pass `-s prepare.build=<buildid>` to pin one.
- **Member names** come from that release's `BuildManifest.plist` through
  `tools/bnr/members.py`; `043-...` and `141-...` names are not hardcoded.
- **Gatehouse patches** in `gatehouse/src/patch.c` resolve their targets from
  the collection's `LC_SYMTAB` symbols, then validate the instruction shape
  (with code/string patterns where no symbol exists). The boot log prints a
  count for each fixup; a zero count on a new release means a locator needs
  updating, not that a hardcoded address needs bumping.
- **The QEMU AMX/impl-state `mrs` patch** in `tools/patch_kernel.py` finds the
  six-instruction system-register sequence by encoding, not by virtual address.
- **The panic region** is placed from the loaded kernel/boot-data layout (with
  the old 88 MiB offset as a floor), so a larger kernel collection does not
  collide with it.
- **Kexts** are linked against sampled symbols from the kernel collection you
  are booting; rebuild them (`KC=/path/to/kernel.kc`) when testing a new build.

When a new release fails to boot, start with the Gatehouse patch counts and the
serial log. If a fixup reports zero, compare the relevant function in the new
kernel collection and adjust its locator in `patch.c`. Keep the pattern checks:
a locator that does not match must leave the kernel alone rather than patch the
wrong instruction.

## Members we use

Apple ships the archive as a zip64 with a ~169 KiB central directory near the
end, so a member can be pulled with a handful of HTTP Range requests instead of
downloading 25 GiB. `tools/ipsw_extract.py` does this; it streams large members
straight to disk, validates every Range response, and resumes a partial stored
member on a re-run. `tools/bnr/prepare.sh` moves each output into place only
after it is complete, so an interrupted fetch/decrypt/extract resumes cleanly.

| member | size | role |
|---|---|---|
| `kernelcache.release.vma2` | ~22 MiB | the kernel collection (XNU + prelinked kexts) gatehouse loads |
| `BuildManifest.plist` | 31 MiB | identity/member table |
| `043-70867-635.dmg.aea` | 11.27 GiB | **the root volume** (`OS`), AEA profile 1 (decryptable — see below) |
| `Firmware/043-70867-635.dmg.aea.trustcache` | 441,049 B | **the root volume's static trust cache** (IMG4 `trst`, see below) |
| `094-86031-269.dmg` | 7.71 GiB | `Cryptex1,RosettaOS` — plain raw APFS image |
| `043-70637-685.dmg` | 54 MiB | `Cryptex1,AppOS` — plain raw APFS image |
| `043-70833-682.dmg` | 373 MiB | `RestoreRamDisk` — IM4P-wrapped payload |
| `043-70842-681.dmg` | 386 MiB | IM4P-wrapped payload |
| `022-20292-673.dmg.aea` | 1.31 GiB | `BaseSystem` (recovery), AEA |
| `043-70701-646.dmg.aea` | 2.42 GiB | `Cryptex1,SystemOS`, AEA |

`tools/grab_vmapple_rootfs.sh` fetches the root volume together with the plain
images into a destination directory (default `/mnt/windows2/vmapple-rootfs`).

Note that several manifest entries point at `*.dmg` names whose contents are not
UDIF disk images:

* the plain ones with an `NXSB` superblock at offset 32 are **raw APFS
  containers** (they can be walked directly, no `hdiutil`);
* the ones beginning `30 84 .. .. 00 15 16 04 49 4d 34 50` (`IM4P`) are
  **IMG4 payloads** and must be unwrapped first (`tools/im4p_extract.py`).

## The root volume is an encrypted APFS image

`043-70867-635.dmg.aea` is an **AEA** (Apple Encrypted Archive), profile 1
(AES-CTR + HMAC-SHA256, no signature). It is the only copy of the root volume:
the manifest has no plain DMG of `OS`, and the plain members above are the
restore ramdisk and the cryptexes, not the root.

The archive is **not device-bound**, so it can be decrypted here. Its auth data
carries the key-delivery parameters:

```
com.apple.wkms.url          https://wkms.sd.apple.com
com.apple.wkms.auth-data    <base64>
com.apple.wkms.fcs-response {"enc-request": <HPKE enc>, "wrapped-key": <HPKE ct>}
com.apple.wkms.fcs-key-url  https://wkms-public.apple.com/fcs-keys/<id>= ->
                            https://fcs-keys-pub-prod.cdn-apple.com/fcs-keys/<id>=
```

The key URL is a public PEM (a P-256 private key on Apple's CDN). The 32-byte
symmetric key is HPKE-sealed (`DHKEM(P-256, HKDF-SHA256)` + `HKDF-SHA256` +
`AES-256-GCM`, RFC 9180 base mode) to it, so decrypting needs only that fetch —
no device, no personalisation:

`tools/aea_decrypt.py --fcs` does this and streams the AEA out of the IPSW while
decrypting it, so the encrypted copy is never written to disk. It checkpoints
after each completed cluster (in a sidecar `.state` file) and resumes from the
last verified cluster after an interruption; `--no-resume` starts over.

What comes out is **not** a UDIF `.dmg` but a **raw APFS container** — which is
exactly the raw block-device image macOS wants (`NXSB`, 4 KiB blocks):

```
profile          1 (symmetric)
inner size       14,189,330,432 bytes (13.21 GiB)
segment size     1 MiB, 256 segments/cluster, 53 clusters
compression      LZFSE
checksum         SHA-256
```

Decrypting needs a Python with `cryptography` and an LZFSE decoder (`lzfse`,
or `liblzfse.so`).  `./buildnrun` creates a private venv for these when the
system Python lacks them; for a manual extraction:

```sh
python3 -m venv .venv && .venv/bin/pip install cryptography lzfse
PYTHON=.venv/bin/python tools/grab_vmapple_rootfs.sh /mnt/windows2/vmapple-rootfs
```

`Cryptex1,SystemOS` (2.42 GiB) and `BaseSystem` (1.31 GiB) are AEA of the same
shape and decrypt the same way; the two plain APFS cryptexes are the pieces of
the root filesystem Apple mounts into place at boot.

## The static trust cache

Every disk image in the restore image has a matching `Firmware/<name>.trustcache`
member (441,049 bytes for the root volume, 23,411 for the restore ramdisk, ...).
It is the set of cdhashes the boot chain is willing to treat as **platform
binaries**, and macOS 27 refuses to execute `launchd` without it:

```
AMFI: /sbin/launchd: Rejecting signature, binary has platform identifier but
      is not in the trustcache
AMFI: hook..execve() killing init (pid 1): Attempt to execute completely
      unsigned code (must be at least ad-hoc signed).
```

(`amfi_get_out_of_my_way=1` does not relax this on 26A428; the platform-identifier
policy is not boot-arg controlled.)

The member is not a raw structure but an **IMG4** wrapper, which is what iBoot
verifies and then hands over as a payload:

```
30 83 06ba d4           SEQ
  16 04 "IM4P"          16 04 "trst"          16 01 "1"
  04 83 06ba c0         OCTET STRING (441,024 bytes)
    02 00 00 00         version 2
    26 49 6f 5f ...     uuid[16]
    c7 47 00 00         count = 18,375
    ...                 18,375 entries of 24 bytes (24 + 18375*24 = 441,024)
```

XNU finds it through the device tree, exactly where iBoot puts it:

* `/chosen/memory-map/TrustCache` -- a **16-byte** property, `(base, length)`,
  the physical region holding the payload. `kern_trustcache.c` checks the
  property size (`Unexpected /chosen/memory-map/TrustCache property size %u !=
  %zu`), range-checks the region and copies the entries out. The authentic
  static tree has only zeroed `MemoryMapReserved-N` placeholders; the named
  entries are iBoot runtime additions, so a loader that plays iBoot has to add
  this one itself.
* `/osenvironments/<env>/amfi-allows-trust-cache-load` selects whether
  *additional* (loadable) trust caches may be loaded later; it does not
  substitute for the static one.

## Extracting

```sh
# pick the newest VirtualMac2,1 firmware (or pass --build 26C62)
URL=$(python3 tools/bnr/ipsw_resolve.py --device VirtualMac2,1)

# list members (optionally filtered)
python3 tools/ipsw_extract.py --url "$URL" --list --match .dmg

# pull one member to a path
python3 tools/ipsw_extract.py --url "$URL" --extract BuildManifest.plist --out /tmp/BM.plist

# the kernel collection
python3 tools/ipsw_extract.py --url "$URL" \
    --extract kernelcache.release.vma2 --out kernel/kernelcache.release.vma2

# the root volume (decrypted) plus the plain images
PYTHON=.venv/bin/python tools/grab_vmapple_rootfs.sh /mnt/windows2/vmapple-rootfs

# just look at the root volume's header, without downloading the whole thing
.venv/bin/python tools/aea_decrypt.py --url "$URL" --info
```

The BNR prepare step reads the member names from the release's
`BuildManifest.plist` instead of hardcoding `043-...`/`141-...` filenames.
The wizard's first step installs the decoders into `build/bnr/venv` when the
system Python lacks them, and builds the Linux service and reims-vgpu library
before the IPSW step:

```sh
./buildnrun
# or, for a specific build:
./buildnrun -s prepare.build=26C62
```


## The restore ramdisk (`rdsk`)

A restore boot hands XNU two things instead of one: the kernel collection and a
ramdisk.  QEMU's launcher stages the second one behind `RAMDISK=`:

```sh
RAMDISK=/mnt/windows2/restoreramdisk.dmg qemu/run.sh
```

`RAMDISK` is the member as shipped (an IMG4 object with the payload in
`rdsk`); Gatehouse unwraps it, copies the payload into the boot window, and
publishes it the way iBoot does:

* `\gatehouse\ramdisk` -- the IMG4 object.  Only the `rdsk` payload is used.
* `/chosen/memory-map/RAMDisk` -- `{ paddr, length }`.  `IOKitBSDInit` turns
  that into `/dev/md0` before the root device is chosen.
* the command line gains ` rd=md0 -s`.  `rd` names the root device
  (`bsd_rooted_ramdisk()` in `bsd/kern/bsd_init.c`), and `-s` asks the
  ramdisk's `launchd` for a single-user shell on `/dev/console`.

The payload has to live inside the same window as the kernel, because
`arm_vm_physmap_init()` maps `[end_kern, topOfKernelData)` once (device tree,
ramdisk, boot args) and never returns it to the VM allocator.  It is placed
above the panic log, so `topOfKernelData` grows by the ramdisk's size; anything
outside that window is free memory the allocator will hand out from under the
guest.

### Its trust cache is a different IMG4 type

A trust cache module is a `trust_cache_offsets_t` (`u32 num_caches`, then one
`u32` offset per module, offsets relative to the container base).  Each module
is `{ u32 version; uuid_t uuid; u32 num_entries; }` followed by the entries --
22 bytes each at version 1, 24 at version 2.

The wrapper around it is not always `trst`:

| file | IMG4 type | version | entries |
| --- | --- | --- | --- |
| `kernel/trustcache.release.vma2` | `trst` | 2 | 18375 |
| `kernel/ramdisk.trustcache` | `rtsc` | 1 | 1062 |

Only the first module becomes the static trust cache; module 1 is a second
static cache only under `CONFIG_SECOND_STATIC_TRUST_CACHE` with
`allowSecondStaticTC`, and is otherwise skipped as an engineering cache.  So
the module matching the intended root device goes first -- the ramdisk's cache
when `rd=md0`, the platform's otherwise.  Stage the ramdisk's as
`\gatehouse\ramdisktc`.
