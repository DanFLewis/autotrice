/** @file delayed_refs_test.cpp
 *  @brief DELAYED-REFS: `RememberObjects$ TriggeredNewCardLKICopy` / `TriggeredAttackerLKICopy` /
 * `TriggeredBlockerLKICopy` / `TriggeredTargetLKICopy` on a delayed trigger. Scripts are real cards' ability lines (as
 * in Forge), plus a made-up bear and ogre.
 *  @ingroup Tests
 */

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

#include <QByteArray>
#include <QList>
#include <QString>
#include <gtest/gtest.h>
#include <libcockatrice/deck_list/deck_list.h>
#include <libcockatrice/protocol/pb/command_activate_ability.pb.h>
#include <libcockatrice/protocol/pb/command_confirm_combat.pb.h>
#include <libcockatrice/protocol/pb/command_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/command_deal_combat_damage.pb.h>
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
#include <libcockatrice/rules/defined_spec.h>
#include <libcockatrice/rules/player_spec.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/utility/game_role_info.h>
#include <libcockatrice/utility/zone_names.h>

// RNG_Abstract *rng is provided by movecard_rng.cpp (this test is in grouped-tests.cmake).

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
    {"cockatrice", "Name:Cockatrice\n"
                   "ManaCost:3 G G\n"
                   "Types:Creature Cockatrice\n"
                   "PT:2/4\n"
                   "K:Flying\n"
                   "T:Mode$ AttackerBlockedByCreature | ValidCard$ Creature.nonWall | ValidBlocker$ Card.Self | Exe"
                   "cute$ DelTrigBlocked\n"
                   "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | ValidBlocker$ Creature.nonWall | Exe"
                   "cute$ DelTrigBlocker | Secondary$ True\n"
                   "SVar:DelTrigBlocked:DB$ DelayedTrigger | Mode$ Phase | Phase$ EndCombat | ValidPlayer$ Player |"
                   " Execute$ TrigDestroy | RememberObjects$ TriggeredAttackerLKICopy\n"
                   "SVar:DelTrigBlocker:DB$ DelayedTrigger | Mode$ Phase | Phase$ EndCombat | ValidPlayer$ Player |"
                   " Execute$ TrigDestroy | RememberObjects$ TriggeredBlockerLKICopy\n"
                   "SVar:TrigDestroy:DB$ Destroy | Defined$ DelayTriggerRememberedLKI\n"},
    {"serpentine_basilisk",
     "Name:Serpentine Basilisk\n"
     "ManaCost:2 G G\n"
     "Types:Creature Basilisk\n"
     "PT:2/3\n"
     "T:Mode$ DamageDone | ValidSource$ Card.Self | ValidTarget$ Creature | CombatDamage$ True | Trig"
     "gerZones$ Battlefield | Execute$ DelTrig\n"
     "SVar:DelTrig:DB$ DelayedTrigger | Mode$ Phase | Phase$ EndCombat | ValidPlayer$ Player | Execut"
     "e$ TrigDestroy | RememberObjects$ TriggeredTargetLKICopy\n"
     "SVar:TrigDestroy:DB$ Destroy | Defined$ DelayTriggerRememberedLKI\n"
     "K:Morph:1 G G\n"},
    {"tolarian_entrancer",
     "Name:Tolarian Entrancer\n"
     "ManaCost:1 U\n"
     "Types:Creature Human Wizard\n"
     "PT:1/1\n"
     "T:Mode$ AttackerBlockedByCreature | ValidCard$ Card.Self | ValidBlocker$ Creature | Execute$ De"
     "lTrig\n"
     "SVar:DelTrig:DB$ DelayedTrigger | Mode$ Phase | Phase$ EndCombat | ValidPlayer$ Player | Execut"
     "e$ TrigGainControl | RememberObjects$ TriggeredBlockerLKICopy\n"
     "SVar:TrigGainControl:DB$ GainControl | Defined$ DelayTriggerRememberedLKI | NewController$ You\n"},
    {"the_locust_god", "Name:The Locust God\n"
                       "ManaCost:4 U R\n"
                       "Types:Legendary Creature God\n"
                       "PT:4/4\n"
                       "K:Flying\n"
                       "T:Mode$ Drawn | ValidCard$ Card.YouCtrl | TriggerZones$ Battlefield | Execute$ TrigToken\n"
                       "SVar:TrigToken:DB$ Token | TokenScript$ ur_1_1_insect_flying_haste | TokenOwner$ You\n"
                       "A:AB$ Draw | Cost$ 2 U R | NumCards$ 1 | SubAbility$ DBDiscard\n"
                       "SVar:DBDiscard:DB$ Discard | Defined$ You | NumCards$ 1 | Mode$ TgtChoose\n"
                       "T:Mode$ ChangesZone | ValidCard$ Card.Self | Origin$ Battlefield | Destination$ Graveyard | Exe"
                       "cute$ TrigDelay\n"
                       "SVar:TrigDelay:DB$ DelayedTrigger | Mode$ Phase | Phase$ End of Turn | RememberObjects$ Trigger"
                       "edNewCardLKICopy | Execute$ TrigReturn\n"
                       "SVar:TrigReturn:DB$ ChangeZone | Defined$ DelayTriggerRememberedLKI | Origin$ Graveyard | Desti"
                       "nation$ Hand\n"},
    {"lifeline", "Name:Lifeline\n"
                 "ManaCost:5\n"
                 "Types:Artifact\n"
                 "T:Mode$ ChangesZone | ValidCard$ Card.Creature | Origin$ Battlefield | Destination$ Graveyard |"
                 " IsPresent$ Creature | Execute$ TrigLifelineDelay | TriggerZones$ Battlefield\n"
                 "SVar:TrigLifelineDelay:DB$ DelayedTrigger | Mode$ Phase | Phase$ End of Turn | ValidPlayer$ Pla"
                 "yer | Execute$ TrigLifelineReturn | RememberObjects$ TriggeredNewCardLKICopy\n"
                 "SVar:TrigLifelineReturn:DB$ ChangeZone | Defined$ DelayTriggerRememberedLKI | Origin$ Graveyard"
                 " | Destination$ Battlefield\n"},
    {"brood_of_cockroaches",
     "Name:Brood of Cockroaches\n"
     "ManaCost:1 B\n"
     "Types:Creature Insect\n"
     "PT:1/1\n"
     "T:Mode$ ChangesZone | Origin$ Battlefield | Destination$ Graveyard | ValidCard$ Card.Self+YouOw"
     "n | Execute$ DelTrigLeaves\n"
     "SVar:DelTrigLeaves:DB$ DelayedTrigger | Mode$ Phase | Phase$ End of Turn | RememberObjects$ Tri"
     "ggeredNewCardLKICopy | Execute$ DBLoseLife\n"
     "SVar:DBLoseLife:DB$ LoseLife | Defined$ You | LifeAmount$ 1 | SubAbility$ DBChange\n"
     "SVar:DBChange:DB$ ChangeZone | Defined$ DelayTriggerRememberedLKI | Origin$ Graveyard | Destina"
     "tion$ Hand\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\nK:Reach\n"},
    {"ogre", "Name:Test Ogre\nManaCost:3 R\nTypes:Creature Ogre\nPT:2/9\nK:Reach\n"},
    {"forest", "Name:Forest\nTypes:Basic Land Forest\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name : {"Cockatrice", "Serpentine Basilisk", "Tolarian Entrancer", "The Locust God", "Lifeline",
                             "Brood of Cockroaches", "Test Ogre"}) {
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

class DelayedRefsTest : public ::testing::Test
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

    static constexpr int kEndCombat = 8;
    static constexpr int kEndStep = 10;

    /// Moves @p card like move(), then makes the offers the move set off.
    void
    moveAndOffer(Server_Player *from, const char *fromZone, Server_Card *card, Server_Player *to, const char *toZone)
    {
        move(from, fromZone, card, to, toZone);
        GameEventStorage ges;
        game->recomputeStatics(ges);
        game->offerTriggers(ges);
    }

    /// Resolves the one offer @p player has, which must succeed.
    void resolveOnly(Server_Player *player)
    {
        ASSERT_EQ(offers(player).size(), 1);
        ASSERT_EQ(resolveCmd(player, offers(player).first()), Response::RespOk);
    }

    int delayedCount() const
    {
        int n = 0;
        for (const EffectStatic &entry : game->getEffectStatics()) {
            n += entry.delayed ? 1 : 0;
        }
        return n;
    }

    static QString where(const Server_Card *card)
    {
        return card->getZone()->getName();
    }

    static int life(Server_Player *player)
    {
        return player->getCounters().value(Server_Player::LIFE_COUNTER_ID)->getCount();
    }
};

// ---- the attacker and the blocker (Cockatrice, Tolarian Entrancer) ----

TEST_F(DelayedRefsTest, CockatriceDestroysItsOwnBlockerAtEndOfCombatOnce)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    Server_Card *other = place(players[2], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    resolveOnly(players[0]);
    ASSERT_EQ(delayedCount(), 1);
    EXPECT_EQ(where(blocker), QString(ZoneNames::TABLE)) << "nothing before the end of combat";
    EXPECT_TRUE(offers(players[0]).isEmpty());

    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::GRAVE));
    EXPECT_EQ(where(other), QString(ZoneNames::TABLE));
    game->setActivePhase(kEndCombat);
    EXPECT_TRUE(offers(players[0]).isEmpty()) << "it fires once";
    EXPECT_EQ(delayedCount(), 0);
}

TEST_F(DelayedRefsTest, CockatriceBlockingDestroysTheAttackerAndTheTriggerIsTheBlockersControllers)
{
    startGame();
    Server_Card *cockatrice = place(players[1], "Cockatrice", ZoneNames::TABLE);
    Server_Card *ogre = blockedAttack("Test Ogre", {cockatrice});
    resolveOnly(players[1]);
    // The creature that made it may be gone by then: the trigger still happens (rule 603.7).
    moveAndOffer(players[1], ZoneNames::TABLE, cockatrice, players[1], ZoneNames::GRAVE);
    game->setActivePhase(kEndCombat);
    EXPECT_TRUE(offers(players[0]).isEmpty());
    EXPECT_TRUE(offers(players[2]).isEmpty());
    resolveOnly(players[1]);
    EXPECT_EQ(where(ogre), QString(ZoneNames::GRAVE));
}

TEST_F(DelayedRefsTest, EachBlockerOfADoubleBlockIsRememberedByItsOwnTrigger)
{
    startGame();
    Server_Card *ogre = place(players[1], "Test Ogre", ZoneNames::TABLE);
    Server_Card *bear = place(players[1], "Test Bear", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {ogre, bear});
    // G1a: the two blocks' identical triggers share one token; each Resolve takes one member.
    ASSERT_EQ(offers(players[0]).size(), 1);
    ASSERT_EQ(offers(players[0]).first()->getOfferCount(), 2);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    ASSERT_EQ(delayedCount(), 2);
    for (const EffectStatic &entry : game->getEffectStatics()) {
        EXPECT_EQ(entry.remembered.size(), 1);
    }
    game->setActivePhase(kEndCombat);
    ASSERT_EQ(offers(players[0]).size(), 2);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    EXPECT_NE(where(ogre), where(bear));
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    EXPECT_EQ(where(ogre), QString(ZoneNames::GRAVE));
    EXPECT_EQ(where(bear), QString(ZoneNames::GRAVE));
}

TEST_F(DelayedRefsTest, ABlockerThatLeftAndCameBackIsNotDestroyed)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    resolveOnly(players[0]);
    moveAndOffer(players[1], ZoneNames::TABLE, blocker, players[1], ZoneNames::EXILE);
    moveAndOffer(players[1], ZoneNames::EXILE, blocker, players[1], ZoneNames::TABLE);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::TABLE)) << "rule 400.7: a new object";
}

TEST_F(DelayedRefsTest, ABlockerThatLeftForGoodLeavesNothingToDestroy)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    resolveOnly(players[0]);
    moveAndOffer(players[1], ZoneNames::TABLE, blocker, players[1], ZoneNames::HAND);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::HAND));
}

TEST_F(DelayedRefsTest, ABlockerThatLeftBeforeTheTriggerWasMadeIsNotRemembered)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    moveAndOffer(players[1], ZoneNames::TABLE, blocker, players[1], ZoneNames::EXILE);
    moveAndOffer(players[1], ZoneNames::EXILE, blocker, players[1], ZoneNames::TABLE);
    resolveOnly(players[0]);
    ASSERT_EQ(delayedCount(), 1);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::TABLE));
}

TEST_F(DelayedRefsTest, ABlockerUnderAnotherPlayersControlIsStillDestroyed)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    resolveOnly(players[0]);
    moveAndOffer(players[1], ZoneNames::TABLE, blocker, players[2], ZoneNames::TABLE);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::GRAVE)) << "a change of controller is not a new object";
}

TEST_F(DelayedRefsTest, UndoTakesBackTheTriggerAndThenTheDestruction)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Cockatrice", {blocker});
    resolveOnly(players[0]);
    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    EXPECT_EQ(delayedCount(), 0);
    resolveOnly(players[0]); // the offer is back
    ASSERT_EQ(delayedCount(), 1);

    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    ASSERT_EQ(where(blocker), QString(ZoneNames::GRAVE));
    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    EXPECT_EQ(where(blocker), QString(ZoneNames::TABLE));
}

TEST_F(DelayedRefsTest, TolarianEntrancerGainsControlOfItsBlocker)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    blockedAttack("Tolarian Entrancer", {blocker});
    resolveOnly(players[0]);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_TRUE(zone(players[0], ZoneNames::TABLE)->getCards().contains(blocker));
}

// ---- the damaged creature (Serpentine Basilisk) ----

TEST_F(DelayedRefsTest, TheDamagedCreatureIsDestroyedAtEndOfCombat)
{
    startGame();
    Server_Card *blocker = place(players[1], "Test Ogre", ZoneNames::TABLE);
    Server_Card *basilisk = blockedAttack("Serpentine Basilisk", {blocker});
    basilisk->setPT("2/3"); // a card placed outside a command has no P/T yet
    blocker->setPT("2/9");
    Command_DealCombatDamage cmd;
    GameEventStorage ges;
    ASSERT_EQ(players[0]->cmdDealCombatDamage(cmd, rc, ges), Response::RespOk)
        << ges.getGameEventList().first()->getGameEvent().ShortDebugString();
    ges.sendToGame(game);
    ASSERT_EQ(where(blocker), QString(ZoneNames::TABLE));
    resolveOnly(players[0]);
    game->setActivePhase(kEndCombat);
    resolveOnly(players[0]);
    EXPECT_EQ(where(blocker), QString(ZoneNames::GRAVE));
}

// ---- the card in its new zone (The Locust God, Lifeline, Brood of Cockroaches) ----

TEST_F(DelayedRefsTest, TheLocustGodReturnsToHandAtTheNextEndStep)
{
    startGame();
    Server_Card *god = place(players[0], "The Locust God", ZoneNames::TABLE);
    moveAndOffer(players[0], ZoneNames::TABLE, god, players[0], ZoneNames::GRAVE);
    resolveOnly(players[0]);
    ASSERT_EQ(delayedCount(), 1);
    EXPECT_EQ(where(god), QString(ZoneNames::GRAVE));
    game->setActivePhase(kEndStep);
    resolveOnly(players[0]);
    EXPECT_EQ(where(god), QString(ZoneNames::HAND));
    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    EXPECT_EQ(where(god), QString(ZoneNames::GRAVE));
}

TEST_F(DelayedRefsTest, ACardThatLeftTheGraveyardAndCameBackStaysThere)
{
    startGame();
    Server_Card *god = place(players[0], "The Locust God", ZoneNames::TABLE);
    moveAndOffer(players[0], ZoneNames::TABLE, god, players[0], ZoneNames::GRAVE);
    resolveOnly(players[0]);
    moveAndOffer(players[0], ZoneNames::GRAVE, god, players[0], ZoneNames::EXILE);
    moveAndOffer(players[0], ZoneNames::EXILE, god, players[0], ZoneNames::GRAVE);
    game->setActivePhase(kEndStep);
    for (Server_Card *offer : offers(players[0])) {
        EXPECT_EQ(resolveCmd(players[0], offer), Response::RespOk);
    }
    EXPECT_EQ(where(god), QString(ZoneNames::GRAVE)) << "rule 400.7: a new object";
}

TEST_F(DelayedRefsTest, LifelineReturnsEachPlayersCreatureToItsOwner)
{
    startGame();
    place(players[0], "Lifeline", ZoneNames::TABLE);
    place(players[0], "Test Ogre", ZoneNames::TABLE); // "if another creature is on the battlefield"
    Server_Card *first = place(players[1], "Test Bear", ZoneNames::TABLE);
    Server_Card *second = place(players[2], "Test Bear", ZoneNames::TABLE);
    moveAndOffer(players[1], ZoneNames::TABLE, first, players[1], ZoneNames::GRAVE);
    resolveOnly(players[0]);
    moveAndOffer(players[2], ZoneNames::TABLE, second, players[2], ZoneNames::GRAVE);
    resolveOnly(players[0]);
    ASSERT_EQ(delayedCount(), 2);
    game->setActivePhase(kEndStep);
    ASSERT_EQ(offers(players[0]).size(), 2);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    ASSERT_EQ(resolveCmd(players[0], offers(players[0]).first()), Response::RespOk);
    EXPECT_TRUE(zone(players[1], ZoneNames::TABLE)->getCards().contains(first));
    EXPECT_TRUE(zone(players[2], ZoneNames::TABLE)->getCards().contains(second));
}

TEST_F(DelayedRefsTest, BroodOfCockroachesLosesLifeEvenWhenTheCardMovedOn)
{
    startGame();
    Server_Card *brood = place(players[0], "Brood of Cockroaches", ZoneNames::TABLE);
    const int before = life(players[0]);
    moveAndOffer(players[0], ZoneNames::TABLE, brood, players[0], ZoneNames::GRAVE);
    resolveOnly(players[0]);
    moveAndOffer(players[0], ZoneNames::GRAVE, brood, players[0], ZoneNames::EXILE);
    EXPECT_EQ(life(players[0]), before);
    game->setActivePhase(kEndStep);
    resolveOnly(players[0]);
    EXPECT_EQ(life(players[0]), before - 1);
    EXPECT_EQ(where(brood), QString(ZoneNames::EXILE));
}

} // namespace
