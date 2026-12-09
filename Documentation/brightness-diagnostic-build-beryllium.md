# POCO brightness diagnostic build (not device validation)

The local Darwin 27 CoreBrightness cache was inspected with `ipsw class-dump`
using the original cache under `../ios27/cryptex/os/System/Library/Caches/com.apple.dyld/`.
Both `BrightnessSystem` and `BrightnessSystemClient` declare a boolean
`setProperty:forKey:` and an object-returning `copyPropertyForKey:`. Runtime
encodings still need to be captured; the injection checks them before replacing
methods. The void server wrapper remains supported for other runtime versions.

Brightness diagnostics now open `/dev/console` with close-on-exec, falling back
to standard error, and emit a constructor/backend message even without key tracing.
Unvalidated factor handling was removed from the unfinished change. No Control
Center hit-testing change is enabled.

Local validation:

- Kernel build passed with explicit `DARWIN_SDK=../sdks/iPhoneOS16.5.sdk`
  (absolute path) and `TOOLCHAIN=llvm`.
- Generated board table includes `.haptic_spmi = { .peripheral = 0x3c0 }`.
- Darwin injection build/signing passed with explicit SDK and `THEOS=../theos`
  (absolute paths).
- Ten brightness host scenarios passed under ASan/UBSan (116 checks), including
  boolean-server forwarding and the existing void-server coverage.
- Board schema check, passive haptic identification host test, and diff whitespace
  check passed.

Build artifact SHA256:

```
8997dc601bf76b297cf61ced842d3aa392645ba7366c2cdcfba9e2cc408406e4  mach.development.bcm2837
67c05bc9f778da505a27dad851fc367629de342ee7bb6a3462396de0df5031ce  libhakios-brightness.dylib
```

## Offline staging follow-up

An isolated candidate is now staged at
`../device-evidence/poco-f1/brightness-console-test.z50fdtk5/`.
Only the brightness dylib differs in the root tree; Metal and all other root
files remain byte-identical. EFI changes are limited to the root image, kernel,
accompanying board DTS, and generated configuration hashes. Boot arguments are
unchanged, including the provisional `adreno_speed=4` (596 MHz), radio/audio
opt-outs, passive `haptic_identify=1`, and the 300-second return timer.

The packed candidate passed the offline image inspector, including exact payload
comparisons, loader hash, DTBs, image geometry, arguments, and Mach-O layout.
Its staging-time SHA256 is
`d90e740fa032c4a5e6fbd418227666019fd23d02d42427a148b2111e998f3e9e`.
The boot CLI must repack with a fresh epoch and inspect that exact image again
before sending it; this staging-time hash is not a future boot authorization.

Root verification passed `apfsck -cw` and the independent kernel APFS reader:
all 102 entries match the source tree and metadata manifest. The first verification
wrapper failed due to its default tool-path mismatch; rerunning with explicit
tool paths passed (`root-verification-explicit.log`).

No boot was attempted: POCO serial `8b4b2f9a` was absent from both ADB and fastboot.
The unrelated connected Pixel was not accessed. A fresh serial-qualified oops
baseline must be captured when the POCO is reconnected, before the one-shot boot.
No fresh native-oops evidence was collected.
Brightness interaction, passive haptic runtime identity, and GPU completion remain
unverified. Next: isolate the root/kernel updates, verify the complete image and
596 MHz baseline, then perform one qualified RAM boot and retrieve all four oops
slots before another run. Wi-Fi and audio/haptic playback remain disabled.
