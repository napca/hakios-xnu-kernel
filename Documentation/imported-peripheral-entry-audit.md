# Imported Wi-Fi and audio: direct-entry safety audit

This is offline containment work, not peripheral enablement. Both
`hakios_wcn3990_startup_ready()` and `hakios_mi8_audio_startup_ready()` remain
unconditionally false for every board. Passive board descriptors and successful
firmware-storage probing do not authorize device startup.

## Wi-Fi

The central remoteproc startup gate alone did not cover direct callers of the
imported LX/WLFW adapter. `drivers/board/mi8_rproc.c` now rejects these paths
before side effects when Wi-Fi startup is unauthorized:

- `mi8_lx_fw_ready()` and `mi8_lx_irq_lines()`;
- `lx_os_wlfw_enable()` and `lx_os_wlfw_wait_ready()`;
- `mi8_lx_firmware()` (before caller-pointer access, allocation or storage I/O);
- `mi8_lx_turn()` (before request dispatch or worker creation);
- start/ready workers (before imported driver startup or callback delivery).

Readiness callback registration rejects null callbacks; the ready worker also
checks for null before calling. The existing errno conventions are preserved:
WLFW operations return negative errno, firmware acquisition positive errno.
Disabled callback registration does not publish a callback. Rejected output
arguments are left untouched. The independent bounded storage probe is unchanged.

## Audio

Native `mi8_audio_run()`, `_run_afe()` and `_run_play()` now reject before entering
the GLINK/APR/pin path. `mi8_audio_smmu_run()` and `_begin()` reject before mapping
the shared SMMU at `0x15000000`; `mi8_rproc_audio_smmu_begin()` rejects before
locking or publishing a route claim. Audio authorization remains independent of
radio authorization. No new rail, modem, ADSP, DMA, interrupt or amplifier
ownership is granted.

Pure protocol/SMMU host models remain usable. Teardown and retained-mapping
inspection are not replaced with startup gates: cleanup must not be silently
suppressed for an existing owner.

## Validation and limits

`workbench/imported_entry_gate_test.py` compiles production guard prefixes with
the real policy header and replaces the downstream body with `abort()`. Fourteen
entry paths return their disabled result for both null and non-null board
pointers without reaching the downstream body; workers terminate without calling
the driver or callback. Invalid sentinel pointers exercise rejection before
dereference. Normal and ASan/UBSan variants pass.

This extraction test does not compile entire native drivers, prove safe teardown,
test concurrent registration, or emulate a physical SMMU. Full assembled-XNU
build validation remains outstanding. Explicit ath10k/ath11k/none build selection,
linked backend identity checks, backend-specific callback routing, and provenance
review remain outstanding; these guards do not substitute for that work.

No device operation, boot, flash, EFI edit or diagnostic partition write was
performed. Source remains uncommitted.
