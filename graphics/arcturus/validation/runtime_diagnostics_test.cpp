#include "../runtime/chip_name.h"
#include "../runtime/profile_log.h"
#include "test.hpp"
#include <cstring>

TEST(runtime_chip_name_matches_detected_id) {
    CHECK(std::strcmp(hm_chip_name(0x06030001), "Adreno 630") == 0);
    CHECK(std::strcmp(hm_chip_name(0x06030500), "Adreno 642L") == 0);
    CHECK(std::strcmp(hm_chip_name(0), "Adreno") == 0);
    CHECK(std::strcmp(hm_chip_name(0x06060000), "Adreno") == 0);
}

TEST(focused_diagnostics_preserve_failures_and_canaries) {
    for (const char *process : {"backboardd", "SpringBoard", "iconservicesagent", ""}) {
        for (const char *message : {"no device: refused", "device: Adreno 630", "pipeline compilation failed",
                                    "canary: fragment buffer changed", "GPU completion failed"}) {
            CHECK(hm_profile_log_selected(process, message));
            CHECK(!hm_profile_log_timing(message));
        }
    }
    CHECK(hm_profile_log_selected(nullptr, "no device: refused"));
    CHECK(!hm_profile_log_selected(nullptr, "fps: 0 frames/s over 2 s"));
}

TEST(focused_diagnostics_keep_compositor_summary_not_inventories) {
    for (const char *message : {"timeline: made 1 committed 2 done 3", "fps: 0.0 frames/s over 2 s",
                                "fps: ... gaps between commits while something moves",
                                "fps: ... passes timed by the GPU: slowest", "fps: ... slow pass 1: draw 1080x2246",
                                "fps: ... work per buffer: 3 passes"}) {
        CHECK(hm_profile_log_selected("backboardd", message));
        CHECK(hm_profile_log_timing(message));
        CHECK(!hm_profile_log_selected("iconservicesagent", message));
    }
    for (const char *message : {"fps: ... sampled: textures", "fps: ... a pass: full inventory",
                                "timeline: a texture of 1080x2246", "passes: full inventory"}) {
        CHECK(!hm_profile_log_selected("backboardd", message));
    }
}
