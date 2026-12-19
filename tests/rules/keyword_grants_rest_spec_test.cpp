// W21-6: Remaining keyword grant forms (protection, ward, landwalk).
// Scripts are made-up cards.

#include <QMap>
#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
KeywordGrant parseGrant(const QString &keyword, const QMap<QString, QString> &svars = {}, bool battlefield = true)
{
    const QString line = QStringLiteral("Mode$ Continuous | Affected$ Creature.YouCtrl | AddKeyword$ %1").arg(keyword);
    return KeywordGrant::parse(ScriptAbility::parse(line), svars, battlefield);
}

FaceSupport supportFor(const QString &staticLine, const QMap<QString, QString> &svars = {})
{
    CardFace face;
    face.svars = svars;
    face.statics.append(ScriptAbility::parse(staticLine));
    return checkSupport(face);
}
} // namespace

TEST(KeywordGrantsRestSpecTest, ChosenTypeProtectionAndLandwalkFormsAreGrantable)
{
    for (const char *k : {"Protection:Creature.ChosenType:ChosenType", "Protection:ChosenType",
                          "Protection:Artifact.ChosenType:chosen artifact", "Landwalk:ChosenType", "Landwalk:YourBasic",
                          "Hexproof:Card.MonoColor:monocolored", "Hexproof:Instant", "Toxic:1", "Toxic:3"}) {
        const QString kw = QString::fromLatin1(k);
        const KeywordGrant g = parseGrant(kw);
        EXPECT_TRUE(g.supported()) << k << ": " << g.unsupported.join(",").toStdString();
        const FaceSupport s =
            supportFor(QStringLiteral("Mode$ Continuous | Affected$ Creature.YouCtrl | AddKeyword$ %1").arg(kw));
        EXPECT_FALSE(s.vetoedByStatic) << k << ": " << s.vetoReasons.join(",").toStdString();
    }
}

TEST(KeywordGrantsRestSpecTest, VariableWardWithMeasurableSVarIsGrantable)
{
    const QMap<QString, QString> svars = {{QStringLiteral("X"), QStringLiteral("Count$YourCountersExperience")}};
    const KeywordGrant g = parseGrant(QStringLiteral("Ward:X"), svars);
    EXPECT_TRUE(g.supported()) << g.unsupported.join(",").toStdString();
    const FaceSupport s =
        supportFor(QStringLiteral("Mode$ Continuous | AffectedDefined$ Self | AddKeyword$ Ward:X"), svars);
    EXPECT_FALSE(s.vetoedByStatic) << s.vetoReasons.join(",").toStdString();
}

TEST(KeywordGrantsRestSpecTest, MixedGrantWithPTAndRemainingKeywordsIsSupported)
{
    const FaceSupport s = supportFor(QStringLiteral(
        "Mode$ Continuous | AffectedDefined$ Equipped | Affected$ Creature | AddPower$ 2 | AddToughness$ 2 | "
        "AddKeyword$ Hexproof:Card.MonoColor:monocolored"));
    EXPECT_FALSE(s.vetoedByStatic) << s.vetoReasons.join(",").toStdString();
}

TEST(KeywordGrantsRestSpecTest, AnimateAndEffectStaticsKeepNewParamFormsVetoed)
{
    for (const char *k : {"Protection:Creature.ChosenType:ChosenType", "Landwalk:ChosenType", "Landwalk:YourBasic",
                          "Ward:X", "Hexproof:Card.MonoColor:monocolored", "Toxic:1"}) {
        const QMap<QString, QString> svars = {{QStringLiteral("X"), QStringLiteral("Count$YourCountersExperience")}};
        EXPECT_FALSE(parseGrant(QString::fromLatin1(k), svars, false).supported()) << k;
    }
}

TEST(KeywordGrantsRestSpecTest, UnimplementedAndUnsupportedFormsStayExplicitlyRefused)
{
    // Variable Ward without a measurable SVar stays refused.
    EXPECT_TRUE(
        supportFor(QStringLiteral("Mode$ Continuous | AffectedDefined$ Self | AddKeyword$ Ward:X")).vetoedByStatic);
    EXPECT_TRUE(supportFor(QStringLiteral("Mode$ Continuous | AffectedDefined$ Self | AddKeyword$ Ward:X"),
                           {{QStringLiteral("X"), QStringLiteral("Count$NotImplementedExpr")}})
                    .vetoedByStatic);

    // Trailing exceptions, player/noted/dynamic protection, non-basic landwalk selectors, non-mana Sac ward,
    // invalid Toxic, and unimplemented trigger keywords stay refused.
    for (const char *k : {"Protection:Card.Black:black:Card.CardUID_HostCardUID",
                          "Protection:Card.ChosenColor:chosenColor:Card.CardUID_HostCardUID",
                          "Protection:Card.nonColorless:each color:Aura",
                          "Protection:Creature.NotedType",
                          "Protection from cardColors",
                          "Protection from colorsYouCtrl",
                          "Protection from NotCommanderColorID",
                          "Protection:Player.Opponent:opponents",
                          "Protection:Card.IsRingbearer:Ring-bearers",
                          "Landwalk:Land.nonBasic:Nonbasic land",
                          "Landwalk:Land.Artifact:artifact land",
                          "Landwalk",
                          "Ward:Sac<1/Permanent>",
                          "Ward:Pay 3 life",
                          "Hexproof:Card.ChosenColor:chosenColor",
                          "Hexproof:Player.Opponent:opponents",
                          "Toxic:0",
                          "Toxic:X",
                          "Toxic",
                          "Afterlife:1",
                          "Annihilator:2",
                          "Flanking"}) {
        const FaceSupport s =
            supportFor(QStringLiteral("Mode$ Continuous | Affected$ Creature.YouCtrl | AddKeyword$ %1")
                           .arg(QString::fromLatin1(k)));
        // Continuous AddKeyword reads these forms since J2a (#1523).
        const bool readNow = QStringLiteral("Protection:Card.Black:black:Card.CardUID_HostCardUID "
                                            "Protection:Card.ChosenColor:chosenColor:Card.CardUID_HostCardUID "
                                            "Protection:Card.IsRingbearer:Ring-bearers Afterlife:1 Annihilator:2 "
                                            "Flanking")
                                 .split(' ')
                                 .contains(QString::fromLatin1(k));
        EXPECT_EQ(s.vetoedByStatic, !readNow) << k;
    }

    // Player-targeted protection static (e.g. Affected$ You,Creature.YouCtrl) stays refused.
    EXPECT_TRUE(supportFor(QStringLiteral(
                               "Mode$ Continuous | Affected$ You,Creature.YouCtrl | AddKeyword$ Protection:ChosenType"))
                    .vetoedByStatic);
}
