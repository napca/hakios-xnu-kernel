#!/usr/bin/env python3
"""Compile the actual BoardGPU submit admission blocks against a minimal host model.

This checks the production guards, not a rewritten policy; it does not emulate
IOKit, command validation, GPU execution, or recovery hardware.
"""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class SubmissionGuards(unittest.TestCase):
    def test_actual_admission_blocks(self):
        source = (Path(__file__).resolve().parents[1] /
                  "drivers/iokit/BoardGPU.cpp").read_text()
        submit = source.split("HakiosGPUUserClient::submit(", 1)[1].split(
            "HakiosGPUUserClient::show(", 1)[0]
        marker = "if (fClosed || !hakios_gpu_ready() || gGPUReported) {"
        blocks = []
        for tail in submit.split(marker)[1:]:
            blocks.append(marker + tail.split("\n\t}", 1)[0] + "\n\t}")
        self.assertEqual(len(blocks), 2, "entry and post-unlock-wait guards required")
        self.assertLess(submit.index(marker), submit.index("for (uint32_t waited"))
        self.assertLess(submit.index("gpuWait(fLastFence"), submit.rindex(marker))
        self.assertLess(submit.rindex(marker), submit.index("hakios_gpu_submit(addresses"))
        harness = r'''
#include <cassert>
#include <cstdint>
static bool fClosed, ready, gGPUReported;
static int gGPULock, unlocks, submitted;
static bool hakios_gpu_ready() { return ready; }
static void IOLockUnlock(int) { ++unlocks; }
enum { kIOReturnSuccess, kIOReturnNotOpen, kIOReturnNotReady, kIOReturnTimeout };
static int attempt(bool closeDuringWait, bool stopDuringWait, bool dieDuringWait) {
    int ret = kIOReturnSuccess;
    ENTRY
    fClosed = fClosed || closeDuringWait;
    ready = ready && !stopDuringWait;
    gGPUReported = gGPUReported || dieDuringWait;
    AFTER_WAIT
    ++submitted;
    IOLockUnlock(gGPULock);
out:
    return ret;
}
int main() {
    for (unsigned bits = 0; bits < 64; ++bits) {
        fClosed = bits & 1; ready = !(bits & 2); gGPUReported = bits & 4;
        unlocks = submitted = 0;
        bool closed = fClosed || (bits & 8);
        bool stopped = !ready || (bits & 16);
        bool dead = gGPUReported || (bits & 32);
        // An entry rejection precedes simulated events during a wait.
        int expected = fClosed ? kIOReturnNotOpen : !ready ? kIOReturnNotReady :
            gGPUReported ? kIOReturnTimeout : closed ? kIOReturnNotOpen :
            stopped ? kIOReturnNotReady : dead ? kIOReturnTimeout : kIOReturnSuccess;
        assert(attempt(bits & 8, bits & 16, bits & 32) == expected);
        assert(unlocks == 1);
        assert(submitted == (expected == kIOReturnSuccess));
    }
}
'''.replace("ENTRY", blocks[0]).replace("AFTER_WAIT", blocks[1])
        with tempfile.TemporaryDirectory(prefix="gpu-guard-") as tmp:
            cpp = Path(tmp) / "guard.cpp"
            binary = Path(tmp) / "guard"
            cpp.write_text(harness)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall",
                            "-Wextra", "-Werror", *os.environ.get("GPU_TEST_FLAGS", "").split(),
                            str(cpp), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
