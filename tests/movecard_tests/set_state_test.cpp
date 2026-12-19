/** @file set_state_test.cpp
 *  @brief Tests for SetState Transform and Flip (XFORM-S1b): support check, triggered self-transform,
 *         targeted transform, one-way flip, refusals and undo. Scripts are made-up cards.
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
#include <libcockatrice/protocol/pb/command_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/command_deck_select.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_resolve_card.pb.h>
#include <libcockatrice/protocol/pb/command_undo_resolve.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_user.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
// The RNG_Abstract *rng global comes from the grouped movecard test binary, not from this file.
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
    {"turner", "Name:Test Turner\nManaCost:1 G\nTypes:Creature Human\nPT:1/1\n"
               "T:Mode$ ChangesZone | Origin$ Any | Destination$ Battlefield | ValidCard$ Card.Self | "
               "Execute$ TrigTransform | TriggerDescription$ When this enters, transform it.\n"
               "SVar:TrigTransform:DB$ SetState | Defined$ Self | Mode$ Transform\n"
               "AlternateMode:DoubleFaced\n\nALTERNATE\n\nName:Test Turned\nTypes:Creature Werewolf\nPT:3/3\n"},
    {"chainzap", "Name:Test Chain Zap\nManaCost:1 U\nTypes:Instant\n"
        "A:SP$ TargetOnly | ValidTgts$ Creature | SubAbility$ DBTurn\n"
        "SVar:DBTurn:DB$ SetState | Defined$ Targeted | Mode$ Transform\n"},
    {"zap", "Name:Test Turn Spell\nManaCost:1 U\nTypes:Instant\nA:SP$ SetState | ValidTgts$ Creature | Mode$ Transform\n"},
    {"flipspell", "Name:Test Flip Spell\nManaCost:1 U\nTypes:Instant\nA:SP$ SetState | ValidTgts$ Creature | Mode$ Flip\n"},
    {"faceup", "Name:Test Face Up Spell\nManaCost:1 U\nTypes:Instant\nA:SP$ SetState | ValidTgts$ Creature | Mode$ TurnFaceUp\n"},
    {"cond", "Name:Test Cond Spell\nManaCost:1 U\nTypes:Instant\n"
             "A:SP$ SetState | ValidTgts$ Creature | Mode$ Transform | ConditionPresent$ Card.YouCtrl\n"},
    {"gated", "Name:Test Gated Turn\nManaCost:1 G\nTypes:Instant\n"
              "A:SP$ SetState | ValidTgts$ Creature | Mode$ Transform | ConditionCheckSVar$ X | "
              "ConditionSVarCompare$ GE2\nSVar:X:Count$Valid Creature.YouCtrl\n"},
    {"villager", "Name:Test Villager\nManaCost:1 G\nTypes:Creature Human\nPT:1/1\n"
                 "AlternateMode:DoubleFaced\n\nALTERNATE\n\nName:Test Wolf\nTypes:Creature Werewolf\nPT:3/3\n"},
    {"kamigawa", "Name:Test Budoka\nManaCost:1 G\nTypes:Creature Human Monk\nPT:1/1\n"
                 "AlternateMode:Flip\n\nALTERNATE\n\nName:Test Budoka Awake\nTypes:Creature Spirit\nPT:3/3\n"},
    {"bear", "Name:Test Bear\nManaCost:1 G\nTypes:Creature Bear\nPT:2/2\n"},
};

std::string makeDeck()
{
    DeckList deck;
    for (const char *name : {"Test Turner", "Test Turn Spell", "Test Chain Zap", "Test Flip Spell", "Test Face Up Spell",
                             "Test Cond Spell", "Test Gated Turn",
                             "Test Villager", "Test Budoka", "Test Bear"}) {
        for (int i = 0; i < 4; ++i) {
            deck.addCard(name, "main");
        }
    }
    for (int i = 0; i < 30; ++i) {
        deck.addCard("Test Bear", "main");
    }
    return deck.writeToString_Native().toStdString();
}

class SetStateTest : public ::testing::Test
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

    /// Moves the first card called @p name from the library to @p zone.
    static Server_Card *put(Server_Player *player, const QString &name, const char *zone)
    {
        Server_CardZone *deck = player->getZones().value(ZoneNames::DECK);
        Server_CardZone *to = player->getZones().value(zone);
        const QList<Server_Card *> cards = deck->getCards();
        for (int i = 0; i < cards.size(); ++i) {
            if (cards[i]->getName() == name) {
                CardToMove move;
                move.set_card_id(i); // the library addresses cards by position
                GameEventStorage ges;
                EXPECT_EQ(player->moveCard(ges, deck, {&move}, to, 0, 0), Response::RespOk);
                return to->getCards().last();
            }
        }
        ADD_FAILURE() << "no " << name.toStdString();
        return nullptr;
    }

    static Response::ResponseCode resolve(Server_Player *player, Server_Card *card)
    {
        Command_ResolveCard cmd;
        cmd.set_card_id(card->getId());
        ResponseContainer rc(0);
        GameEventStorage ges;
        return player->cmdResolveCard(cmd, rc, ges);
    }

    static Response::ResponseCode undoResolve(Server_Player *player)
    {
        Command_UndoResolve cmd;
        ResponseContainer rc(0);
        GameEventStorage ges;
        return player->cmdUndoResolve(cmd, rc, ges);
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

    /// Casts @p spell at @p target: puts it on the stack with an arrow and resolves it.
    Response::ResponseCode castAt(Server_Player *caster, const QString &spell, Server_Card *target)
    {
        Server_Card *onStack = put(caster, spell, ZoneNames::STACK);
        (void)arrow(caster, onStack, target); // an arrow to a face-down card is refused: the resolve then has no target
        return resolve(caster, onStack);
    }

    /// Enters a card from hand onto the battlefield by a move, as a client would, and returns it.
    Server_Card *enter(Server_Player *player, const QString &name)
    {
        Server_Card *card = put(player, name, ZoneNames::HAND);
        GameCommand command;
        auto *cmd = command.MutableExtension(Command_MoveCard::ext);
        cmd->set_start_player_id(player->getPlayerId());
        cmd->set_start_zone(ZoneNames::HAND);
        cmd->mutable_cards_to_move()->add_card()->set_card_id(card->getId());
        cmd->set_target_player_id(player->getPlayerId());
        cmd->set_target_zone(ZoneNames::TABLE);
        cmd->set_x(0);
        cmd->set_y(0);
        ResponseContainer rc(0);
        GameEventStorage ges;
        EXPECT_EQ(player->processGameCommand(command, rc, ges), Response::RespOk);
        return player->getZones().value(ZoneNames::TABLE)->getCard(card->getId());
    }

    static Server_Card *offerOn(Server_Player *player)
    {
        for (Server_Card *card : player->getZones().value(ZoneNames::STACK)->getCards()) {
            if (card->isOfferedTrigger()) {
                return card;
            }
        }
        return nullptr;
    }
};

TEST_F(SetStateTest, SupportCheck)
{
    using rules::checkAbilityLink;
    using rules::ScriptAbility;
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Defined$ Self | Mode$ Transform")), QStringList{});
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("SP$ SetState | ValidTgts$ Creature | Mode$ Flip")), QStringList{});
    // Everything else stays manual.
    EXPECT_EQ(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Defined$ Self | Mode$ TurnFaceUp")), QStringList{});
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Defined$ Self | Mode$ Unspecialize")).isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("DB$ Meld | Name$ A | Primary$ B | Secondary$ C")).isEmpty());
    // TARGETS-NONE-2: Defined$ forms the shared resolver reads.
    for (const char *form : {"Targeted", "ParentTarget", "Enchanted", "Equipped", "Remembered"}) {
        EXPECT_EQ(checkAbilityLink(ScriptAbility::parse(QStringLiteral("DB$ SetState | Defined$ %1 | Mode$ Transform").arg(form))),
                  QStringList{})
            << form;
    }
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Defined$ TriggeredCard | Mode$ Transform")).isEmpty());
    // CONDITION-GATE (#443) measures a battlefield ConditionPresent$; a gate on another zone stays manual.
    // A ConditionPresent$ gate on another zone is measured since H8 (#1514).
    EXPECT_TRUE(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Mode$ Transform | ConditionPresent$ Card | ConditionZone$ Graveyard")).isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("SP$ SetState | ValidTgts$ Player | Mode$ Transform")).isEmpty());
    EXPECT_FALSE(checkAbilityLink(ScriptAbility::parse("DB$ SetState | Defined$ Self | Mode$ Transform | Bogus$ 1")).isEmpty());
    EXPECT_NE(EffectHandlerRegistry::instance().find(QStringLiteral("SetState")), nullptr);
}

TEST_F(SetStateTest, ATriggerTransformsItsOwnSourceAndUndoRestoresTheFace)
{
    startGame();
    Server_Card *turner = enter(players[0], "Test Turner");
    ASSERT_NE(turner, nullptr);
    EXPECT_EQ(turner->getActiveFace(), QString());
    Server_Card *offer = offerOn(players[0]);
    ASSERT_NE(offer, nullptr);
    ASSERT_EQ(resolve(players[0], offer), Response::RespOk);
    EXPECT_EQ(turner->getActiveFace(), "Test Turned");
    // Turning it by hand meanwhile makes undo refuse.
    turner->setActiveFace("Test Turner");
    EXPECT_EQ(undoResolve(players[0]), Response::RespContextError);
    turner->setActiveFace("Test Turned");
    ASSERT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_EQ(turner->getActiveFace(), QString());
}

TEST_F(SetStateTest, ATargetedTransformTurnsTheOtherFaceAndBack)
{
    startGame();
    Server_Card *villager = put(players[1], "Test Villager", ZoneNames::TABLE);
    ASSERT_EQ(castAt(players[0], "Test Turn Spell", villager), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), "Test Wolf");
    ASSERT_EQ(castAt(players[0], "Test Turn Spell", villager), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), "Test Villager"); // the front face, by name
    ASSERT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), "Test Wolf");
    ASSERT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), QString());
}

TEST_F(SetStateTest, AFlipTurnsOnlyOneWay)
{
    startGame();
    Server_Card *budoka = put(players[1], "Test Budoka", ZoneNames::TABLE);
    ASSERT_EQ(castAt(players[0], "Test Flip Spell", budoka), Response::RespOk);
    EXPECT_EQ(budoka->getActiveFace(), "Test Budoka Awake");
    ASSERT_EQ(castAt(players[0], "Test Flip Spell", budoka), Response::RespOk);
    EXPECT_EQ(budoka->getActiveFace(), "Test Budoka Awake"); // a flipped card stays flipped
}

TEST_F(SetStateTest, RefusalsChangeNothing)
{
    startGame();
    Server_Card *bear = put(players[1], "Test Bear", ZoneNames::TABLE);
    EXPECT_EQ(castAt(players[0], "Test Turn Spell", bear), Response::RespContextError); // single-faced
    EXPECT_EQ(bear->getActiveFace(), QString());

    Server_Card *villager = put(players[1], "Test Villager", ZoneNames::TABLE);
    villager->setFaceDown(true);
    EXPECT_EQ(castAt(players[0], "Test Turn Spell", villager), Response::RespContextError);
    villager->setFaceDown(false);
    EXPECT_EQ(castAt(players[0], "Test Flip Spell", villager), Response::RespContextError); // transform card, flip mode
    EXPECT_EQ(castAt(players[0], "Test Face Up Spell", villager),
              Response::RespContextError); // a face-up villager: nothing to turn up
    EXPECT_EQ(castAt(players[0], "Test Cond Spell", villager), Response::RespContextError);
    EXPECT_EQ(villager->getActiveFace(), QString());
}

TEST_F(SetStateTest, ADefinedTargetedTransformTurnsTheEarlierLinksTargetAndUndoRestores)
{
    startGame();
    Server_Card *villager = put(players[1], "Test Villager", ZoneNames::TABLE);
    ASSERT_EQ(castAt(players[0], "Test Chain Zap", villager), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), "Test Wolf");
    ASSERT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_NE(villager->getActiveFace(), "Test Wolf");
}

TEST_F(SetStateTest, ACountGateRunsOrSkipsTheTransform)
{
    startGame();
    Server_Card *villager = put(players[0], "Test Villager", ZoneNames::TABLE);
    EXPECT_EQ(castAt(players[0], "Test Gated Turn", villager), Response::RespOk);
    EXPECT_NE(villager->getActiveFace(), "Test Wolf"); // one creature: the gate fails
    put(players[0], "Test Bear", ZoneNames::TABLE);
    EXPECT_EQ(castAt(players[0], "Test Gated Turn", villager), Response::RespOk);
    EXPECT_EQ(villager->getActiveFace(), "Test Wolf");
    EXPECT_EQ(undoResolve(players[0]), Response::RespOk);
    EXPECT_NE(villager->getActiveFace(), "Test Wolf");
}

TEST_F(SetStateTest, ACountGateStandsOnlyWhereEarlierLinksCannotChangeIt)
{
    const auto reasons = [](const char *first, const char *count) {
        rules::CardFace face;
        face.svars.insert(QStringLiteral("Turn"),
                          QStringLiteral("DB$ SetState | Mode$ Transform | ConditionCheckSVar$ X"));
        face.svars.insert(QStringLiteral("X"), QString::fromLatin1(count));
        return rules::checkAbilityChain(face, rules::ScriptAbility::parse(QString::fromLatin1(first)));
    };
    const char *token = "AB$ Token | Cost$ T | TokenScript$ g_1_1_snake | SubAbility$ Turn";
    const char *draw = "AB$ Draw | Cost$ T | SubAbility$ Turn";
    EXPECT_EQ(reasons(token, "Count$Valid Creature.YouCtrl"), QStringList{});
    // F1-3: the resolver reads the count again when the step runs, so a draw before it no longer matters.
    EXPECT_EQ(reasons(draw, "Count$ValidHand Card.YouOwn"), QStringList{});
    EXPECT_EQ(reasons(draw, "Count$Valid Creature.YouCtrl"), QStringList{});
}

} // namespace
