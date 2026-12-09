# POCO peripheral continuation: qualification before wider enablement

## Easier-first order

1. Persistent settings: two consecutive successful save/load generations and a
   remembered brightness/layout change; publishing writable devices is insufficient.
2. PMI8998 haptics: physical startup tap, then Darwin actuator routing and shutdown.
3. WCN3990 Bluetooth: HCI reset/version first, firmware second, scanning/pairing last.
4. USB: distinguish working bootloader fastboot from native XNU device mode.
   The existing `arch/arm64/boot/src/usb.c` relies on UEFI protocols; it is not
   a native DWC3 driver or an iPhone/usbmux service.
5. Wi-Fi: remoteproc memory ownership, modem startup, WLFW/SNOC/ath10k, then
   scan/join/DHCP/traffic. An ath10k-linked image does not demonstrate networking.
6. Audio: Beryllium TAS2559/WCD9340/ADSP transport, codec/power sequencing, then
   bounded low-volume playback; do not reuse Dipper TAS2557 assumptions.
7. Cellular/baseband: authenticated modem startup and IPC before SIM/service,
   data/call testing. Do not claim telephony from MBA authentication alone.

## Concrete SPMI runtime routing defect found

`drivers/board/haptic.c:serve()` creates `/dev/hakios-haptic` and calls
`HakiosHapticsReady()` before consuming actuator PCM. Only the AW86927 worker
calls `serve()`. `spmi_haptic_thread()` instead polls `heard_us` without creating
the device or publishing the notifier. Those are prerequisites for Darwin's
haptic service and for the audio plug-in's writes to reach `haptic_write()`.
Therefore the SPMI worker's successful boot tap does **not** establish UI haptics.

The source now registers the shared PCM endpoint only after successful SPMI
setup, aborts on setup failures, latches transport faults, and attempts to stop
partial starts and shutdown playback. The worker withdraws readiness on exit;
quiesce also stops SPMI playback. Runtime polling consumes `onset_us` once per
waveform rather than once per PCM write. Production helper extraction tests
cover endpoint failure, tap ordering, fault latch, partial-start stop and leaving
under ASan/UBSan; existing 35 driver scenarios pass as well. This does not test
the entire worker/concurrent teardown or establish complete synchronization of
the existing volatile PCM accumulators. Device qualification is pending in
`runtime-haptic-test.dhcndfr7`.

## Persistence startup evidence

The staged root has both `/bin/var_store` and a watcher line at the start of
`/etc/rc.jobs`. Empty root `/LaunchDaemons` is expected with the separate system
image build; it does not prove missing startup. Local system27-metal.apfs has
`/System/Library/LaunchDaemons/demo.plist`, label com.hakios.demo, running
`/hakios/sbin/init /hakios/etc/rc.jobs` at load. Its presence on the device and
successful execution have not been independently established. Console-output
absence in native oops is not conclusive. New kernel diagnostics report watcher
registration and skip reasons at orderly return; persistence remains unfixed
until successful saves/restores and interactive validation.

## Evidence limits

Early returns with stale oops correlate with `mi8rp_mss=6`, but are not a decoded
panic and do not identify the faulting instruction. Preserve step5 as baseline
until early-stage evidence and reference review justify another step6 test.

Persistent keychain storage is separate opt-in and unencrypted. Do not enable it
just to test brightness/layout persistence.

## Standalone native persistence write defect

The first archive-header read from both 8 GiB and 10 GiB slots was zero after a
run whose watcher registered. `ufs_cwrite()` still read
`ufs_page->part[part].block_size` before calling `ufs_write()`. Standalone native
UFS intentionally has no loader mailbox page (`ufs_page == NULL`), so the first
`var_store` character write could fault before the archive header was committed.
It now uses the already-populated `ufs_local_parts[part].block_size`. The
`standalone_character_write` regression exercises the real cdev path with a null
loader page and a successful native write model under ASan/UBSan. A fresh RAM
boot is required to establish that the archive commits and restores.
