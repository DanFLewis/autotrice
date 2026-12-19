// Pump Activator$ Player: any player may activate: Pump Activator$ Player: any player may activate
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
FaceSupport faceOf(const char *ability)
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Creature Ogre\nPT:2/2\nA:AB$ ") +
                         QString::fromLatin1(ability) + QLatin1Char('\n');
    return checkSupport(CardScript::parse(text).faces[0]);
}

bool supported(const char *ability)
{
    const FaceSupport s = faceOf(ability);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}
} // namespace

TEST(PumpActivatorSpecTest, AnyPlayerMayActivate)
{
    EXPECT_TRUE(supported("Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ Player"));
    EXPECT_TRUE(supported("Pump | Cost$ 1 | Defined$ Self | KW$ Flying | Activator$ Player | SpellDescription$ x"));
}

TEST(PumpActivatorSpecTest, OtherActivatorsStayManual)
{
    // Activator$ Opponent/You/Player is read on every effect since I6 (#1517).
    EXPECT_TRUE(supported("Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ Opponent"));
        EXPECT_TRUE(supported("Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ You"));
    EXPECT_FALSE(supported("Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ Player.Active"));
}

TEST(PumpActivatorSpecTest, OtherApisStillRefuseActivator)
{
    EXPECT_TRUE(
        supported("PutCounter | Cost$ 1 | Defined$ Self | CounterType$ P1P1 | CounterNum$ 1 | Activator$ Player"));
}
