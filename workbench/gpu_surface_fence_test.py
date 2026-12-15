#!/usr/bin/env python3
"""Exercise the actual surface-fence wait helper with a lock-checking fence."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest


class SurfaceFence(unittest.TestCase):
    def test_fence_is_sampled_under_publication_lock(self):
        source = (Path(__file__).resolve().parents[1] /
                  "drivers/iokit/BoardGPU.cpp").read_text()
        function = "bool\nMiniIOSurfaceDrawn(" + source.split(
            "bool\nMiniIOSurfaceDrawn(", 1)[1].split("\n}\n", 1)[0] + "\n}\n"
        harness = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
static bool locked, ready = true, completed = true;
static unsigned sampled, waited;
static uint32_t observed;
static int storage;
static int *gGPULock = &storage;
struct Fence {
    uint32_t value;
    operator uint32_t() const { assert(locked); ++sampled; return value; }
};
struct MiniIOSurface { Fence drawn; };
static void IOLockLock(int *) { assert(!locked); locked = true; }
static void IOLockUnlock(int *) { assert(locked); locked = false; }
static bool hakios_gpu_ready() { assert(locked); return ready; }
static bool gpuWait(uint32_t fence, uint64_t) {
    assert(locked); ++waited; observed = fence; return completed;
}
FUNCTION
int main() {
    MiniIOSurface s{{83}};
    assert(MiniIOSurfaceDrawn(&s, 500));
    assert(sampled == 1 && waited == 1 && observed == 83 && !locked);
    completed = false;
    assert(!MiniIOSurfaceDrawn(&s, 500));
    assert(waited == 2 && !locked);
    s.drawn.value = 0;
    assert(MiniIOSurfaceDrawn(&s, 0));
    assert(waited == 2 && !locked);
    gGPULock = nullptr;
    assert(MiniIOSurfaceDrawn(&s, 0));
    assert(sampled == 3 && !locked);
}
'''.replace("FUNCTION", function)
        with tempfile.TemporaryDirectory(prefix="gpu-surface-fence-") as tmp:
            cpp = Path(tmp) / "fence.cpp"
            binary = Path(tmp) / "fence"
            cpp.write_text(harness)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall",
                            "-Wextra", "-Werror", *os.environ.get("GPU_TEST_FLAGS", "").split(),
                            str(cpp), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    unittest.main()
