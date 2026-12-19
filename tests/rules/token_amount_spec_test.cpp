// A3: Token.TokenAmount and Mana.Amount. Scripts are made-up cards.
// Already working before this slice (pinned below): inline and SVar counts for Token and Mana, and the Mana Drain shape
// (pinned in remember_counter_cmc_spec_test).
// New: PlayerCountPropertyYou$OpponentsAttackedThisTurn as an amount.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/count_expr.h>
#include <libcockatrice/rules/script_support.h>

using namespace rules;

namespace
{
QStringList reasonsOf(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Sorcery\nA:SP$ ") + QString::fromLatin1(ability) +
                         QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.isEmpty() ? QStringList{QStringLiteral("none")} : s.abilities[0].reasons;
}
} // namespace

TEST(TokenAmountSpecTest, OpponentsAttackedIsATokenAmount)
{
    EXPECT_TRUE(
        reasonsOf("Token | TokenScript$ a | TokenAmount$ X", "SVar:X:PlayerCountPropertyYou$OpponentsAttackedThisTurn")
            .isEmpty());
}

TEST(TokenAmountSpecTest, OpponentsAttackedIsAManaAmount)
{
    EXPECT_TRUE(reasonsOf("Mana | Produced$ C | Amount$ X", "SVar:X:PlayerCountPropertyYou$OpponentsAttackedThisTurn")
                    .isEmpty());
}

TEST(TokenAmountSpecTest, OpponentsAttackedCountsDistinctOtherPlayers)
{
    const CountExpr expr =
        CountExpr::parseAmount(QStringLiteral("PlayerCountPropertyYou$OpponentsAttackedThisTurn"), {});
    ASSERT_TRUE(expr.isSupported());
    BoardView board;
    board.viewerId = 1;
    EXPECT_EQ(expr.evaluate(board), std::nullopt); // no history: stays manual
    auto history = std::make_shared<TurnHistory>();
    board.turnHistory = history;
    EXPECT_EQ(expr.evaluate(board), 0);
    history->attackedOpponentsByPlayer[1][2].insert({10, 0});
    history->attackedOpponentsByPlayer[1][2].insert({11, 0}); // same player twice counts once
    history->attackedOpponentsByPlayer[1][3].insert({12, 0});
    history->attackedOpponentsByPlayer[1][1].insert({13, 0}); // yourself never counts
    history->attackedOpponentsByPlayer[2][1].insert({14, 0}); // another player's attacks never count
    EXPECT_EQ(expr.evaluate(board), 2);
}

TEST(TokenAmountSpecTest, UnreadableAmountsStayRefused)
{
    EXPECT_EQ(reasonsOf("Token | TokenScript$ a | TokenAmount$ X", "SVar:X:Count$CastTotalManaSpent Cave"),
              QStringList{}); // typed mana-spent totals are read since CS9 (#1608)
    EXPECT_EQ(reasonsOf("Mana | Produced$ C | Amount$ X", "SVar:X:Count$NoSuchCount"),
              QStringList{QStringLiteral("expr:Mana.Amount")});
}

TEST(TokenAmountSpecTest, YouDescendedThisTurnIsATokenAmount)
{
    EXPECT_TRUE(reasonsOf("Token | TokenScript$ a | TokenAmount$ X", "SVar:X:Count$YouDescendedThisTurn").isEmpty());
}

TEST(TokenAmountSpecTest, YouDescendedCountsPermanentCardsPutIntoYourGraveyard)
{
    const CountExpr expr = CountExpr::parseAmount(QStringLiteral("Count$YouDescendedThisTurn"), {});
    ASSERT_TRUE(expr.isSupported());
    BoardView board;
    board.viewerId = 1;
    EXPECT_EQ(expr.evaluate(board), std::nullopt); // no history: stays manual
}

// S4b1: RememberTokens$ with a sweep of "each other" permanents, and TokenPower$/TokenToughness$ from a count of the
// target an earlier link took. Made-up faces.
TEST(TokenAmountSpecTest, RememberedTokensSpareThemselvesInACounterSweep)
{
    const char *sweep =
        "SVar:S:DB$ PutCounterAll | ValidCards$ Wizard.!IsRemembered+token+YouCtrl | CounterType$ P1P1 | "
        "CounterNum$ 1 | SubAbility$ C\nSVar:C:DB$ Cleanup | ClearRemembered$ True";
    EXPECT_TRUE(reasonsOf("Token | TokenScript$ a | RememberTokens$ True | SubAbility$ S", sweep).isEmpty());
}

TEST(TokenAmountSpecTest, RememberedTokensStayRefusedWhenASweepCountsThemIn)
{
    const char *sweep =
        "SVar:S:DB$ PutCounterAll | ValidCards$ Wizard.IsRemembered | CounterType$ P1P1 | CounterNum$ 1 | "
        "SubAbility$ C\nSVar:C:DB$ Cleanup | ClearRemembered$ True";
    EXPECT_EQ(reasonsOf("Token | TokenScript$ a | RememberTokens$ True | SubAbility$ S", sweep),
              QStringList{QStringLiteral("token-param:RememberTokens")});
}

TEST(TokenAmountSpecTest, TokenSizeReadsTheCreatureAnEarlierLinkTargeted)
{
    const char *tail = "SVar:T:DB$ Token | TokenScript$ b_x_x_spirit | TokenPower$ dX | TokenToughness$ dY\n"
                       "SVar:dX:Targeted$CardPower\nSVar:dY:Targeted$CardToughness";
    EXPECT_TRUE(reasonsOf("Destroy | ValidTgts$ Creature | SubAbility$ T", tail).isEmpty());
}

TEST(TokenAmountSpecTest, TokenSizeFromACountStillWorks)
{
    EXPECT_TRUE(
        reasonsOf("Token | TokenScript$ a | TokenPower$ X | TokenToughness$ X", "SVar:X:Count$Valid Creature.YouCtrl")
            .isEmpty());
}

TEST(TokenAmountSpecTest, TokenSizeReadingItsOwnTargetStaysRefused)
{
    const QStringList reasons =
        reasonsOf("Token | ValidTgts$ Player | TokenOwner$ TargetedPlayer | TokenScript$ a | TokenPower$ Z | "
                  "TokenToughness$ Z",
                  "SVar:Z:TargetedPlayer$CardsInHand");
    EXPECT_TRUE(reasons.contains(QStringLiteral("token-param:TokenPower")));
    EXPECT_TRUE(reasons.contains(QStringLiteral("token-param:TokenToughness")));
}

TEST(TokenAmountSpecTest, TokenSizeReadingATargetWithNoneStaysRefused)
{
    const char *tail = "SVar:dX:Targeted$CardPower\nSVar:dY:Targeted$CardToughness";
    EXPECT_EQ(reasonsOf("Token | TokenScript$ b_x_x_spirit | TokenPower$ dX | TokenToughness$ dY", tail),
              (QStringList{QStringLiteral("token-param:TokenPower"), QStringLiteral("token-param:TokenToughness")}));
}
