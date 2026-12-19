#include <gtest/gtest.h>

#include <apps/openmw/mwworld/surfacematerial.hpp>


namespace
{
    TEST(SurfaceMaterial, OnlyRecognizableWoodenPropsFloat)
    {
        using MWWorld::propWaterDensity;
        EXPECT_LT(propWaterDensity("m\\Misc_Com_Wood_Cup_01.nif", ""), 1.f);
        EXPECT_LT(propWaterDensity("misc.nif", "misc_com_wood_bowl_01"), 1.f);
        EXPECT_LT(propWaterDensity("contain_crate_01.nif", ""), 1.f);
        EXPECT_GT(propWaterDensity("wood/unknown.nif", ""), 1.f);
        EXPECT_GT(propWaterDensity("mushroom.nif", ""), 1.f);
        EXPECT_GT(propWaterDensity("wood_hilt.nif", "steel longsword"), 1.f);
        EXPECT_GT(propWaterDensity("iron_shield.nif", "wooden shield"), 1.f);
        EXPECT_GT(propWaterDensity("glass_bottle.nif", "wood"), 1.f);
        EXPECT_GT(propWaterDensity("iron_arrow.nif", ""), propWaterDensity("", ""));
    }

    // The RagdollSleep tests of Bru 0.5.2 drive its Bullet ragdoll step action directly; Kurenai's ragdolls run on
    // Jolt, whose own sleeping replaces that code.
}
