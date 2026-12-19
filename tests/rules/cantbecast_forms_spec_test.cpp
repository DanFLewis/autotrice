// CantBeCast statics: remaining Valid, Caster and Condition forms.
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/cast_restriction.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
QStringList reasonsOf(const char *line)
{
    CardFace face;
    return checkStaticLine(face, ScriptAbility::parse(QString::fromLatin1(line)));
}
CastRestrictionStatic parse(const char *line)
{
    return CastRestrictionStatic::parse(ScriptAbility::parse(QString::fromLatin1(line)));
}
} // namespace

// Forms the parser already read: pinned.
TEST(CantbecastFormsSpecTest, ValidCardAndCasterFiltersAlreadyRead)
{
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.nonCreature | Caster$ You").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Instant,Sorcery | Caster$ You").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.cmcLE3 | Caster$ Opponent").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | Caster$ You.!Active").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card | Caster$ Player.Opponent").isEmpty());
}

TEST(CantbecastFormsSpecTest, SimpleConditionsAlreadyRead)
{
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.Self | CheckSVar$ X | SVarCompare$ EQ0 | EffectZone$ All")
                    .isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.Self | EffectZone$ All | IsPresent$ Snow.Land+YouCtrl | "
                          "PresentCompare$ EQ0")
                    .isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card | Condition$ PlayerTurn | Caster$ Opponent").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card | Condition$ PlayerTurn | Caster$ Opponent | "
                          "IsPresent$ Card.Self+AttachedTo Creature")
                    .isEmpty());
}

TEST(CantbecastFormsSpecTest, NotCastFromTheirHandIsRead)
{
    const CastRestrictionStatic s =
        parse("Mode$ CantBeCast | ValidCard$ Card.!wasCastFromTheirHand | Caster$ Opponent");
    EXPECT_TRUE(s.isSupported());
    EXPECT_TRUE(s.notFromCasterHand);
    EXPECT_EQ(s.who, ValidSelector::PlayerWord::Opponent);
    EXPECT_TRUE(s.card.unsupported.isEmpty());
    // Another term in the same clause is kept.
    const CastRestrictionStatic more = parse("Mode$ CantBeCast | ValidCard$ Card.!wasCastFromTheirHand+nonLand");
    EXPECT_TRUE(more.isSupported());
    EXPECT_TRUE(more.notFromCasterHand);
    EXPECT_FALSE(parse("Mode$ CantBeCast | ValidCard$ Card").notFromCasterHand);
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.!wasCastFromTheirHand | Caster$ Opponent").isEmpty());
}

TEST(CantbecastFormsSpecTest, UnsupportedFormsStayManual)
{
    // Only CantBeCast reads it, and only in a single clause.
    // Card.!wasCastFromTheirHand reads under CantBeActivated and in multi-clause lists since CS4 (#1586).
    EXPECT_TRUE(reasonsOf("Mode$ CantBeActivated | ValidCard$ Card.!wasCastFromTheirHand").isEmpty());
    EXPECT_TRUE(reasonsOf("Mode$ CantBeCast | ValidCard$ Creature.!wasCastFromTheirHand,Artifact").isEmpty());
    EXPECT_FALSE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.NamedCardFoo | Caster$ Player.Opponent").isEmpty());
    EXPECT_FALSE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card.SharesColorWith LastCastThisTurn").isEmpty());
    EXPECT_FALSE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card | Caster$ Player.attackedBySourceThisCombat").isEmpty());
    EXPECT_FALSE(reasonsOf("Mode$ CantBeCast | ValidCard$ Card | cmcGT$ Turns | Caster$ Opponent").isEmpty());
}
