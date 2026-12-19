/** @file keyword_grant_param_test.cpp
 *  @brief GRANT-PARAM-KEYWORDS: which parameterised keywords a battlefield static may grant. */
#include <QMap>
#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
KeywordGrant grant(const QString &keyword, bool battlefield = true)
{
    const QString line =
        QStringLiteral("S:Mode$ Continuous | Affected$ Creature.YouCtrl | AddKeyword$ %1").arg(keyword);
    return KeywordGrant::parse(ScriptAbility::parse(line.mid(2)), {}, battlefield);
}
} // namespace

TEST(KeywordGrantParam, ProtectionWardAndLandwalkAreGrantable)
{
    for (const char *k : {"Protection from black", "Protection from everything", "Protection from each color",
                          "Protection:Creature:creatures", "Protection:Artifact", "Protection:Card.Red:red",
                          "Protection:Card.ChosenColor:chosenColor", "Landwalk:Island", "Ward:PayLife<2>", "Ward:2"}) {
        const KeywordGrant g = grant(QString::fromLatin1(k));
        EXPECT_TRUE(g.unsupported.isEmpty()) << k << ": " << g.unsupported.join(",").toStdString();
    }
}

TEST(KeywordGrantParam, AnimateAndEffectStaticsKeepTheOldVeto)
{
    for (const char *k : {"Protection from black", "Landwalk:Island", "Ward:PayLife<2>"}) {
        EXPECT_FALSE(grant(QString::fromLatin1(k), false).unsupported.isEmpty()) << k;
    }
}

TEST(KeywordGrantParam, UnreadableOrUnimplementedFormsStayManual)
{
    for (const char *k : {"Protection:Card.Black:black:Card.CardUID_HostCardUID", "Protection from cardColors",
                          "Protection:Creature.NotedType", "Protection:Player.Opponent:opponents", "Ward:X",
                          "Ward:Sac<1/Permanent>", "Afterlife:1", "Annihilator:2", "Flanking", "Ward:Pay 3 life"}) {
        CardFace face;
        face.statics.append(
            ScriptAbility::parse(QStringLiteral("Mode$ Continuous | Affected$ Creature.YouCtrl | AddKeyword$ %1")
                                     .arg(QString::fromLatin1(k))));
        // Continuous AddKeyword reads these forms since J2a (#1523).
        const bool readNow = QStringLiteral("Protection:Card.Black:black:Card.CardUID_HostCardUID Afterlife:1 "
                                            "Annihilator:2 Flanking")
                                 .split(' ')
                                 .contains(QString::fromLatin1(k));
        EXPECT_EQ(checkSupport(face).vetoedByStatic, !readNow) << k;
    }
}
