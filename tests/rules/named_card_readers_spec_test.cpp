// E7: Effects and statics that read the named card: the NamedCard selector reads the name the source stored.
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/valid_selector.h>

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

bool abilitySupported(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Artifact\nA:AB$ ") +
                         QString::fromLatin1(ability) + QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}

QStringList staticReasons(const char *line)
{
    CardFace face;
    return checkStaticLine(face, ScriptAbility::parse(QString::fromLatin1(line)));
}

CardFacts facts(const QString &name, bool nameKnown = true)
{
    CardFacts f;
    f.nameKnown = nameKnown;
    f.name = name;
    f.sourceChosenKnown = true;
    return f;
}
} // namespace

TEST(NamedCardReadersSpecTest, TheSelectorIsSupported)
{
    EXPECT_TRUE(ValidSelector::parse("Card.NamedCard").isSupported());
    EXPECT_TRUE(ValidSelector::parse("Creature.NamedCard+YouCtrl").isSupported());
}

TEST(NamedCardReadersSpecTest, MatchesTheStoredNameOnly)
{
    const ValidSelector sel = ValidSelector::parse("Card.NamedCard");
    CardFacts a = facts("Made Up One");
    a.sourceChosenName = "Made Up One";
    EXPECT_EQ(sel.matches(a), Match::Yes);
    CardFacts b = facts("Made Up Two");
    b.sourceChosenName = "Made Up One";
    EXPECT_EQ(sel.matches(b), Match::No);
}

TEST(NamedCardReadersSpecTest, NothingNamedMatchesNothingAndNoSourceStaysUnknown)
{
    const ValidSelector sel = ValidSelector::parse("Card.NamedCard");
    CardFacts none = facts("Made Up One");
    EXPECT_EQ(sel.matches(none), Match::No);
    CardFacts noSource = facts("Made Up One");
    noSource.sourceChosenKnown = false;
    noSource.sourceChosenName = "Made Up One";
    EXPECT_EQ(sel.matches(noSource), Match::Unknown);
}

TEST(NamedCardReadersSpecTest, AHiddenOrUnreadableNameDoesNotLeakOrMatch)
{
    const ValidSelector sel = ValidSelector::parse("Card.NamedCard");
    CardFacts down = facts(QString(), false);
    down.nameless = true;
    down.sourceChosenName = "Made Up One";
    EXPECT_EQ(sel.matches(down), Match::No);
    CardFacts unreadable = facts(QString(), false);
    unreadable.sourceChosenName = "Made Up One";
    EXPECT_EQ(sel.matches(unreadable), Match::Unknown);
}

TEST(NamedCardReadersSpecTest, StaticsThatReadTheNameAreSupported)
{
    EXPECT_TRUE(staticReasons("Mode$ CantBeCast | ValidCard$ Card.NamedCard | Caster$ Player.Opponent").isEmpty());
    EXPECT_TRUE(staticReasons("Mode$ CantBeActivated | ValidCard$ Card.NamedCard | ValidSA$ Activated").isEmpty());
}

TEST(NamedCardReadersSpecTest, TheChainMayReadTheName)
{
    EXPECT_TRUE(
        abilitySupported("NameCard | Cost$ T | Defined$ You | ChooseFromList$ Alpha One,Beta Two | SubAbility$ DBD",
                         "SVar:DBD:DB$ DestroyAll | ValidCards$ Card.NamedCard"));
}

TEST(NamedCardReadersSpecTest, OutOfScopeShapesStayRefused)
{
    // Free naming, a value read of the name, and an unknown selector word stay manual.
    // NameCard with a Card.NamedCard reader is supported since N1 (#1477).
    EXPECT_TRUE(abilitySupported("NameCard | Cost$ T | Defined$ You | ValidCards$ Card | SubAbility$ DBD",
                                  "SVar:DBD:DB$ Destroy | ValidTgts$ Card.NamedCard"));
    // A spell has no permanent to keep the name on.
    EXPECT_FALSE(supported("NameCard | Defined$ You | ChooseFromList$ A One,B Two | SubAbility$ DBD",
                           "SVar:DBD:DB$ Destroy | ValidTgts$ Card.NamedCard"));
    EXPECT_FALSE(ValidSelector::parse("Card.NamedCardFoo").isSupported());
}
