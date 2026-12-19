// Continuous RemoveKeyword$: the affected permanents lose the named plain keywords while the static applies.
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
FaceSupport supportOf(const char *staticLine)
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Enchantment Creature\nPT:1/1\nS:") +
                         QString::fromLatin1(staticLine) + QLatin1Char('\n');
    return checkSupport(CardScript::parse(text).faces[0]);
}

bool vetoed(const char *staticLine)
{
    return supportOf(staticLine).vetoed;
}
} // namespace

TEST(RemovekeywordSpecTest, ParsesKeywordsAndSelector)
{
    const KeywordRemoval r = KeywordRemoval::parse(ScriptAbility::parse(
        QStringLiteral("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample & First Strike")));
    EXPECT_TRUE(r.supported()) << r.unsupported.join(',').toStdString();
    EXPECT_EQ(r.keywords, (QStringList{"Trample", "First Strike"}));
}

TEST(RemovekeywordSpecTest, PlainRemovalIsSupported)
{
    EXPECT_FALSE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample | "
                        "Description$ Creatures your opponents control lose trample."));
    EXPECT_FALSE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ First Strike"));
}

TEST(RemovekeywordSpecTest, AffectedDefinedSelfIsSupported)
{
    EXPECT_FALSE(vetoed("Mode$ Continuous | AffectedDefined$ Self | RemoveKeyword$ Flying"));
}

TEST(RemovekeywordSpecTest, ParameterisedKeywordsStayManual)
{
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Protection:Card.Red"));
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Ward:2"));
}

TEST(RemovekeywordSpecTest, UnknownKeywordStaysManual)
{
    // Banding is a known keyword since L7 (#1553).
    EXPECT_FALSE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Banding"));
}

TEST(RemovekeywordSpecTest, EmptyRemovalStaysManual)
{
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ "));
}

TEST(RemovekeywordSpecTest, OtherFormsStayManual)
{
    // Mixed with a grant or a gate, outside the battlefield, or with a selector that reads keywords.
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample | AddKeyword$ Flying"));
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample | "
                       "IsPresent$ Creature.YouCtrl"));
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample | "
                       "AffectedZone$ Graveyard"));
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.withFlying | RemoveKeyword$ Trample"));
    EXPECT_TRUE(vetoed("Mode$ Continuous | Affected$ Creature.OppCtrl | RemoveKeyword$ Trample | "
                       "RemoveAllAbilities$ True"));
}
