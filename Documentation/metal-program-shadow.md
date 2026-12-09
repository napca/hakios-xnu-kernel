# Program-match invalidation inside appendDeduped

`appendDeduped()` computes a program match at entry to suppress redundant HLSQ
invalidates and shader-code preloads. Its unknown-packet path clears the register
and program shadow, but previously left that entry-time boolean true. Any shader
state later in the same appended stream could therefore be suppressed using an
invalid match. Clear that boolean at the same point as the shadow.

The regression `program_shadow_invalidated_inside_appended_stream` seeds a matching
program, then appends an indirect-draw packet followed by the same shader state.
It checks both the invalidate and preload survive. This is a packet-transform
test, not an executed GPU workload; the zero-payload indirect packet deliberately
serves only as a shadow-invalidating marker.

Evidence is under work-root `device-evidence/poco-f1/program-shadow-validation/`.
The fixed normal suite has 323 tests and zero failed checks (Mesa-dependent tests
are skipped). The ASan suite also passes 323 tests. A separately compiled pre-fix
production source with the new test reproduces two failed checks: both the
invalidate and preload counts are zero instead of one (`prefixed.log`). The
initial pre-fix harness selected a non-compiler make output line and produced no
binary; the corrected harness selected the actual compiler command and completed.

This does not establish a cause of the POCO freeze. Normal draw generation emits
shader state before its indirect draw, so this ordering is a helper-contract
regression rather than a demonstrated ordinary render path. No PM4 recovery,
clock, resource-lifetime or device changes accompany it. Latest no-specialization
hardware capture still shows an active-IB GPU stall; see root SKILL.md and the
nospec run's REVIEW.md for evidence and limits.
