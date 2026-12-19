/** @file gain_control_mass_spec_test.cpp
 *  @brief W21-8 GAINCONTROL-MASS: `GainControl | AllValid$` with no target or Defined$ is "gain control of all
 * <selector>", for good or until end of turn, optionally untapped and with haste. Anything else beside it stays manual.
 *  @ingroup Tests
 */

#include <gtest/gtest.h>
#include <libcockatrice/rules/control_spec.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
ControlSpec control(const QString &line)
{
    return ControlSpec::parse(ScriptAbility::parse(line));
}
QStringList reasons(const QString &line)
{
    return checkAbilityLink(ScriptAbility::parse(line));
}
} // namespace

TEST(GainControlMass, ReadsTheEndOfTurnTakeWithUntapAndHaste)
{
    const ControlSpec s =
        control("SP$ GainControl | AllValid$ Creature | Untap$ True | AddKWs$ Haste | LoseControl$ EOT");
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.allValid, "Creature");
    EXPECT_TRUE(s.untap);
    EXPECT_EQ(s.addKeywords, QStringList{"Haste"});
    EXPECT_EQ(s.duration, ControlSpec::Duration::UntilEndOfTurn);
    EXPECT_TRUE(
        reasons("SP$ GainControl | AllValid$ Creature | Untap$ True | AddKWs$ Haste | LoseControl$ EOT").isEmpty());
}

TEST(GainControlMass, ReadsThePermanentTakeWithOrWithoutNewController)
{
    EXPECT_TRUE(reasons("SP$ GainControl | AllValid$ Permanent.YouOwn").isEmpty());
    EXPECT_TRUE(reasons("SP$ GainControl | AllValid$ Creature.OppCtrl | NewController$ You").isEmpty());
    EXPECT_EQ(control("SP$ GainControl | AllValid$ Creature.OppCtrl").duration, ControlSpec::Duration::Indefinite);
}

TEST(GainControlMass, OtherShapesStayManual)
{
    // Another controller, another duration, a remembered result, a target or a Defined$ beside it, a player named by a
    // target, and a selector the engine cannot test.
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature | NewController$ Targeted").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature | LoseControl$ LeavesPlay").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature | RememberControlled$ True").isEmpty());
    // AllValid with a targeted player is supported since M2-2 (#1578).
    EXPECT_TRUE(reasons("SP$ GainControl | AllValid$ Creature | ValidTgts$ Opponent").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature | Defined$ Self").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature.TargetedPlayerCtrl").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature.ControlledBy TriggeredTarget").isEmpty());
    EXPECT_FALSE(reasons("SP$ GainControl | AllValid$ Creature.madeUpTest").isEmpty());
    // Keywords only apply until end of turn, so an indefinite take with AddKWs is refused.
    EXPECT_TRUE(control("SP$ GainControl | AllValid$ Creature | AddKWs$ Haste").reasons.contains("param:GainControl.AddKWs"));
    // No subject at all reads Defined$ Self (A1), so it is not a mass take.
    EXPECT_EQ(control("SP$ GainControl | NewController$ You").defined, "Self");
}
