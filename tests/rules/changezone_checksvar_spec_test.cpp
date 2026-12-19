// AB$ ChangeZone CheckSVar activation gate.
// Scripts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
bool supported(const char *kind, const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Artifact\nA:") + QString::fromLatin1(kind) +
                         QStringLiteral("$ ChangeZone | ") + QString::fromLatin1(ability) + QLatin1Char('\n') +
                         QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}

const char *kSearch = "Cost$ T | Origin$ Library | Destination$ Hand | ChangeType$ Land.Basic | ChangeNum$ 1 | ";
const char *kSearchNoCost = "Origin$ Library | Destination$ Hand | ChangeType$ Land.Basic | ChangeNum$ 1 | ";
const char *kXY = "SVar:X:Count$Valid Land.YouCtrl\nSVar:Y:Count$Valid Land.OppCtrl\n";

QString line(const char *base, const char *gate)
{
    return QString::fromLatin1(base) + QString::fromLatin1(gate);
}
} // namespace

TEST(ChangezoneChecksvarSpecTest, ActivatedSearchWithMeasurableGateIsSupported)
{
    EXPECT_TRUE(supported("AB", line(kSearch, "CheckSVar$ X | SVarCompare$ GE7").toLatin1().constData(), kXY));
    EXPECT_TRUE(supported("AB", line(kSearch, "CheckSVar$ X | SVarCompare$ GTY").toLatin1().constData(), kXY));
}

TEST(ChangezoneChecksvarSpecTest, UnmeasurableOrIncompleteGateStaysManual)
{
    // Count$YourSpeed is read since the Speed work (#1349).
    EXPECT_TRUE(supported("AB", line(kSearch, "CheckSVar$ X | SVarCompare$ GE7").toLatin1().constData(),
                           "SVar:X:Count$YourSpeed\n"));
    EXPECT_FALSE(supported("AB", line(kSearch, "CheckSVar$ Missing | SVarCompare$ GE7").toLatin1().constData(), kXY));
    EXPECT_FALSE(supported("AB", line(kSearch, "SVarCompare$ GE7").toLatin1().constData(), kXY));
}

TEST(ChangezoneChecksvarSpecTest, SpellAndLinkFormsStayManual)
{
    // Positive control: the same lines without the gate are supported, so only CheckSVar can refuse the gated ones.
    EXPECT_TRUE(supported("SP", kSearchNoCost));
    EXPECT_TRUE(supported("DB", kSearchNoCost));
    EXPECT_FALSE(supported("SP", line(kSearchNoCost, "CheckSVar$ X | SVarCompare$ GE7").toLatin1().constData(), kXY));
    EXPECT_FALSE(supported("DB", line(kSearchNoCost, "CheckSVar$ X | SVarCompare$ GE7").toLatin1().constData(), kXY));
}
