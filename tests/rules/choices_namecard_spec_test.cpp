// W19-14 + W22-9: ChooseNumber, hand choices, and non-proto choice forms: W19-14 + W22-9: ChooseNumber, hand choices,
// and non-proto choice forms Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/choose_spec.h>
#include <libcockatrice/rules/count_expr.h>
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

const char *kNumberChain = "ChooseNumber | Defined$ You | Min$ 0 | Max$ 5 | SubAbility$ DBDraw\n"
                           "SVar:DBDraw:DB$ Draw | NumCards$ X\nSVar:X:Count$ChosenNumber";

TEST(ChoicesNamecardSpecTest, ChooseNumberWithAReaderIsSupported)
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Sorcery\nA:SP$ ") +
                         QString::fromLatin1(kNumberChain) + QLatin1Char('\n');
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    ASSERT_EQ(s.abilities.size(), 1);
    EXPECT_TRUE(s.abilities[0].supported);
}

TEST(ChoicesNamecardSpecTest, ChooseNumberBoundsAreRead)
{
    const ChooseNumberSpec spec = ChooseNumberSpec::parse(ScriptAbility::parse("SP$ ChooseNumber | Min$ 2 | Max$ 7"));
    EXPECT_TRUE(spec.reasons.isEmpty());
    EXPECT_EQ(spec.min, 2);
    EXPECT_EQ(spec.max, 7);
    EXPECT_TRUE(ChooseNumberSpec::parse(ScriptAbility::parse("SP$ ChooseNumber | Max$ 3")).reasons.isEmpty());
}

TEST(ChoicesNamecardSpecTest, ChooseNumberStaysManualForOtherShapes)
{
    for (const char *line :
         {"SP$ ChooseNumber | Min$ 0 | Max$ X", "SP$ ChooseNumber | Min$ 0", "SP$ ChooseNumber | Min$ 5 | Max$ 2",
          "SP$ ChooseNumber | Min$ 0 | Max$ 500", "SP$ ChooseNumber | Min$ 0 | Max$ 3 | Defined$ Opponent"}) {
        EXPECT_FALSE(ChooseNumberSpec::parse(ScriptAbility::parse(line)).reasons.isEmpty()) << line;
    }
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ ChooseNumber | Min$ 0 | Max$ 3 | Random$ True | "
                                                       "SubAbility$ DBA"))
                     .isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ ChooseNumber | Min$ 0 | Max$ 3 | ChooseAnyNumber$ True | "
                                                       "SubAbility$ DBA"))
                     .isEmpty());
}

TEST(ChoicesNamecardSpecTest, ChooseNumberNobodyReadsStaysManual)
{
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ ChooseNumber | Min$ 0 | Max$ 3")).isEmpty());
    EXPECT_FALSE(supported("ChooseNumber | Min$ 0 | Max$ 3 | SubAbility$ DBA\nSVar:DBA:DB$ Draw | NumCards$ 1"));
}

TEST(ChoicesNamecardSpecTest, ChosenNumberCountIsUnknownUntilChosen)
{
    const CountExpr expr = CountExpr::parse(QStringLiteral("Count$ChosenNumber"), {});
    ASSERT_TRUE(expr.isSupported());
    BoardView board;
    EXPECT_FALSE(expr.evaluate(board).has_value());
    board.chosenNumber = 4;
    EXPECT_EQ(expr.evaluate(board), 4);
}

TEST(ChoicesNamecardSpecTest, NameCardStaysUnsupported)
{
    // NameCard with Defined$ You is supported since N1 (#1477).
    EXPECT_TRUE(
        supported("NameCard | Defined$ You | ValidCards$ Card | SubAbility$ DBA\nSVar:DBA:DB$ Draw | NumCards$ 1"));
}
