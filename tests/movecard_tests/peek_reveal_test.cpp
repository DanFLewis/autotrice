/** @file peek_reveal_test.cpp
 *  @brief Tests for PeekAndReveal (CHOICE-APIS): the support check, the pick and order prompts, who sees the
 *         cards, stale answers and undo. Scripts are made-up cards.
 *  @ingroup Tests
 */

#include "game/effect_handler.h"
#include "game/game_config.h"
#include "game/server_card.h"
#include "game/server_cardzone.h"
#include "game/server_counter.h"
#include "game/server_game.h"
#include "game/server_player.h"
#include "server_abstractuserinterface.h"
#include "server_response_containers.h"
#include "server_room.h"
#include "server_test_helpers.h"

#include <gtest/gtest.h>
#include <libcockatrice/deck_list/deck_list.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_prompt_response.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/event_prompt_closed.pb.h>
#include <libcockatrice/protocol/pb/event_prompt_request.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_prompt.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/utility/game_role_info.h>
#include <libcockatrice/utility/zone_names.h>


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
    {"peek", "Name:Test Peek\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | PeekAmount$ 2 | NoReveal$ True\n"},
    {"reveal", "Name:Test Reveal\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | NoPeek$ True | RememberRevealed$ "
               "True | SubAbility$ DBCleanup\n"
               "SVar:DBCleanup:DB$ Cleanup | ClearRemembered$ True\n"},
    {"maybe", "Name:Test Maybe\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | RevealValid$ Creature,Sorcery | "
              "RevealOptional$ True\n"},
    {"zombie", "Name:Test Zombie Look\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | RevealValid$ Zombie | "
               "RevealOptional$ True\n"},
    {"everyone", "Name:Test Everyone\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | Defined$ Player | "
                 "RememberRevealed$ True\n"},
    {"spy", "Name:Test Spy\nManaCost:U\nTypes:Sorcery\nA:SP$ PeekAndReveal | Defined$ Opponent | NoReveal$ True\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name :
         {"Test Peek", "Test Reveal", "Test Maybe", "Test Zombie Look", "Test Everyone", "Test Spy"}) {
        deck.addCard(name, "main");
    }
    for (int i = 0; i < 40; ++i) {
        deck.addCard("Test Bear", "main");
    }
    return deck.writeToString_Native().toStdString();
}

QList<Event_GameLogNotice> noticesOf(const GameEventStorage &ges, Event_GameLogNotice::NoticeType type)
{
    QList<Event_GameLogNotice> result;
    for (const auto *item : ges.getGameEventList()) {
        const GameEvent &event = item->getGameEvent();
        if (event.HasExtension(Event_GameLogNotice::ext) &&
            event.GetExtension(Event_GameLogNotice::ext).notice_type() == type) {
            result.append(event.GetExtension(Event_GameLogNotice::ext));
        }
    }
    return result;
}

Event_PromptRequest requestOf(const GameEventStorage &ges, bool toOthers = false)
{
    for (const auto *item : ges.getGameEventList()) {
        const GameEvent &event = item->getGameEvent();
        if (event.HasExtension(Event_PromptRequest::ext) &&
            item->getRecipients().testFlag(GameEventStorageItem::SendToOthers) == toOthers) {
            return event.GetExtension(Event_PromptRequest::ext);
        }
    }
    return {};
}

class PeekRevealTest : public ::testing::Test
{
protected:
    LowestRng testRng;
    ScriptedServer server;
    Server_Room room{0, 0, "", "", "", "", false, "", {}, &server};
    ServerInfo_User users[3];
    QuietUserInterface *uis[3] = {};
    Server_Game *game = nullptr;
    Server_Player *players[3] = {};

    void SetUp() override
    {
        rng = &testRng;
        for (const auto &script : kScripts) {
            server.library.addScript(script[0], script[1]);
        }
        for (int i = 0; i < 3; ++i) {
            users[i].set_name(std::string(1, char('A' + i)));
            users[i].set_user_level(ServerInfo_User::IsRegistered);
            uis[i] = new QuietUserInterface(&server, users[i]);
        }
    }

    void TearDown() override
    {
        delete game;
        for (auto *ui : uis) {
            delete ui;
        }
        rng = nullptr;
    }

    void startGame()
    {
        GameConfig config{.creatorInfo = users[0],
                          .gameId = 1,
                          .description = QString(),
                          .password = QString(),
                          .maxPlayers = 3,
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
        ResponseContainer rc(0);
        for (auto *ui : uis) {
            game->addPlayer(ui, rc, GameRoleInfo{}, false);
        }
        const auto all = game->getPlayers();
        for (int i = 0; i < 3; ++i) {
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

    /// Moves the first card called @p name from the library to the stack, so only bears are left near the top.
    static Server_Card *cast(Server_Player *player, const QString &name)
    {
        Server_CardZone *deck = player->getZones().value(ZoneNames::DECK);
        Server_CardZone *stack = player->getZones().value(ZoneNames::STACK);
        const QList<Server_Card *> cards = deck->getCards();
        for (int i = 0; i < cards.size(); ++i) {
            if (cards[i]->getName() == name) {
                CardToMove move;
                move.set_card_id(i); // the library addresses cards by position
                GameEventStorage ges;
                EXPECT_EQ(player->moveCard(ges, deck, {&move}, stack, 0, 0), Response::RespOk);
                return stack->getCards().last();
            }
        }
        ADD_FAILURE() << "no " << name.toStdString();
        return nullptr;
    }

    static QList<int> ids(const Server_CardZone *zone)
    {
        QList<int> result;
        for (const Server_Card *card : zone->getCards()) {
            result.append(card->getId());
        }
        return result;
    }

    static QList<int> library(Server_Player *player)
    {
        return ids(player->getZones().value(ZoneNames::DECK));
    }

    static Response::ResponseCode resolve(Server_Player *player, Server_Card *card, GameEventStorage &ges)
    {
        Command_ResolveCard cmd;
        cmd.set_card_id(card->getId());
        ResponseContainer rc(0);
        return player->cmdResolveCard(cmd, rc, ges);
    }

    static Response::ResponseCode
    answer(Server_Player *player, unsigned promptId, std::initializer_list<unsigned> options, GameEventStorage &ges)
    {
        Command_PromptResponse cmd;
        cmd.set_prompt_id(promptId);
        for (unsigned o : options) {
            cmd.add_option(o);
        }
        ResponseContainer rc(0);
        return player->cmdPromptResponse(cmd, rc, ges);
    }

    static Response::ResponseCode undoResolve(Server_Player *player)
    {
        Command_UndoResolve cmd;
        ResponseContainer rc(0);
        GameEventStorage ges;
        return player->cmdUndoResolve(cmd, rc, ges);
    }

    unsigned pendingId() const
    {
        return game->getPendingResolve() ? game->getPendingResolve()->promptId : 0;
    }
};

TEST_F(PeekRevealTest, SupportCheck)
{
    using rules::checkAbilityLink;
    using rules::ScriptAbility;
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | PeekAmount$ 3 | NoReveal$ True")),
              QStringList{});
    EXPECT_EQ(checkAbilityLink(
                  ScriptAbility::parse("DB$ PeekAndReveal | NoPeek$ True | RememberRevealed$ True | SubAbility$ X")),
              QStringList{});
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse(
                  "SP$ PeekAndReveal | Defined$ You | PeekAmount$ 6 | NoReveal$ True | RememberPeeked$ True")),
              QStringList{});
    EXPECT_TRUE(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | PeekAmount$ 21"))
                    .contains(QStringLiteral("cap:PeekAndReveal.PeekAmount")));
    EXPECT_TRUE(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | PeekAmount$ X"))
                    .contains(QStringLiteral("expr:PeekAndReveal.PeekAmount")));
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | Defined$ Player")), QStringList{});
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | Defined$ Opponent | NoPeek$ True")),
              QStringList{});
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | Defined$ Targeted")).isEmpty());
    EXPECT_FALSE(
        checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | Defined$ Player | RevealOptional$ True")).isEmpty());
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | ValidTgts$ Opponent | NoPeek$ True")),
              QStringList{});
    EXPECT_EQ(
        checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | RevealValid$ Creature | RevealOptional$ True")),
        QStringList{});
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | RevealValid$ Card.sharesCreatureTypeWith")),
              QStringList{});
    // sharesCreatureTypeWith Targeted is a readable selector since E3 (#1401).
    EXPECT_TRUE(
        checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | RevealValid$ Card.sharesCreatureTypeWith Targeted"))
            .isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | RevealOptional$ Maybe")).isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ PeekAndReveal | PeekAmount$ 10 | ImprintRevealed$ True"))
                     .isEmpty());
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("AB$ PeekAndReveal | PeekAmount$ 10 | ImprintRevealed$ True")),
              QStringList{});
    EXPECT_NE(EffectHandlerRegistry::instance().find(QStringLiteral("PeekAndReveal")), nullptr);
}

TEST_F(PeekRevealTest, PeekShowsTheCardsOnlyToTheCasterAndMovesNothing)
{
    startGame();
    Server_Card *spell = cast(players[0], "Test Peek");
    const QList<int> before = library(players[0]);
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
    const Event_PromptRequest full = requestOf(ges);
    EXPECT_EQ(full.prompt().kind(), ServerInfo_Prompt::PICK_CARDS);
    EXPECT_EQ(full.prompt().max(), 0u);
    ASSERT_EQ(full.prompt().options_size(), 2);
    EXPECT_EQ(full.prompt().options(0).card().id(), before[0]);
    EXPECT_EQ(requestOf(ges, true).prompt().options_size(), 0); // others see no card
    EXPECT_EQ(library(players[0]), before);

    GameEventStorage done;
    ASSERT_EQ(answer(players[0], full.prompt().prompt_id(), {}, done), Response::RespOk);
    EXPECT_EQ(library(players[0]), before);
    const auto notices = noticesOf(done, Event_GameLogNotice::LIBRARY_LOOKED);
    ASSERT_EQ(notices.size(), 1);
    EXPECT_EQ(notices[0].value(), 2);
    EXPECT_EQ(notices[0].reason().find("Test Bear"), std::string::npos); // the notice names no card
    ASSERT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_EQ(library(players[0]), before);
}

TEST_F(PeekRevealTest, RevealNamesTheTopCardToEveryoneWithoutAPrompt)
{
    startGame();
    Server_Card *spell = cast(players[0], "Test Reveal");
    const QList<int> before = library(players[0]);
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
    EXPECT_EQ(pendingId(), 0u);
    EXPECT_EQ(library(players[0]), before);
    const auto notices = noticesOf(ges, Event_GameLogNotice::LIBRARY_LOOKED);
    ASSERT_EQ(notices.size(), 1);
    EXPECT_NE(notices[0].reason().find("revealed"), std::string::npos);
}

TEST_F(PeekRevealTest, OptionalRevealAsksAfterThePeekAndRevealsOnlyOnYes)
{
    for (const bool yes : {true, false}) {
        delete game;
        game = nullptr;
        startGame();
        Server_Card *spell = cast(players[0], "Test Maybe");
        const QList<int> before = library(players[0]);
        GameEventStorage ges;
        ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
        GameEventStorage asked;
        ASSERT_EQ(answer(players[0], pendingId(), {}, asked), Response::RespOk);
        const Event_PromptRequest confirm = requestOf(asked);
        ASSERT_EQ(confirm.prompt().kind(), ServerInfo_Prompt::CONFIRM);
        ASSERT_EQ(confirm.prompt().options_size(), 2);
        GameEventStorage done;
        ASSERT_EQ(answer(players[0], pendingId(), {yes ? 0u : 1u}, done), Response::RespOk);
        const auto notices = noticesOf(done, Event_GameLogNotice::LIBRARY_LOOKED);
        ASSERT_EQ(notices.size(), 1);
        EXPECT_EQ(notices[0].reason().find("revealed Test") != std::string::npos, yes);
        EXPECT_EQ(library(players[0]), before);
    }
}

TEST_F(PeekRevealTest, ACardThatDoesNotMatchCannotBeRevealed)
{
    startGame();
    Server_Card *spell = cast(players[0], "Test Zombie Look");
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
    GameEventStorage asked;
    ASSERT_EQ(answer(players[0], pendingId(), {}, asked), Response::RespOk);
    ASSERT_EQ(requestOf(asked).prompt().options_size(), 1); // only "don't reveal"
    GameEventStorage done;
    ASSERT_EQ(answer(players[0], pendingId(), {0u}, done), Response::RespOk);
    const auto notices = noticesOf(done, Event_GameLogNotice::LIBRARY_LOOKED);
    ASSERT_EQ(notices.size(), 1);
    EXPECT_EQ(notices[0].reason(), "revealed nothing");
}

TEST_F(PeekRevealTest, DefinedPlayerRevealsTheTopOfEveryLibrary)
{
    startGame();
    Server_Card *spell = cast(players[0], "Test Everyone");
    const QList<int> before = library(players[1]);
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
    EXPECT_EQ(pendingId(), 0u);
    const auto notices = noticesOf(ges, Event_GameLogNotice::LIBRARY_LOOKED);
    ASSERT_EQ(notices.size(), 3);
    EXPECT_NE(notices[1].reason().find("from B's library"), std::string::npos);
    EXPECT_EQ(library(players[1]), before);
}

TEST_F(PeekRevealTest, PeekingAtOpponentsAsksTheCasterOncePerLibrary)
{
    startGame();
    Server_Card *spell = cast(players[0], "Test Spy");
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], spell, ges), Response::RespOk);
    const Event_PromptRequest first = requestOf(ges);
    ASSERT_EQ(first.prompt().options_size(), 1);
    EXPECT_EQ(first.prompt().options(0).card().id(), library(players[1])[0]);
    EXPECT_EQ(requestOf(ges, true).prompt().options_size(), 0); // not even the owner sees it
    GameEventStorage second;
    ASSERT_EQ(answer(players[0], pendingId(), {}, second), Response::RespOk);
    EXPECT_EQ(requestOf(second).prompt().options(0).card().id(), library(players[2])[0]);
    GameEventStorage done;
    ASSERT_EQ(answer(players[0], pendingId(), {}, done), Response::RespOk);
    const auto notices = noticesOf(done, Event_GameLogNotice::LIBRARY_LOOKED);
    ASSERT_EQ(notices.size(), 2);
    EXPECT_EQ(notices[0].reason().find("Test Bear"), std::string::npos);
}

} // namespace
