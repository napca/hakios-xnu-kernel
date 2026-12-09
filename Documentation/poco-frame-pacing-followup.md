# POCO frame pacing: fresh diagnostic evidence

## Completed RAM run

Run: `../device-evidence/poco-f1/brightness-console-test.z50fdtk5/`.
Sent image SHA256:
`42f1f87210a4ec151220bf4514e1bce4dfb55af9e8283500040c8d9a7103b20d`.
Fresh four-slot capture:
`../device-evidence/poco-f1/oops-readback-20261208T075938.023034Z/`.
Combined SHA256:
`bef8f4dc6e62b04b70f2430c3a4071abdd0bf27fb6dc97162d7f379cf31b7ef1`.
The baseline was freshly read before the send. One RAM boot, natural Android
return, no flash or forced reset; active EFI and prior evidence preserved.

User observation: brightness slider still dimmed; interface laggy. Near 60 fps
is the requested target, not an achieved or measured result.

## Findings

- Passive haptic read now succeeds: slot1 line 904, peripheral `0x3c0`, channel
  250, type `0x15`, subtype `0x9`. Playback remains unavailable/disabled.
- GPU clock reports 596 MHz at 241.48 and 301.49 seconds. GPU temperatures at
  those samples are about 42–44 C; these samples do not characterize CPU thermals.
- Unlike earlier stalled runs, captured submissions keep completing through
  300.57 seconds. No captured permanent GPU timeout establishes this run's lag
  as the earlier permanent-stall failure.
- GPU-work averages vary strongly: 2.315 ms over 279 completions at 214.28 s,
  141.617 ms over 31 at 230.23 s, 60.022 ms over 67 at 240.81 s, then 1.409 ms
  over 74 at 295.52 s. Wait averages reach 204.637 ms in the 240.81-s interval.
  These aggregate submissions are NOT displayed frames or isolated backboardd
  draws. Client attribution and pass-level timing are needed.
- No `fps:` or five-second framebuffer summaries were found in the captured
  slots, despite initial swap diagnostics. Therefore no displayed FPS estimate
  is justified. A missing message is not proof of a dead presentation thread.
- No brightness constructor or hook messages were captured, despite the verified
  root dylib replacement and injection configuration. Determine whether injection
  is configured, the image loads, or logging fails before changing UI policy.

## Narrow next diagnostic

Preserve the 596-MHz clock, GMEM-off knobs, memory quarantine, and disabled
radios/playback. First diagnose the missing injection and framebuffer statistics.
Kernel injection-selection logging currently goes only to `loader_log_line()`;
it is invisible with the required no-raw-log loader. A bounded, opt-in kernel
msgbuf diagnostic is preferable to enabling raw loader logging or flooding the
four-slot capture with all dyld libraries.

Use existing bounded `metal_fps=timeline` for encode/commit/completion attribution
only after checking that the staged plug-in supports it and log routing works.
GPU summary statistics alone cannot separate encoding, other clients' queued
work, GPU execution, and panel presentation. A controlled gesture workload must
exclude the networking/SSH commands in `darwin/userland/rc.jobs.fps`: that stock
script is not safe to run unchanged while Wi-Fi validation is incomplete.

`metal_nospec=1` deliberately disables uber-shader specialization and may cost
performance; it remains a controlled diagnostic baseline, not an optimized
configuration. Removing it is an A/B experiment, not an established fix. The
parser checks for the key's presence, so `metal_nospec=0` would still disable
specialization; the key must actually be removed for that comparison.

Do not reduce the 500-ms GPU wait or force incomplete fences to success to make
the UI appear faster. Do not increase clocks, enable speculative recovery, or
discard required resource barriers without a separate correctness test.

## Timeline diagnostic result

Run `frame-timeline-test.q74sbp5h` completed one qualified RAM boot and fresh
four-slot readback at `oops-readback-20261208T081211.354199Z`. Sent image SHA256:
`89af9bd1c4bdbbff04558a2042fb944af16522ae227edfa8f19e71b5b3276c38`.
Combined oops SHA256:
`7eb0eafce794ea2d852a11d44c4f6e142348fac8abf0db5a9e87a0af4e29208a`.
The exact root comparison changes only brightness; the Metal binary is identical.
Kernel changes are bounded opt-in injection-selection logging. Added boot args:
`inject_trace=1 metal_fps=timeline`. All frequency and hardware safety settings
remain as before. APFS verification and packed-image checks passed. Brightness
host scenarios, including diagnostic-bridge cap coverage, passed under ASan/UBSan;
GPU admission/surface-fence/routing regressions passed.

Slot2 lines 994–1004 now establish injection selection, library construction,
`backend=wled`, and both compatible hooks in SpringBoard and backboardd.
Runtime setter encodings are `B@:@@`, copiers `@@:@`. No property-call messages
occur in retained excerpts. Absence is not proof that none happened: verbose
Metal logging has displaced substantial portions of the log. No factor or
hit-testing behavior was changed and no brightness fix is established.

Slot0's end retains backboardd's timeline at 306.32 s:
made 306197.4 ms, committed 306236.4 ms, done 306321.5 ms, GPU 45.84 ms.
That individual sample is about 39 ms encode and 85.1 ms commit-to-completion.
The nearby aggregate covers only three command buffers over 57.1 seconds, with
32.7 ms mean encode, 73.5 ms mean completion and 85.3 ms maximum completion.
It is not a representative gesture benchmark. Metal's `0 presented` counter is
not the framebuffer's presentation count and must not be reported as zero UI FPS.
The sample's slowest full-screen passes take roughly 14 ms individually.

Backboardd's canary summary at 306.36 s reports 350 changed of 98546 fingerprints,
zero out-of-order completions and zero detected reuse-before-completion. This is
a correctness warning, not proof of CPU misuse: the fingerprint mechanism does
not distinguish legitimate GPU writes or subresource aliasing from unsafe changes.
The first detailed change messages are not retained. Iconservicesagent's retained
summaries report zero changed fingerprints. Do not infer a cause from the count.

Next work should make diagnostics lower-volume and client-selective before another
boot, retain first-change canary evidence, and identify a full-screen expensive pass.
Current timeline mode prints large texture/pass listings even for icon generation,
crowding out relevant history. No performance optimization or 60-fps result is
claimed by this measurement run.
