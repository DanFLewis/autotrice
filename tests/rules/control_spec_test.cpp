// The cards below are made up, written in Forge's script syntax. The real-corpus count at the end reads Forge
// scripts from FORGE_CARDSFOLDER at runtime when it is set and is skipped otherwise.

#include <QMap>
#include <gtest/gtest.h>
#include <iostream>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/control_spec.h>

using namespace rules;

namespace
{
ControlSpec ability(const QString &line)
{
    return ControlSpec::parse(ScriptAbility::parse(line));
}

ControlSpec staticLine(const QString &line)
{
    return ControlSpec::parse(ScriptAbility::parse(line));
}
} // namespace

TEST(ControlSpecGain, ThreatenShape)
{
    const ControlSpec s = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Creature | LoseControl$ EOT | Untap$ True | "
                                                 "AddKWs$ Haste | SpellDescription$ Steal it for a turn."));
    EXPECT_EQ(s.api, ControlSpec::Api::GainControl);
    EXPECT_EQ(s.kind, "SP");
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.validTgts, "Creature");
    EXPECT_EQ(s.newController, "You");
    EXPECT_TRUE(s.endOfTurn);
    EXPECT_FALSE(s.leavesPlay);
    EXPECT_TRUE(s.untap);
    EXPECT_EQ(s.addKeywords, QStringList{"Haste"});
    EXPECT_EQ(s.duration, ControlSpec::Duration::UntilEndOfTurn);
}

TEST(ControlSpecGain, IndefiniteSteal)
{
    const ControlSpec s = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Creature.OppCtrl | TgtPrompt$ Pick"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.duration, ControlSpec::Duration::Indefinite);
    EXPECT_FALSE(s.untap);
    EXPECT_TRUE(s.addKeywords.isEmpty());
    EXPECT_TRUE(s.loseControl.isEmpty());
}

TEST(ControlSpecGain, WhileSourceConditions)
{
    const ControlSpec s = ability(
        QStringLiteral("AB$ GainControl | Cost$ 1 R R T | ValidTgts$ Artifact | LoseControl$ Untap,LeavesPlay,LoseControl,StaticCommandCheck"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_TRUE(s.untapCondition);
    EXPECT_TRUE(s.leavesPlay);
    EXPECT_TRUE(s.loseControlCondition);
    EXPECT_TRUE(s.staticCommandCheck);
    EXPECT_FALSE(s.endOfTurn);
    EXPECT_EQ(s.duration, ControlSpec::Duration::WhileSource);
    EXPECT_EQ(s.loseControl.size(), 4);
}

TEST(ControlSpecGain, SeveralKeywords)
{
    const ControlSpec s = ability(QStringLiteral("DB$ GainControl | Defined$ Targeted | LoseControl$ EOT | AddKWs$ Haste & Flying"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.defined, "Targeted");
    EXPECT_EQ(s.addKeywords, (QStringList{"Haste", "Flying"}));
}

TEST(ControlSpecGain, DonateToTargetedPlayer)
{
    const ControlSpec s = ability(QStringLiteral("AB$ GainControl | Cost$ 2 | Defined$ Self | ValidTgts$ Opponent"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_TRUE(s.targetsPlayer);
    EXPECT_TRUE(s.opponentOnly);
    EXPECT_TRUE(s.controllerIsTarget);
}

TEST(ControlSpecGain, NewControllerReferences)
{
    const ControlSpec a = ability(QStringLiteral("DB$ GainControl | Defined$ Self | NewController$ TriggeredPlayer"));
    EXPECT_TRUE(a.isSupported());
    EXPECT_EQ(a.newController, "TriggeredPlayer");
    const ControlSpec b = ability(QStringLiteral("DB$ GainControl | Defined$ Self | NewController$ Player.Chosen"));
    EXPECT_TRUE(b.isSupported());
    const ControlSpec c = ability(QStringLiteral("DB$ GainControl | Defined$ Self | NewController$ Player.withMostLife"));
    EXPECT_FALSE(c.isSupported());
    EXPECT_TRUE(c.reasons.contains("newController:Player.withMostLife"));
}

TEST(ControlSpecGain, TargetCounts)
{
    const ControlSpec s = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Artifact | TargetMin$ 0 | TargetMax$ 2"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.targetMin, 0);
    EXPECT_EQ(s.targetMax, 2);
    const ControlSpec x = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Artifact | TargetMax$ X"));
    EXPECT_FALSE(x.isSupported());
    EXPECT_TRUE(x.reasons.contains("param:TargetMax"));
}

TEST(ControlSpecGain, UnsupportedParamsGetReasons)
{
    // W21-8: the plain mass take is read now; a target beside AllValid$ is not.
    EXPECT_TRUE(
        ability(QStringLiteral("SP$ GainControl | AllValid$ Creature.OppCtrl | NewController$ You")).isSupported());
    // AllValid with a targeted player is read since M2-2 (#1578).
    EXPECT_FALSE(ability(QStringLiteral("SP$ GainControl | AllValid$ Creature.OppCtrl | ValidTgts$ Player"))
                     .reasons.contains("param:AllValid"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ GainControl | ValidTgts$ Creature | RememberControlled$ True"))
                    .reasons.contains("param:RememberControlled"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ GainControl | ValidTgts$ Creature | UnlessCost$ 2 | UnlessPayer$ You"))
                    .reasons.contains("param:UnlessCost"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ GainControl | ValidTgts$ Creature | ConditionCheckSVar$ X"))
                    .reasons.contains("param:ConditionCheckSVar"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ GainControl | ValidTgts$ Creature | Optional$ True"))
                    .reasons.contains("param:Optional"));
}

TEST(ControlSpecGain, UnsupportedValuesGetReasons)
{
    const ControlSpec dur = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Creature | LoseControl$ EndOfCombat"));
    EXPECT_FALSE(dur.isSupported());
    EXPECT_TRUE(dur.reasons.contains("loseControl:EndOfCombat"));
    const ControlSpec remembered = ability(QStringLiteral("DB$ GainControl | Defined$ ChosenCard"));
    EXPECT_TRUE(remembered.reasons.contains("defined:ChosenCard"));
    const ControlSpec cmc = ability(QStringLiteral("SP$ GainControl | ValidTgts$ Creature.cmcLEX"));
    EXPECT_FALSE(cmc.isSupported());
    EXPECT_FALSE(cmc.reasons.filter("valid:").isEmpty());
    const ControlSpec both = ability(QStringLiteral("DB$ GainControl | ValidTgts$ Creature | Defined$ Self"));
    EXPECT_TRUE(both.reasons.contains("shape:targetAndDefined"));
    const ControlSpec none = ability(QStringLiteral("DB$ GainControl | NewController$ You"));
    EXPECT_TRUE(none.isSupported());
    EXPECT_EQ(none.defined, "Self");
}

TEST(ControlSpecExchange, TwoTargets)
{
    const ControlSpec s = ability(
        QStringLiteral("SP$ ExchangeControl | ValidTgts$ Creature | TargetMin$ 2 | TargetMax$ 2 | SpellDescription$ Swap two."));
    EXPECT_EQ(s.api, ControlSpec::Api::ExchangeControl);
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.targetMin, 2);
    EXPECT_EQ(s.targetMax, 2);
    EXPECT_EQ(s.duration, ControlSpec::Duration::Indefinite);
    const ControlSpec sameType = ability(QStringLiteral("SP$ ExchangeControl | ValidTgts$ Permanent | TargetMin$ 2 | "
                                                        "TargetMax$ 2 | TargetsWithSameCardType$ True"));
    EXPECT_TRUE(sameType.isSupported());
    EXPECT_TRUE(sameType.sameCardType);
}

TEST(ControlSpecExchange, SourceAndOneTarget)
{
    const ControlSpec s = ability(QStringLiteral("AB$ ExchangeControl | Cost$ 5 | Defined$ Self | ValidTgts$ Permanent.nonLand"));
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.defined, "Self");
}

TEST(ControlSpecExchange, UnsupportedShapes)
{
    EXPECT_TRUE(ability(QStringLiteral("SP$ ExchangeControl | ValidTgts$ Permanent | TargetMin$ 2 | TargetMax$ 2 | "
                                       "TargetsWithSharedCardType$ ParentTarget"))
                    .reasons.contains("param:TargetsWithSharedCardType"));
    EXPECT_TRUE(ability(QStringLiteral("SP$ ExchangeControl | ValidTgts$ Creature"))
                    .reasons.contains("shape:exchangeTargetCount"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ ExchangeControl | Defined$ Remembered | SubAbility$ DBCleanup"))
                    .reasons.contains("defined:Remembered"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ ExchangeControl | Defined$ Self | ValidTgts$ Creature | Optional$ True"))
                    .reasons.contains("param:Optional"));
}

TEST(ControlSpecPlayer, ControlTargetPlayer)
{
    const ControlSpec s = ability(QStringLiteral("AB$ ControlPlayer | Cost$ 4 T | ValidTgts$ Player | SpellDescription$ Drive."));
    EXPECT_EQ(s.api, ControlSpec::Api::ControlPlayer);
    EXPECT_TRUE(s.isSupported());
    EXPECT_TRUE(s.targetsPlayer);
    EXPECT_EQ(s.duration, ControlSpec::Duration::NextTurn);
    EXPECT_EQ(s.newController, "You");
}

TEST(ControlSpecPlayer, ControllerAndDefined)
{
    const ControlSpec a = ability(QStringLiteral("DB$ ControlPlayer | Defined$ Player.Chosen | Controller$ ParentTarget"));
    EXPECT_TRUE(a.isSupported());
    EXPECT_EQ(a.defined, "Player.Chosen");
    EXPECT_EQ(a.newController, "ParentTarget");
    const ControlSpec combat = ability(QStringLiteral("SP$ ControlPlayer | ValidTgts$ Opponent | Combat$ True"));
    EXPECT_FALSE(combat.isSupported());
    EXPECT_TRUE(combat.reasons.contains("param:Combat"));
    EXPECT_TRUE(ability(QStringLiteral("DB$ ControlPlayer | ValidTgts$ Opponent | Condition$ OptionalCost"))
                    .reasons.contains("param:Condition"));
}

TEST(ControlSpecStatic, ControlEnchanted)
{
    const ControlSpec s =
        staticLine(QStringLiteral("Mode$ Continuous | AffectedDefined$ Enchanted | GainControl$ You | Description$ You control it."));
    EXPECT_EQ(s.api, ControlSpec::Api::Static);
    EXPECT_TRUE(s.isSupported());
    EXPECT_EQ(s.newController, "You");
    EXPECT_EQ(s.affectedDefined, "Enchanted");
    EXPECT_EQ(s.duration, ControlSpec::Duration::WhileSource);
}

TEST(ControlSpecStatic, AffectedSelectorAndUnsupported)
{
    const ControlSpec filtered = staticLine(
        QStringLiteral("Mode$ Continuous | AffectedDefined$ Enchanted | Affected$ Permanent | GainControl$ You"));
    EXPECT_TRUE(filtered.isSupported());
    EXPECT_EQ(filtered.affected, "Permanent");
    const ControlSpec monarch =
        staticLine(QStringLiteral("Mode$ Continuous | AffectedDefined$ Enchanted | GainControl$ Player.isMonarch"));
    EXPECT_FALSE(monarch.isSupported());
    EXPECT_TRUE(monarch.reasons.contains("newController:Player.isMonarch"));
    const ControlSpec conditional = staticLine(
        QStringLiteral("Mode$ Continuous | AffectedDefined$ Enchanted | GainControl$ You | Condition$ PlayerTurn"));
    EXPECT_TRUE(conditional.reasons.contains("param:Condition"));
    const ControlSpec extra = staticLine(
        QStringLiteral("Mode$ Continuous | Affected$ Creature.YouCtrl | GainControl$ You | AddKeyword$ Haste"));
    EXPECT_TRUE(extra.reasons.contains("param:AddKeyword"));
}

TEST(ControlSpecParse, IgnoresOtherLines)
{
    EXPECT_EQ(ability(QStringLiteral("SP$ Destroy | ValidTgts$ Creature")).api, ControlSpec::Api::None);
    // GainControlVariant is now read (CTRL-S1a); an unsupported param still leaves a reason.
    const ControlSpec variant = ability(QStringLiteral("SP$ GainControlVariant | AllValid$ Creature"));
    EXPECT_EQ(variant.api, ControlSpec::Api::GainControlVariant);
    EXPECT_FALSE(variant.isSupported());
    EXPECT_EQ(staticLine(QStringLiteral("Mode$ Continuous | Affected$ Creature | AddPower$ 1")).api, ControlSpec::Api::None);
    EXPECT_EQ(staticLine(QStringLiteral("Mode$ CantAttack | GainControl$ You")).api, ControlSpec::Api::None);
    EXPECT_FALSE(ControlSpec().isSupported());
}

TEST(ControlSpecFace, FindsAbilitiesStaticsAndSubAbilities)
{
    const CardScript script = CardScript::parse(QStringLiteral(
        "Name:Made Up Mind Thief\n"
        "ManaCost:2 U\n"
        "Types:Creature Wizard\n"
        "A:AB$ GainControl | Cost$ T | ValidTgts$ Creature | LoseControl$ EOT | SubAbility$ DBSwap\n"
        "SVar:DBSwap:DB$ ExchangeControl | Defined$ Self | ValidTgts$ Creature.OppCtrl\n"
        "S:Mode$ Continuous | AffectedDefined$ Enchanted | GainControl$ You\n"
        "SVar:X:Count$Valid Creature.YouCtrl\n"));
    const QList<ControlSpec> specs = ControlSpec::parseFace(script.faces.value(0));
    ASSERT_EQ(specs.size(), 3);
    int supported = 0;
    QMap<int, int> byApi;
    for (const ControlSpec &s : specs) {
        supported += s.isSupported();
        ++byApi[int(s.api)];
    }
    EXPECT_EQ(supported, 3);
    EXPECT_EQ(byApi.size(), 3);
}

TEST(ControlSpecCorpus, RealFileCounts)
{
    const QString folder = qEnvironmentVariable("FORGE_CARDSFOLDER");
    if (folder.isEmpty()) {
        GTEST_SKIP() << "set FORGE_CARDSFOLDER to count real scripts";
    }
    CardScriptLibrary library;
    ASSERT_GT(library.index(folder), 0);
    // Per API: files with at least one such line, and files where every such line is supported.
    QMap<QString, int> files, full;
    QMap<QString, int> reasons;
    const QMap<ControlSpec::Api, QString> names = {{ControlSpec::Api::GainControl, "GainControl"},
                                                   {ControlSpec::Api::ExchangeControl, "ExchangeControl"},
                                                   {ControlSpec::Api::ControlPlayer, "ControlPlayer"},
                                                   {ControlSpec::Api::Static, "Static GainControl$"}};
    for (const QString &path : library.paths()) {
        const auto script = library.load(path);
        if (!script) {
            continue;
        }
        QMap<QString, bool> allOk;
        for (const CardFace &face : script->faces) {
            for (const ControlSpec &s : ControlSpec::parseFace(face)) {
                const QString name = names.value(s.api);
                allOk[name] = allOk.value(name, true) && s.isSupported();
                for (const QString &r : s.reasons) {
                    ++reasons[name + " " + r];
                }
            }
        }
        for (auto it = allOk.cbegin(); it != allOk.cend(); ++it) {
            ++files[it.key()];
            full[it.key()] += it.value();
        }
    }
    for (auto it = files.cbegin(); it != files.cend(); ++it) {
        std::cout << "ControlSpec " << it.key().toStdString() << ": " << it.value() << " files, " << full.value(it.key())
                  << " parse fully\n";
    }
    for (auto it = reasons.cbegin(); it != reasons.cend(); ++it) {
        if (it.value() >= 3) {
            std::cout << "  reason " << it.key().toStdString() << " x" << it.value() << "\n";
        }
    }
    EXPECT_GT(files.value("GainControl"), 0);
}

TEST(ControlSpecGain, ManaValueXTargetNeedsAReadableX)
{
    const ScriptAbility dominate = ScriptAbility::parse(
        QStringLiteral("SP$ GainControl | ValidTgts$ Creature.cmcLEX | SpellDescription$ Gain control."));
    EXPECT_FALSE(ControlSpec::parse(dominate).isSupported());
    EXPECT_TRUE(ControlSpec::parse(dominate, true).isSupported());
}
