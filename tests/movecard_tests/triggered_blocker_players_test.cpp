/** @file triggered_blocker_players_test.cpp
 *  @brief TRIGGERED-BLOCKER-PLAYERS: `Defined$ TriggeredBlockerController` names the controller recorded with each
 * AttackerBlockedByCreature trigger (last-known), only where the trigger records a blocker; the reflexive form is
 * refused. Scripts are made-up cards.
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
#include <libcockatrice/protocol/pb/command_confirm_combat.pb.h>
#include <libcockatrice/protocol/pb/command_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_declare_attacker.pb.h>
#include <libcockatrice/protocol/pb/command_declare_blocker.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/game_commands.pb.h>
#include <libcockatrice/protocol/pb/game_event_container.pb.h>
#include <libcockatrice/protocol/pb/response.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/player_spec.h>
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

/// A server with a card script library, as Servatrice has when game/forge_cardsfolder is set.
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
    {"stinger",
     "Name:Test Stinger\nManaCost:G\nTypes:Creature Wolf\nPT:2/2\n"
     "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | ValidBlocker$ Creature | Execute$ TrigLose\n"
     "SVar:TrigLose:DB$ LoseLife | Defined$ TriggeredBlockerController | LifeAmount$ 3\n"},
    {"burner", "Name:Test Burner\nManaCost:R\nTypes:Creature Elemental\nPT:2/2\n"
               "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | ValidBlocker$ Creature | Execute$ TrigBurn\n"
               "SVar:TrigBurn:DB$ DealDamage | Defined$ TriggeredBlockerController | NumDmg$ 2\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
    {"forest", "Name:Forest\nTypes:Basic Land Forest\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name : {"Test Stinger", "Test Burner"}) {
        deck.addCard(name, "main");
        deck.addCard(name, "main");
    }
    for (int i = 0; i < 4; ++i) {
        deck.addCard("Test Bear", "main");
    }
    for (int i = 0; i < 10; ++i) {
        deck.addCard("Forest", "main");
    }
    return deck.writeToString_Native().toStdString();
}

class TriggeredBlockerPlayersTest : public ::testing::Test
{
protected:
    LowestRng testRng;
    ScriptedServer server;
    Server_Room room{0, 0, "", "", "", "", false, "", {}, &server};
    ServerInfo_User users[3];
    QuietUserInterface *uis[3] = {};
    Server_Game *game = nullptr;
    Server_Player *players[3] = {};
    ResponseContainer rc{0};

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

    void startGame(bool automate = true)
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
                          .automateCardEffects = automate};
        game = new Server_Game(config, &room);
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
        ASSERT_EQ(game->getActivePlayer(), players[0]->getPlayerId());
    }

    static Server_CardZone *zone(Server_Player *player, const char *name)
    {
        return player->getZones().value(name, nullptr);
    }

    /// Moves the first card called @p name from the library to @p to (a zone name) outside any command.
    static Server_Card *place(Server_Player *player, const QString &name, const char *to)
    {
        for (const char *from : {ZoneNames::DECK, ZoneNames::HAND}) {
            const QList<Server_Card *> cards = zone(player, from)->getCards();
            for (int index = 0; index < cards.size(); ++index) {
                if (cards[index]->getName() != name || qstrcmp(from, to) == 0) {
                    continue;
                }
                const QList<Server_Card *> before = zone(player, to)->getCards();
                CardToMove move;
                move.set_card_id(index); // hidden zones address a card by position
                GameEventStorage ges;
                EXPECT_EQ(player->moveCard(ges, zone(player, from), {&move}, zone(player, to), 0, 0), Response::RespOk);
                for (Server_Card *card : zone(player, to)->getCards()) {
                    if (!before.contains(card)) {
                        return card;
                    }
                }
            }
        }
        ADD_FAILURE() << "no " << name.toStdString();
        return nullptr;
    }

    /// Moves @p card between two zones, which may belong to different players, outside any command.
    static void
    move(Server_Player *from, const char *fromZone, Server_Card *card, Server_Player *to, const char *toZone)
    {
        CardToMove item;
        item.set_card_id(card->getId());
        GameEventStorage ges;
        ASSERT_EQ(from->moveCard(ges, zone(from, fromZone), {&item}, zone(to, toZone), 0, 0), Response::RespOk);
        ASSERT_TRUE(zone(to, toZone)->getCards().contains(card));
    }

    Response::ResponseCode send(Server_Player *player, const GameCommand &command)
    {
        GameEventStorage ges;
        const Response::ResponseCode response = player->processGameCommand(command, rc, ges);
        ges.sendToGame(game);
        return response;
    }

    Response::ResponseCode resolveCmd(Server_Player *player, const Server_Card *card)
    {
        GameCommand command;
        command.MutableExtension(Command_ResolveCard::ext)->set_card_id(card->getId());
        return send(player, command);
    }

    Response::ResponseCode undoCmd(Server_Player *player)
    {
        GameCommand command;
        command.MutableExtension(Command_UndoResolve::ext);
        return send(player, command);
    }

    static QList<Server_Card *> offers(Server_Player *player)
    {
        QList<Server_Card *> result;
        for (Server_Card *card : zone(player, ZoneNames::STACK)->getCards()) {
            if (card->isOfferedTrigger()) {
                result.append(card);
            }
        }
        return result;
    }

    static constexpr int kDeclareAttackers = 5;

    Response::ResponseCode declare(Server_Player *player, const Server_Card *card, int defender, int defenderCard = -1)
    {
        Command_DeclareAttacker cmd;
        cmd.set_card_id(card->getId());
        cmd.set_defender_player_id(defender);
        cmd.set_defender_card_id(defenderCard);
        GameEventStorage ges;
        const Response::ResponseCode response = player->cmdDeclareAttacker(cmd, rc, ges);
        ges.sendToGame(game);
        return response;
    }

    Response::ResponseCode confirm(Server_Player *player, bool unconfirm = false)
    {
        Command_ConfirmCombat cmd;
        cmd.set_step(Command_ConfirmCombat::ATTACKERS);
        cmd.set_unconfirm(unconfirm);
        GameEventStorage ges;
        const Response::ResponseCode response = player->cmdConfirmCombat(cmd, rc, ges);
        ges.sendToGame(game);
        return response;
    }

    static constexpr int kDeclareBlockers = 6;

    Response::ResponseCode block(Server_Player *player, const Server_Card *blocker, const Server_Card *attacked)
    {
        Command_DeclareBlocker cmd;
        cmd.set_card_id(blocker->getId());
        cmd.set_attacker_player_id(players[0]->getPlayerId());
        cmd.set_attacker_card_id(attacked->getId());
        GameEventStorage ges;
        const Response::ResponseCode response = player->cmdDeclareBlocker(cmd, rc, ges);
        ges.sendToGame(game);
        return response;
    }

    Response::ResponseCode confirmBlockers(Server_Player *player, bool unconfirm = false)
    {
        Command_ConfirmCombat cmd;
        cmd.set_step(Command_ConfirmCombat::BLOCKERS);
        cmd.set_unconfirm(unconfirm);
        GameEventStorage ges;
        const Response::ResponseCode response = player->cmdConfirmCombat(cmd, rc, ges);
        ges.sendToGame(game);
        return response;
    }

    /// Puts @p name on player 0's battlefield and declares it against @p defender.
    Server_Card *attacker(const QString &name, int defender = 1, int defenderCard = -1)
    {
        Server_Card *card = place(players[0], name, ZoneNames::TABLE);
        EXPECT_EQ(declare(players[0], card, defender, defenderCard), Response::RespOk);
        return card;
    }

    /// Player 0 attacks with @p name, player 1 blocks it with @p blockers; everything is confirmed.
    Server_Card *blockedAttack(const QString &name, const QList<Server_Card *> &blockers)
    {
        game->setActivePhase(kDeclareAttackers);
        Server_Card *card = attacker(name);
        EXPECT_EQ(confirm(players[0]), Response::RespOk);
        game->setActivePhase(kDeclareBlockers);
        for (const Server_Card *blocker : blockers) {
            EXPECT_EQ(block(players[1], blocker, card), Response::RespOk);
        }
        EXPECT_EQ(confirmBlockers(players[1]), Response::RespOk);
        return card;
    }

    /// The one offer of @p player that recorded @p blocker (by pointer, whether or not it has moved since).
    static Server_Card *offerAbout(Server_Player *player, const Server_Card *blocker)
    {
        Server_Card *found = nullptr;
        for (Server_Card *offer : offers(player)) {
            if (offer->getOfferedEvent().blocker.data() == blocker) {
                EXPECT_EQ(found, nullptr) << "two offers name the same blocker";
                found = offer;
            }
        }
        return found;
    }

    static void expectNoBlocker(const TriggerEventRecord &record)
    {
        EXPECT_TRUE(record.blocker.isNull());
        EXPECT_EQ(record.blockerPtr(), nullptr);
        EXPECT_EQ(record.blockerZoneChanges, -1);
        EXPECT_EQ(record.blockerController, -1);
    }
};

TEST_F(TriggeredBlockerPlayersTest, ADoubleBlockGivesTwoTriggersEachLosingLifeForItsOwnBlockersController)
{
    startGame();
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Stinger", {first, second});
    // G1a: the two triggers share one token; each Resolve takes one member.
    ASSERT_EQ(offers(players[0]).size(), 1);
    ASSERT_EQ(offers(players[0]).first()->getOfferCount(), 2);
    // The second blocker changes controller before anything resolves; its trigger still names the block-time one.
    move(players[1], ZoneNames::TABLE, second, players[2], ZoneNames::TABLE);
    for (int member = 0; member < 2; ++member) {
        ASSERT_EQ(offers(players[0]).size(), 1);
        ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    }
    EXPECT_EQ(players[1]->getLifeTotal(), 40 - 6);
    EXPECT_EQ(players[2]->getLifeTotal(), 40);
    EXPECT_EQ(players[0]->getLifeTotal(), 40);
}

TEST_F(TriggeredBlockerPlayersTest, ABlockerThatLeftBeforeResolveStillNamesItsLastKnownController)
{
    startGame();
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Burner", {bear});
    ASSERT_EQ(offers(players[0]).size(), 1);
    move(players[1], ZoneNames::TABLE, bear, players[1], ZoneNames::HAND);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    EXPECT_EQ(players[1]->getLifeTotal(), 40 - 2) << "DealDamage reads the same recorded controller";
    EXPECT_EQ(players[0]->getLifeTotal(), 40);
}

TEST_F(TriggeredBlockerPlayersTest, ABlockerThatChangedControllerStillNamesTheBlockTimeController)
{
    startGame();
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Stinger", {bear});
    move(players[1], ZoneNames::TABLE, bear, players[2], ZoneNames::TABLE);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    EXPECT_EQ(players[1]->getLifeTotal(), 37);
    EXPECT_EQ(players[2]->getLifeTotal(), 40);
}

TEST_F(TriggeredBlockerPlayersTest, UndoRestoresTheLifeAndTheTrigger)
{
    startGame();
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Stinger", {bear});
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    ASSERT_EQ(players[1]->getLifeTotal(), 37);
    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    EXPECT_EQ(players[1]->getLifeTotal(), 40);
    ASSERT_EQ(offers(players[0]).size(), 1);
    EXPECT_EQ(offers(players[0]).first()->getOfferedEvent().blockerController, players[1]->getPlayerId());
}

namespace
{
bool supported(const char *text)
{
    const rules::CardScript script = rules::CardScript::parse(QString::fromLatin1(text));
    EXPECT_EQ(script.faces.size(), 1);
    if (script.faces.size() != 1) {
        return false;
    }
    const rules::FaceSupport support = rules::checkSupport(script.faces[0]);
    return !support.vetoed && !support.abilities.isEmpty() && support.abilities[0].supported;
}
} // namespace

TEST(TriggeredBlockerPlayersSupport, OnlyATriggerThatRecordsABlockerIsSupported)
{
    const char *head = "Name:T\nManaCost:G\nTypes:Creature Wolf\nPT:2/2\n";
    for (const char *effect : {"DB$ LoseLife | Defined$ TriggeredBlockerController | LifeAmount$ 3",
                               "DB$ DealDamage | Defined$ TriggeredBlockerController | NumDmg$ 2"}) {
        const QByteArray blocked =
            QByteArray(head) +
            "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | Execute$ Eff\nSVar:Eff:" + effect + "\n";
        EXPECT_TRUE(supported(blocked.constData())) << effect;
        // A trigger without the record is refused, whether the blocker is the subject or not.
        for (const char *mode : {"Attacks | ValidCard$ Card.Self", "AttackerBlocked | ValidCard$ Card.Self",
                                 "Blocks | ValidCard$ Card.Self",
                                 "ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Card.Self"}) {
            const QByteArray other =
                QByteArray(head) + "T:Mode$ " + mode + " | Execute$ Eff\nSVar:Eff:" + effect + "\n";
            EXPECT_FALSE(supported(other.constData())) << mode << " " << effect;
        }
    }
}

TEST(TriggeredBlockerPlayersSupport, TheReflexiveFormStaysRefused)
{
    const char *script = "Name:T\nManaCost:G\nTypes:Creature Wolf\nPT:2/2\n"
                         "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | Execute$ Imm\n"
                         "SVar:Imm:DB$ ImmediateTrigger | Execute$ Eff\n"
                         "SVar:Eff:DB$ LoseLife | Defined$ TriggeredBlockerController | LifeAmount$ 3\n";
    EXPECT_FALSE(supported(script));
}

TEST(TriggeredBlockerPlayersSupport, OtherTriggeredPlayerNamesAreUnchanged)
{
    using rules::PlayerSpec;
    EXPECT_EQ(PlayerSpec::parse("TriggeredBlockerController").kind, PlayerSpec::Kind::TriggeredBlockerController);
    EXPECT_TRUE(PlayerSpec::parse("TriggeredBlockerController").usesTriggered());
    EXPECT_EQ(PlayerSpec::parse("TriggeredBlocker").kind, PlayerSpec::Kind::Unsupported);
}

} // namespace
