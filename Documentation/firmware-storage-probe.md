# Isolated firmware-read diagnostic

This diagnostic checks the storage/firmware-read path needed before the SDM845
remoteproc and Wi-Fi port can proceed. It is **not a Wi-Fi or remoteproc startup
test**. Build success and host regressions are not hardware validation.

One explicitly authorized POCO F1 hardware run has now completed successfully
for this storage scope: see [the beryllium result](firmware-storage-probe-beryllium.md).
The original staged artifact's README/inspection remain preparation-time
snapshots, not the current hardware status. No further boot is needed for this
result.

## Isolation and limits

`firmware_probe=1` selects an early startup allowlist in `drivers.c`: board
identification, native UFS capacity/GPT discovery, and one bounded firmware read
probe. It bypasses the remaining driver startup, including imported modem,
WLAN/WLFW, DSP/audio, Bluetooth and GPU paths, even if old arguments remain.
Other parsed nonzero values isolate startup but run neither UFS nor the probe.

This allowlist covers central board-driver startup, not all kernel activity.
The existing IOKit framebuffer scanout/flip path initializes independently and
still ran in the recorded diagnostic. Its `adreno:`-tagged display register-map
messages are not 3D GPU/GMU startup. This is not an all-MMIO-isolated boot.

The probe forces standalone native UFS instead of trusting a loader inventory
or write offer. Ordinary LUNs 0–7 are scanned with bounded capacity and primary
GPT validation; only 4096-byte blocks and at most `UINT32_MAX` blocks are
supported. There are no board-specific partition offsets. Duplicate exact
names and ambiguous slot aliases are refused. Inventory overflow or controller
death rejects all publication. Discovery does not authorize writes.

Only the validated named `modem` mapping is read, using a read-only FAT16 reader
with no image fallback:

| Files under `image/` | File data inspected |
| --- | --- |
| `adsp.mdt`, `modem.mdt` | Whole file, each at most 64 KiB |
| `mba.mbn`, `wlanmdsp.mbn`, `bdwlan.102`, `bdwlan.104`, `bdwlan.bin` | At most a 512-byte prefix |

The prefix limit is **512 bytes** in the current source and regression test;
earlier diagnostic builds used 4096. Native storage transfers still use
4096-byte blocks. Whole-file reads require a real FAT end-of-chain marker at
EOF; prefix reads establish nothing about the unread suffix.

The budgets are 256 partition read calls, 2 MiB of attempted read bytes and
15 seconds checked between requests. A synchronous UFS command already in
flight cannot be cancelled by that deadline. Capacity/GPT discovery is separate
from this probe budget. Allocation failure, unavailable/ambiguous mappings and
unsupported or malformed filesystem/metadata layouts may prevent useful results.

ELF/packed-MDT consistency and FNV output are structural/read evidence, not
authentication, reserved-RAM validation or permission to load firmware. The
probe does not load firmware, start a remote processor or access radio-reserved
RAM. Packed split MDT support does not imply support for padded/unsplit files
or external hash fallback.

## Logging is an explicit write exception

`ufs_oops_log=1` permits log writes only within the uniquely mapped `oops`
partition through the controller's immutable write window. Duplicate `oops`
names disable logging. **With logging enabled, this is not a zero-write boot.**
The first four 1-MiB slots carry `HLOG0001`, a little-endian 64-bit payload
length, and text (the native logger saves at most 256 KiB per slot).

Old UFS write/check/benchmark/worker and controller hang/leave/slot/buffer
arguments cannot opt this diagnostic into those paths. The native controller
still takes over hardware and performs normal command/DMA traffic. Host fakes
cannot establish real controller handoff, DMA/cache correctness, hardware
timing, or shutdown/loader compatibility. Independent review was unavailable
for the initial staged diagnostic; local review found no further confirmed
defect, not proof of safety.

## Image preparation and hardware evidence

Use a separately staged **complete EFI**, leaving the active EFI unchanged.
Clear staged `Kernel.RootImage` and select `OC/RamDisk/root.img`; merely removing
`root_apfs` does not select the small RAM shell. Preserve the existing
configuration and pack using existing-config helpers, not a configuration
regeneration through `opencore build`.

Remove peripheral/root-storage arguments instead of relying solely on isolation.
Keep `-v`, framebuffer height `2246`, `Misc.Debug.ReturnAfter=0` and exactly one
`loader_return_after=300`. Inspect the actual packed image for the intended
kernel hash, small RAM root, no Darwin `ramdisk1`/identity entry, and unique
effective arguments. Record image/config/kernel checksums and source/test
provenance.

Hardware runs remain owner-run unless explicitly delegated. The owner delegated
the one completed diagnostic using `opencore boot --secs 300`; that is not
blanket permission for additional boots or radio startup. Target POCO F1 serial
`8b4b2f9a` explicitly in every ADB/fastboot command. Do not operate the other
phone. Leave at least 40 seconds between rounds. Collect all four `oops` slots
before another run can overwrite them. Check logs for standalone LUN/GPT
discovery, the mapped modem size, FAT validation, per-file reads and the final
probe summary. Missing expected lines are an incomplete result, not success.

**Logging hazard on the tested Android ROM:** GPT-named `logdump` is
`/dev/block/sda16`, mounted read/write as ext4 at `/metadata`. Do not use it for
raw logging, erase it, or change its filesystem to obtain a loader log. Both
captured prefixes are ext4 metadata, not a usable loader log; a changed hash is
not evidence of loader logging. OpenDuet currently exposes no EFI block/partition
protocols for the loader's `find_log_partition()` path. Do not enable those
protocols/raw writes without solving partition ownership and authorization.
The observed automatic Android reboot does not by itself prove orderly loader
handoff, UFS shutdown/restoration or loader-log persistence.

Successful modem discovery/reads are storage evidence only. Positive board/SoC
capabilities and correct beryllium resources, reserved RAM, LX backend/callbacks
and object selection must be completed before enabling radio startup; see the
[offline WCN3990 prerequisite review](wifi-wcn3990-beryllium.md). GPU VA accounting
results remain separate from GPU completion and rendering failures.
