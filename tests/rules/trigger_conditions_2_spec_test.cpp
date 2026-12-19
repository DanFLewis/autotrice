/** @file trigger_conditions_2_spec_test.cpp
 *  @brief Parsing of Mode$ AbilityCast ValidSA$ / ValidCard$, Mode$ CounterAdded ValidSource$, and a presence gate over
 *         the battlefield and the graveyard together.
 *  @ingroup Tests
 */

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/trigger_spec.h>

using rules::TriggerSpec;

namespace
{

TriggerSpec parse(const QString &line)
{
    const rules::CardScript script = rules::CardScript::parse(
        QStringLiteral("Name:Sample\nManaCost:1\nTypes:Creature Test\nPT:1/1\nT:%1 | Execute$ Trig\n"
                       "SVar:Trig:DB$ Draw\n")
            .arg(line));
    return TriggerSpec::parse(script.faces.first().triggers.first());
}

std::string reasons(const TriggerSpec &spec)
{
    return spec.unsupported.join(QStringLiteral(", ")).toStdString();
}

TEST(AbilityCastSpec, TheKindsAPermanentAloneHasNeedNoZone)
{
    for (const char *kind : {"Loyalty", "Boast", "PowerUp"}) {
        const TriggerSpec spec =
            parse(QStringLiteral("Mode$ AbilityCast | ValidActivatingPlayer$ You | ValidSA$ Activated.%1").arg(kind));
        EXPECT_TRUE(spec.unsupported.isEmpty()) << kind << ": " << reasons(spec);
        EXPECT_EQ(spec.event, TriggerSpec::Event::AbilityActivated);
        EXPECT_EQ(spec.activationKind, QString::fromLatin1(kind));
    }
    const TriggerSpec named = parse("Mode$ AbilityCast | ValidCard$ Planeswalker.Chandra | ValidSA$ Activated.Loyalty");
    EXPECT_TRUE(named.unsupported.isEmpty()) << reasons(named);
    EXPECT_FALSE(named.activationFromBattlefield);
}

TEST(AbilityCastSpec, ANonManaAbilityOfAPermanent)
{
    for (const char *line :
         {"ValidCard$ Artifact.inZoneBattlefield,Creature.inZoneBattlefield | "
          "ValidSA$ SpellAbility.!ManaAbility",
          "ValidCard$ Creature.EquippedBy+inRealZoneBattlefield | ValidSA$ SpellAbility.!ManaAbility",
          "ValidCard$ Permanent.inZoneBattlefield | ValidSA$ Activated.!ManaAbility"}) {
        const TriggerSpec spec = parse(QStringLiteral("Mode$ AbilityCast | ") + line);
        EXPECT_TRUE(spec.unsupported.isEmpty()) << line << ": " << reasons(spec);
        EXPECT_TRUE(spec.activationFromBattlefield);
        EXPECT_TRUE(spec.activationKind.isEmpty());
    }
}

TEST(AbilityCastSpec, ExhaustKeepsItsOwnEvent)
{
    const TriggerSpec spec = parse("Mode$ AbilityCast | ValidActivatingPlayer$ You | ValidSA$ Activated.Exhaust");
    EXPECT_TRUE(spec.unsupported.isEmpty()) << reasons(spec);
    EXPECT_EQ(spec.event, TriggerSpec::Event::ExhaustActivated);
    EXPECT_FALSE(parse("Mode$ AbilityCast | ValidCard$ Creature | ValidSA$ Activated.Exhaust").unsupported.isEmpty());
}

TEST(AbilityCastSpec, FormsTheEventCannotTellStayManual)
{
    for (const char *line :
         {"ValidCard$ Artifact,Creature.inZoneBattlefield | ValidSA$ SpellAbility.!ManaAbility",
          "ValidCard$ Artifact,Creature.inZoneBattlefield | ValidSA$ Activated.Loyalty",
          "ValidCard$ Card.Self | ValidSA$ Activated.Outlast", "ValidSA$ Activated.Eternalize,Activated.Embalm",
          "ValidSA$ Activated.Loyalty | TargetsValid$ Player",
          "ValidSA$ Activated.Loyalty | ValidActivatingPlayer$ Player.EnchantedBy"}) {
        EXPECT_FALSE(parse(QStringLiteral("Mode$ AbilityCast | ") + line).unsupported.isEmpty()) << line;
    }
    // The activation record (CS10, #1611) lets the event tell these forms apart.
    for (const char *line : {"ValidCard$ Elemental.inZoneBattlefield", "ValidSA$ SpellAbility.!ManaAbility",
                             "ValidCard$ Artifact | ValidSA$ SpellAbility.!ManaAbility",
                             "ValidCard$ Artifact.inZoneBattlefield | ValidSA$ Activated.!hasTapCost",
                             "ValidSA$ Activated.Loyalty+CountersRemovedToPayGE2"}) {
        EXPECT_TRUE(parse(QStringLiteral("Mode$ AbilityCast | ") + line).unsupported.isEmpty()) << line;
    }
}

TEST(AbilityCastSpec, FormsTheEventCanTellParse)
{
    // No ValidSA$ hears mana abilities too; !ManaAbility and !hasTapCost are read from the event.
    const TriggerSpec any = parse("Mode$ AbilityCast | ValidCard$ Elemental.inZoneBattlefield");
    EXPECT_TRUE(any.unsupported.isEmpty()) << reasons(any);
    EXPECT_TRUE(any.activationFromBattlefield);
    EXPECT_TRUE(any.activationIncludesMana);
    // cycling and unearth count too: they are activated abilities that are not mana abilities.
    const TriggerSpec notMana = parse("Mode$ AbilityCast | ValidSA$ SpellAbility.!ManaAbility");
    EXPECT_TRUE(notMana.unsupported.isEmpty()) << reasons(notMana);
    EXPECT_FALSE(notMana.activationIncludesMana);
    const TriggerSpec artifact = parse("Mode$ AbilityCast | ValidCard$ Artifact | ValidSA$ SpellAbility.!ManaAbility");
    EXPECT_TRUE(artifact.unsupported.isEmpty()) << reasons(artifact);
    EXPECT_FALSE(artifact.activationIncludesMana);
    const TriggerSpec noTap =
        parse("Mode$ AbilityCast | ValidCard$ Artifact.inZoneBattlefield | ValidSA$ Activated.!hasTapCost");
    EXPECT_TRUE(noTap.unsupported.isEmpty()) << reasons(noTap);
    EXPECT_EQ(noTap.activationTapCost, -1);
    const TriggerSpec loyalty = parse("Mode$ AbilityCast | ValidSA$ Activated.Loyalty+CountersRemovedToPayGE2");
    EXPECT_TRUE(loyalty.unsupported.isEmpty()) << reasons(loyalty);
    EXPECT_EQ(loyalty.activationKind, QStringLiteral("Loyalty"));
    EXPECT_TRUE(loyalty.activationAlsoKinds.contains(QStringLiteral("CountersRemovedToPayGE2")));
}

TEST(AbilityCastSpec, CopyingTheAbility)
{
    const QString card =
        QStringLiteral("Name:Sample\nManaCost:1\nTypes:Artifact Equipment\n"
                       "T:Mode$ AbilityCast | ValidCard$ Creature.EquippedBy+inRealZoneBattlefield | "
                       "ValidSA$ SpellAbility.!ManaAbility | TriggerZones$ Battlefield | Execute$ Trig\n"
                       "SVar:Trig:%1\n");
    const auto supported = [&](const QString &effect) {
        const rules::CardScript script = rules::CardScript::parse(card.arg(effect));
        return rules::checkSupport(script.faces.first()).abilities.value(0).supported;
    };
    EXPECT_TRUE(supported("DB$ CopySpellAbility | Defined$ TriggeredSpellAbility | MayChooseTarget$ True"));
    // Who activated it is not kept for the chain yet.
    EXPECT_FALSE(supported("DB$ DealDamage | Defined$ TriggeredActivator | NumDmg$ 2"));
}

TEST(CounterAddedSpec, ValidSource)
{
    const QString base = QStringLiteral("Mode$ CounterAdded | ValidCard$ Creature.Other | CounterType$ P1P1");
    const TriggerSpec you = parse(base + QStringLiteral(" | ValidSource$ You"));
    EXPECT_TRUE(you.unsupported.isEmpty()) << reasons(you);
    EXPECT_EQ(you.activator, TriggerSpec::PlayerFilter::You);
    EXPECT_EQ(parse(base).activator, TriggerSpec::PlayerFilter::Any);
    EXPECT_TRUE(parse(base + QStringLiteral(" | ValidSource$ Creature"))
                    .unsupported.contains(QStringLiteral("trigger-param:CounterAdded.ValidSource")));
}

TEST(PresenceGateSpec, YourBattlefieldAndGraveyardTogether)
{
    const QString base = QStringLiteral(
        "Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Card.Self | IsPresent$ %1%2");
    const QString zones = QStringLiteral(" | PresentZone$ Battlefield,Graveyard");
    const QString yours = QStringLiteral(" | PresentPlayer$ You");
    const TriggerSpec spec = parse(base.arg("Desert", zones + yours));
    EXPECT_TRUE(spec.unsupported.isEmpty()) << reasons(spec);
    EXPECT_TRUE(spec.gate.conditional);
    for (const QString &line : {base.arg("Desert", zones), base.arg("Desert", zones + " | PresentPlayer$ Opponent"),
                                base.arg("Desert.tapped", zones + yours),
                                base.arg("Desert", zones + yours + " | CheckSVar$ Count$CardPower")}) {
        EXPECT_TRUE(parse(line).unsupported.isEmpty()) << line.toStdString();
    }
    EXPECT_FALSE(
        parse(base.arg("Desert", QStringLiteral(" | PresentZone$ Battlefield,Stack") + yours)).unsupported.isEmpty());
}

} // namespace
