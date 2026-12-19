// PUMP-PROTECT-EACH-COLOR: a Pump/PumpAll `KW$ Protection from each color` is a keyword grant the engine reads.

#include <gtest/gtest.h>
#include <libcockatrice/rules/protection_spec.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

TEST(PumpProtectEachColor, KeywordIsAccepted)
{
    QStringList bad;
    EXPECT_EQ(pumpKeywords(QStringLiteral("Protection from each color"), &bad),
              QStringList{QStringLiteral("Protection from each color")});
    EXPECT_TRUE(bad.isEmpty());
    EXPECT_TRUE(ProtectionSpec::parse(QStringLiteral("Protection from each color")).eachColor);
}

TEST(PumpProtectEachColor, OtherProtectionStaysManual)
{
    QStringList bad;
    // Colour protection is a known pump keyword since L7 (#1553).
    EXPECT_FALSE(pumpKeywords(QStringLiteral("Protection from red"), &bad).isEmpty());
    EXPECT_TRUE(bad.isEmpty());
}
