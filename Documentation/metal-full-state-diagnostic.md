# Full-state rendering isolation

`metal_nodedup=1` opts out of per-draw register/program-state deduplication in
the Metal plug-in. The default remains unchanged. The plug-in logs when the
switch is active and passes it through a public C setter, including deferred
recording in queue order. Each draw still runs with its full state; no shaders,
draws, attachments or resource barriers are deliberately skipped.

This isolates both `appendDeduped`'s register/program suppression and the matching
static-key fast path in `CommandBuffer::draw`. Unlike disabling GMEM alone, it
also applies to the all-sysmem path. Larger command streams and slower rendering
are expected. It is a diagnostic, not a claim that deduplication causes the stall.
With GMEM enabled, dedup-dependent grouped-state optimizations are also disabled;
use both `metal_gmem=0 metal_gmem_draws=0` for the bounded POCO comparison.

Existing render tests compare full and deduplicated encoding; the C API render
test now additionally exercises this setter for immediate and deferred buffers
when a host Mesa compiler is available. A non-Mesa suite explicitly skips that
C API rendering coverage and must not be reported as having executed it.

The staged POCO comparison retains the previous kernel, true sysmem, canary,
nospec, gpu_keep=0, native oops and the 300-second natural return. Only the root
plug-in content and added diagnostic boot argument differ. The plug-in also
contains the independently regressed program-shadow invalidation correction;
that correction has not been identified as a normal-path hardware cause.
Evidence and per-run outcome live under work-root device-evidence/poco-f1 and
SKILL.md. No speculative clock, GMU or recovery changes are included.
