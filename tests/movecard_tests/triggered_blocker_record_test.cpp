/** @file triggered_blocker_record_test.cpp
 *  @brief TRIGGERED-BLOCKER: an AttackerBlockedByCreature offer records its own blocker, the blocker's zone count and
 * its controller; copies and undo keep them, and no other mode records one. Scripts are made-up cards.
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
#include <libcockatrice/rules/card_script_library.h>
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
    {"biter", "Name:Test Biter\nManaCost:G\nTypes:Creature Wolf\nPT:2/2\n"
              "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | ValidBlocker$ Creature | Execute$ TrigLife\n"
              "SVar:TrigLife:DB$ GainLife | LifeAmount$ 1\n"},
    {"snarler", "Name:Test Snarler\nManaCost:G\nTypes:Creature Wolf\nPT:2/2\n"
                "T:Mode$ AttackerBlocked | ValidCard$ Card.Self | Execute$ TrigLife\n"
                "SVar:TrigLife:DB$ GainLife | LifeAmount$ 1\n"},
    {"rusher", "Name:Test Rusher\nManaCost:R\nTypes:Creature Goblin\nPT:2/1\n"
               "T:Mode$ AttackerUnblocked | ValidCard$ Card.Self | TriggerZones$ Battlefield | Execute$ TrigLife\n"
               "SVar:TrigLife:DB$ GainLife | LifeAmount$ 1\n"},
    {"charger", "Name:Test Charger\nManaCost:R\nTypes:Creature Goblin\nPT:2/1\n"
                "T:Mode$ Attacks | ValidCard$ Card.Self | Execute$ TrigLife\n"
                "SVar:TrigLife:DB$ GainLife | LifeAmount$ 1\n"},
    {"wall", "Name:Test Wall\nManaCost:1 W\nTypes:Creature Wall\nPT:0/4\n"
             "T:Mode$ Blocks | ValidCard$ Card.Self | ValidBlocked$ Creature | Execute$ TrigLife\n"
             "SVar:TrigLife:DB$ GainLife | LifeAmount$ 1\n"},
    {"resonator", "Name:Test Resonator\nManaCost:2\nTypes:Artifact\n"
                  "A:AB$ CopySpellAbility | Cost$ 2 T | TargetType$ Triggered.YouCtrl | ValidTgts$ Card,Emblem | "
                  "MayChooseTarget$ True\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
    {"forest", "Name:Forest\nTypes:Basic Land Forest\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name :
         {"Test Biter", "Test Snarler", "Test Rusher", "Test Charger", "Test Wall", "Test Resonator"}) {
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

class TriggeredBlockerRecordTest : public ::testing::Test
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

    /// G1a: identical triggers share one token, so the records are per member: each token's current member, then the
    /// ones queued behind it, in the order they resolve.
    static QList<const TriggerEventRecord *> memberRecords(Server_Player *player)
    {
        QList<const TriggerEventRecord *> records;
        for (const Server_Card *offer : offers(player)) {
            records.append(&offer->getOfferedEvent());
            for (const OfferedMember &member : offer->getOfferedQueue()) {
                records.append(&member.event);
            }
        }
        return records;
    }

    /// The one member record of @p player's offers that recorded @p blocker (by pointer, moved since or not).
    static const TriggerEventRecord *recordAbout(Server_Player *player, const Server_Card *blocker)
    {
        const TriggerEventRecord *found = nullptr;
        for (const TriggerEventRecord *record : memberRecords(player)) {
            if (record->blocker.data() == blocker) {
                EXPECT_EQ(found, nullptr) << "two members name the same blocker";
                found = record;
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

TEST_F(TriggeredBlockerRecordTest, EachOfTwoBlockersHasItsOwnTrigger)
{
    startGame();
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *biter = blockedAttack("Test Biter", {first, second});
    // G1a: the two triggers share one token with two members, each recording its own blocker.
    ASSERT_EQ(offers(players[0]).size(), 1);
    ASSERT_EQ(offers(players[0]).first()->getOfferCount(), 2);
    for (Server_Card *blocker : {first, second}) {
        const TriggerEventRecord *found = recordAbout(players[0], blocker);
        ASSERT_NE(found, nullptr);
        const TriggerEventRecord &record = *found;
        EXPECT_EQ(record.blockerPtr(), blocker);
        EXPECT_EQ(record.blockerZoneChanges, blocker->getZoneChanges());
        EXPECT_EQ(record.blockerController, players[1]->getPlayerId());
        EXPECT_EQ(record.attackerPtr(), biter) << "the attacker is recorded as before";
        EXPECT_EQ(record.attackerController, players[0]->getPlayerId());
    }
}

TEST_F(TriggeredBlockerRecordTest, ABlockerThatLeftAndReturnedIsAnotherObject)
{
    startGame();
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Biter", {first, second});
    // G1a: one token, two members; the records are the members' (they stay put while the blockers move).
    ASSERT_EQ(offers(players[0]).size(), 1);
    const TriggerEventRecord *offer = recordAbout(players[0], first);
    const TriggerEventRecord *other = recordAbout(players[0], second);
    ASSERT_NE(offer, nullptr);
    ASSERT_NE(other, nullptr);

    move(players[1], ZoneNames::TABLE, first, players[1], ZoneNames::HAND);
    EXPECT_EQ(offer->blockerPtr(), nullptr) << "it left";
    move(players[1], ZoneNames::HAND, first, players[1], ZoneNames::TABLE);
    EXPECT_EQ(offer->blocker.data(), first);
    EXPECT_NE(offer->blockerZoneChanges, first->getZoneChanges());
    EXPECT_EQ(offer->blockerPtr(), nullptr) << "it came back as a new object";
    EXPECT_EQ(offer->blockerController, players[1]->getPlayerId()) << "last known";
    EXPECT_EQ(other->blockerPtr(), second) << "the other trigger is untouched";
}

TEST_F(TriggeredBlockerRecordTest, TheControllerIsTheOneAtBlockTime)
{
    startGame();
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Biter", {bear});
    ASSERT_EQ(offers(players[0]).size(), 1);
    move(players[1], ZoneNames::TABLE, bear, players[2], ZoneNames::TABLE);
    const TriggerEventRecord &record = offers(players[0]).first()->getOfferedEvent();
    EXPECT_EQ(record.blockerController, players[1]->getPlayerId());
    EXPECT_EQ(record.blockerPtr(), bear) << "changing control is not a zone change";
}

TEST_F(TriggeredBlockerRecordTest, UndoKeepsEachTriggersOwnBlocker)
{
    startGame();
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Biter", {first, second});
    // G1a: one token, two members; a Resolve takes the current member and the other becomes current.
    ASSERT_EQ(offers(players[0]).size(), 1);
    ASSERT_EQ(offers(players[0]).first()->getOfferCount(), 2);
    const TriggerEventRecord &head = offers(players[0]).first()->getOfferedEvent();
    Server_Card *taken = static_cast<Server_Card *>(head.blocker.data());
    ASSERT_TRUE(taken == first || taken == second);
    Server_Card *left = taken == first ? second : first;
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    ASSERT_EQ(offers(players[0]).size(), 1);
    EXPECT_EQ(offers(players[0]).first()->getOfferCount(), 1);
    EXPECT_EQ(offers(players[0]).first()->getOfferedEvent().blockerPtr(), left);

    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    ASSERT_EQ(offers(players[0]).size(), 1);
    ASSERT_EQ(offers(players[0]).first()->getOfferCount(), 2);
    EXPECT_EQ(offers(players[0]).first()->getOfferedEvent().blockerPtr(), taken) << "the taken member is current again";
    for (Server_Card *blocker : {first, second}) {
        const TriggerEventRecord *back = recordAbout(players[0], blocker);
        ASSERT_NE(back, nullptr);
        EXPECT_EQ(back->blockerPtr(), blocker);
        EXPECT_EQ(back->blockerController, players[1]->getPlayerId());
    }
}

TEST_F(TriggeredBlockerRecordTest, ACopiedTriggerKeepsTheOriginalsBlocker)
{
    startGame();
    Server_Card *resonator = place(players[0], "Test Resonator", ZoneNames::TABLE);
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Test Biter", {first, second});
    // G1a: one token for both triggers; its current member is the one that gets copied.
    ASSERT_EQ(offers(players[0]).size(), 1);
    Server_Card *original = offers(players[0]).first();
    Server_Card *copied = static_cast<Server_Card *>(original->getOfferedEvent().blocker.data());
    ASSERT_TRUE(copied == first || copied == second);

    GameCommand activate;
    activate.MutableExtension(Command_ActivateAbility::ext)->set_card_id(resonator->getId());
    activate.MutableExtension(Command_ActivateAbility::ext)->set_ability_index(0);
    ASSERT_EQ(send(players[0], activate), Response::RespOk);
    Server_Card *ability = nullptr;
    for (Server_Card *card : zone(players[0], ZoneNames::STACK)->getCards()) {
        if (card->isOfferedAbility()) {
            ability = card;
        }
    }
    ASSERT_NE(ability, nullptr);
    GameCommand target;
    auto *arrow = target.MutableExtension(Command_CreateArrow::ext);
    arrow->set_start_player_id(players[0]->getPlayerId());
    arrow->set_start_zone(ZoneNames::STACK);
    arrow->set_start_card_id(ability->getId());
    arrow->set_target_player_id(players[0]->getPlayerId());
    arrow->set_target_zone(ZoneNames::STACK);
    arrow->set_target_card_id(original->getId());
    ASSERT_EQ(send(players[0], target), Response::RespOk);
    ASSERT_EQ(resolveCmd(players[0], ability), Response::RespOk);

    int members = 0;
    for (const Server_Card *offer : offers(players[0])) {
        members += offer->getOfferCount();
    }
    ASSERT_EQ(members, 3);
    int aboutCopied = 0;
    for (const TriggerEventRecord *record : memberRecords(players[0])) {
        aboutCopied += record->blockerPtr() == copied ? 1 : 0;
        EXPECT_EQ(record->blockerController, players[1]->getPlayerId());
    }
    EXPECT_EQ(aboutCopied, 2) << "the original and its copy";
}

TEST_F(TriggeredBlockerRecordTest, OtherCombatModesRecordNoBlocker)
{
    startGame();
    expectNoBlocker(TriggerEventRecord());
    Server_Card *wall = place(players[1], "Test Wall", ZoneNames::TABLE);
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    game->setActivePhase(kDeclareAttackers);
    attacker("Test Rusher"); // left unblocked
    attacker("Test Charger");
    Server_Card *snarler = attacker("Test Snarler");
    ASSERT_EQ(confirm(players[0]), Response::RespOk);
    ASSERT_EQ(offers(players[0]).size(), 1) << "Attacks";
    game->setActivePhase(kDeclareBlockers);
    ASSERT_EQ(block(players[1], wall, snarler), Response::RespOk);
    ASSERT_EQ(block(players[1], bear, snarler), Response::RespOk);
    ASSERT_EQ(confirmBlockers(players[1]), Response::RespOk);
    EXPECT_EQ(offers(players[0]).size(), 3) << "Attacks, AttackerBlocked and AttackerUnblocked";
    ASSERT_EQ(offers(players[1]).size(), 1) << "Blocks";
    for (Server_Card *offer : offers(players[0]) + offers(players[1])) {
        expectNoBlocker(offer->getOfferedEvent());
    }
    EXPECT_EQ(offers(players[1]).first()->getOfferedEvent().attackerPtr(), snarler);
}

TEST(TriggeredBlockerScope, OnlyTheOncePerBlockerModeHasTheFlag)
{
    using Event = rules::TriggerSpec::Event;
    EXPECT_FALSE(rules::TriggerScope().hasTriggeredBlocker);
    EXPECT_TRUE(rules::triggerScopeFor(Event::AttackerBlockedByCreature).hasTriggeredBlocker);
    for (const Event event : {Event::AttackerBlocked, Event::AttackerUnblocked, Event::Blocks, Event::Attacks,
                              Event::AttackersDeclared, Event::DamageDone, Event::Entered, Event::Dies}) {
        EXPECT_FALSE(rules::triggerScopeFor(event).hasTriggeredBlocker) << int(event);
    }
    EXPECT_TRUE(rules::triggerScopeFor(
                    rules::ScriptAbility::parse("Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | Execute$ X"))
                    .hasTriggeredBlocker);
}

} // namespace
