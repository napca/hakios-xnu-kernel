# POCO F1 native firmware-read result — 2026-12-07

**One storage-only hardware probe passed on POCO F1 (`beryllium`), serial
`8b4b2f9a`.** All four saved `oops` slots contain the new isolation marker and
the same successful seven-file result. This clears a native-storage prerequisite;
it does **not** establish working Wi-Fi, remoteproc startup, authenticated
firmware, safe radio-reserved RAM, or GPU completion/rendering.

## Boot and evidence identity

The owner explicitly authorized one assistant-run temporary RAM boot through
the OpenCore CLI, using a separate complete copied EFI:

```sh
./opencore -s 8b4b2f9a boot /tmp/opencode/firmware-storage.UquLiu/hardware-prefix512.m4dnr_3e/EFI --secs 300
```

No partition was flashed, no unlock was performed, and no forced host reset or
second round was needed. The 40-second gap, `-v`, framebuffer 1080×2246,
`Misc.Debug.ReturnAfter=0`, and exactly one `loader_return_after=300` were retained.
The CLI's actual packed image was checked before confirmation, including the
small 4-MiB RAM root and absence of a Darwin second-root/identity payload.

| Artifact | SHA256 |
| --- | --- |
| Prepared image | `e83b6ae5de463b5c8f37dcfb239927bea4c75c4e30e42c0b153db5d0d3bf02c3` |
| Actual CLI image, 9,801,728 bytes | `bf3d62eb06307a74187f9da7417e0b700ba6f22a9686bb238e2addca66f2ae29` |
| Kernel, 20,192,040 bytes | `eb3f8082aa7f74b5dac2232722ded0154b005bdc7d6ec558eb1efcd717064fad` |
| Diagnostic plist | `70915f1ddffda0ce08074eb03f511f03c288c4eb7d390fb92647da2629856003` |
| Collected four-slot `oops`, 4,194,304 bytes | `c1b278e880374bc1825012a330938b7e692ec6ed0246048d27d1940278edfaaf` |

The only payload change from the prepared image is the CLI-added
`epoch=1796624608`; derived container length/compression changes are accounted
for by the offline image gate. Both the active hardware-tested 414-MHz EFI and
the separate run EFI were unchanged after collection. All source changes are
uncommitted; existing unrelated Wi-Fi/audio/OpenCore work is retained.

The kernel build timestamp is shared with the older baseline, so it is not
sufficient run identity. The inspected image, changed before/after slots and new
isolation/probe markers provide the relevant evidence together.

## Native multi-LUN discovery and firmware reads

The standalone driver published **86 named partitions across six ordinary
LUNs**, mask `0x3f`, only after capacity and primary-GPT validation:

| LUN | 4096-byte blocks | Named partitions |
| --- | ---: | ---: |
| 0 | 30,038,016 | 22 |
| 1 | 2,048 | 2 |
| 2 | 2,048 | 2 |
| 3 | 8,192 | 5 |
| 4 | 1,179,648 | 48 |
| 5 | 8,192 | 7 |

LUNs 6–7 returned sense key 5 / ASC `0x25` / ASCQ `0x00` (no supported LUN)
and were skipped, without rejecting the validated LUNs. The named `modem`
partition was **201,326,592 bytes** on LUN 4, matching Android `sde46` geometry.
No hardcoded modem offset was used. Read-only FAT16 validated **12,283 clusters
of 16,384 bytes** in that volume.

| File under `image/` | File size, bytes | File data read, bytes | FNV32 |
| --- | ---: | ---: | --- |
| `adsp.mdt` | 7,516 | 7,516, whole | `878c780d` |
| `modem.mdt` | 8,412 | 8,412, whole | `e319334b` |
| `mba.mbn` | 238,304 | 512, prefix only | `acee445e` |
| `wlanmdsp.mbn` | 3,645,892 | 512, prefix only | `da4431bb` |
| `bdwlan.102` | 19,152 | 512, prefix only | `d1828815` |
| `bdwlan.104` | 19,152 | 512, prefix only | `77ff3e7a` |
| `bdwlan.bin` | 26,328 | 512, prefix only | `feacea48` |

Both MDT metadata layouts were structurally consistent (16 ADSP segments,
30 modem segments). Neither this structural check nor FNV authenticates the
firmware, validates reserved RAM, or says anything about the five unread file
suffixes. Four available cached host references matched size/inspected FNV;
these are references, not proof of exact device firmware provenance.

The probe finished at **8.062352 s**:

```text
firmware-probe: finished: 7 files found / 7 read; 45 read calls, 174136 bytes attempted; no firmware loaded or radio started
```

This is within 256 partition calls / 2 MiB attempted bytes / 15 s checked
between requests. Capacity/GPT discovery is outside those probe counters;
synchronous in-flight commands cannot be cancelled by the deadline. Native
storage requests remain 4096-byte granular even for a 512-byte file prefix.

The `drivers.c` isolation allowlist suppressed peripheral startup, including
the imported modem/WLFW, DSP/audio, Bluetooth and 3D GPU paths. Existing IOKit
framebuffer scanout still initialized independently: display-only
`adreno:`-tagged GCC/DISPCC/INTF maps precede the isolation marker and scan/flip
setup appears afterward. This was not an all-MMIO-isolated boot. The saved
contiguous-page allocation failures during framebuffer setup remain unexplained
by this storage result.

## Automatic reboot observed; final handoff not proven

The newest saved slot ends at **297.778404 s**; the earlier three end at
8.645920, 57.731284 and 117.742923 s. Android ADB first answered at the
320.02-second check and `sys.boot_completed=1` was observed at 330.08 s after
send. Its boot ID changed from `6e4f144c-0107-4be9-96a1-fb7b0c7acb31` to
`d4df3bee-e62f-4c76-ab66-8beb07a90f7a`. No host reset/retry was used.

This establishes an automatic reboot and completed new Android boot, consistent
with the requested timer. **It does not establish the exact final loader-return
reason, orderly handoff, final UFS shutdown/restoration, or log persistence.**
Saved snapshots can omit the final events and are not final-return traces.

### `logdump` is Android `/metadata` on this ROM

Read-only Android inventory shows:

```text
/dev/block/by-name/logdump -> /dev/block/sda16
/dev/block/sda16 /metadata ext4 rw,...
```

Both captured 2-MiB prefixes have ext4 magic `53ef` at offset `0x438`, Android
metadata strings and no usable loader log; both decoded text files are empty.
Their changed hashes are **not loader-write evidence**: Android mounts this
filesystem read/write. Do not erase, format, repair, unmount or write raw logs
there. A GPT name is not ownership or write authorization.

Offline source inspection provides a concrete missing facility: OpenDuet's
`bs_locate_handle_buffer()` always returns `EFI_NOT_FOUND`, and protocol lookup
exposes no block/partition protocols (`xnu-opencore/Platform/OpenDuet/OpenDuet.c`,
lines 851–905). The loader's `find_log_partition()` requires them
(`arch/arm64/boot/src/logstore.c`, lines 5–37). Thus the CLI's logdump collection
cannot establish loader persistence for this path. Adding protocol support
without first solving ownership/write authorization would create a data hazard.

The native `oops` logger did work under explicit `ufs_oops_log=1`: its immutable
window was LUN 0, LBA 4096, 4096 blocks, matching Android `sda11` geometry. This
diagnostic was **not zero-write**; discovery/reads imply no broader write rights.

## Evidence and next boundary

Host evidence directory:

```text
/tmp/opencode/firmware-storage.UquLiu/hardware-prefix512.m4dnr_3e/
```

It contains the actual image and unpacked payload, before/after raw snapshots,
all four decoded slots with exact payloads/hashes, timing and serial-qualified
command records, Android storage inventory, `RESULT.md`, offline
`analyze_result.py` and `evidence-analysis.json`. The original preparation
artifact at `../diagnostic-prefix512/` remains checksummed and unchanged; its
not-hardware-tested/owner-run wording describes preparation-time status and is
superseded for this one run by this result. The host `/tmp` artifacts are local
working evidence, not a permanent external archive.

No further boot is needed to report these reads. Before enabling radios, finish
positive board/SoC capability gates, verified beryllium MSA/RMTFS reservations,
WCN3990 MMIO/IRQ/SMMU/backend callbacks and explicit ath10k object selection,
using the dipper and mainline references. The
[offline WCN3990 prerequisite review](wifi-wcn3990-beryllium.md) records the
five-supply/RF-clock, calibration/host-cap and positive-registration boundary.
GPU completion/rendering remains a separate unresolved problem. See
[probe design and safety limits](firmware-storage-probe.md).
