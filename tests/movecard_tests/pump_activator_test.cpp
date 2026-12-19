/** @file pump_activator_test.cpp
 *  @brief Pump Activator$ Player: any player may activate: Pump Activator$ Player: any player may activate
 *         Uses made-up scripts only.
 *  @ingroup Tests
 */

#include "game/game_config.h"
#include "game/server_card.h"
#include "game/server_cardzone.h"
#include "game/server_game.h"
#include "game/server_player.h"
#include "server_abstractuserinterface.h"
#include "server_response_containers.h"
#include "server_room.h"
#include "server_test_helpers.h"

#include <QList>
#include <QString>
#include <gtest/gtest.h>
#include <libcockatrice/deck_list/deck_list.h>
#include <libcockatrice/protocol/pb/command_activate_ability.pb.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/game_commands.pb.h>
#include <libcockatrice/protocol/pb/game_event_container.pb.h>
#include <libcockatrice/protocol/pb/response.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/utility/game_role_info.h>
#include <libcockatrice/utility/zone_names.h>

// RNG_Abstract *rng is provided by movecard_rng.cpp (this test is in grouped-tests.cmake).

namespace
{

class QuietRng : public RNG_Abstract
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
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
    {"ogre", "Name:Test Ogre\nManaCost:2 R\nTypes:Creature Ogre\nPT:2/2\n"
             "A:AB$ Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ Player | SpellDescription$ x\n"},
    {"mine", "Name:Test Mine\nManaCost:2 R\nTypes:Creature Ogre\nPT:2/2\n"
             "A:AB$ Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | SpellDescription$ x\n"},
    {"foe", "Name:Test Foe\nManaCost:2 R\nTypes:Creature Ogre\nPT:2/2\n"
            "A:AB$ Pump | Cost$ 1 R | Defined$ Self | NumAtt$ +2 | Activator$ Opponent | SpellDescription$ x\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (int i = 0; i < 30; ++i) {
        deck.addCard("Test Bear", "main");
        if (i < 3) {
            for (const char *name : {"Test Ogre", "Test Mine", "Test Foe"}) {
                deck.addCard(name, "main");
            }
        }
    }
    return deck.writeToString_Native().toStdString();
}

class PumpActivatorTest : public ::testing::Test
{
protected:
    QuietRng testRng;
    ScriptedServer server;
    Server_Room room{0, 0, "", "", "", "", false, "", {}, &server};
    ServerInfo_User users[3];
    QuietUserInterface *uis[3] = {};
    Server_Game *game = nullptr;
    Server_Player *players[3] = {};

    void SetUp() override
    {
        rng = &testRng;
        for (const auto &[path, text] : kScripts) {
            server.library.addScript(path, text);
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

    void startGame(bool commander = false, bool automate = true)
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
                          .commanderRules = commander,
                          .automateCardEffects = automate};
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

    static Server_CardZone *zone(Server_Player *player, const char *name)
    {
        return player->getZones().value(name, nullptr);
    }

    static Server_Card *put(Server_Player *player, const QString &name, const char *to = ZoneNames::TABLE)
    {
        for (const char *from : {ZoneNames::HAND, ZoneNames::DECK}) {
            const QList<Server_Card *> cards = zone(player, from)->getCards();
            for (int i = 0; i < cards.size(); ++i) {
                if (cards[i]->getName() == name) {
                    const QList<Server_Card *> before = zone(player, to)->getCards();
                    CardToMove move;
                    move.set_card_id(qstrcmp(from, ZoneNames::DECK) == 0 ? i : cards[i]->getId());
                    GameEventStorage ges;
                    EXPECT_EQ(player->moveCard(ges, zone(player, from), {&move}, zone(player, to), 0, 0),
                              Response::RespOk);
                    for (Server_Card *moved : zone(player, to)->getCards()) {
                        if (!before.contains(moved)) {
                            return moved;
                        }
                    }
                }
            }
        }
        ADD_FAILURE() << "no " << name.toStdString();
        return nullptr;
    }

    static Response::ResponseCode resolve(Server_Player *player, Server_Card *card, GameEventStorage &ges)
    {
        Command_ResolveCard cmd;
        cmd.set_card_id(card ? card->getId() : 12345);
        ResponseContainer rc(0);
        return player->cmdResolveCard(cmd, rc, ges);
    }

    static Response::ResponseCode undoResolve(Server_Player *player, GameEventStorage &ges)
    {
        Command_UndoResolve cmd;
        ResponseContainer rc(0);
        return player->cmdUndoResolve(cmd, rc, ges);
    }

    static QString noticeText(const GameEventStorage &ges)
    {
        for (const auto *item : ges.getGameEventList()) {
            const GameEvent &event = item->getGameEvent();
            if (event.HasExtension(Event_GameLogNotice::ext)) {
                return QString::fromStdString(event.GetExtension(Event_GameLogNotice::ext).reason());
            }
        }
        return {};
    }
};

Response::ResponseCode activate(Server_Player *player, Server_Card *source, int controllerId = -1)
{
    Command_ActivateAbility cmd;
    cmd.set_card_id(source->getId());
    cmd.set_zone(ZoneNames::TABLE);
    cmd.set_ability_index(0);
    cmd.set_pay_cost(false);
    if (controllerId >= 0) {
        cmd.set_player_id(controllerId);
    }
    ResponseContainer rc(0);
    GameEventStorage ges;
    return player->cmdActivateAbility(cmd, rc, ges);
}

Server_Card *stackTop(Server_Player *player)
{
    const QList<Server_Card *> cards = player->getZones().value(ZoneNames::STACK)->getCards();
    return cards.isEmpty() ? nullptr : cards.last();
}

// "Any player may activate this ability": an opponent of the permanent's controller activates it, and the pump lands on
// the source.
TEST_F(PumpActivatorTest, AnotherPlayerActivatesAndPumpsTheSource)
{
    startGame();
    Server_Card *ogre = put(players[0], "Test Ogre");
    ASSERT_NE(ogre, nullptr);
    ASSERT_EQ(activate(players[1], ogre, players[0]->getPlayerId()), Response::RespOk);
    Server_Card *token = stackTop(players[1]);
    ASSERT_NE(token, nullptr);
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[1], token, ges), Response::RespOk) << noticeText(ges).toStdString();
    ASSERT_EQ(game->getEotBuffs().size(), 1);
    EXPECT_EQ(game->getEotBuffs().first().addPower, 2);
    EXPECT_EQ(game->getEotBuffs().first().targetCardId, ogre->getId());
    GameEventStorage undoGes;
    ASSERT_EQ(undoResolve(players[1], undoGes), Response::RespOk);
    EXPECT_TRUE(game->getEotBuffs().isEmpty());
}

TEST_F(PumpActivatorTest, TheControllerStillActivates)
{
    startGame();
    Server_Card *ogre = put(players[0], "Test Ogre");
    ASSERT_NE(ogre, nullptr);
    ASSERT_EQ(activate(players[0], ogre), Response::RespOk);
    Server_Card *token = stackTop(players[0]);
    ASSERT_NE(token, nullptr);
    GameEventStorage ges;
    ASSERT_EQ(resolve(players[0], token, ges), Response::RespOk);
    ASSERT_EQ(game->getEotBuffs().size(), 1);
    EXPECT_EQ(game->getEotBuffs().first().targetCardId, ogre->getId());
}

// A plain pump (no Activator$) can't be activated by another player; Activator$ Opponent can since #1517.
TEST_F(PumpActivatorTest, OtherAbilitiesRefuseAnotherPlayer)
{
    startGame();
    Server_Card *mine = put(players[0], "Test Mine");
    Server_Card *foe = put(players[0], "Test Foe");
    ASSERT_NE(mine, nullptr);
    ASSERT_NE(foe, nullptr);
    EXPECT_NE(activate(players[1], mine, players[0]->getPlayerId()), Response::RespOk);
    // Activator$ Opponent is read since I6 (#1517), so the other player does activate it.
    EXPECT_EQ(activate(players[1], foe, players[0]->getPlayerId()), Response::RespOk);
    EXPECT_NE(activate(players[0], foe), Response::RespOk);
    EXPECT_NE(stackTop(players[1]), nullptr);
    EXPECT_EQ(stackTop(players[0]), nullptr);
    EXPECT_TRUE(game->getEotBuffs().isEmpty());
    // The controller still activates a plain pump.
    EXPECT_EQ(activate(players[0], mine), Response::RespOk);
}

} // namespace
