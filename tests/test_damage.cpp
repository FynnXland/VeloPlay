#include <gtest/gtest.h>

#include "../third_party/chiaki/vp_damage.h"

TEST(Damage, FollowsAPictureBuiltOnALostOne) {
    VpDamage damage{};
    EXPECT_FALSE(vp_damage_note(&damage, 10, false, 9, false));
    EXPECT_FALSE(vp_damage_pending(&damage, 11));
    // 11 never arrives; the library points 12 at 10 instead.
    EXPECT_TRUE(vp_damage_note(&damage, 12, false, 10, true));
    EXPECT_TRUE(vp_damage_note(&damage, 13, false, 12, false)); // built on 12
    // The console heard of the loss and goes on from a picture that arrived.
    EXPECT_FALSE(vp_damage_note(&damage, 14, false, 10, false));
    EXPECT_FALSE(vp_damage_note(&damage, 15, false, 14, false));
    EXPECT_TRUE(vp_damage_note(&damage, 16, false, 13, false)); // still a bad one to build on
}

TEST(Damage, EndsWithAWholePictureAndCountsPastTheEndOfTheNumbers) {
    VpDamage damage{};
    EXPECT_TRUE(vp_damage_note(&damage, 65535, false, 65533, true));
    EXPECT_TRUE(vp_damage_note(&damage, 0, false, 65535, false));
    EXPECT_TRUE(vp_damage_note(&damage, 1, false, 0, false));
    EXPECT_FALSE(vp_damage_note(&damage, 2, true, 1, false));
    EXPECT_FALSE(vp_damage_pending(&damage, 3));
    EXPECT_FALSE(vp_damage_note(&damage, 3, false, 2, false));
}

TEST(Damage, IsForgottenOnceNothingCanReferToItAnyMore) {
    VpDamage damage{};
    EXPECT_TRUE(vp_damage_note(&damage, 100, false, 98, true));
    EXPECT_TRUE(vp_damage_pending(&damage, 116));
    EXPECT_FALSE(vp_damage_pending(&damage, 117));
}
