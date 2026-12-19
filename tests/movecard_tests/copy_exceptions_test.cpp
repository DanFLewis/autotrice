/** @file copy_exceptions_test.cpp
 *  @brief W22-12 COPY-EXCEPTIONS on the server: CopyPermanent RememberTokens$ (read only when nothing later reads the
 *         tokens), Clone NewName$ (handler and enters-as-a-copy), a copy of the copy, 3 players, undo, and the near
 *         misses that stay manual (a reader of the tokens, GainThisAbility$, a Clone Duration$). Made-up cards.
 *         Grouped test: the shared `RNG_Abstract *rng = nullptr;` comes from the group.
 *  @ingroup Tests
 */

#include "game/effect_handler.h"
#include "game/game_config.h"
#include "game/server_arrow.h"
#include "game/server_card.h"
#include "game/server_cardzone.h"
#include "game/server_counter.h"
#include "game/server_game.h"
#include "game/server_player.h"
#include "game/server_rules_support.h"
#include "game/server_sba.h"
#include "server_abstractuserinterface.h"
#include "server_response_containers.h"
#include "server_room.h"
#include "server_test_helpers.h"

#include <gtest/gtest.h>
#include <libcockatrice/deck_list/deck_list.h>
#include <libcockatrice/protocol/pb/command_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_prompt_response.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/game_commands.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/valid_selector.h>
#include <libcockatrice/utility/game_role_info.h>
#include <libcockatrice/utility/zone_names.h>
#include <memory>

namespace
{

class LowestRng : public RNG_Abstract
{
public:
    unsigned int rand(int min, int) override
    {
        return static_cast<unsigned int>(min);
    }
};

class QuietUserInterface : public Server_AbstractUserInterface
{
public:
    QuietUserInterface(Server *_server, const ServerInfo_User &_userInfo) : Server_AbstractUserInterface(_server)
    {
        setUserInfo(_userInfo);
    }
    int getLastCommandTime() const override
    {
        return 0;
    }
    bool addSaidMessageSize(int) override
    {
        return true;
    }
    void sendProtocolItem(const Response &) override
    {
    }
    void sendProtocolItem(const SessionEvent &) override
    {
    }
    void sendProtocolItem(const GameEventContainer &) override
    {
    }
    void sendProtocolItem(const RoomEvent &) override
    {
    }
};

class ScriptedServer : public FakeServer
{
public:
    rules::CardScriptLibrary library;
    const rules::CardScriptLibrary *getCardScriptLibrary() const override
    {
        return &library;
    }
};

const char *kScripts[][2] = {
    {"gift",
     "Name:Test Gift\nManaCost:1 U\nTypes:Instant\n"
     "A:SP$ CopyPermanent | ValidTgts$ Creature | Controller$ Opponent | RememberTokens$ True | SubAbility$ DBCleanup\n"
     "SVar:DBCleanup:DB$ Cleanup | ClearRemembered$ True\n"},
    {"remember", "Name:Test Remember\nManaCost:1 U\nTypes:Instant\n"
                 "A:SP$ CopyPermanent | ValidTgts$ Creature | RememberTokens$ True | SubAbility$ DBCleanup\n"
                 "SVar:DBCleanup:DB$ Cleanup | ClearRemembered$ True\n"},
    {"reader",
     "Name:Test Reader\nManaCost:1 U\nTypes:Instant\n"
     "A:SP$ CopyPermanent | ValidTgts$ Creature | RememberTokens$ True | SubAbility$ DBCounter\n"
     "SVar:DBCounter:DB$ PutCounter | Defined$ Remembered | CounterType$ P1P1 | CounterNum$ 2 | SubAbility$ DBCleanup\n"
     "SVar:DBCleanup:DB$ Cleanup | ClearRemembered$ True\n"},
    {"plain", "Name:Test Plain\nManaCost:1 U\nTypes:Instant\nA:SP$ CopyPermanent | ValidTgts$ Creature\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
    {"shell", "Name:Test Shell\nManaCost:3\nTypes:Creature Shapeshifter\nPT:0/0\n"},
    {"imposter", "Name:Test Imposter\nManaCost:3 U\nTypes:Creature Shapeshifter\nPT:0/0\n"
                 "K:ETBReplacement:Copy:DBCopy:Optional\n"
                 "SVar:DBCopy:DB$ Clone | Choices$ Creature.Other | NewName$ Test Impostor | AddTypes$ Legendary\n"},
    {"gainer", "Name:Test Gainer\nManaCost:3 U\nTypes:Creature Shapeshifter\nPT:0/0\n"
               "K:ETBReplacement:Copy:DBCopy:Optional\n"
               "SVar:DBCopy:DB$ Clone | Choices$ Creature.Other | NewName$ Test Gained | GainThisAbility$ True\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name :
         {"Test Gift", "Test Remember", "Test Reader", "Test Plain", "Test Shell", "Test Imposter", "Test Gainer"}) {
        deck.addCard(name, "main");
    }
    for (int i = 0; i < 6; ++i) {
        deck.addCard("Test Bear", "main");
    }
    return deck.writeToString_Native().toStdString();
}

class CopyExceptionsTest : public ::testing::Test
{
protected:
    static constexpr int kPlayers = 3; // Commander games have three or more players
    LowestRng testRng;
    ScriptedServer server;
    Server_Room room{0, 0, "", "", "", "", false, "", {}, &server};
    ServerInfo_User users[kPlayers];
    QuietUserInterface *uis[kPlayers] = {};
    Server_Game *game = nullptr;
    Server_Player *players[kPlayers] = {};
    ResponseContainer rc{0};
    std::unique_ptr<GameEventStorage> last;

    void SetUp() override
    {
        rng = &testRng;
        for (const auto &script : kScripts) {
            server.library.addScript(script[0], script[1]);
        }
        for (int i = 0; i < kPlayers; ++i) {
            users[i].set_name(std::string(1, char('A' + i)));
            users[i].set_user_level(ServerInfo_User::IsRegistered);
            uis[i] = new QuietUserInterface(&server, users[i]);
        }
        GameConfig config{.creatorInfo = users[0],
                          .gameId = 1,
                          .description = QString(),
                          .password = QString(),
                          .maxPlayers = kPlayers,
                          .gameTypes = QList<int>(),
                          .onlyBuddies = false,
                          .onlyRegistered = false,
                          .spectatorsAllowed = false,
                          .spectatorsNeedPassword = false,
                          .spectatorsCanTalk = false,
                          .spectatorsSeeEverything = false,
                          .startingLifeTotal = 40,
                          .shareDecklistsOnLoad = false,
                          .shufflePlayers = false,
                          .commanderRules = false,
                          .automateCardEffects = true};
        game = new Server_Game(config, &room);
        for (auto *ui : uis) {
            game->addPlayer(ui, rc, GameRoleInfo{}, false);
        }
        const auto all = game->getPlayers();
        for (int i = 0; i < kPlayers; ++i) {
            players[i] = qobject_cast<Server_Player *>(all.value(i));
            ASSERT_NE(players[i], nullptr);
            Command_DeckSelect cmd;
            cmd.set_deck(makeDeck());
            GameEventStorage ges;
            ASSERT_EQ(players[i]->cmdDeckSelect(cmd, rc, ges), Response::RespOk);
            players[i]->setReadyStart(true);
        }
        QMetaObject::invokeMethod(game, "doStartGameIfReady", Qt::DirectConnection, Q_ARG(bool, false));
        ASSERT_TRUE(game->getGameStarted());
    }

    void TearDown() override
    {
        delete game;
        for (auto *ui : uis) {
            delete ui;
        }
        rng = nullptr;
    }

    static Server_CardZone *zone(Server_Player *player, const char *name)
    {
        return player->getZones().value(name, nullptr);
    }

    /// Moves the first library card called @p name to @p to (a stack or a hand; the battlefield is put()).
    static Server_Card *moveFromLibrary(Server_Player *player, const QString &name, const char *to)
    {
        Server_CardZone *deck = zone(player, ZoneNames::DECK);
        const QList<Server_Card *> cards = deck->getCards();
        for (int i = 0; i < cards.size(); ++i) {
            if (cards[i]->getName() == name) {
                CardToMove move;
                move.set_card_id(i);
                GameEventStorage ges;
                EXPECT_EQ(player->moveCard(ges, deck, {&move}, zone(player, to), 0, 0), Response::RespOk);
                return zone(player, to)->getCards().last();
            }
        }
        ADD_FAILURE() << "no " << name.toStdString();
        return nullptr;
    }

    static Server_Card *put(Server_Player *player, const QString &name)
    {
        return moveFromLibrary(player, name, ZoneNames::TABLE);
    }

    /// A card into the hand and then onto the battlefield with a client's Command_MoveCard, so its "enters as" runs.
    Server_Card *enter(Server_Player *player, const QString &name)
    {
        Server_Card *inHand = moveFromLibrary(player, name, ZoneNames::HAND);
        GameCommand command;
        auto *cmd = command.MutableExtension(Command_MoveCard::ext);
        cmd->set_start_player_id(player->getPlayerId());
        cmd->set_start_zone(ZoneNames::HAND);
        cmd->set_target_player_id(player->getPlayerId());
        cmd->set_target_zone(ZoneNames::TABLE);
        cmd->set_x(0);
        cmd->set_y(0);
        cmd->mutable_cards_to_move()->add_card()->set_card_id(inHand->getId());
        last = std::make_unique<GameEventStorage>();
        EXPECT_EQ(player->processGameCommand(command, rc, *last), Response::RespOk);
        return zone(player, ZoneNames::TABLE)->getCards().last();
    }

    Response::ResponseCode answer(Server_Player *player, unsigned option)
    {
        const PendingResolve *pending = game->getPendingResolve();
        EXPECT_NE(pending, nullptr);
        GameCommand command;
        auto *cmd = command.MutableExtension(Command_PromptResponse::ext);
        cmd->set_prompt_id(pending ? pending->promptId : 0);
        cmd->add_option(option);
        last = std::make_unique<GameEventStorage>();
        return player->processGameCommand(command, rc, *last);
    }

    static Response::ResponseCode arrow(Server_Player *player, const Server_Card *spell, const Server_Card *target)
    {
        Command_CreateArrow cmd;
        cmd.set_start_player_id(spell->getZone()->getPlayer()->getPlayerId());
        cmd.set_start_zone(ZoneNames::STACK);
        cmd.set_start_card_id(spell->getId());
        cmd.set_target_player_id(target->getZone()->getPlayer()->getPlayerId());
        cmd.set_target_zone(target->getZone()->getName().toStdString());
        cmd.set_target_card_id(target->getId());
        ResponseContainer rc(0);
        GameEventStorage ges;
        return player->cmdCreateArrow(cmd, rc, ges);
    }

    /// Casts @p spellName from @p caster at @p target and resolves it.
    Response::ResponseCode cast(Server_Player *caster, const QString &spellName, const Server_Card *target)
    {
        Server_Card *spell = moveFromLibrary(caster, spellName, ZoneNames::STACK);
        EXPECT_EQ(arrow(caster, spell, target), Response::RespOk);
        Command_ResolveCard cmd;
        cmd.set_card_id(spell->getId());
        last = std::make_unique<GameEventStorage>();
        return caster->cmdResolveCard(cmd, rc, *last);
    }

    QString refusal() const
    {
        for (const auto *item : last->getGameEventList()) {
            const GameEvent &event = item->getGameEvent();
            if (event.HasExtension(Event_GameLogNotice::ext) &&
                event.GetExtension(Event_GameLogNotice::ext).notice_type() == Event_GameLogNotice::RESOLVE_REFUSED) {
                return QString::fromStdString(event.GetExtension(Event_GameLogNotice::ext).reason());
            }
        }
        return {};
    }

    static int tokensOf(Server_Player *player)
    {
        int n = 0;
        for (const Server_Card *card : zone(player, ZoneNames::TABLE)->getCards()) {
            n += card->getName() == QLatin1String("Test Bear") && card->getCopyOf() == QLatin1String("Test Bear") ? 1
                                                                                                                  : 0;
        }
        return n;
    }

    Response::ResponseCode undoResolve(Server_Player *player)
    {
        Command_UndoResolve cmd;
        GameEventStorage ges;
        return player->cmdUndoResolve(cmd, rc, ges);
    }

    /// Plans @p line with the handler of its API as a Clone of @p source, picking the first offered card.
    QString planClone(const QString &line, Server_Card *source, EffectPlan &plan, int *offered = nullptr)
    {
        const EffectHandler *handler = EffectHandlerRegistry::instance().find("Clone");
        EXPECT_NE(handler, nullptr);
        QList<Server_Player *> live = {players[0], players[1], players[2]};
        EffectPlanContext ctx;
        ctx.game = game;
        ctx.caster = players[0];
        ctx.library = &server.library;
        ctx.sourcePermanent = source;
        ctx.players = live;
        ctx.ask = [&](const PromptSpec &spec, QStringList &keys) {
            if (offered) {
                *offered = spec.options.size();
            }
            keys = {spec.options.value(0).key};
            return true;
        };
        return handler->plan(rules::ScriptAbility::parse(line), ctx, plan);
    }
};

TEST_F(CopyExceptionsTest, RememberTokensWithNothingReadingThemMakesTheTokenAndUndoRemovesIt)
{
    Server_Card *bear = put(players[0], "Test Bear");
    ASSERT_EQ(cast(players[1], "Test Remember", bear), Response::RespOk) << refusal().toStdString();
    EXPECT_EQ(tokensOf(players[1]), 1);
    EXPECT_EQ(tokensOf(players[0]), 0); // the bear is a card, not a token copy
    EXPECT_EQ(tokensOf(players[2]), 0);
    ASSERT_EQ(undoResolve(players[1]), Response::RespOk);
    EXPECT_EQ(tokensOf(players[1]), 0);
}

TEST_F(CopyExceptionsTest, EachOpponentGetsTheirOwnTokenWithThreePlayersAndUndoRemovesBoth)
{
    Server_Card *bear = put(players[0], "Test Bear");
    ASSERT_EQ(cast(players[1], "Test Gift", bear), Response::RespOk) << refusal().toStdString();
    EXPECT_EQ(tokensOf(players[0]), 1);
    EXPECT_EQ(tokensOf(players[1]), 0); // the caster is not an opponent
    EXPECT_EQ(tokensOf(players[2]), 1);
    // Each token is on its own controller's battlefield, owned by that player.
    for (int i : {0, 2}) {
        for (const Server_Card *card : zone(players[i], ZoneNames::TABLE)->getCards()) {
            EXPECT_EQ(card->getZone()->getPlayer(), players[i]);
        }
    }
    ASSERT_EQ(undoResolve(players[1]), Response::RespOk);
    EXPECT_EQ(tokensOf(players[0]), 0);
    EXPECT_EQ(tokensOf(players[2]), 0);
}

TEST_F(CopyExceptionsTest, ALinkThatPutsCountersOnTheTokensReadsThemThroughATokenGroup)
{
    // Q5b: counters on the remembered tokens are acted on (the tokens are filed under a token group), no longer manual.
    Server_Card *bear = put(players[0], "Test Bear");
    ASSERT_EQ(cast(players[1], "Test Reader", bear), Response::RespOk) << refusal().toStdString();
    ASSERT_EQ(tokensOf(players[1]), 1);
    EXPECT_EQ(tokensOf(players[0]), 0);
    for (Server_Card *card : zone(players[1], ZoneNames::TABLE)->getCards()) {
        EXPECT_EQ(card->getCounters().value(card->counterIdForType(QStringLiteral("P1P1")), 0), 2);
    }
    ASSERT_EQ(undoResolve(players[1]), Response::RespOk);
    EXPECT_EQ(tokensOf(players[1]), 0);
}

TEST_F(CopyExceptionsTest, CloneNewNameIsAnExceptionAndUndoRestoresTheOldCopyState)
{
    put(players[0], "Test Bear");
    Server_Card *shell = put(players[0], "Test Shell");
    EffectPlan plan;
    ASSERT_EQ(
        planClone("DB$ Clone | Choices$ Creature.Other | NewName$ Test Mirror Image | AddTypes$ Legendary", shell, plan)
            .toStdString(),
        std::string());
    ASSERT_EQ(plan.effects.size(), 1);
    GameEventStorage ges;
    QList<ResolveUndoStep> steps;
    plan.effects.first()->execute(ges, steps);
    ASSERT_EQ(steps.size(), 1);
    EXPECT_EQ(shell->getCopyOf(), QString("Test Bear"));
    EXPECT_EQ(shell->getCopyMods().newName, QString("Test Mirror Image"));
    EXPECT_EQ(shell->getCopyMods().addTypes, QStringList{"Legendary"});
    EXPECT_FALSE(shell->getCopyMods().isEmpty());
    EXPECT_TRUE(shell->getAnnotation().contains("named Test Mirror Image"));
    // The copy has its stated name as a copiable exception, and no more of the copied card's name than that.
    const EffectHandler *handler = EffectHandlerRegistry::instance().find("Clone");
    EXPECT_TRUE(handler->checkUndo(game, steps.first()).isEmpty());
    handler->undo(game, steps.first(), ges);
    EXPECT_TRUE(shell->getCopyOf().isEmpty());
    EXPECT_TRUE(shell->getCopyMods().newName.isEmpty());
    EXPECT_TRUE(shell->getCopyMods().isEmpty());
    EXPECT_FALSE(shell->getAnnotation().contains("named"));
}

TEST_F(CopyExceptionsTest, ACopyWithAStatedNameIsNotCopiedBytheServerSoItsNameCannotBeLost)
{
    put(players[0], "Test Bear");
    Server_Card *shell = put(players[0], "Test Shell");
    EffectPlan plan;
    ASSERT_EQ(planClone("DB$ Clone | Choices$ Creature.Other | NewName$ Test Mirror Image", shell, plan).toStdString(),
              std::string());
    GameEventStorage ges;
    QList<ResolveUndoStep> steps;
    plan.effects.first()->execute(ges, steps);
    ASSERT_EQ(shell->getCopyMods().newName, QString("Test Mirror Image"));
    // A token copy of the copy: refused, so the copy of the copy is made by hand with the name it has.
    EXPECT_NE(cast(players[1], "Test Plain", shell), Response::RespOk);
    EXPECT_EQ(tokensOf(players[1]), 0);
    EXPECT_TRUE(zone(players[1], ZoneNames::TABLE)->getCards().isEmpty());
    // Another Clone is not offered it either: only the bear is a plain card.
    Server_Card *other = put(players[2], "Test Shell");
    EffectPlan again;
    int offered = 0;
    ASSERT_EQ(planClone("DB$ Clone | Choices$ Creature.Other", other, again, &offered).toStdString(), std::string());
    EXPECT_EQ(offered, 1);
    // A Clone that is itself a copy can't become another by the server either.
    EffectPlan third;
    EXPECT_FALSE(planClone("DB$ Clone | Choices$ Creature.Other", shell, third).isEmpty());
    EXPECT_TRUE(third.effects.isEmpty());
}

TEST_F(CopyExceptionsTest, NearMissesStayManual)
{
    put(players[0], "Test Bear");
    Server_Card *shell = put(players[0], "Test Shell");
    for (const char *line : {"DB$ Clone | Choices$ Creature.Other | NewName$ X | GainThisAbility$ True",
                             // Duration$ UntilYourNextTurn is supported since J7 (#1550).
                             "DB$ Clone | Choices$ Creature.Other | NewName$ ChosenName"}) {
        EffectPlan plan;
        EXPECT_FALSE(planClone(line, shell, plan).isEmpty()) << line;
        EXPECT_TRUE(plan.effects.isEmpty()) << line;
        EXPECT_TRUE(shell->getCopyOf().isEmpty()) << line;
    }
}

TEST_F(CopyExceptionsTest, EntersAsACopyKeepsTheStatedNameAndUndoesAsOneUnit)
{
    put(players[0], "Test Bear");
    Server_Card *imposter = enter(players[1], "Test Imposter");
    ASSERT_NE(game->getPendingResolve(), nullptr);
    ASSERT_EQ(answer(players[1], 0), Response::RespOk);
    EXPECT_EQ(imposter->getCopyOf(), QString("Test Bear"));
    EXPECT_EQ(imposter->getCopyMods().newName, QString("Test Impostor"));
    EXPECT_EQ(imposter->getCopyMods().addTypes, QStringList{"Legendary"});
    EXPECT_TRUE(imposter->getAnnotation().contains("named Test Impostor"));
    // The copy of the copy (with its name and exceptions): not made by the server, it is made by hand.
    EXPECT_NE(cast(players[2], "Test Plain", imposter), Response::RespOk);
    EXPECT_EQ(tokensOf(players[2]), 0);
    ASSERT_EQ(undoResolve(players[1]), Response::RespOk);
    EXPECT_TRUE(imposter->getCopyOf().isEmpty());
    EXPECT_TRUE(imposter->getCopyMods().isEmpty());
}

TEST_F(CopyExceptionsTest, EntersAsACopyWithGainThisAbilityIsNotAutomated)
{
    put(players[0], "Test Bear");
    Server_Card *gainer = enter(players[1], "Test Gainer");
    EXPECT_EQ(game->getPendingResolve(), nullptr);
    EXPECT_TRUE(gainer->getCopyOf().isEmpty());
    EXPECT_TRUE(gainer->getCopyMods().isEmpty());
}

} // namespace
