# Indirect draw register-shadow regression

## Scope and evidence boundary

`appendDeduped()` previously exempted `CP_DRAW_INDIRECT_MULTI` from shadow
invalidation. That packet writes `VFD_INDEX_OFFSET` and
`VFD_INSTANCE_START_OFFSET` from runtime indirect arguments, without type-4
register writes. The next direct draw could therefore lose necessary restoring
writes because the shadow still described the direct draw before the indirect one.

This is a host-reproduced command encoding bug, **not a demonstrated cause or
fix for the backboardd GPU stall**. The available hardware trace does not prove
indirect draws occurred. No device commands, kernel builds/staging, resets or
commits were performed for this change. The parent's hardware capture was not
touched.

## Regression

`indirect_draw_register_shadow_restores_direct_offsets` in `render_test.cpp`
encodes one sysmem pass with one program/table and three draws:

1. Direct draw with offsets `(0,0)`.
2. Indirect draw whose arguments specify starts `(9,2)`.
3. Direct draw with offsets `(0,0)` again.

It invokes the production pass encoder/appender with deduplication enabled,
and repeats without deduplication as a control. It walks packet boundaries,
counts actual type-4 restoration writes for **both** registers after the indirect
packet, and checks effective offsets at direct draws. It also submits the stream
to the fake GPU, checking three draws, one sysmem pass, no faults, and the final
vertex offset. The packet walk models the indirect offsets from this fixture's
arguments; the fake independently interprets the indirect packet/address. The
fake does not execute shaders or rasterize, and its final-draw observation does
not expose instance-start offset; the explicit packet checks cover that register.

Before changing production source, the targeted test failed with five failed
checks: deduplication emitted zero restoration writes for either register and
left `(9,2)`. The non-deduplicated control emitted one restoration write per
register and left `(0,0)`. The fake independently observed final vertex offset 9
in the deduplicated case.

## Fix

Remove `CP_DRAW_INDIRECT_MULTI` from the shadow-preserving whitelist so it takes
the existing conservative `regs.clear()` path. This also forgets cached program
identity, allowing safe re-emission on the next draw. It requires no new shadow
API, packet format changes, or runtime argument reads. Some redundant state may
be emitted after indirect draws; targeted invalidation can be a later optimization.

## Durable host evidence

Paths below are relative to the work root, outside the kernel source tree:

`device-evidence/poco-f1/indirect-shadow-host/run.oTiPK43e/`

- `baseline-source.txt`: timestamp, unchanged production source SHA256, empty
  production-source diff.
- `baseline-build.log`, `baseline-result.txt`: initial mistaken build-target
  invocation (`out/host/metal-test`, no such target); no test ran.
- `baseline-build-2.log`, `baseline-result-2.txt`, `baseline-regression.log`:
  corrected `make -C hakios-xnu-kernel/components/metal/plugin out/host/tests`,
  then `out/host/tests indirect_draw_register_shadow_restores_direct_offsets`;
  build exit 0, regression exit 1, one test / five failed checks.
- `fixed-normal-suite.log`, `fixed-normal-result.txt`: `make -C
  hakios-xnu-kernel/components/metal/plugin test`, exit 0; **322 tests, zero
  failed checks**.
- `fixed-regression.log`, `fixed-regression-result.txt`: same targeted binary
  invocation after fixing; exit 0, one test / zero failed checks; both modes emit
  restoration writes `(1,1)` and finish at `(0,0)`.
- `fixed-asan-suite.log`, `fixed-asan-result.txt`: `make -C
  hakios-xnu-kernel/components/metal/plugin asan`, exit 0; **322 tests, zero
  failed checks**, with no reported sanitizer errors.

Normal and AddressSanitizer suites are run sequentially, not concurrently.
These are default no-Mesa host builds: tests requiring Mesa report their own
not-run limits, including compiler and compressed-texture coverage. Passing
suite totals do not mean those optional paths or real GPU behavior were tested.

## Correction to earlier unrelated lifetime review

Do not infer a `gpu_keep=2` defect merely from fresh GEM's initially null
`kernel` pointer: `BoardGPU.cpp::keep()` derives a mapping from
`IOBufferMemoryDescriptor::getBytesNoCopy()`, and `gemNew()` restores the retained
mapping. Mapping lifetime semantics need separate assessment before claiming a
defect. This change does not investigate or modify that path.
