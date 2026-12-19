// Costs below are made up in Forge syntax. With FORGE_CARDSFOLDER set, the last test reads the real scripts.

#include <QFile>
#include <gtest/gtest.h>
#include <libcockatrice/rules/alt_cast_spec.h>
#include <libcockatrice/rules/card_script.h>

using namespace rules;

namespace
{
AlternativeCostStatic alt(const char *cost)
{
    return AlternativeCostStatic::parse(
        ScriptAbility::parse(QStringLiteral("Mode$ AlternativeCost | ValidSA$ Spell.Self | EffectZone$ All | Cost$ ") +
                             QLatin1String(cost)),
        {});
}
} // namespace

TEST(AltCostDiscardTapSpec, DiscardOfAType)
{
    const AlternativeCostStatic s = alt("Discard<1/Swamp/Swamp card>");
    ASSERT_TRUE(s.isSupported()) << s.reasons.join(", ").toStdString();
    ASSERT_EQ(s.picks.size(), 1);
    EXPECT_EQ(s.picks[0].kind, AltCostPick::Discard);
    EXPECT_EQ(s.picks[0].count, 1);
    EXPECT_TRUE(s.cost.parts.isEmpty()) << "the pick leaves the cost the pool pays";
}

TEST(AltCostDiscardTapSpec, TapOfATypeAloneAndWithMana)
{
    const AlternativeCostStatic dwarves = alt("tapXType<3/Dwarf>");
    ASSERT_TRUE(dwarves.isSupported()) << dwarves.reasons.join(", ").toStdString();
    ASSERT_EQ(dwarves.picks.size(), 1);
    EXPECT_EQ(dwarves.picks[0].kind, AltCostPick::Tap);
    EXPECT_EQ(dwarves.picks[0].count, 3);

    const AlternativeCostStatic mana = alt("3 U tapXType<1/Artifact>");
    ASSERT_TRUE(mana.isSupported()) << mana.reasons.join(", ").toStdString();
    EXPECT_EQ(mana.cost.mana.shards.size(), 2);
    EXPECT_EQ(mana.picks.size(), 1);
    EXPECT_TRUE(alt("W tapXType<4/Creature.withFlying>").isSupported());
}

TEST(AltCostDiscardTapSpec, WhatTheServerCannotPayStaysManual)
{
    EXPECT_TRUE(alt("Discard<1/Island> Discard<1/Card.Other>").reasons.contains("cost:several-picks"));
    EXPECT_TRUE(alt("Discard<1/Swamp> tapXType<1/Creature>").reasons.contains("cost:several-picks"));
    for (const char *cost : {"Discard<1/Card.SharesColorWith/color sharing>", "Discard<1/Hand>", "Discard<1/Random>",
                             "Discard<X/Card>", "Discard<1/CARDNAME>", "tapXType<X/Creature>", "tapXType<1/CARDNAME>",
                             "tapXType<1/Artifact;Creature>"}) {
        EXPECT_FALSE(alt(cost).isSupported()) << cost;
    }
    // sharesCreatureTypeWith Targeted is a readable selector since E3 (#1401).
    EXPECT_TRUE(alt("tapXType<2/Creature.sharesCreatureTypeWith Targeted>").isSupported());
}

TEST(AltCostDiscardTapSpec, RealScripts)
{
    const QString folder = qEnvironmentVariable("FORGE_CARDSFOLDER");
    if (folder.isEmpty()) {
        GTEST_SKIP() << "FORGE_CARDSFOLDER not set";
    }
    auto supported = [&folder](const char *file) {
        QFile f(folder + QLatin1Char('/') + QLatin1String(file));
        EXPECT_TRUE(f.open(QIODevice::ReadOnly)) << file;
        const CardScript script = CardScript::parse(QString::fromUtf8(f.readAll()));
        const QList<AlternativeCostStatic> alts = AlternativeCostStatic::forSpell(script.faces.value(0));
        EXPECT_EQ(alts.size(), 1) << file;
        return alts.size() == 1 && alts[0].isSupported();
    };
    for (const char *file : {"a/abolish.txt", "f/flameshot.txt", "o/outbreak.txt", "s/snag.txt", "a/angelic_favor.txt",
                             "l/lashknife.txt", "o/orims_cure.txt", "r/ramosian_rally.txt", "s/sivvis_valor.txt",
                             "s/sephara_skys_blade.txt", "t/the_lady_of_otaria.txt", "z/zahid_djinn_of_the_lamp.txt"}) {
        EXPECT_TRUE(supported(file)) << file;
    }
    EXPECT_FALSE(supported("f/foil.txt"));
    EXPECT_FALSE(supported("d/dream_halls.txt"));
}
