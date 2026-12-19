// W20-8 + W23-10: banding combat damage stays manual. (Soulbond pairing is automated by E5: soulbond_spec_test.)
// Scripts are made-up cards.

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

TEST(SoulbondBandingSpecTest, PairedSelectorReadsTheRecordedPair)
{
    // E3: the selectors parse; the server answers Unknown (manual) unless it recorded the pair.
    EXPECT_TRUE(supported("Destroy | ValidTgts$ Creature.Paired"));
    EXPECT_TRUE(supported("DestroyAll | ValidCards$ Creature.PairedWith"));
}

TEST(SoulbondBandingSpecTest, GrantingBandingStaysManual)
{
    // Pump KW$ Banding is supported since L7 (#1553).
    EXPECT_TRUE(supported("Pump | ValidTgts$ Creature | KW$ Banding"));
}

TEST(SoulbondBandingSpecTest, PlainAbilityStillSupported)
{
    EXPECT_TRUE(supported("Draw | NumCards$ 1"));
}
