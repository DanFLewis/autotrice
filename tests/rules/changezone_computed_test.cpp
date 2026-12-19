// CHANGEZONE-COMPUTED: AtRandom$ with DefinedPlayer$ on a hand or graveyard pick, and AtRandom$ on a search of the
// caster's own library. Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/zone_move_spec.h>

using namespace rules;

namespace
{
bool supported(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:B\nTypes:Sorcery\nA:SP$ ChangeZone | ") +
                         QString::fromLatin1(ability) + QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}
} // namespace

TEST(ChangeZoneComputed, RandomPickFromYourOwnHandOrGraveyardNamingYouIsSupported)
{
    EXPECT_TRUE(supported(
        "Origin$ Graveyard | Destination$ Exile | ChangeType$ Card | ChangeNum$ 1 | Hidden$ True | AtRandom$ True | "
        "DefinedPlayer$ You | Mandatory$ True"));
    EXPECT_TRUE(supported("Origin$ Hand | Destination$ Exile | ChangeType$ Card | ChangeNum$ 2 | AtRandom$ True | "
                          "DefinedPlayer$ You"));
}

TEST(ChangeZoneComputed, RandomPickStillRefusesWhatAPlayerWouldChoose)
{
    EXPECT_FALSE(supported("Origin$ Graveyard | Destination$ Exile | ChangeType$ Card | Hidden$ True | AtRandom$ True | "
                           "DefinedPlayer$ You | Chooser$ Opponent"));
    EXPECT_FALSE(supported("Origin$ Graveyard | Destination$ Exile | ChangeType$ Card | Hidden$ True | AtRandom$ True | "
                           "DefinedPlayer$ Nobody"));
    EXPECT_FALSE(supported("Origin$ Hand | Destination$ Library | ChangeType$ Card | AtRandom$ True | Reorder$ True | "
                           "DefinedPlayer$ You"));
}

TEST(ChangeZoneComputed, RandomPickFromALibraryStaysManual)
{
    // The search shuffles and its undo is refused, so a random library pick is not automated (yet).
    EXPECT_FALSE(supported("Origin$ Library | Destination$ Hand | ChangeType$ Creature | AtRandom$ True | ChangeNum$ 1"));
}

TEST(ChangeZoneComputed, RandomPickReadsAComputedCountButNotAnUnreadableOne)
{
    EXPECT_TRUE(supported("Origin$ Graveyard | Destination$ Hand | ChangeType$ Creature | Hidden$ True | AtRandom$ True | "
                          "DefinedPlayer$ You | ChangeNum$ X",
                          "SVar:X:Count$Valid Creature.YouCtrl\n"));
    // Count$YourSpeed is read since the Speed work (#1349).
    EXPECT_TRUE(supported("Origin$ Graveyard | Destination$ Hand | ChangeType$ Creature | Hidden$ True | AtRandom$ True | "
                           "DefinedPlayer$ You | ChangeNum$ X",
                           "SVar:X:Count$YourSpeed\n"));
}
