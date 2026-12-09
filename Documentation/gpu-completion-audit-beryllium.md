# Beryllium GPU completion audit

## Evidence boundary

### Native-oops follow-up (2026-12-07)

The earlier no-current-log limitation below is historical. Two subsequent
logging-enabled RAM tests have durable captures under
`device-evidence/poco-f1/` in the work root:

- `oops-ui-test.ki8qln/slot0.txt:1214–1215`, GMEM on: at 212.917 s,
  submitted 34/completed 31, rptr=wptr=831; first IB 0x23280000,
  8908 words remaining, no CP fault/protection.
- `sysmem-ui-test.OHP8Vh/slot0.txt:1216–1217`, GMEM off with the same
  kernel: at 222.813 s, submitted 175/completed 172, rptr=wptr=4215;
  first IB 0x20490000, 8073 words remaining, no CP fault/protection.

Correction: the nominal sysmem test does not isolate GMEM. The bundled
HakiosMetal plug-in enables GMEM when `hm_gmem_on() || hm_gmem_draws()!=0`;
the latter defaults to 56. Thus `metal_gmem=0` alone still allows heavy passes
in GMEM. This was verified in the actual bundled binary (SHA256
`60d635495c601820473a180411b3000d915de917d8fc22c35faaa1395be26aeb`),
not just the current source. Both `metal_gmem=0 metal_gmem_draws=0` are
required for the controlled all-sysmem comparison. The earlier inference
that disabling GMEM failed to eliminate the stall is withdrawn.
More submissions before a diagnostic do not prove UI correctness.
Both runs returned naturally to Android and all four native slots were decoded.
Latest screen outcome remains unconfirmed. See root SKILL.md for hashes.

Stall owner attribution in `HakiosGPUUserClient::says()` and `gpuSayWhose()`
previously called `hakios_tl()`, which sends only to `loader_log_line()`
(`drivers/board/input.c`). That is not the kernel msgbuf captured by the native
oops writer, and this device requires a no-raw-log loader. The two rare owner
messages now use IOLog so the next captured stall can identify the owning
client without enabling loader raw logging. No PM4, clock or recovery behavior
changed. Full XNU rebuild and existing submission guard/surface fence host
tests passed. The diagnostic RAM run `gpu-owner-test._6qllbp7` subsequently
captured both stalled IBs as backboardd's (pid36), at214.498s, global fence
163 versus160 complete, backboardd last fence161. Attribution now works;
the rendering stall remains. Four native slots were captured after natural
Android return. A true all-sysmem comparison with both knobs zero was sent
once at2026-12-07T15:27:29Z in `true-sysmem-test.w94jkkbo`; its capture and
screen outcome were pending at send. Its subsequent native capture confirms
another stall with both GMEM routes off: slot0 lines1071–1073,213.838s,
fence71/completed70, backboardd IB1 at0x26870000 with4432 words remaining,
IB2 inactive, no CP fault/protection. This establishes that the stall does
not require GMEM, without establishing an alternative cause or UI success.
See root SKILL.md for current per-run status and the next gpu_keep=0 isolation.

### Historical evidence boundary

The latest normal-testing RAM boot reached a frozen lockscreen according to the
user. No current-run XNU trace was recovered: persistent loader logging and native
`oops` logging were disabled. The four preserved `oops` slots still contain the
earlier storage diagnostic. This audit does not establish that freeze's cause.

An **older** 414-MHz UI-test trace supplies the relevant observed sequence:

- 203.308697 s: the framebuffer drops a swap after waiting 500 ms for GPU work;
  the previous frame remains on the panel.
- 219.930884 s: last submitted fence 86, completed fence 83, ring read/write
  pointers both 2079, but nested command buffers still have 1078 and 111 words
  remaining. An empty ring does not imply completed indirect-buffer execution.
- 274.198179 s: Novatek reports 15,000 valid reports, zero failed reads and 146
  positions. That proves polling/decoding in the older test, not delivery through
  HID to the lockscreen, and says nothing definitive about the latest test.

Host evidence: `/tmp/opencode/allocator-repaired/oops-414-slot0.txt`, lines
1027, 1172–1173 and 1585. These `/tmp` files are not a permanent archive.

## Confirmed source defects corrected

### Submission after permanent timeout

`drivers/iokit/BoardGPU.cpp`'s `gpuWait()` marks the GPU unavailable for further
waits after an unsuccessful long wait/recovery. Previously `submit()` ignored
that state and could continue feeding the ring and marking surfaces with new
fences. The observed later submission statistics therefore cannot be interpreted
as proof the GPU resumed executing work.

Submission now checks client-open, GPU-owned and not-permanently-failed state
under `gGPULock`, both on entry and after the display/fairness waits that release
the lock. A permanent failure returns a timeout without submitting new commands.
Client shutdown and end-of-run also reject work. Existing outstanding buffers
remain quarantined; no incomplete fence is forced to success by this change.

### Recovery invisible to Metal

`components/metal/plugin/src/command.cpp` compares `Gpu::faults()` before commit
and after waiting. Its fake GPU already exposes completed recoveries through
`MSM_PARAM_FAULTS`. The real driver's `hakios_gpu_parameter()` instead always
returned zero for that parameter.

The real driver now reports a completed-recovery generation, advanced only after
reinitialization succeeds and abandoned fences are retired. Failed attempts and
disabled recovery do not advance it: they must not authorize reuse of memory
that the GPU might still access. GET_PARAM is serialized with recovery using
`gGPULock`. This is the existing Metal driver's recovery-generation contract,
not a new claim to count all physical GPU faults or identify the exact faulting
client. The counter is global and can conservatively mark work spanning a reset
as failed, even if some of that work actually completed.

Recovery remains opt-in. Nothing here enables `gpu_recover=1` or establishes that
GX-only recovery is safe on the SDM845's firmware-managed GMU.

## Reference comparison and unresolved initial stall

### Follow-up: surface fence publication

`MiniIOSurfaceDrawn()` previously sampled `surface->drawn` before acquiring
`gGPULock`, although `submit()` publishes that fence under the lock. The read,
including the zero-fence fast path, now occurs under the publication lock.
`workbench/gpu_surface_fence_test.py` compiles the actual helper with a fence
whose conversion asserts lock ownership. It failed on the old helper at that
assertion and passes normally and under ASan/UBSan after the change. It also
checks timeout propagation, zero fences, and the no-GPU-lock startup path.
This does not make waiting and subsequent framebuffer copying one atomic
operation: concurrent submissions during/after a wait remain a separate audit
question, as does the intentional shown-surface wait timeout.

The Metal fake-GPU suite also passed: 321 tests, zero failed checks, in the normal
host build. Mesa-dependent cases report themselves skipped in that build.

Read-only local references:

- `ref-linux/a6xx_gpu.c`, `a6xx_submit()`: CCU invalidation, indirect buffers,
  scratch sequence number, CACHE_FLUSH_TS fence event, then ring flush.
- `dipper-extract/mi8_adreno.c`, `mi8_gpu_submit_inner()`: CCU invalidation,
  indirect buffers and CACHE_FLUSH_TS fence event; optional profiling.

The current driver follows that broad completion scheme. Unlike those submission
paths it also defaults to waiting for idle before its end timestamp. This is a
difference to investigate, not sufficient evidence to remove the wait. No PM4
event, IRQ enable, A630 clock vote, ring control, GMU or DCVS change is justified
by this audit alone, and none is made here.

Outstanding questions include the stalled IB contents, cache visibility and
shader/GMEM behavior. Zero CP fault/protection bits do not exclude a pipeline
stall. Zero lost/refused GPU VA allocations do not exclude a bad command stream,
SMMU/cache issues, or separate contiguous framebuffer allocation failures.
The framebuffer's timeout-and-drop policy preserves the old screen by design;
removing that wait would risk showing GPU-incomplete memory, not fix rendering.

## Host regressions and limitations

- `workbench/adreno_driver_test.c`, `recovery_generation`: uses the real C driver
  to check zero before recovery, opt-in/ownership rejection, unsuccessful-attempt
  isolation, and visibility of completed-generation values. It does not emulate
  a successful physical GPU reset.
- `workbench/gpu_submission_guard_test.py`: extracts and compiles the two actual
  production admission blocks, tests 64 combinations of initial failure/close/
  stop state and changes during the unlocked waits, and checks their placement
  before ring submission. It does not compile or emulate the entire IOKit client.

Normal and ASan/UBSan host tests passed: 22 driver scenarios and all 64 admission
combinations. Hardware execution and a full rebuilt XNU image remain unvalidated
for these changes. No device operation, new boot, EFI modification or diagnostic
partition write was performed for this audit. Changes remain uncommitted.
