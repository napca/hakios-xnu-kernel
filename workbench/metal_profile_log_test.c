#include <assert.h>
#include <stdio.h>
#include "../graphics/arcturus/runtime/profile_log.h"
int main(void)
{
	assert(hm_profile_log_selected("backboardd", "canary: fragment buffer changed"));
	assert(hm_profile_log_selected("backboardd", "timeline: made 1 committed 2 done 3"));
	assert(hm_profile_log_selected("backboardd", "fps: 0.0 frames/s over 2 s"));
	assert(hm_profile_log_selected("backboardd", "fps: ... gaps between commits while something moves"));
	assert(hm_profile_log_selected("backboardd", "fps: ... passes timed by the GPU: slowest"));
	assert(hm_profile_log_selected("iconservicesagent", "canary: changed"));
	assert(!hm_profile_log_selected("backboardd", "fps: ... sampled: textures"));
	assert(!hm_profile_log_selected("backboardd", "fps: ... a pass: full inventory"));
	assert(hm_profile_log_selected("SpringBoard", "pipeline compilation failed"));
	assert(!hm_profile_log_timing("pipeline compilation failed"));
	puts("metal profile log: 10 checks passed");
}
