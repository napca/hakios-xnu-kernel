# Dipper reference follow-up on POCO F1

Read-only source review and Android device-tree inspection following the
brightness-slider RAM run. No peripheral was enabled by this review.

## Concrete candidates

- `../dipper-xnu/patches/hackios-userland.patch` has a CoreBrightness bridge
  accepting a `DisplayBrightness` dictionary's `Brightness` number, and a
  separately tracked display brightness factor. Our current brightness hook
  accepts scalar numbers/booleans and only boolean-return setters. Dipper's
  setter bridge assumes an object return; its iOS16 ABI must not be transplanted
  into iOS27 without runtime method-encoding evidence.
- That patch also describes disabled Control Center slider view interaction
  and contains hit-testing diagnostics. This is relevant to the user's dimmed,
  nonresponsive slider, but is not proof of the same cause on iOS27. Do not
  force every slider interactive or synthesize display capabilities blindly.
- `patches/xnu-mi8.patch` replaces the AW86927 haptic backend with PMI8998
  SPMI haptics. Our current haptic driver is AW86927-only. The POCO's live
  Android tree confirms `qcom,qpnp-haptics` at slave3/peripheral0xc0. This is a
  useful new backend candidate, not justification to enable the AW86927 path.
- The same live tree confirms **TAS2559** at I2C address0x4c. Dipper's TAS2557
  firmware/calibration and speaker power settings cannot be assumed compatible.
- PMI8998 battery readout is already implemented locally: the latest native
  trace shows SOC, voltage, current and temperature plus IOKit publication.
  This is not a new missing driver to import; charge-cycle validation is pending.

## Haptic board differences measured read-only

Evidence: workspace `device-evidence/poco-f1/peripheral-reference-20261207/`.
All device commands target serial8b4b2f9a, identity verified as beryllium.
Only Android device-tree properties and sysfs directory names were read.

- POCO `qcom,vmax-mv`: **2812**, not Dipper's documented3100mV.
- Current limit:800mA; wave sample rate4878us; play-rate6667us.
- Three eight-byte effects are captured in `haptics-properties.json`.
- Backend work needs explicit board data, register identity/ownership validation,
  bounded playback and stop/teardown tests. Do not inherit Dipper voltage or
  its fixed-frequency/resonance assumptions.

The next implementation priority outside rendering is a board-data-driven
PMI8998 haptic backend, beginning with a read-only peripheral identification
mode and host-tested transfer/limit/teardown behavior before playback.
Wi-Fi resource ownership and reserved memory remain separate blockers;
reference code alone does not make those runtime paths ready.
