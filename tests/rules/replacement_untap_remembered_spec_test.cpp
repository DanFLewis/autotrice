// C4: replacement:Untap and replacement:remembered
// An Effect's `Event$ Untap` line that reads the cards the Effect remembers. Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/replacement_spec.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
bool supported(const QString &effect, const QString &line)
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Sorcery\n"
                                        "A:SP$ Tap | ValidTgts$ Creature | SubAbility$ DBHold\n"
                                        "SVar:DBHold:DB$ Effect | ") +
                         effect + QStringLiteral("\nSVar:Stay:") + line + QLatin1Char('\n');
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}

const QString kYou = QStringLiteral("Event$ Untap | ValidCard$ Card.IsRemembered | ValidStepTurnToController$ You | "
                                    "Layer$ CantHappen");
const QString kActivator = QStringLiteral("Event$ Untap | ValidCard$ Card.IsRemembered | "
                                          "ValidStepTurnToController$ Player.Activator | Layer$ CantHappen");
const QString kHold =
    QStringLiteral("ReplacementEffects$ Stay | RememberObjects$ Targeted | ExileOnMoved$ Battlefield | ");
} // namespace

TEST(ReplacementUntapRememberedSpecTest, RememberedCardsStayTappedThroughTheirControllersUntapStep)
{
    EXPECT_TRUE(supported(kHold + QStringLiteral("Duration$ Permanent"), kYou));
}

TEST(ReplacementUntapRememberedSpecTest, ActivatorStepEndsWithTheNextUntap)
{
    EXPECT_TRUE(supported(kHold + QStringLiteral("Duration$ UntilTheEndOfYourNextUntap"), kActivator));
    EXPECT_TRUE(supported(kHold + QStringLiteral("Duration$ Permanent"), kActivator));
}

TEST(ReplacementUntapRememberedSpecTest, TheUntapDurationBelongsToAnUntapHoldAlone)
{
    EXPECT_FALSE(supported(kHold + QStringLiteral("StaticAbilities$ Stay | Duration$ UntilTheEndOfYourNextUntap"),
                           QStringLiteral("Mode$ Continuous | Affected$ Card.IsRemembered | AddPower$ 1")));
    // Duration$ UntilUntaps is read since I7c (#1537).
    EXPECT_TRUE(supported(kHold + QStringLiteral("Duration$ UntilUntaps"), kYou)); // not read yet
}

TEST(ReplacementUntapRememberedSpecTest, OnlyTheCardsASetRemembersAreRead)
{
    // a remembered player's step, a line with no remembered cards, and an effect that remembers none
    EXPECT_FALSE(supported(kHold + QStringLiteral("Duration$ Permanent"),
                           QStringLiteral("Event$ Untap | ValidCard$ Creature | ValidStepTurnToController$ "
                                          "Player.IsRemembered | Layer$ CantHappen")));
    EXPECT_FALSE(supported(kHold + QStringLiteral("Duration$ Permanent"),
                           QStringLiteral("Event$ Untap | ValidCard$ Creature | ValidStepTurnToController$ You | "
                                          "Layer$ CantHappen")));
    EXPECT_FALSE(supported(QStringLiteral("ReplacementEffects$ Stay | Duration$ Permanent"), kYou));
}

TEST(ReplacementUntapRememberedSpecTest, UnreadFiltersOfTheLineKeepItManual)
{
    EXPECT_FALSE(
        supported(kHold + QStringLiteral("Duration$ Permanent"), kYou + QStringLiteral(" | IsPresent$ Card.Self")));
    EXPECT_FALSE(supported(kHold + QStringLiteral("Duration$ Permanent"),
                           QStringLiteral("Event$ Untap | ValidCard$ Card.IsRemembered | Layer$ CantHappen")));
    EXPECT_FALSE(supported(kHold + QStringLiteral("Duration$ Permanent"),
                           QStringLiteral("Event$ Untap | ValidCard$ Card.IsRemembered | ValidStepTurnToController$ "
                                          "Opponent | Layer$ CantHappen")));
}

TEST(ReplacementUntapRememberedSpecTest, APermanentsOwnLineNeverReadsTheRememberedSet)
{
    const CardScript script = CardScript::parse(
        QStringLiteral("Name:Test\nManaCost:1\nTypes:Enchantment\nR:Event$ Untap | ValidCard$ Card.IsRemembered | "
                       "ValidStepTurnToController$ You | Layer$ CantHappen\n"));
    ASSERT_EQ(script.faces[0].replacements.size(), 1);
    const ReplacementSpec spec = ReplacementSpec::parse(script.faces[0], script.faces[0].replacements[0]);
    EXPECT_NE(spec.kind, ReplacementSpec::UntapPrevention);
    ReplacementSpec::UntapBlock block;
    EXPECT_TRUE(ReplacementSpec::parseEffectUntapBlock(script.faces[0].replacements[0], block));
    EXPECT_TRUE(block.rememberedCards);
    EXPECT_FALSE(block.activator);
}
