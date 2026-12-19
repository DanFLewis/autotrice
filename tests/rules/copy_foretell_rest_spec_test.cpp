// W22-12 + W23-12: Temporary clones, GainThisAbility, and remaining foretell shapes: W22-12 + W23-12: Temporary clones,
// GainThisAbility, and remaining foretell shapes Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
bool supported(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Sorcery\nA:SP$ ") + QString::fromLatin1(ability) +
                         QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}
} // namespace

// W22-12: a Clone that lasts until end of turn is automated (it reverts at cleanup); other durations stay manual.
TEST(CopyForetellRestSpecTest, CloneUntilEndOfTurnIsSupported)
{
    EXPECT_TRUE(supported("Clone | Choices$ Creature.Other | Duration$ UntilEndOfTurn"));
    EXPECT_TRUE(supported("Clone | Choices$ Creature.Other | Duration$ EOT | AddKeywords$ Haste"));
}

TEST(CopyForetellRestSpecTest, CloneWithoutDurationStaysPermanentAndSupported)
{
    EXPECT_TRUE(supported("Clone | Choices$ Creature.Other"));
    EXPECT_TRUE(supported("Clone | Choices$ Creature.Other | Duration$ Permanent"));
}

TEST(CopyForetellRestSpecTest, LongerCloneDurationsStayManual)
{
    EXPECT_FALSE(supported("Clone | Choices$ Creature.Other | Duration$ UntilHostLeavesPlay"));
    // Clone Duration$ UntilYourNextTurn is supported since J7 (#1550).
    EXPECT_TRUE(supported("Clone | Choices$ Creature.Other | Duration$ UntilYourNextTurn"));
}

TEST(CopyForetellRestSpecTest, GainThisAbilityStaysManual)
{
    EXPECT_FALSE(supported("Clone | Choices$ Creature.Other | GainThisAbility$ True"));
    EXPECT_FALSE(supported("Clone | Choices$ Creature.Other | Duration$ UntilEndOfTurn | GainThisAbility$ True"));
}

TEST(CopyForetellRestSpecTest, CopyPermanentDurationUnchanged)
{
    // Only a Clone reverts; a CopyPermanent token with an end-of-turn Duration$ is still not read.
    EXPECT_FALSE(supported("CopyPermanent | Defined$ Self | Duration$ UntilEndOfTurn"));
}
