// POCO's already-integrated A630 selection, checked independently of the fake
// GPU's A635 geometry. These are encoding/selection tests, not physical rendering.
#include "arcturus-engine/a6xx.hpp"
#include "test.hpp"

using namespace arcturus::engine::a6xx;

namespace {
struct ActiveChipScope {
    const uint32_t previous = activeChipId();
    explicit ActiveChipScope(uint32_t chip) { setActiveChipId(chip); }
    ~ActiveChipScope() { setActiveChipId(previous); }
};
}  // namespace

TEST(a630_traits_keep_the_poco_geometry_separate_from_a635) {
    ActiveChipScope chip(kChipIdA630);
    CHECK(isA630());
    CHECK_EQ(instrCacheSize(), 64u);
    CHECK_EQ(fibersPerSp(), 128u * 16u);
    CHECK(!hasLpac());
    CHECK_EQ(gmemBytes(), 1024u * 1024u);
    CHECK_EQ(gmemBase(), 0x100000ull);
    CHECK_EQ(gmemCcuColorOffset(), 1024u * 1024u -
             kNumCcu * kSysmemPerCcuColorCacheSize / kGmemCcuColorCacheFraction);
}

TEST(a630_static_register_overrides_match_the_gen1_reference) {
    ActiveChipScope chip(kChipIdA630);
    // Mesa 25.0.7 freedreno_devices.py: GPUId(630), a6xx_gen1.
    const RegWrite expected[] = {
        {REG_A6XX_SP_DBG_ECO_CNTL, 0x0u},
        {REG_A6XX_TPL1_DBG_ECO_CNTL, 0x00108000u},
        {REG_A6XX_VPC_DBG_ECO_CNTL, 0x0u},
        {REG_A6XX_GRAS_DBG_ECO_CNTL, 0x00000880u},
        {REG_A6XX_HLSQ_DBG_ECO_CNTL, 0x00080000u},
        {REG_A6XX_SP_CHICKEN_BITS, 0x00001430u},
        {REG_A6XX_UCHE_UNKNOWN_0E12, 0x10000001u},
        {REG_A6XX_UCHE_CLIENT_PF, 0x00000004u},
        {REG_A6XX_RB_UNKNOWN_8E01, 0x00000001u},
    };
    for (const RegWrite& w : expected) {
        CHECK_EQ(staticRegValue({w.reg, 0xdeadbeefu}), w.value);
    }
    CHECK_EQ(staticRegValue({REG_A6XX_PC_MODE_CNTL, 0x1fu}), 0x1fu);
}

TEST(a630_selection_does_not_leak_into_a635_defaults) {
    const uint32_t previous = activeChipId();
    {
        ActiveChipScope poco(kChipIdA630);
        CHECK(isA630());
        {
            ActiveChipScope other(kChipId);
            CHECK(!isA630());
            CHECK_EQ(instrCacheSize(), kInstrCacheSize);
            CHECK_EQ(fibersPerSp(), kFibersPerSp);
            CHECK_EQ(hasLpac(), kHasLpac);
            CHECK_EQ(gmemBytes(), 512u * 1024u);
            CHECK_EQ(gmemBase(), 0ull);
            CHECK_EQ(gmemCcuColorOffset(), kGmemCcuColorOffset);
            CHECK_EQ(staticRegValue({REG_A6XX_TPL1_DBG_ECO_CNTL, kMagicTpl1DbgEcoCntl}),
                     kMagicTpl1DbgEcoCntl);
        }
        CHECK(isA630());
    }
    CHECK_EQ(activeChipId(), previous);
}
