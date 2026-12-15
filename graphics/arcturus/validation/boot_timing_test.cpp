#include "../runtime/boot_timing.h"
#include "../runtime/profile_args.h"
#include "test.hpp"
#include <thread>
#include <vector>
#include <atomic>

TEST(boot_timing_is_exact_opt_in_and_independent_of_gpu_profiling) {
    for (const char* args : {"", "metal_fps=0", "metal_fps=1", "metal_boot_timing", "metal_boot_timing=",
                             "metal_boot_timing=0", "metal_boot_timing=10", "not_metal_boot_timing=1",
                             "x=metal_boot_timing=1", "metal_boot_timing_extra=1",
                             "metal_boot_timing=1 metal_boot_timing=0", "metal_boot_timing=1 metal_boot_timing=1"})
        CHECK(!hm_boot_timing_selected(args, "backboardd"));
    for (const char* args : {"metal_boot_timing=1", "metal_fps=0 metal_boot_timing=1", "\tmetal_boot_timing=1\r\n"}) {
        CHECK(hm_boot_timing_selected(args, "backboardd"));
        CHECK(!hm_profile_args_on(args));
    }
}

TEST(boot_timing_selects_only_known_startup_clients) {
    for (const char* name : {"backboardd", "SpringBoard", "iconservicesagent"})
        CHECK(hm_boot_timing_selected("metal_boot_timing=1", name));
    for (const char* name : {"", "backboardd-helper", "cameracaptured", "springboard"})
        CHECK(!hm_boot_timing_selected("metal_boot_timing=1", name));
    CHECK(!hm_boot_timing_selected(nullptr, "backboardd"));
    CHECK(!hm_boot_timing_selected("metal_boot_timing=1", nullptr));
}

TEST(boot_timing_budget_saturates_without_wrapping) {
    unsigned used = 0;
    for (unsigned i = 1; i <= HM_BOOT_TIMING_LIMIT; i++) CHECK(hm_boot_timing_claim(&used) == i);
    for (unsigned i = 0; i < 1000; i++) CHECK(hm_boot_timing_claim(&used) == 0);
    CHECK(used == HM_BOOT_TIMING_LIMIT);
    used = ~0u;
    CHECK(hm_boot_timing_claim(&used) == 0);
    CHECK(used == ~0u);
}

TEST(boot_timing_budget_is_shared_by_concurrent_callers) {
    unsigned used = 0;
    std::atomic<unsigned> admitted{0}, sum{0};
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 8; i++) threads.emplace_back([&] {
        for (unsigned n = 0; n < 1000; n++) {
            unsigned sequence = hm_boot_timing_claim(&used);
            if (sequence) { admitted++; sum += sequence; }
        }
    });
    for (auto& thread : threads) thread.join();
    CHECK(admitted == HM_BOOT_TIMING_LIMIT);
    CHECK(sum == HM_BOOT_TIMING_LIMIT * (HM_BOOT_TIMING_LIMIT + 1) / 2);
    CHECK(used == HM_BOOT_TIMING_LIMIT);
}
