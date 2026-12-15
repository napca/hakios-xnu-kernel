#include "../runtime/profile_args.h"
#include "test.hpp"

TEST(profiling_is_not_enabled_by_zero_or_substrings) {
    for (const char* args : {"", "metal_fps=0", "metal_fps=", "metal_fps=00", "metal_fps=10",
                             "not_metal_fps=1", "metal_fps_extra=1", "x=metal_fps", "metal_fps=timeline-bad",
                             "gpu=1 metal_fps=0 metal_gmem=1", "metal_fps=0\tmetal_fps_extra=1"}) {
        CHECK(!hm_profile_args_on(args));
    }
}

TEST(profiling_accepts_only_complete_supported_tokens) {
    for (const char* args : {"metal_fps", "metal_fps=1", "metal_fps=draws", "metal_fps=passes",
                             "metal_fps=timeline", "metal_fps=timeline,draws", "metal_fps=mainpass",
                             "gpu=1 metal_fps=1 metal=1", " \tmetal_fps=timeline\r\n"}) {
        CHECK(hm_profile_args_on(args));
    }
}

TEST(profiling_process_selection_is_exact_and_opt_in) {
    CHECK(hm_profile_process_selected("metal_fps=1", "iconservicesagent"));
    CHECK(hm_profile_process_selected("metal_profile_proc=backboardd", "backboardd"));
    CHECK(hm_profile_process_selected(" \tmetal_profile_proc=backboardd\r\ngpu=1", "backboardd"));
    CHECK(!hm_profile_process_selected("metal_profile_proc=backboardd", "SpringBoard"));
    CHECK(!hm_profile_process_selected("metal_profile_proc=backboardd-extra", "backboardd"));
    CHECK(!hm_profile_process_selected("metal_profile_proc=", "backboardd"));
    CHECK(!hm_profile_process_selected("metal_profile_proc", "backboardd"));
    CHECK(!hm_profile_process_selected("metal_profile_proc=", ""));
    CHECK(!hm_profile_process_selected("metal_profile_proc=backboardd", nullptr));
    CHECK(hm_profile_process_selected("not_metal_profile_proc=backboardd", "SpringBoard"));
}
