// W21-10 + W21-11 + W24-8: Remaining ChangeZoneAll forms (library, attacking, attached, shuffle, Hurkyl's Recall).
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
bool supported(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1 U\nTypes:Sorcery\nA:SP$ ") +
                         QString::fromLatin1(ability) + QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}

QStringList reasonsOf(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1 U\nTypes:Sorcery\nA:SP$ ") +
                         QString::fromLatin1(ability) + QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.isEmpty() ? QStringList{} : s.abilities[0].reasons;
}
} // namespace

TEST(ZoneAllRestSpecTest, HurkylsRecallTargetedPlayerOwnIsSupported)
{
    EXPECT_TRUE(supported("ChangeZoneAll | ValidTgts$ Player | ChangeType$ Artifact.TargetedPlayerOwn | "
                          "UseAllOriginZones$ True | Origin$ Battlefield | Destination$ Hand"));
    EXPECT_TRUE(supported("ChangeZoneAll | ValidTgts$ Opponent | ChangeType$ Artifact.TargetedPlayerOwn | "
                          "Origin$ Battlefield | Destination$ Hand"));
    // TargetedPlayerOwn without a player target stays manual.
    // TargetedPlayerOwn is read relative to the target since J5a (#1499).
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Artifact.TargetedPlayerOwn | "
                           "Origin$ Battlefield | Destination$ Hand"));
}

TEST(ZoneAllRestSpecTest, LibraryOriginFormsAreSupported)
{
    // Library -> Exile (Leveler / Caldera Breaker / Jace, the Mind Sculptor shapes)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card.YouOwn | Origin$ Library | Destination$ Exile"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Mountain.YouOwn | Origin$ Library | Destination$ Exile | "
                          "RememberChanged$ True"));
    EXPECT_TRUE(supported("ChangeZoneAll | ValidTgts$ Player | Origin$ Library | Destination$ Exile | "
                          "ChangeType$ Card"));

    // Library -> Hand / Graveyard / Battlefield with IsRemembered + Shuffle$ True (Gifts / Burning-Rune / Ecological)
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Library | Destination$ Hand | ChangeType$ Card.IsRemembered | "
                          "Shuffle$ True | SubAbility$ DBCleanup",
                          "SVar:DBCleanup:DB$ Cleanup | ClearRemembered$ True"));
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Library | Destination$ Graveyard | ChangeType$ Card.IsRemembered | "
                          "Shuffle$ True"));
    EXPECT_TRUE(
        supported("ChangeZoneAll | Origin$ Library | Destination$ Battlefield | ChangeType$ Card.IsRemembered | "
                  "Shuffle$ True | Tapped$ True"));

    // Library -> Library (rest-to-bottom random or ordered)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card.IsRemembered | Origin$ Library | Destination$ Library | "
                          "LibraryPosition$ -1 | RandomOrder$ True"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card.IsRemembered | Origin$ Library | Destination$ Library | "
                          "LibraryPosition$ -1"));
}

TEST(ZoneAllRestSpecTest, LibraryDestinationsAndPositionsAreSupported)
{
    // Battlefield / Hand / Graveyard / Exile -> Library with 0 (top) or -1 (bottom)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Creature | Origin$ Battlefield | Destination$ Library | "
                          "LibraryPosition$ -1"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Enchantment | Origin$ Battlefield | Destination$ Library | "
                          "LibraryPosition$ 0"));
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Hand | Destination$ Library | ChangeType$ Card.YouOwn | "
                          "RememberChanged$ True | LibraryPosition$ -1 | SubAbility$ DBDraw",
                          "SVar:DBDraw:DB$ Draw | NumCards$ 2"));
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Exile | Destination$ Library | ChangeType$ Card"));
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Graveyard | Destination$ Library | ChangeType$ Card | "
                          "LibraryPosition$ -1"));

    // LibraryPosition$ -1 + Shuffle$ True (Whirlpool Warrior / Winds of Change)
    EXPECT_TRUE(supported("ChangeZoneAll | Origin$ Hand | Destination$ Library | ChangeType$ Card.YouOwn | "
                          "LibraryPosition$ -1 | RememberChanged$ True | Shuffle$ True | SubAbility$ DBDraw",
                          "SVar:DBDraw:DB$ Draw | NumCards$ 2"));

    // Invalid positions or contradictory flags stay manual.
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Graveyard | Destination$ Library | "
                           "LibraryPosition$ 6"));
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Graveyard | Destination$ Library | "
                           "Shuffle$ True | LibraryPosition$ -1 | RandomOrder$ True"));
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Graveyard | Destination$ Library | "
                           "Shuffle$ False"));
}

TEST(ZoneAllRestSpecTest, ShuffleAndMultiOriginVariants)
{
    // Shuffle$ True followed by safe non-library-reading links (ExileSelf, SetLife, Untap, DealDamage)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Hand,Graveyard | Destination$ Library | "
                          "Shuffle$ True | UseAllOriginZones$ True | SubAbility$ DBDraw",
                          "SVar:DBDraw:DB$ Draw | NumCards$ 7 | SubAbility$ DBExile\n"
                          "SVar:DBExile:DB$ ChangeZone | Origin$ Stack | Destination$ Exile"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Hand,Graveyard,Battlefield | "
                          "Destination$ Library | Shuffle$ True | UseAllOriginZones$ True | SubAbility$ DBDraw",
                          "SVar:DBDraw:DB$ Draw | NumCards$ 7 | SubAbility$ DBSetLife\n"
                          "SVar:DBSetLife:DB$ SetLife | Defined$ Player | LifeAmount$ 20"));

    // Shuffle$ True followed by library-reading link stays manual.
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card.YouOwn | Origin$ Graveyard | Destination$ Library | "
                           "Shuffle$ True | SubAbility$ DBMill",
                           "SVar:DBMill:DB$ Mill | NumCards$ 2 | Defined$ You"));
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card.YouOwn | Origin$ Graveyard | Destination$ Library | "
                           "Shuffle$ True | SubAbility$ DBDig",
                           "SVar:DBDig:DB$ Dig | DigNum$ 3 | ChangeNum$ 1"));

    // Shuffle$ True on non-Library origin/destination stays manual.
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Graveyard | Destination$ Hand | Shuffle$ True"));
    // Multi-origin without UseAllOriginZones$ True stays manual.
    EXPECT_FALSE(supported("ChangeZoneAll | ChangeType$ Card | Origin$ Hand,Graveyard | Destination$ Library | "
                           "Shuffle$ True"));
}

TEST(ZoneAllRestSpecTest, AttackingAndAttachedFiltersAreSupported)
{
    // Attacking filters (Aetherize, Angel of the Dire Hour, Settle the Wreckage shapes)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Creature.attacking | Origin$ Battlefield | Destination$ Hand"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Creature.attacking | Origin$ Battlefield | Destination$ Exile"));
    EXPECT_TRUE(supported("ChangeZoneAll | ValidTgts$ Player | ChangeType$ Creature.attacking | "
                          "Origin$ Battlefield | Destination$ Exile | RememberChanged$ True"));

    // Attached & AttachedTo <host-selector> filters (Mark of Eviction / Orzhov Charm / plain Attached shapes)
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card.Attached | Origin$ Battlefield | Destination$ Hand"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Card.EnchantedBy,Aura.AttachedTo Card.EnchantedBy | "
                          "Origin$ Battlefield | Destination$ Hand"));
    EXPECT_TRUE(supported("ChangeZoneAll | ChangeType$ Aura.AttachedTo Creature.YouCtrl | "
                          "Origin$ Battlefield | Destination$ Hand"));
    EXPECT_TRUE(
        supported("ChangeZoneAll | ChangeType$ Creature.IsRemembered,Aura.AttachedTo Creature.IsRemembered+YouCtrl | "
                  "Origin$ Battlefield | Destination$ Hand"));

    // Card target on ChangeZoneAll stays manual.
    EXPECT_FALSE(
        reasonsOf("ChangeZoneAll | ValidTgts$ Creature | ChangeType$ TargetedCard.Self,Aura.AttachedTo Targeted | "
                  "Origin$ Battlefield | Destination$ Hand")
            .isEmpty());
}
