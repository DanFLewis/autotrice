/** @file valid_negated_shares_test.cpp
 *  @brief Q1b: selector properties used negated and shares-with references (65 cards): Q1b: selector properties used
 * negated and shares-with references (65 cards) Uses made-up scripts only.
 *  @ingroup Tests
 */

#include "game/game_config.h"
#include "game/server_arrow.h"
#include "game/server_card.h"
#include "game/server_cardzone.h"
#include "game/server_game.h"
#include "game/server_player.h"
#include "game/server_rules_support.h"
#include "server_abstractuserinterface.h"
#include "server_response_containers.h"
#include "server_room.h"
#include "server_test_helpers.h"

#include <QList>
#include <QString>
#include <gtest/gtest.h>
#include <libcockatrice/deck_list/deck_list.h>
#include <libcockatrice/protocol/pb/command_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_pay_cost.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_set_active_phase.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/game_commands.pb.h>
#include <libcockatrice/protocol/pb/game_event_container.pb.h>
#include <libcockatrice/protocol/pb/response.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/valid_selector.h>
#include <libcockatrice/utility/game_role_info.h>
#include <libcockatrice/utility/zone_names.h>

RNG_Abstract *rng = nullptr; // referenced by the server_remote library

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
    {"free_bear", "Name:Test Free Bear\nManaCost:no cost\nTypes:Creature Bear\nPT:2/2\n"},
    {"trinket", "Name:Test Trinket\nManaCost:1\nTypes:Artifact\n"},
    // Q1b: `Remembered`: the milled card is remembered, and the next link destroys the creatures sharing a card
    // type with it.
    {"remember_smash", "Name:Test Remember Smash\nManaCost:1\nTypes:Sorcery\n"
                       "A:SP$ Mill | NumCards$ 1 | Defined$ You | RememberMilled$ True | SubAbility$ DBSmash\n"
                       "SVar:DBSmash:DB$ DestroyAll | ValidCards$ Creature.sharesCardTypeWith Remembered\n"},
    // Q1b: `TriggeredCards`: the entering creature's types, so only creatures sharing a creature type with it die.
    {"type_shrine", "Name:Test Type Shrine\nManaCost:1\nTypes:Artifact\n"
                    "T:Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Creature.YouCtrl | "
                    "TriggerZones$ Battlefield | Execute$ TrigSmash\n"
                    "SVar:TrigSmash:DB$ DestroyAll | ValidCards$ Creature.sharesCreatureTypeWith TriggeredCards\n"},
    // Q1b: `CastSaSource`: X counts this turn's other casts, i.e. all of them but the resolving spell itself.
    {"cast_counter", "Name:Test Cast Counter\nManaCost:no cost\nTypes:Instant\n"
                     "A:SP$ Draw | NumCards$ X\nSVar:X:Count$ThisTurnCast_Card.!CastSaSource\n"},
    // Q1b: `TriggeredCard` names the event's card, so only the entering bear is tapped.
    {"trigger_tapper",
     "Name:Test Trigger Tapper\nManaCost:2\nTypes:Artifact\n"
     "T:Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Creature.Other+YouCtrl | "
     "TriggerZones$ Battlefield | Execute$ TrigTap\n"
     "SVar:TrigTap:DB$ TapAll | ValidCards$ TriggeredCard\n"},
    // Q1b: the generic `!` negation of the same property: every other creature is tapped instead.
    {"trigger_untapper",
     "Name:Test Trigger Untapper\nManaCost:2\nTypes:Artifact\n"
     "T:Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Creature.Other+YouCtrl | "
     "TriggerZones$ Battlefield | Execute$ TrigTapRest\n"
     "SVar:TrigTapRest:DB$ TapAll | ValidCards$ Creature.!TriggeredCard\n"},
    // Q1b: a DamageDone trigger aimed at a permanent (the record carries damagedCard, not damagedPlayer).
    {"burn", "Name:Test Burn\nManaCost:R\nTypes:Instant\nA:SP$ DealDamage | ValidTgts$ Creature | NumDmg$ 1\n"},
    {"warden", "Name:Test Warden\nManaCost:2\nTypes:Creature Human\nPT:2/2\n"
               "T:Mode$ DamageDone | ValidTarget$ Card.Self | TriggerZones$ Battlefield | Execute$ TrigTapRest\n"
               "SVar:TrigTapRest:DB$ TapAll | ValidCards$ Creature.!TriggeredTarget\n"},
    // Q1b: the Geralf shape: X counts this turn's enters of a type, minus the trigger's own card.
    {"zombie", "Name:Test Zombie\nManaCost:B\nTypes:Creature Zombie\nPT:2/2\n"},
    {"herder", "Name:Test Herder\nManaCost:2 B\nTypes:Creature Human\nPT:2/2\n"
               "T:Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | TriggerZones$ Battlefield | "
               "ValidCard$ Zombie.YouCtrl | Execute$ DBPutCounter\n"
               "SVar:DBPutCounter:DB$ PutCounter | Defined$ TriggeredCard | CounterNum$ X | CounterType$ P1P1\n"
               "SVar:X:Count$ThisTurnEntered_Battlefield_Zombie.YouCtrl+!TriggeredCard\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (int i = 0; i < 30; ++i) {
        deck.addCard("Test Bear", "main");
    }
    deck.addCard("Test Trigger Tapper", "main");
    deck.addCard("Test Trigger Untapper", "main");
    deck.addCard("Test Burn", "main");
    deck.addCard("Test Warden", "main");
    for (int i = 0; i < 4; ++i) {
        deck.addCard("Test Zombie", "main");
    }
    deck.addCard("Test Herder", "main");
    deck.addCard("Test Trinket", "main");
    deck.addCard("Test Trinket", "main");
    deck.addCard("Test Remember Smash", "main");
    deck.addCard("Test Type Shrine", "main");
    deck.addCard("Test Cast Counter", "main");
    deck.addCard("Test Free Bear", "main");
    return deck.writeToString_Native().toStdString();
}

class ValidNegatedSharesTest : public ::testing::Test
{
protected:
    QuietRng testRng;
    ScriptedServer server;
    Server_Room room{0, 0, "", "", "", "", false, "", {}, &server};
    ServerInfo_User users[3];
    QuietUserInterface *uis[3] = {};
    Server_Game *game = nullptr;
    Server_Player *players[3] = {};
    ResponseContainer rc{0};
    QString lastNotice; ///< the last game-log notice of a command, for why a resolve refused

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
            if (qstrcmp(from, to) == 0) {
                continue;
            }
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

    Response::ResponseCode send(Server_Player *player, const GameCommand &command)
    {
        GameEventStorage ges;
        const Response::ResponseCode response = player->processGameCommand(command, rc, ges);
        lastNotice.clear();
        for (const auto *item : ges.getGameEventList()) {
            const GameEvent &event = item->getGameEvent();
            if (event.HasExtension(Event_GameLogNotice::ext)) {
                lastNotice = QString::fromStdString(event.GetExtension(Event_GameLogNotice::ext).reason());
            }
        }
        ges.sendToGame(game);
        return response;
    }

    Response::ResponseCode moveCmd(Server_Player *player, Server_Card *card, const char *from, const char *to)
    {
        GameCommand command;
        auto *cmd = command.MutableExtension(Command_MoveCard::ext);
        cmd->set_start_player_id(player->getPlayerId());
        cmd->set_start_zone(from);
        cmd->mutable_cards_to_move()->add_card()->set_card_id(card->getId());
        cmd->set_target_player_id(player->getPlayerId());
        cmd->set_target_zone(to);
        cmd->set_x(0);
        cmd->set_y(0);
        return send(player, command);
    }

    Response::ResponseCode resolveCmd(Server_Player *player, Server_Card *card)
    {
        GameCommand command;
        command.MutableExtension(Command_ResolveCard::ext)->set_card_id(card->getId());
        return send(player, command);
    }

    /// Casts @p card from its owner's hand and pays its cost (a "no cost" card needs no mana).
    Response::ResponseCode cast(Server_Player *player, Server_Card *card)
    {
        GameCommand move;
        auto *cmd = move.MutableExtension(Command_MoveCard::ext);
        cmd->set_start_player_id(player->getPlayerId());
        cmd->set_start_zone(ZoneNames::HAND);
        cmd->set_target_player_id(player->getPlayerId());
        cmd->set_target_zone(ZoneNames::STACK);
        cmd->set_x(0);
        cmd->set_y(0);
        cmd->mutable_cards_to_move()->add_card()->set_card_id(card->getId());
        const Response::ResponseCode moved = send(player, move);
        if (moved != Response::RespOk) {
            return moved;
        }
        GameCommand pay;
        pay.MutableExtension(Command_PayCost::ext)->set_card_id(card->getId());
        return send(player, pay);
    }

    /// @p player draws an arrow from @p spell on the stack to @p target, a card or a player.
    static Response::ResponseCode arrow(Server_Player *player, const Server_Card *spell, Server_ArrowTarget *target)
    {
        Command_CreateArrow cmd;
        cmd.set_start_player_id(spell->getZone()->getPlayer()->getPlayerId());
        cmd.set_start_zone(ZoneNames::STACK);
        cmd.set_start_card_id(spell->getId());
        if (const auto *card = dynamic_cast<Server_Card *>(target)) {
            cmd.set_target_player_id(card->getZone()->getPlayer()->getPlayerId());
            cmd.set_target_zone(card->getZone()->getName().toStdString());
            cmd.set_target_card_id(card->getId());
        } else {
            cmd.set_target_player_id(dynamic_cast<Server_Player *>(target)->getPlayerId());
        }
        ResponseContainer rc(0);
        GameEventStorage ges;
        return player->cmdCreateArrow(cmd, rc, ges);
    }

    Response::ResponseCode undoCmd(Server_Player *player)
    {
        GameCommand command;
        command.MutableExtension(Command_UndoResolve::ext);
        return send(player, command);
    }

    static QList<Server_Card *> triggerOffers(Server_Player *player)
    {
        QList<Server_Card *> result;
        for (Server_Card *card : zone(player, ZoneNames::STACK)->getCards()) {
            if (card->isOfferedTrigger() && !card->isOfferedAbility()) {
                result.append(card);
            }
        }
        return result;
    }
};

TEST_F(ValidNegatedSharesTest, FirstTurnControlledReadsSummoningSickness)
{
    startGame();
    Server_Card *bear = put(players[0], "Test Bear");
    ASSERT_NE(bear, nullptr);
    const rules::ValidSelector plain = rules::ValidSelector::parse("Creature.firstTurnControlled");
    const rules::ValidSelector negated = rules::ValidSelector::parse("Creature.!firstTurnControlled");
    ASSERT_TRUE(plain.isSupported());
    ASSERT_TRUE(negated.isSupported());

    // It just arrived: summoning sick, so not controlled since its controller's turn began.
    ASSERT_TRUE(bear->getSummoningSick());
    rules::CardFacts facts = serverrules::factsOf(server.library, bear, true);
    EXPECT_TRUE(facts.controlledSinceTurnKnown);
    EXPECT_EQ(plain.matches(facts), rules::Match::No);
    EXPECT_EQ(negated.matches(facts), rules::Match::Yes);

    // Their turn began with it on the battlefield.
    bear->setSummoningSick(false);
    facts = serverrules::factsOf(server.library, bear, true);
    EXPECT_EQ(plain.matches(facts), rules::Match::Yes);
    EXPECT_EQ(negated.matches(facts), rules::Match::No);

    // Off the battlefield the flag is not read: Unknown, never a guess.
    Server_Card *inHand = zone(players[0], ZoneNames::HAND)->getCards().value(0, nullptr);
    if (inHand) {
        facts = serverrules::factsOf(server.library, inHand, true);
        EXPECT_EQ(plain.matches(facts), rules::Match::Unknown);
    }
}

TEST_F(ValidNegatedSharesTest, TriggeredCardPropertyNamesTheTriggersCard)
{
    startGame();
    ASSERT_NE(put(players[0], "Test Trigger Tapper"), nullptr);
    Server_Card *bystander = put(players[0], "Test Bear");
    ASSERT_NE(bystander, nullptr);
    game->takeTriggerEvents(); // the setup moves are not the trigger under test

    Server_Card *entering = put(players[0], "Test Bear", ZoneNames::HAND);
    ASSERT_NE(entering, nullptr);
    ASSERT_EQ(moveCmd(players[0], entering, ZoneNames::HAND, ZoneNames::TABLE), Response::RespOk);
    ASSERT_EQ(triggerOffers(players[0]).size(), 1);
    ASSERT_EQ(resolveCmd(players[0], triggerOffers(players[0]).first()), Response::RespOk);

    EXPECT_TRUE(entering->getTapped()) << "the entering bear is the trigger's card";
    EXPECT_FALSE(bystander->getTapped()) << "another bear is not the trigger's card";

    ASSERT_EQ(undoCmd(players[0]), Response::RespOk);
    EXPECT_FALSE(entering->getTapped());
    EXPECT_EQ(triggerOffers(players[0]).size(), 1) << "the offer comes back";
}

TEST_F(ValidNegatedSharesTest, NegatedTriggeredCardMatchesEveryOtherCard)
{
    startGame();
    ASSERT_NE(put(players[0], "Test Trigger Untapper"), nullptr);
    Server_Card *bystander = put(players[0], "Test Bear");
    ASSERT_NE(bystander, nullptr);
    game->takeTriggerEvents();

    Server_Card *entering = put(players[0], "Test Bear", ZoneNames::HAND);
    ASSERT_NE(entering, nullptr);
    ASSERT_EQ(moveCmd(players[0], entering, ZoneNames::HAND, ZoneNames::TABLE), Response::RespOk);
    ASSERT_EQ(triggerOffers(players[0]).size(), 1);
    ASSERT_EQ(resolveCmd(players[0], triggerOffers(players[0]).first()), Response::RespOk);

    EXPECT_FALSE(entering->getTapped()) << "the trigger's card is excluded by !TriggeredCard";
    EXPECT_TRUE(bystander->getTapped()) << "every other creature matches !TriggeredCard";
}

TEST_F(ValidNegatedSharesTest, DamageToAPermanentNamesItAsTriggeredTarget)
{
    startGame();
    Server_Card *warden = put(players[0], "Test Warden");
    ASSERT_NE(warden, nullptr);
    Server_Card *bystander = put(players[0], "Test Bear");
    ASSERT_NE(bystander, nullptr);
    game->takeTriggerEvents();

    Server_Card *burn = put(players[0], "Test Burn", ZoneNames::STACK);
    ASSERT_NE(burn, nullptr);
    ASSERT_EQ(arrow(players[0], burn, warden), Response::RespOk);
    ASSERT_EQ(resolveCmd(players[0], burn), Response::RespOk);
    ASSERT_EQ(warden->getDamage(), 1);
    ASSERT_EQ(triggerOffers(players[0]).size(), 1);
    ASSERT_EQ(resolveCmd(players[0], triggerOffers(players[0]).first()), Response::RespOk);

    EXPECT_FALSE(warden->getTapped()) << "the damaged permanent is the trigger's target";
    EXPECT_TRUE(bystander->getTapped()) << "another creature is not the trigger's target";
}

TEST_F(ValidNegatedSharesTest, ZombiesThatEnteredThisTurnCountForX)
{
    startGame();
    // An earlier Zombie this turn: not the card that set the trigger off, so X counts it.
    ASSERT_NE(put(players[0], "Test Zombie"), nullptr);
    ASSERT_NE(put(players[0], "Test Herder"), nullptr);
    game->takeTriggerEvents();

    Server_Card *entering = put(players[0], "Test Zombie", ZoneNames::HAND);
    ASSERT_NE(entering, nullptr);
    ASSERT_EQ(moveCmd(players[0], entering, ZoneNames::HAND, ZoneNames::TABLE), Response::RespOk);
    ASSERT_EQ(triggerOffers(players[0]).size(), 1);
    ASSERT_EQ(resolveCmd(players[0], triggerOffers(players[0]).first()), Response::RespOk);

    // ThisTurnEntered_Battlefield_Zombie.YouCtrl+!TriggeredCard is one: the earlier Zombie, not the entering one.
    EXPECT_EQ(entering->getCounter(entering->counterIdForType(QStringLiteral("P1P1"))), 1);
}

TEST_F(ValidNegatedSharesTest, RememberedRefNamesTheEarlierLinksCard)
{
    startGame();
    Server_Card *onTable = put(players[0], "Test Bear");
    Server_Card *artifact = put(players[0], "Test Trinket");
    ASSERT_TRUE(onTable && artifact);
    Server_Card *spell = put(players[0], "Test Remember Smash", ZoneNames::STACK);
    ASSERT_NE(spell, nullptr);
    ASSERT_EQ(resolveCmd(players[0], spell), Response::RespOk) << lastNotice.toStdString();

    // The milled card is a Creature: the creature on the battlefield dies, the artifact does not.
    EXPECT_TRUE(zone(players[0], ZoneNames::GRAVE)->getCards().contains(onTable));
    EXPECT_TRUE(zone(players[0], ZoneNames::TABLE)->getCards().contains(artifact));
}

TEST_F(ValidNegatedSharesTest, TriggeredCardsRefNamesTheTriggersObjects)
{
    startGame();
    ASSERT_NE(put(players[0], "Test Type Shrine"), nullptr);
    Server_Card *bystander = put(players[0], "Test Bear");
    Server_Card *zombie = put(players[0], "Test Zombie");
    ASSERT_TRUE(bystander && zombie);
    game->takeTriggerEvents(); // the setup moves are not the trigger under test

    Server_Card *entering = put(players[0], "Test Bear", ZoneNames::HAND);
    ASSERT_NE(entering, nullptr);
    ASSERT_EQ(moveCmd(players[0], entering, ZoneNames::HAND, ZoneNames::TABLE), Response::RespOk);
    ASSERT_EQ(triggerOffers(players[0]).size(), 1);
    ASSERT_EQ(resolveCmd(players[0], triggerOffers(players[0]).first()), Response::RespOk);

    // Every Bear shares a creature type with the entering Bear; the Zombie does not.
    const QList<Server_Card *> grave = zone(players[0], ZoneNames::GRAVE)->getCards();
    EXPECT_TRUE(grave.contains(bystander));
    EXPECT_TRUE(grave.contains(entering));
    EXPECT_FALSE(grave.contains(zombie));
}

TEST_F(ValidNegatedSharesTest, CastSaSourceExcludesTheResolvingSpellFromCastCounts)
{
    startGame();
    GameCommand phase;
    phase.MutableExtension(Command_SetActivePhase::ext)->set_phase(3);
    ASSERT_EQ(send(players[0], phase), Response::RespOk);
    Server_Card *bear = put(players[0], "Test Free Bear", ZoneNames::HAND);
    Server_Card *counter = put(players[0], "Test Cast Counter", ZoneNames::HAND);
    ASSERT_TRUE(bear && counter);
    const int handBefore = zone(players[0], ZoneNames::HAND)->getCards().size();
    ASSERT_EQ(cast(players[0], bear), Response::RespOk);
    ASSERT_EQ(cast(players[0], counter), Response::RespOk);
    ASSERT_EQ(resolveCmd(players[0], counter), Response::RespOk);

    // Two spells were cast this turn and the counter drew one card: only the Bear is an "other" cast.
    EXPECT_EQ(zone(players[0], ZoneNames::HAND)->getCards().size(), handBefore - 1);
}

} // namespace
