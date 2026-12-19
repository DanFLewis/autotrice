#include "server_card_effects.h"

#include "../server.h"
#include "../server_room.h"
#include "defined_resolver.h"
#include "effect_handler.h"
#include "effect_support.h"
#include "effects/damage_counter_removal.h"
#include "effects/earlier_targets.h"
#include "effects/entering_amount.h"
#include "effects/guarded_effect.h"
#include "effects/link_condition_gate.h"
#include "effects/minigame_expand.h"
#include "effects/replacement_body.h"
#include "effects/resolve_arms.h"
#include "effects/token_replace.h"
#include "effects/vote_expand.h"
#include "resolve_pause.h"
#include "server_arrow.h"
#include "server_cant_target.h"
#include "server_card.h"
#include "server_cardzone.h"
#include "server_combat.h"
#include "server_counter.h"
#include "server_effect_statics.h"
#include "server_enter_event.h"
#include "server_etb_counters.h"
#include "server_eval_cache.h"
#include "server_game.h"
#include "server_gap_recorder.h"
#include "server_granted_abilities.h"
#include "server_keyword_statics.h"
#include "server_mana.h"
#include "server_mutators.h"
#include "server_player.h"
#include "server_response_containers.h"
#include "server_rules_support.h"
#include "server_unless_cost.h"

#include <QHash>
#include <QMap>
#include <QPair>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <libcockatrice/protocol/pb/card_attributes.pb.h>
#include <libcockatrice/protocol/pb/command_attach_card.pb.h>
#include <libcockatrice/protocol/pb/command_create_token.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_set_card_counter.pb.h>
#include <libcockatrice/protocol/pb/command_set_designation.pb.h>
#include <libcockatrice/protocol/pb/command_shuffle.pb.h>
#include <libcockatrice/protocol/pb/event_create_arrow.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/event_set_card_attr.pb.h>
#include <libcockatrice/protocol/pb/event_set_card_counter.pb.h>
#include <libcockatrice/protocol/pb/response_valid_targets.pb.h>
#include <libcockatrice/protocol/pb/serverinfo_arrow.pb.h>
#include <libcockatrice/rng/rng_abstract.h>
#include <libcockatrice/rules/ability_grant.h>
#include <libcockatrice/rules/alt_cast_spec.h>
#include <libcockatrice/rules/attach_spec.h>
#include <libcockatrice/rules/branch_spec.h>
#include <libcockatrice/rules/cant_regenerate.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/change_targets.h>
#include <libcockatrice/rules/count_expr.h>
#include <libcockatrice/rules/defined_spec.h>
#include <libcockatrice/rules/dice_spec.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/effects/effect_static.h>
#include <libcockatrice/rules/flow_spec.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/link_facts.h>
#include <libcockatrice/rules/memory_spec.h>
#include <libcockatrice/rules/optional_attack_cost.h>
#include <libcockatrice/rules/parsed_specs.h>
#include <libcockatrice/rules/paused_pick.h>
#include <libcockatrice/rules/player_spec.h>
#include <libcockatrice/rules/repeat_each.h>
#include <libcockatrice/rules/replacement_spec.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/static_condition.h>
#include <libcockatrice/rules/target_spec.h>
#include <libcockatrice/rules/token_effect.h>
#include <libcockatrice/rules/triggers/chapter.h>
#include <libcockatrice/rules/unless_spec.h>
#include <libcockatrice/rules/valid_selector.h>
#include <libcockatrice/utility/zone_names.h>
#include <numeric>
#include <tuple>
#include <utility>

using effecthandlers::findLivePlayer;
using effecthandlers::nameOf;
using effectsupport::blockingReplacer;
using effectsupport::findOwner;
using effectsupport::forgeZone;
using effectsupport::moveCards;
using effectsupport::moveVerdict;
using effectsupport::recreateToken;
using effectsupport::restoreCardState;
using effectsupport::snapshotCard;
using serverrules::chooseFace;
using serverrules::FaceChoice;
using serverrules::faceOf;
using serverrules::factsOf;
using serverrules::livePlayers;

namespace
{

/// C1-6/C1-10: whether a link reads, draws from or changes a library (a Dig body then can't trust the real top cards).
bool linkTouchesLibrary(const rules::ScriptAbility &other)
{
    static const QSet<QString> libraryApis = {"Draw",          "Mill",          "Dig",
                                              "DigUntil",      "DigMultiple",   "Scry",
                                              "Surveil",       "Shuffle",       "RearrangeTopOfLibrary",
                                              "ChangeZoneAll", "PeekAndReveal", "RevealHand"};
    return libraryApis.contains(other.api) ||
           other.param(QStringLiteral("Origin")).contains(QLatin1String("Library")) ||
           other.param(QStringLiteral("Destination")).contains(QLatin1String("Library"));
}

} // namespace

namespace
{

using resolvearms::Step;

/// RX1: a once-only Effect line prevented this damage, so its Effect is used up with the rest of the resolve; undo puts
/// it back where it was.
class RetireEffectEffect : public PlannedEffect
{
public:
    RetireEffectEffect(Server_Game *_game, int _effectId) : game(_game), effectId(_effectId)
    {
    }

    void execute(GameEventStorage &, QList<ResolveUndoStep> &undoSteps) override
    {
        ResolveUndoStep step;
        if (effectsupport::retireEffectStatic(game, effectId, step)) {
            undoSteps.append(step);
        }
    }

private:
    Server_Game *game;
    int effectId;
};

/// RX2: "you gain life equal to the damage prevented this way", for a once-only Effect line. Undone as a life step.
class GainPreventedLifeEffect : public PlannedEffect
{
public:
    GainPreventedLifeEffect(Server_Game *_game, int _playerId, int _amount)
        : game(_game), playerId(_playerId), amount(_amount)
    {
    }

    void execute(GameEventStorage &ges, QList<ResolveUndoStep> &undoSteps) override
    {
        if (auto *gainer = qobject_cast<Server_Player *>(game->getPlayers().value(playerId))) {
            ResolveUndoStep step;
            mutators::changeLife(gainer, ges, amount, &step);
            undoSteps.append(step);
        }
    }

private:
    Server_Game *game;
    int playerId;
    int amount;
};

/// The mana a payer chose to pay for an UnlessCost$ link (PROMPT-S6), taken from their pool when the resolve runs.
/// Undone through the resolver's own Counter steps.
class UnlessPaymentEffect : public PlannedEffect
{
public:
    UnlessPaymentEffect(Server_Player *_payer, rules::ManaPool _spend) : payer(_payer), spend(_spend)
    {
    }

    void execute(GameEventStorage &ges, QList<ResolveUndoStep> &undoSteps) override
    {
        for (int i = 0; i < rules::ManaPool::TypeCount; ++i) {
            const int amount = spend.at(i);
            const int id = ManaTapper::counterIdFor(payer, rules::ManaPool::letter(i));
            if (amount <= 0 || id < 0) {
                continue;
            }
            const Server_Counter *counter = payer->getCounters().value(id, nullptr);
            const int before = counter ? counter->getCount() : 0;
            payer->changeCounter(id, -amount, ges);
            const int change = (counter ? counter->getCount() : 0) - before;
            if (change != 0) {
                ResolveUndoStep step;
                step.kind = ResolveUndoStep::Counter;
                step.playerId = payer->getPlayerId();
                step.counterId = id;
                step.delta = change;
                undoSteps.append(step);
            }
        }
    }

private:
    Server_Player *payer;
    rules::ManaPool spend;
};

/// What an accepted UnlessCost$ takes from @p pool, or an empty pool when the server can't choose (a colour choice,
/// a short pool): the payer then pays by hand and nothing is deducted.
rules::ManaPool
unlessPayment(const rules::Cost &cost, const rules::ManaPool &pool, const rules::ManaConversion &conversion = {})
{
    const rules::PaymentPlan plan = rules::planPayment(cost, pool, 0, {}, conversion);
    if (plan.status == rules::PaymentPlan::Forced) {
        return plan.payment.spend;
    }
    if (plan.status == rules::PaymentPlan::NeedsChoice && cost.mana.genericAmount() == cost.mana.manaValue() &&
        cost.mana.genericAmount() <= pool.total()) {
        // Generic mana only: any mana pays it, colourless first.
        rules::ManaPool spend;
        int left = cost.mana.genericAmount();
        const int order[] = {5, 0, 1, 2, 3, 4};
        for (int i : order) {
            const int take = qMin(left, pool.at(i));
            spend.at(i) = take;
            left -= take;
        }
        return spend;
    }
    return {};
}

/// The ways @p payer may spend mana as though it were another kind on an unless cost or ward (MANA-CONVERT).
rules::ManaConversion unlessConv(Server_Player *payer, const rules::CardScriptLibrary &library)
{
    return CostPayer::unlessConversion(payer->getGame(), &library, payer);
}

/// UNLESS-VARIABLE-MANA: what the payer owes for @p unless, with the text the prompt shows. A literal cost is
/// @p literalText as written; a variable one is the generic mana its SVar works out to now. Returns false when that
/// amount can't be known (a manual cast that charged no X). @p free is set when the amount is zero or less: nothing
/// is owed, so the payer has paid.
bool unlessOwed(const rules::UnlessSpec &unless,
                const QString &literalText,
                const EffectPlanContext &ctx,
                rules::Cost &cost,
                QString &text,
                bool &free,
                int times = 0)
{
    free = false;
    if (!unless.perCounter.isEmpty() && !unless.hasPart) {
        // KW-CUMULATIVE-UPKEEP: the literal mana cost is owed once per counter (@p times, worked out by the caller).
        free = times <= 0;
        cost = rules::Cost().plus(unless.cost, qMax(0, times));
        text = QStringLiteral("%1 x%2").arg(literalText).arg(qMax(0, times));
        return true;
    }
    if (!unless.variable) {
        cost = unless.cost;
        text = literalText;
        if (unless.hasPart) {
            // G9c: the mana (when the cost has some) and every part, as one cost.
            QStringList pieces;
            for (const rules::ManaShard &shard : unless.hasMana ? unless.cost.mana.shards : QList<rules::ManaShard>()) {
                pieces.append(QStringLiteral("{%1}").arg(shard.text));
            }
            const QString mana = pieces.join(QString());
            const QString parts = unless.partText();
            text = mana.isEmpty() ? parts : parts.isEmpty() ? mana : mana + QStringLiteral(", ") + parts;
        }
        return true;
    }
    int amount = 0;
    if (!effectsupport::evalAmount(unless.amountText, ctx, &amount)) {
        return false;
    }
    free = amount <= 0;
    cost = rules::Cost::parse(QString::number(qMax(0, amount)));
    text = QStringLiteral("{%1}").arg(qMax(0, amount));
    return true;
}

using resolvearms::Target;

bool isIndestructible(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    // Printed, granted and keyword-counter indestructible alike.
    return combatKeywordsOf(library, card).contains(QStringLiteral("Indestructible"));
}

/// The card's toughness, read from the P/T the players see, else the script's base toughness. Returns
/// false when it can't be known (a `*` toughness, or a token without P/T).
bool toughnessOf(const rules::CardScriptLibrary &library, const Server_Card *card, int &toughness)
{
    const QString pt = card->getPT();
    if (!pt.isEmpty()) {
        const int slash = pt.indexOf(QLatin1Char('/'));
        bool ok = false;
        toughness = slash < 0 ? 0 : pt.mid(slash + 1).trimmed().toInt(&ok);
        return ok;
    }
    if (card->getFaceDown()) {
        toughness = 2;
        return true;
    }
    int power = 0;
    const rules::CardFace *face = serverrules::printedFaceOf(library, card);
    if (!face || !face->basePowerToughness(power, toughness)) {
        return false;
    }
    serverrules::applyCopyPt(card, power, toughness); // ETB-CLONE-MODS
    return true;
}

/// The card's own script has an ability that regenerates it.
bool hasRegenerate(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    const rules::CardFace *face = card->getFaceDown() ? nullptr : faceOf(library, card);
    for (const rules::ScriptAbility &a : face ? face->abilities : QList<rules::ScriptAbility>()) {
        if (a.api == QLatin1String("Regenerate")) {
            return true;
        }
    }
    return false;
}

/// `NoRegen$ True` on a Destroy or DestroyAll link: the permanent is destroyed even through a shield.
bool cantRegenerate(const rules::ScriptAbility &link)
{
    return link.param(QStringLiteral("NoRegen")).trimmed() == QLatin1String("True");
}

/// `Mode$ CantRegenerate` statics: whether a face-up permanent's static covers @p card, so a shield on it is not used.
/// Each ValidCard$ is judged from the static's source (`Self`, `Other`, `YouCtrl`); a gated static counts only while
/// its condition holds. A part the server can't read never covers (the support check keeps such a card manual).
bool cantBeRegenerated(Server_Game *game,
                       const rules::CardScriptLibrary &library,
                       const Server_Player *cardController,
                       const Server_Card *card)
{
    const QList<Server_Player *> players = serverrules::livePlayers(game);
    const auto covers = [&](const rules::ScriptAbility &line, const rules::CardFace *face, Server_Player *controller,
                            const Server_Card *source) {
        const rules::CantRegenerateStatic spec = rules::CantRegenerateStatic::parse(line);
        if (!spec.isSupported()) {
            return false;
        }
        if (spec.hasCard) {
            const rules::CardFacts facts =
                serverrules::factsOf(library, card, cardController && cardController == controller, card == source,
                                     source->getParentCard() == card, source);
            if (spec.card.matches(facts) != rules::Match::Yes) {
                return false;
            }
        }
        if (spec.condition.conditional) {
            rules::BoardView board = serverrules::buildBoard(players, library, controller, source,
                                                             serverrules::anyTypeChangingStatic(players, library));
            board.yourTurn = game->getActivePlayer() == controller->getPlayerId();
            if (spec.condition.evaluate(spec.condition.measure(board, face->svars)) != rules::Match::Yes) {
                return false;
            }
        }
        return true;
    };
    // AG2: an Animate's `staticAbilities$` can give a permanent a CantRegenerate line; its SVars are the grantor's.
    const StaticGrants grantedStatics(game, library, false, true);
    for (Server_Player *controller : players) {
        for (const Server_Card *source : serverrules::permanentsOf(controller)) {
            const rules::CardFace *face = (source->getFaceDown() || !serverrules::exists(source))
                                              ? nullptr
                                              : serverrules::faceOf(library, source);
            if (!face) {
                continue;
            }
            for (const rules::ScriptAbility &line : face->statics) {
                if (covers(line, face, controller, source)) {
                    return true;
                }
            }
            if (!grantedStatics.empty()) {
                for (const GrantedStatic &granted : grantedStatics.of(source)) {
                    if (!granted.uncertain && covers(granted.ability, granted.face, controller, source)) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

/// Whether a regeneration shield (MASS-S5) would replace the destruction of @p card on @p controller's battlefield:
/// it has one and no CantRegenerate static covers it.
bool wouldRegenerate(Server_Game *game,
                     const rules::CardScriptLibrary &library,
                     const Server_Player *controller,
                     const Server_Card *card)
{
    return controller && game->regenShieldsOf(controller->getPlayerId(), card->getId()) > 0 &&
           !cantBeRegenerated(game, library, controller, card);
}

/// Uses up one regeneration shield on @p card: it is tapped and its damage healed instead of being destroyed. The
/// undo step records the damage and tapped state it had, and the shield, so an undo puts all three back.
void regenerateCard(Server_Game *game,
                    Server_Player *controller,
                    Server_Card *card,
                    ResolveRecord &record,
                    GameEventStorage &ges,
                    int noticePlayerId)
{
    const int playerId = controller->getPlayerId();
    EndOfTurnBuff shield;
    bool found = false;
    for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
        if (buff.regenShield && buff.targetPlayerId == playerId && buff.targetCardId == card->getId()) {
            shield = buff;
            found = true;
            break;
        }
    }
    if (!found) {
        return;
    }
    game->removeEotBuffs({shield});
    ResolveUndoStep undoStep;
    undoStep.kind = ResolveUndoStep::Handler;
    undoStep.handler = QStringLiteral("Regenerate");
    undoStep.playerId = playerId;
    undoStep.cardId = card->getId();
    undoStep.tappedBefore = card->getTapped();
    undoStep.delta = card->getDamage();
    undoStep.addedBuffs = {shield};
    undoStep.data.insert(QStringLiteral("mode"), QStringLiteral("consume"));
    // Rule 701.19a: a regenerated creature is removed from combat. The whole combat is kept for the undo.
    if (game->getCombat().isActive()) {
        undoStep.combatBefore = std::make_shared<CombatState>(game->getCombat());
        undoStep.data.insert(QStringLiteral("combat"), true);
        undoStep.data.insert(QStringLiteral("wasAttacking"), card->getAttacking());
        combat::cardLeft(game, ges, playerId, card->getId());
        if (card->getAttacking()) {
            controller->setCardAttrHelper(ges, playerId, ZoneNames::TABLE, card->getId(), AttrAttacking,
                                          QStringLiteral("0"));
        }
    }
    if (!card->getTapped()) {
        mutators::setCardTapped(controller, ges, card->getId(), true, false);
    }
    if (card->getDamage() > 0) {
        mutators::setCardDamage(controller, ges, card->getId(), 0);
    }
    record.steps.append(undoStep);
    Event_GameLogNotice notice;
    notice.set_notice_type(Event_GameLogNotice::REGENERATED);
    notice.set_card_id(card->getId());
    notice.set_card_name(nameOf(card).toStdString());
    notice.set_value(undoStep.delta);
    ges.enqueueGameEvent(notice, noticePlayerId);
}

bool hasType(const rules::CardFace *face, const QString &type)
{
    return face && face->types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(type);
}

/// A creature for damage purposes: face-down, scripted with the Creature type, or a token with P/T.
bool isCreature(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    if (card->getFaceDown()) {
        return true;
    }
    const rules::CardFace *face = serverrules::printedFaceOf(library, card);
    return face ? hasType(face, QStringLiteral("Creature")) : !card->getPT().isEmpty();
}

/// The one counter a planeswalker or battle carries, or false when it has none or several kinds.
bool loyaltyCounterOf(const rules::CardScriptLibrary &library, const Server_Card *card, int &counterId)
{
    const rules::CardFace *face = card->getFaceDown() ? nullptr : serverrules::printedFaceOf(library, card);
    if (!face || hasType(face, QStringLiteral("Creature")) ||
        !(hasType(face, QStringLiteral("Planeswalker")) || hasType(face, QStringLiteral("Battle")))) {
        return false;
    }
    if (card->getCounters().size() != 1) {
        return false;
    }
    counterId = card->getCounters().cbegin().key();
    return true;
}

/// The zone a ChangeZone Destination$ names, or an empty string for zones not resolved yet.
QString zoneFor(const QString &destination)
{
    if (destination == QLatin1String("Graveyard")) {
        return ZoneNames::GRAVE;
    }
    if (destination == QLatin1String("Exile")) {
        return ZoneNames::EXILE;
    }
    if (destination == QLatin1String("Hand")) {
        return ZoneNames::HAND;
    }
    if (destination == QLatin1String("Library")) {
        return ZoneNames::DECK;
    }
    return {};
}

/// The one notice for a batch of cards a graveyard redirect sent to @p zone instead: card_id and card_name are
/// the permanent whose replacement did it, zone_name where the cards went, value how many, reason their names.
Event_GameLogNotice
redirectNotice(const Server_Card *redirector, const QString &zone, const QList<ResolveSnapshotCard> &cards)
{
    Event_GameLogNotice notice;
    notice.set_notice_type(Event_GameLogNotice::GRAVEYARD_REDIRECTED);
    notice.set_card_id(redirector->getId());
    notice.set_card_name(nameOf(redirector).toStdString());
    notice.set_zone_name(zone.toStdString());
    notice.set_value(cards.size());
    QStringList names;
    for (const ResolveSnapshotCard &snap : cards) {
        names.append(snap.name);
    }
    notice.set_reason(names.join(QStringLiteral(", ")).toStdString());
    return notice;
}

enum class Legality
{
    Legal,
    Illegal,
    Unknown, ///< the server can't tell; resolve refuses and the query leaves the card unmarked
};

/// Whether @p player can be targeted by a spell with @p spec (written as @p valid). Fills @p reason when not.
Legality playerTargetLegality(const rules::TargetSpec &spec,
                              const QString &valid,
                              const Server_Player *caster,
                              const Server_Player *player,
                              QString &reason,
                              const rules::CardScriptLibrary *library = nullptr,
                              const Server_Card *targeting = nullptr)
{
    if (spec.players == rules::TargetSpec::None) {
        reason = QStringLiteral("this spell can't target a player (%1)").arg(valid);
        return Legality::Illegal;
    }
    if (player->getConceded()) {
        reason = QStringLiteral("the targeted player has left the game");
        return Legality::Illegal;
    }
    if (spec.players == rules::TargetSpec::OpponentsOnly && player == caster) {
        reason = QStringLiteral("this spell targets an opponent, not you");
        return Legality::Illegal;
    }
    if (spec.activeOnly && player->getPlayerId() != player->getGame()->getActivePlayer()) {
        reason = QStringLiteral("this spell targets the opponent whose turn it is");
        return Legality::Illegal;
    }
    if (library && targeting) {
        // CANT-TARGET: a `Mode$ CantTarget` static on the board names this player.
        reason = serverrules::cantTargetPlayerRefusal(player->getGame(), *library, caster, targeting, player);
        if (!reason.isEmpty()) {
            return Legality::Illegal;
        }
    }
    return Legality::Legal;
}

/// Whether @p card can be targeted by a spell with @p spec (written as @p valid): it must be on a live
/// player's battlefield, match the selector and not have Shroud or (for opponents) Hexproof. Fills
/// @p reason when not. @p controller receives whose battlefield it is on, when known. A handler that accepts
/// cards in other zones (EffectHandler::targetZones) passes them in @p otherZones; those cards go through the same
/// selector but not the battlefield-only keyword checks.
Legality cardTargetLegality(const rules::CardScriptLibrary &library,
                            const Server_Player *caster,
                            const rules::TargetSpec &spec,
                            const QString &valid,
                            const Server_Card *card,
                            Server_Player *&controller,
                            QString &reason,
                            const Server_Card *source = nullptr,
                            const QStringList &otherZones = {},
                            const Server_Card *targeting = nullptr,
                            std::optional<int> xValue = std::nullopt)
{
    Server_CardZone *zone = card->getZone();
    const bool onBattlefield = zone && zone->getName() == QLatin1String(ZoneNames::TABLE);
    // TGTZONE: a non-empty zone list is exhaustive; a link that picks its target in a graveyard doesn't take the
    // battlefield (an empty list is the default: the battlefield only).
    const bool battlefieldAllowed = otherZones.isEmpty() || otherZones.contains(QLatin1String(ZoneNames::TABLE));
    if (!zone || (onBattlefield && !battlefieldAllowed) || (!onBattlefield && !otherZones.contains(zone->getName()))) {
        reason = onBattlefield || !zone || otherZones.isEmpty()
                     ? QStringLiteral("%1 is not on the battlefield").arg(nameOf(card))
                     : QStringLiteral("%1 is not in the zone this spell targets").arg(nameOf(card));
        return Legality::Illegal;
    }
    if (onBattlefield && !serverrules::exists(card)) {
        reason = QStringLiteral("%1 is phased out").arg(nameOf(card)); // PHASING: it can't be targeted
        return Legality::Illegal;
    }
    // S1a1: a `TgtZone$ Stack` target is another spell: not the spell itself, and not an ability token.
    if (zone->getName() == QLatin1String(ZoneNames::STACK)) {
        if (card == targeting) {
            reason = QStringLiteral("%1 can't target itself").arg(nameOf(card));
            return Legality::Illegal;
        }
        if (card->isOfferedTrigger() || card->isOfferedAbility()) {
            reason = QStringLiteral("%1 is an ability, not a spell").arg(nameOf(card));
            return Legality::Illegal;
        }
    }
    controller = dynamic_cast<Server_Player *>(zone->getPlayer());
    if (!controller || controller->getConceded()) {
        reason = QStringLiteral("the controller of %1 has left the game; resolve it by hand").arg(nameOf(card));
        return Legality::Unknown;
    }
    const bool needKw = !spec.cards.keywordsRead().isEmpty();
    rules::CardFacts facts =
        factsOf(library, card, controller == caster, source && card == source, false, nullptr, needKw);
    if (!onBattlefield) {
        facts.ownerKnown = true; // every non-battlefield zone (graveyard, exile, ...) belongs to its owner
        facts.youOwn = controller == caster;
    }
    facts.xValue = xValue;
    effectsupport::applyTriggeredTargetFacts(facts, targeting, controller->getPlayerId());
    if (onBattlefield && source && caster && caster->getGame()) {
        // J5c: `blockingSource` / `blockedBySource` read the source's combat entry; unknown until blocks are settled.
        serverrules::fillCombatRelations(facts, card, source, nullptr, caster->getGame()->getCombat(), caster);
    }
    const rules::Match m = spec.cards.matches(facts);
    if (m == rules::Match::No) {
        reason = QStringLiteral("%1 is not a legal target (%2)").arg(nameOf(card), valid);
        return Legality::Illegal;
    }
    if (m == rules::Match::Unknown) {
        reason = QStringLiteral("can't tell whether %1 is %2; resolve it by hand").arg(nameOf(card), valid);
        return Legality::Unknown;
    }
    // CANT-TARGET: a `Mode$ CantTarget` static on the board names this card (any zone the static affects).
    reason = serverrules::cantTargetCardRefusal(controller->getGame(), library, caster, targeting, card);
    if (!reason.isEmpty()) {
        return Legality::Illegal;
    }
    // Shroud, Hexproof and Hexproof from a quality, printed or granted. Ward is not a restriction: it triggers.
    if (onBattlefield) {
        switch (targetKeywordVerdict(library, card, controller, caster, targeting, reason)) {
            case TargetKeywordVerdict::Blocked:
                return Legality::Illegal;
            case TargetKeywordVerdict::Unknown:
                return Legality::Unknown;
            case TargetKeywordVerdict::Allowed:
                break;
        }
    }
    return Legality::Legal;
}

/// The card's own script says it can't be countered: `K:CantBeCountered` or `R:Event$ Counter | ValidCard$ Card.Self`
/// (Abrupt Decay), or a battlefield permanent's `R:Event$ Counter | ValidSA$ Spell... | ActiveZones$ Battlefield`
/// covers it (Rhythm of the Wild). Effect-granted forms (Cavern of Souls) are not seen.
bool cantBeCountered(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    if (const auto *owner =
            card->getZone() ? dynamic_cast<const Server_Player *>(card->getZone()->getPlayer()) : nullptr;
        owner && owner->getGame() &&
        effectsupport::grantedUncounterableBy(library, livePlayers(owner->getGame()), card)) {
        return true;
    }
    const rules::CardFace *face = card->getFaceDown() ? nullptr : serverrules::printedFaceOf(library, card);
    if (!face) {
        return false;
    }
    for (const QString &keyword : face->keywords) {
        if (keyword.section(QLatin1Char(':'), 0, 0).trimmed() == QLatin1String("CantBeCountered")) {
            return true;
        }
    }
    for (const rules::ScriptAbility &r : face->replacements) {
        if (r.api == QLatin1String("Counter") &&
            r.param(QStringLiteral("ValidCard")).trimmed() == QLatin1String("Card.Self")) {
            return true;
        }
    }
    return false;
}

/// A2: whether one of the TargetType$ terms in @p kinds takes a stack object of @p kind, which is the counterspell
/// caster's own when @p youCtrl. A spell is also judged against the term's card words with @p facts. Legal when a term
/// takes it, Illegal when none does, Unknown when only an unreadable card word stood in the way.
Legality counterKindLegality(const rules::CounterKinds &kinds,
                             rules::CounterKinds::Kind kind,
                             bool youCtrl,
                             const rules::CardFacts *facts)
{
    bool unknown = false;
    for (const rules::CounterKinds::Term &term : kinds.terms) {
        if (term.kind != kind || (term.ctrl == rules::CounterKinds::Ctrl::You && !youCtrl) ||
            (term.ctrl == rules::CounterKinds::Ctrl::NotYou && youCtrl)) {
            continue;
        }
        if (term.hasSelector) {
            const rules::Match m = facts ? term.selector.matches(*facts) : rules::Match::Unknown;
            if (m == rules::Match::No) {
                continue;
            }
            if (m == rules::Match::Unknown) {
                unknown = true;
                continue;
            }
        }
        return Legality::Legal;
    }
    return unknown ? Legality::Unknown : Legality::Illegal;
}

/// Whether @p card can be countered by the counterspell @p source (which @p caster cast), written as @p valid:
/// it must be a spell on a live player's stack other than @p source, match the selector and be counterable.
/// Fills @p reason when not. @p controller receives whose stack it is on, when known.
Legality stackTargetLegality(const rules::CardScriptLibrary &library,
                             const Server_Player *caster,
                             const rules::TargetSpec &spec,
                             const QString &valid,
                             const Server_Card *card,
                             const Server_Card *source,
                             Server_Player *&controller,
                             QString &reason,
                             std::optional<int> xValue = std::nullopt,
                             const rules::CounterKinds *kinds = nullptr)
{
    Server_CardZone *zone = card->getZone();
    if (!zone || zone->getName() != QLatin1String(ZoneNames::STACK)) {
        reason = QStringLiteral("%1 is not on the stack").arg(nameOf(card));
        return Legality::Illegal;
    }
    if (card == source) {
        reason = QStringLiteral("%1 can't counter itself").arg(nameOf(card));
        return Legality::Illegal;
    }
    controller = dynamic_cast<Server_Player *>(zone->getPlayer());
    if (!controller || controller->getConceded()) {
        reason = QStringLiteral("the controller of %1 has left the game; resolve it by hand").arg(nameOf(card));
        return Legality::Unknown;
    }
    if (card->isOfferedTrigger()) {
        // An ability token on the stack (CR 701.6a): countered when TargetType$ names its kind. Only real triggered
        // abilities are told apart: a printed trigger (index below kReadAheadOffer), a Saga chapter (CR 715.2b, a
        // triggered ability; its token holds the Saga on the battlefield, so the final-chapter
        // sacrifice follows from the SBA check) and Ward (CR 702.21a). Everything else the server offers is no stack
        // object the rules know and stays manual: the read-ahead choice (kReadAheadOffer) and the lore counter
        // (kLoreOffer) are replacement/turn-based steps, not triggers (CR 715.3a-c, 702.155b), and the immediate,
        // granted, attack-cost, cycling and effect offers (90000 and up) are server conveniences.
        const bool activated = card->isOfferedAbility();
        const int trigger = card->getOfferedTrigger();
        const bool plainTrigger = (trigger >= 0 && trigger < rules::kReadAheadOffer) ||
                                  (trigger >= rules::kChapterOfferBase && trigger < rules::kTypeCyclingOfferBase) ||
                                  rules::isWardOffer(trigger);
        if (!activated && !plainTrigger) {
            reason = QStringLiteral("can't tell what kind of ability %1 is; resolve it by hand").arg(nameOf(card));
            return Legality::Unknown;
        }
        if (!kinds ||
            counterKindLegality(*kinds,
                                activated ? rules::CounterKinds::Kind::Activated : rules::CounterKinds::Kind::Triggered,
                                controller == caster, nullptr) != Legality::Legal) {
            reason = QStringLiteral("%1 is %2 ability, which this spell can't counter")
                         .arg(nameOf(card), activated ? QStringLiteral("an activated") : QStringLiteral("a triggered"));
            return Legality::Illegal;
        }
        // ValidTgts$ describes the ability's source (Rust: an artifact's ability).
        const Server_Card *abilitySource = card->getOfferedTriggerSource();
        if (!abilitySource) {
            bool anySource = !spec.cardTerms.isEmpty();
            for (const QString &term : spec.cardTerms) {
                anySource = anySource && (term == QLatin1String("Card") || term == QLatin1String("Emblem"));
            }
            if (!anySource) {
                reason = QStringLiteral("the source of %1 is gone, so %2 can't be checked; resolve it by hand")
                             .arg(nameOf(card), valid);
                return Legality::Unknown;
            }
            return Legality::Legal;
        }
        const rules::Match sourceMatch =
            spec.cards.matches(factsOf(library, abilitySource, controller == caster, false));
        if (sourceMatch == rules::Match::No) {
            reason = QStringLiteral("%1 is not a legal target (%2)").arg(nameOf(card), valid);
            return Legality::Illegal;
        }
        if (sourceMatch == rules::Match::Unknown) {
            reason = QStringLiteral("can't tell whether %1 is %2; resolve it by hand").arg(nameOf(card), valid);
            return Legality::Unknown;
        }
        return Legality::Legal;
    }
    if (kinds && !kinds->spell) {
        reason = QStringLiteral("%1 is a spell, which this ability can't counter").arg(nameOf(card));
        return Legality::Illegal;
    }
    rules::CardFacts facts = factsOf(library, card, controller == caster, false);
    facts.xValue = xValue;
    if (kinds) {
        // A2: Spell.nonCreature, Spell.OppCtrl, ... narrow which spells a term takes.
        const Legality kindLegality =
            counterKindLegality(*kinds, rules::CounterKinds::Kind::Spell, controller == caster, &facts);
        if (kindLegality == Legality::Illegal) {
            reason = QStringLiteral("%1 is a spell this ability can't counter (TargetType$)").arg(nameOf(card));
            return Legality::Illegal;
        }
        if (kindLegality == Legality::Unknown) {
            reason = QStringLiteral("can't tell whether %1 is a spell this ability can counter; resolve it by hand")
                         .arg(nameOf(card));
            return Legality::Unknown;
        }
    }
    const rules::Match m = spec.cards.matches(facts);
    if (m == rules::Match::No) {
        reason = QStringLiteral("%1 is not a legal target (%2)").arg(nameOf(card), valid);
        return Legality::Illegal;
    }
    if (m == rules::Match::Unknown) {
        reason = QStringLiteral("can't tell whether %1 is %2; resolve it by hand").arg(nameOf(card), valid);
        return Legality::Unknown;
    }
    if (cantBeCountered(library, card)) {
        reason = QStringLiteral("%1 can't be countered").arg(nameOf(card));
        return Legality::Illegal;
    }
    return Legality::Legal;
}

/// The arrows the caster drew from @p spell.
QList<Server_Arrow *> arrowsFrom(Server_Player *caster, const Server_Card *spell)
{
    QList<Server_Arrow *> arrows;
    for (Server_Arrow *arrow : caster->getArrows()) {
        if (arrow->getStartCard() == spell) {
            arrows.append(arrow);
        }
    }
    return arrows;
}

/// `TargetValidTargeting$` of a Counter link: the countered @p spell (on @p controller's stack) must have at least one
/// arrow at a player or card the filter names, judged from @p caster's side ("you" is the counterspell's caster). A
/// trailing `inRealZoneBattlefield` needs the targeted card on the battlefield. Legal when the link has no filter.
struct CounterTargetFilter
{
    QList<rules::ValidSelector::PlayerWord> players;
    struct CardAlt
    {
        rules::ValidSelector selector;
        bool battlefield;
    };
    QList<CardAlt> alternatives;
    bool supported = true;
};

CounterTargetFilter parseCounterTargetFilter(const QString &filter)
{
    CounterTargetFilter parsed;
    for (const QString &raw : filter.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        QString part = raw.trimmed();
        const auto word = rules::ValidSelector::parsePlayerWord(part);
        if (word != rules::ValidSelector::PlayerWord::None) {
            parsed.players.append(word);
            continue;
        }
        const QString zoneProp = QStringLiteral("inRealZoneBattlefield");
        bool battlefield = false;
        for (const QString &sep : {QStringLiteral("+"), QStringLiteral(".")}) {
            if (part.endsWith(sep + zoneProp)) {
                part.chop(zoneProp.size() + 1);
                battlefield = true;
            }
        }
        if (part.isEmpty() || part == QLatin1String("*")) {
            part = QStringLiteral("Card");
        }
        const rules::ValidSelector selector = rules::ValidSelector::parse(part);
        if (!selector.isSupported()) {
            parsed.supported = false;
        }
        parsed.alternatives.append({selector, battlefield});
    }
    return parsed;
}

Legality counterTargetingLegality(const rules::CardScriptLibrary &library,
                                  const Server_Player *caster,
                                  const rules::ScriptAbility &link,
                                  const Server_Card *spell,
                                  Server_Player *controller,
                                  QString &reason)
{
    const QString filter = link.param(QStringLiteral("TargetValidTargeting")).trimmed();
    if (filter.isEmpty() || !controller) {
        return Legality::Legal;
    }
    const CounterTargetFilter parsed = parseCounterTargetFilter(filter);
    bool sawArrow = false;
    bool unknown = false;
    for (const Server_Arrow *arrow : controller->getArrows()) {
        if (arrow->getStartCard() != spell) {
            continue;
        }
        sawArrow = true;
        if (const auto *player = dynamic_cast<const Server_Player *>(arrow->getTargetItem())) {
            if (rules::ChangeTargetsSpec::playerAdmitted(parsed.players, player == caster)) {
                return Legality::Legal;
            }
            continue;
        }
        const auto *target = dynamic_cast<const Server_Card *>(arrow->getTargetItem());
        if (!target || !target->getZone()) {
            unknown = true;
            continue;
        }
        const bool onTable = target->getZone()->getName() == QLatin1String(ZoneNames::TABLE);
        if (onTable && !serverrules::exists(target)) {
            continue; // PHASING: phased-out permanents don't count as targeted on the battlefield
        }
        const bool youControl = target->getZone()->getPlayer() == caster;
        rules::CardFacts facts = factsOf(library, target, youControl, false);
        if (!onTable) {
            facts.offBattlefield = true;
            facts.ownerKnown = true;
            facts.youOwn = target->getZone()->getPlayer() == caster;
        }
        for (const CounterTargetFilter::CardAlt &alt : parsed.alternatives) {
            if (alt.battlefield && !onTable) {
                continue;
            }
            const rules::Match m = alt.selector.matches(facts);
            if (m == rules::Match::Yes) {
                return Legality::Legal;
            }
            unknown = unknown || m == rules::Match::Unknown;
        }
    }
    if (unknown) {
        reason = QStringLiteral("can't tell whether %1 targets %2; resolve it by hand").arg(nameOf(spell), filter);
        return Legality::Unknown;
    }
    reason = sawArrow ? QStringLiteral("%1 doesn't target %2").arg(nameOf(spell), filter)
                      : QStringLiteral("%1 has no target").arg(nameOf(spell));
    return Legality::Illegal;
}

/// The built-in effects that act on every target of a link with several arrows.
bool isMultiTargetBuiltin(const QString &api)
{
    return api == QLatin1String("DealDamage") || api == QLatin1String("Destroy") ||
           api == QLatin1String("ChangeZone") || api == QLatin1String("Pump") || api == QLatin1String("PutCounter") ||
           api == QLatin1String("RemoveCounter") || api == QLatin1String("Draw") || api == QLatin1String("GainLife") ||
           api == QLatin1String("LoseLife") || api == QLatin1String("Mill") || api == QLatin1String("Discard") ||
           api == QLatin1String("Counter");
}

/// The range of targets @p link takes: `TargetMin$` (default 1) and `TargetMax$` (default 1), as the rules
/// layer accepts them (plain integers, or amounts the caller works out when the spell resolves and passes as
/// @p minOverride / @p maxOverride; -1 means "read the plain integer").
void targetRange(const rules::ScriptAbility &link, int &min, int &max, int maxOverride = -1, int minOverride = -1)
{
    max = 1;
    min = 1;
    bool ok = false;
    if (maxOverride >= 0) {
        max = maxOverride; // TargetMax$ X, worked out by the caller when the spell resolves; 0 is a real answer
    } else if (const int n = link.param(QStringLiteral("TargetMax")).trimmed().toInt(&ok); ok && n >= 1) {
        max = n;
    }
    if (minOverride >= 0) {
        min = minOverride; // TargetMin$ X likewise
    } else if (const int n = link.param(QStringLiteral("TargetMin")).trimmed().toInt(&ok); ok && n >= 0) {
        min = n;
    }
    min = qMin(min, max);
}

bool hasComputableX(const QMap<QString, QString> &svars)
{
    return svars.contains(QStringLiteral("X")) &&
           rules::CountExpr::parseAmount(QStringLiteral("X"), svars).isSupported();
}

/// Reads what one arrow points at, for @p link. Sets @p reasonOut when not Legal.
/// A Token link whose TokenOwner$ is the chain's targeted player (`Targeted`, `ThisTargetedPlayer`, `TargetedAndYou`)
/// may carry the ValidTgts$ that player comes from.
bool tokenOwnerReadsTarget(const rules::ScriptAbility &link)
{
    const rules::PlayerSpec::Kind kind = rules::PlayerSpec::parse(link.param(QStringLiteral("TokenOwner"))).kind;
    return kind == rules::PlayerSpec::Kind::TargetedPlayer || kind == rules::PlayerSpec::Kind::TargetedAndYou;
}

Legality readTarget(const rules::CardScriptLibrary &library,
                    Server_Player *caster,
                    const Server_Card *spell,
                    const Server_Card *source,
                    const rules::ScriptAbility &link,
                    const Server_Arrow *arrow,
                    Target &target,
                    const QStringList &otherZones,
                    QString &reasonOut,
                    bool allowX = false,
                    std::optional<int> xValue = std::nullopt)
{
    const QString valid = link.param(QStringLiteral("ValidTgts")).trimmed();
    const rules::TargetSpec spec = rules::TargetSpec::parse(valid, allowX, true);
    Server_ArrowTarget *item = arrow->getTargetItem();
    if (auto *player = dynamic_cast<Server_Player *>(item)) {
        const Legality legality = playerTargetLegality(spec, valid, caster, player, reasonOut, &library, spell);
        if (legality != Legality::Legal) {
            return legality;
        }
        target.player = player;
        return Legality::Legal;
    }
    auto *card = dynamic_cast<Server_Card *>(item);
    if (!card) {
        reasonOut = QStringLiteral("can't tell what the arrow points at; resolve it by hand");
        return Legality::Unknown;
    }
    if (!spec.hasCards) {
        reasonOut = QStringLiteral("this spell can't target a card (%1)").arg(valid);
        return Legality::Illegal;
    }
    Server_Player *controller = nullptr;
    const rules::CounterKinds counterKinds = rules::CounterKinds::parse(link.param(QStringLiteral("TargetType")));
    const Legality legality = link.api == QLatin1String("Counter")
                                  ? stackTargetLegality(library, caster, spec, valid, card, spell, controller,
                                                        reasonOut, xValue, &counterKinds)
                                  : cardTargetLegality(library, caster, spec, valid, card, controller, reasonOut,
                                                       source, otherZones, spell, xValue);
    if (legality != Legality::Legal) {
        return legality;
    }
    if (link.api == QLatin1String("Counter")) {
        const Legality targeting = counterTargetingLegality(library, caster, link, card, controller, reasonOut);
        if (targeting != Legality::Legal) {
            return targeting;
        }
    }
    target.card = card;
    target.controller = controller;
    target.zone = card->getZone()->getName();
    return Legality::Legal;
}

/// TargetUnique$ True ("another target"): the link may not take an object an earlier link of the same spell or
/// ability already targets.
bool wantsUniqueTargets(const rules::ScriptAbility &link)
{
    return link.param(QStringLiteral("TargetUnique")).trimmed() == QLatin1String("True");
}

bool sameTarget(const Target &a, const Target &b)
{
    return (a.card && a.card == b.card) || (a.player && a.player == b.player);
}

bool targetedEarlier(const Target &target, const QList<Target> &earlier)
{
    for (const Target &each : earlier) {
        if (sameTarget(target, each)) {
            return true;
        }
    }
    return false;
}

/// The refusal for @p count arrows on a link that takes @p min..@p max, or an empty string.
QString arrowCountReason(const rules::ScriptAbility &link, int min, int max, int count)
{
    if (count == 0 && max == 0) {
        return {}; // an amount worked out to no targets: nothing to point at
    }
    if (count == 0) {
        QString reason = QStringLiteral("draw an arrow from this spell on the stack to its target, then resolve");
        if (link.param(QStringLiteral("TargetMin")).trimmed() == QLatin1String("0")) {
            reason += QStringLiteral(" (or put it in the graveyard by hand if it has no target)");
        }
        return reason;
    }
    if (max == 1 && count > 1) {
        return QStringLiteral("this spell has one target; remove the extra arrows");
    }
    if (count > max || count < min) {
        return min == max ? QStringLiteral("this spell needs %1 targets, but has %2 arrows; draw or remove arrows")
                                .arg(min)
                                .arg(count)
                          : QStringLiteral("this spell needs %1 to %2 targets, but has %3 arrows; draw or remove "
                                           "arrows")
                                .arg(min)
                                .arg(max)
                                .arg(count);
    }
    return {};
}

/// TargetsWithDefinedController$ on a targeted effect other than ChangeZone (which checks its own, in the zone
/// handler): the players the link names, read from the offered trigger's record. @p active is false when the link has
/// no such key. An empty @p named with @p active set means the player could not be told, which refuses every target.
QString namedTargetController(Server_Player *caster,
                              const Server_Card *spell,
                              const Server_Card *source,
                              const rules::ScriptAbility &link,
                              QList<Server_Player *> &named,
                              bool &active)
{
    active = link.has(QStringLiteral("TargetsWithDefinedController")) && link.api != QLatin1String("ChangeZone");
    if (!active) {
        return {};
    }
    Server_Game *game = caster ? caster->getGame() : nullptr;
    if (!game) {
        return QStringLiteral("can't tell which player the targets must be controlled by; resolve it by hand");
    }
    EffectPlanContext context;
    context.game = game;
    context.caster = caster;
    context.spell = const_cast<Server_Card *>(spell);
    context.sourcePermanent = const_cast<Server_Card *>(source);
    context.players = livePlayers(game);
    const QString reason = definedresolver::resolvePlayers(
        rules::PlayerSpec::parse(link.param(QStringLiteral("TargetsWithDefinedController")).trimmed()), context, named);
    if (!reason.isEmpty()) {
        return reason;
    }
    if (named.isEmpty()) {
        return QStringLiteral("can't tell which player the targets must be controlled by; resolve it by hand");
    }
    return {};
}

/// Reads what each of @p arrows points at, for @p link. When @p dropIllegal is true (a spell with several arrows),
/// an arrow whose target is definitely illegal is dropped (TGT-LINKS: the spell still acts on the legal ones; a spell
/// with none left fizzles) and its reason goes to @p dropped. Targets whose legality is Unknown, single-arrow illegal
/// targets, or declarations that can't be read at all (duplicate targets, controller constraints) return a refusal.
QString readLinkTargets(const rules::CardScriptLibrary &library,
                        Server_Player *caster,
                        const Server_Card *spell,
                        const Server_Card *source,
                        const rules::ScriptAbility &link,
                        const QList<Server_Arrow *> &arrows,
                        QList<Target> &targets,
                        QStringList &dropped,
                        const QStringList &otherZones,
                        bool dropIllegal,
                        bool allowX = false,
                        std::optional<int> xValue = std::nullopt)
{
    QList<Target> seenTargets;
    for (const Server_Arrow *arrow : arrows) {
        Target target;
        QString reason;
        const Legality legality =
            readTarget(library, caster, spell, source, link, arrow, target, otherZones, reason, allowX, xValue);
        if (legality == Legality::Unknown) {
            return reason;
        }
        if (legality == Legality::Illegal) {
            // FIZZLE-SINGLE-TARGET (608.2b): an arrow that was legal when drawn and is illegal now (hexproof, left the
            // zone, changed controller...) is dropped like any other illegal target; a spell left with none fizzles.
            if (!dropIllegal && arrow->getDrawnLegality() != Server_Arrow::DrawnLegality::Legal) {
                return reason;
            }
            dropped.append(reason);
            continue;
        }
        for (const Target &seen : seenTargets) {
            if ((target.card && seen.card == target.card) || (target.player && seen.player == target.player)) {
                return QStringLiteral("this spell has two arrows to the same target; remove one");
            }
        }
        seenTargets.append(target);
        targets.append(target);
    }
    // TargetsWithDefinedController$: every target is a card controlled by the player the link names.
    QList<Server_Player *> named;
    bool constrained = false;
    if (const QString reason = namedTargetController(caster, spell, source, link, named, constrained);
        !reason.isEmpty()) {
        return reason;
    }
    if (constrained) {
        for (const Target &each : targets) {
            if (!each.card || !each.controller || !named.contains(each.controller)) {
                return QStringLiteral("every target must be controlled by the player the spell names; change an arrow");
            }
        }
    }
    // TargetsWithSameController$ / TargetsWithDifferentControllers$ / TargetsForEachPlayer$: read from whose zone
    // each card is in (one target per player is the same check as different controllers).
    const bool same = link.param(QStringLiteral("TargetsWithSameController")).trimmed() == QLatin1String("True");
    const bool different =
        link.param(QStringLiteral("TargetsWithDifferentControllers")).trimmed() == QLatin1String("True") ||
        link.param(QStringLiteral("TargetsForEachPlayer")).trimmed() == QLatin1String("True");
    if ((same || different) && targets.size() > 1) {
        QSet<const Server_Player *> controllers;
        for (const Target &each : targets) {
            const Server_Player *who = each.card ? each.controller : each.player;
            if (!who) {
                return QStringLiteral("can't tell who controls one of the targets; resolve it by hand");
            }
            if (different && controllers.contains(who)) {
                return QStringLiteral("this spell's targets must have different controllers; change an arrow");
            }
            controllers.insert(who);
        }
        if (same && controllers.size() > 1) {
            return QStringLiteral("this spell's targets must share one controller; change an arrow");
        }
    }
    return {};
}

/// OFFER-TARGET: every target @p link could take, for an offered trigger with no arrow: the players and the cards on
/// the battlefield (and in the zones the handler names) that pass the same checks an arrow's target does. A target
/// whose legality can't be told sets @p unknownSeen and is left out.
void collectLegalTargets(const rules::CardScriptLibrary &library,
                         Server_Player *caster,
                         const Server_Card *spell,
                         const Server_Card *source,
                         const rules::ScriptAbility &link,
                         const QStringList &otherZones,
                         const QList<Server_Player *> &players,
                         bool allowX,
                         std::optional<int> xValue,
                         QList<Target> &out,
                         bool &unknownSeen)
{
    const QString valid = link.param(QStringLiteral("ValidTgts")).trimmed();
    const rules::TargetSpec spec = rules::TargetSpec::parse(valid, allowX, true);
    if (!spec.isSupported()) {
        unknownSeen = true;
        return;
    }
    QString ignored;
    QList<Server_Player *> named;
    bool constrained = false;
    if (!namedTargetController(caster, spell, source, link, named, constrained).isEmpty()) {
        unknownSeen = true; // the named player can't be told: offer nothing, and the caller refuses
        return;
    }
    for (Server_Player *player : players) {
        if (spec.players != rules::TargetSpec::None && !constrained) {
            const Legality legality = playerTargetLegality(spec, valid, caster, player, ignored, &library, spell);
            if (legality == Legality::Legal) {
                Target target;
                target.player = player;
                out.append(target);
            }
        }
        if (!spec.hasCards) {
            continue;
        }
        QStringList zoneNames;
        if (otherZones.isEmpty() || otherZones.contains(QLatin1String(ZoneNames::TABLE))) {
            zoneNames.append(QString::fromLatin1(ZoneNames::TABLE));
        }
        for (const QString &other : otherZones) {
            if (other != QLatin1String(ZoneNames::TABLE)) {
                zoneNames.append(other);
            }
        }
        for (const QString &zoneName : zoneNames) {
            Server_CardZone *zone = player->getZones().value(zoneName);
            for (Server_Card *card : zone ? zone->getCards() : QList<Server_Card *>()) {
                Server_Player *controller = nullptr;
                const Legality legality = cardTargetLegality(library, caster, spec, valid, card, controller, ignored,
                                                             source, otherZones, spell, xValue);
                if (legality == Legality::Unknown) {
                    unknownSeen = true;
                } else if (legality == Legality::Legal && (!constrained || named.contains(controller))) {
                    Target target;
                    target.card = card;
                    target.controller = controller;
                    target.zone = zoneName;
                    out.append(target);
                }
            }
        }
    }
}

QString describeSkippedLink(const rules::ScriptAbility &link, const QStringList &reasons, const QString &cardName)
{
    QString text = link.param(QStringLiteral("SpellDescription")).trimmed();
    if (text.isEmpty()) {
        text = link.param(QStringLiteral("StackDescription")).trimmed();
    }
    if (!text.isEmpty()) {
        text.replace(QLatin1String("CARDNAME"), cardName);
        text.replace(QLatin1String("NICKNAME"), cardName);
        if (text.size() > 160) {
            text = text.left(157) + QStringLiteral("...");
        }
        return text;
    }
    const QString api = link.api.isEmpty() ? QStringLiteral("effect") : link.api;
    if (reasons.isEmpty() || (reasons.size() == 1 && reasons.first() == QStringLiteral("api:") + api)) {
        return api;
    }
    return QStringLiteral("%1 (%2)").arg(api, reasons.join(QStringLiteral(", ")));
}

/// F1-4: a pick that asks nobody ("sacrifice this", "discard your hand", "discard N at random") behind an earlier
/// effect of the same resolve. Nothing is chosen, shown or removed while planning: the cards are collected when the
/// step runs, so a card an earlier step drew or fetched counts. A change of mind at run time (a replacement effect, a
/// source that is gone) skips the step with the notice guarded steps use, and changes nothing.
class UnpromptedPickEffect : public PlannedEffect
{
public:
    enum Kind
    {
        SacrificeSelf,
        DiscardHand,
        DiscardRandom,
    };

    UnpromptedPickEffect(Server_Game *_game,
                         const rules::CardScriptLibrary *_library,
                         Kind _kind,
                         QList<int> _playerIds,
                         int _amount,
                         int _sourceId,
                         int _sourceZoneChanges,
                         QString _cardName,
                         int _noticePlayerId,
                         std::shared_ptr<std::function<void(const Step &)>> runLeave)
        : game(_game), library(_library), kind(_kind), playerIds(std::move(_playerIds)), amount(_amount),
          sourceId(_sourceId), sourceZoneChanges(_sourceZoneChanges), cardName(std::move(_cardName)),
          noticePlayerId(_noticePlayerId), leaveStep(std::move(runLeave))
    {
    }

    void execute(GameEventStorage &ges, QList<ResolveUndoStep> &undoSteps) override
    {
        if (kind == SacrificeSelf) {
            sacrifice(ges);
            return;
        }
        // Verdicts first: if any card can't go the ordinary way, no player's discard happens at all.
        QList<Step> discards;
        for (int id : playerIds) {
            Server_Player *p = findLivePlayer(game, id);
            Server_CardZone *hand = p ? p->getZones().value(ZoneNames::HAND) : nullptr;
            if (!hand) {
                continue;
            }
            QList<Server_Card *> chosen = hand->getCards();
            if (kind == DiscardRandom && chosen.size() > amount) {
                // Partial Fisher-Yates on the server's RNG: the first `amount` of the shuffled hand.
                for (int i = 0; i < amount; ++i) {
                    chosen.swapItemsAt(i, int(rng->rand(i, chosen.size() - 1)));
                }
                chosen = chosen.mid(0, amount);
            }
            for (Server_Card *c : chosen) {
                const effectsupport::MoveVerdict verdict = moveVerdict(
                    *library, livePlayers(game), c, p, p, QStringLiteral("Hand"), QStringLiteral("Graveyard"));
                const bool madness = verdict.redirector == c && verdict.zone == QLatin1String(ZoneNames::EXILE);
                if (verdict.blocker || (verdict.redirector && !madness)) {
                    skipped(ges, QStringLiteral("a replacement effect changes where discarded cards go"));
                    return;
                }
            }
            if (!chosen.isEmpty()) {
                Step step{Step::Discard, {p}, 0};
                step.discarded = chosen;
                discards.append(step);
            }
        }
        for (const Step &step : discards) {
            QVariantList fromIds; // the ids the cards had in hand: an earlier step's undo is checked against them
            for (const Server_Card *c : step.discarded) {
                fromIds.append(c->getId());
            }
            const int before = int(undoSteps.size());
            resolvearms::executeDiscardStep(game, step, ges, undoSteps);
            if (undoSteps.size() == before + 1 && undoSteps.last().kind == ResolveUndoStep::Discard &&
                undoSteps.last().discardedCardIds.size() == fromIds.size()) {
                undoSteps.last().data.insert(QStringLiteral("fromIds"), fromIds);
            }
        }
    }

private:
    void skipped(GameEventStorage &ges, const QString &why) const
    {
        gaplog::recordGap(game, QStringLiteral("partial:step-skipped"), cardName, {},
                          kind == SacrificeSelf ? QStringLiteral("Sacrifice") : QStringLiteral("Discard"), why,
                          QStringLiteral("resolve"));
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::CARD_PARTIALLY_RESOLVED);
        notice.set_card_name(cardName.toStdString());
        notice.set_value(0);
        notice.set_reason(QStringLiteral("the %1 step was skipped: %2; do it by hand")
                              .arg(kind == SacrificeSelf ? QStringLiteral("sacrifice") : QStringLiteral("discard"), why)
                              .toStdString());
        ges.enqueueGameEvent(notice, noticePlayerId);
    }

    void sacrifice(GameEventStorage &ges)
    {
        Server_Player *controller = findLivePlayer(game, playerIds.first());
        Server_CardZone *table = controller ? controller->getZones().value(ZoneNames::TABLE) : nullptr;
        Server_Card *source = table ? table->getCard(sourceId) : nullptr;
        // Gone, or gone and back as a new object (it is a different card then, with a new zone-change count).
        if (!source || source->getZoneChanges() != sourceZoneChanges) {
            skipped(ges, QStringLiteral("the source is no longer on the battlefield"));
            return;
        }
        Server_Player *owner = nullptr;
        if (!findOwner(game, source, controller, owner).isEmpty()) {
            skipped(ges, QStringLiteral("its owner could not be found"));
            return;
        }
        const effectsupport::MoveVerdict verdict =
            moveVerdict(*library, livePlayers(game), source, controller, owner, QStringLiteral("Battlefield"),
                        QStringLiteral("Graveyard"));
        if (verdict.blocker || verdict.redirector) {
            skipped(ges, QStringLiteral("a replacement effect changes where it goes"));
            return;
        }
        Step step{Step::LeaveBattlefield, {}, 0};
        step.sacrificed = true;
        step.cards[{controller, owner}].append(source);
        (*leaveStep)(step);
    }

    Server_Game *game;
    const rules::CardScriptLibrary *library;
    Kind kind;
    QList<int> playerIds;
    int amount;
    int sourceId;
    int sourceZoneChanges;
    QString cardName;
    int noticePlayerId;
    std::shared_ptr<std::function<void(const Step &)>> leaveStep;
};

/// F1-6: whether @p links are the chain from @p first read straight down, every link before the last one that runs
/// through (nothing spliced in by a choice, a vote or a Branch).
bool pausableChain(const rules::CardFace &face,
                   const rules::ScriptAbility &first,
                   const QList<rules::ScriptAbility> &allLinks)
{
    // CY3: a handler's continuation links (a connive's draw and discard stages) are inserted after the script's own
    // chain by the resolver, so they are not part of it.
    QList<rules::ScriptAbility> links;
    for (const rules::ScriptAbility &link : allLinks) {
        if (!link.has(QStringLiteral("ConniveStage"))) {
            links.append(link);
        }
    }
    rules::ScriptAbility step = first;
    for (int i = 0; i < links.size(); ++i) {
        if (!step.isValid() || step.api != links.at(i).api ||
            (i + 1 < links.size() && !rules::plainBeforePause(step.api))) {
            return false;
        }
        const QString sub = step.param(QStringLiteral("SubAbility")).trimmed();
        step = sub.isEmpty() ? rules::ScriptAbility() : rules::ScriptAbility::parse(face.svars.value(sub));
    }
    return !step.isValid();
}

/// F1-4: the parameters of a Discard or Sacrifice link that ask nobody; the parser's unpromptedPick reads the same list
/// (script_support.cpp), and a link with anything else stays manual.
bool onlyUnpromptedParams(const rules::ScriptAbility &link)
{
    static const QSet<QString> common = {"SubAbility", "StackDescription", "SpellDescription", "AILogic"};
    const bool discard = link.api == QLatin1String("Discard");
    const QString mode = link.param(QStringLiteral("Mode")).trimmed();
    for (const auto &pair : link.params) {
        const QString value = pair.second.trimmed();
        bool ok = false;
        if (common.contains(pair.first)) {
            continue;
        }
        if (discard) {
            if ((pair.first == QLatin1String("Mode") &&
                 (value == QLatin1String("Hand") || value == QLatin1String("Random"))) ||
                (pair.first == QLatin1String("Defined") &&
                 (value == QLatin1String("You") || value == QLatin1String("Player") ||
                  value == QLatin1String("Player.Opponent") || rules::isRememberedPlayer(value))) ||
                (pair.first == QLatin1String("NumCards") && mode == QLatin1String("Random") && value.toInt(&ok) >= 0 &&
                 ok) ||
                (pair.first == QLatin1String("RememberDiscarded") && value == QLatin1String("True"))) {
                // Q8a: a RepeatEach iteration's player is fixed, and remembering the discard asks nothing.
                continue;
            }
            return false;
        }
        if ((pair.first == QLatin1String("SacValid") &&
             (value == QLatin1String("Self") || value == QLatin1String("Card.Self"))) ||
            (pair.first == QLatin1String("Amount") && value == QLatin1String("1")) ||
            (pair.first == QLatin1String("RememberSacrificed") && value == QLatin1String("True"))) {
            continue;
        }
        return false;
    }
    // A missing Defined$ is the effect's controller, as the resolver reads it.
    return !discard || mode == QLatin1String("Hand") || mode == QLatin1String("Random");
}

} // namespace

// The LeaveBattlefield step of a resolve, also run by the last pick of a paused one (F1-6).
void resolvearms::runLeaveStep(Server_Game *game,
                               const rules::CardScriptLibrary &library,
                               const Step &step,
                               const std::function<int(Server_Card *)> &dealtTo,
                               GameEventStorage &ges,
                               QList<ResolveUndoStep> &undoSteps,
                               QList<Event_GameLogNotice> &notices,
                               const std::function<bool(int controllerId, int cardId)> &forget)
{
    QSet<QPair<int, int>> leavingSet;
    for (auto it = step.cards.cbegin(); it != step.cards.cend(); ++it) {
        const int controllerId = it.key().first->getPlayerId();
        for (const Server_Card *permanent : it.value()) {
            leavingSet.insert({controllerId, permanent->getId()});
        }
    }
    ResolveUndoStep undoStep;
    undoStep.kind = ResolveUndoStep::LeaveBattlefield;
    if (step.sacrificed) {
        for (auto it = step.cards.cbegin(); it != step.cards.cend(); ++it) {
            for (Server_Card *permanent : it.value()) {
                game->noteSacrificed(permanent, it.key().first->getPlayerId());
                if (step.exploiter) {
                    noteExploited(game, library, permanent, it.key().first->getPlayerId(), step.exploiter);
                }
            }
        }
    }
    for (auto it = step.cards.cbegin(); it != step.cards.cend(); ++it) {
        Server_Player *battlefield = it.key().first;
        Server_Player *owner = it.key().second;
        QList<QPair<int, Server_Card *>> snapped; // where each card's snapshot is
        for (Server_Card *permanent : it.value()) {
            if (step.sacrificed) {
                rules::CardFacts sacFacts = factsOf(library, permanent, true, false);
                if (permanent->getFaceDown()) {
                    sacFacts.typesKnown = false;
                    sacFacts.types.clear();
                }
                game->noteSacrificed(battlefield->getPlayerId(), owner->getPlayerId(), sacFacts);
            }
            if (forget && forget(battlefield->getPlayerId(), permanent->getId())) {
                continue;
            }
            snapped.append({int(undoStep.leftBattlefield.size()), permanent});
            undoStep.leftBattlefield.append(
                snapshotCard(permanent, battlefield->getPlayerId(), owner->getPlayerId(), step.destination, step.x));
            // Damage this resolve marked is undone with the move; what was there before comes back.
            undoStep.leftBattlefield.last().damage = qMax(0, permanent->getDamage() - dealtTo(permanent));
            for (Server_Card *attached : permanent->getAttachedCards()) {
                if (attached->getZone() && attached->getZone()->getPlayer()) {
                    const int attOwner = attached->getZone()->getPlayer()->getPlayerId();
                    if (!leavingSet.contains({attOwner, attached->getId()})) {
                        undoStep.detachedAttachments.append(
                            {attOwner, attached->getId(), battlefield->getPlayerId(), permanent->getId()});
                    }
                }
            }
        }
        // A card can only move to another player's battlefield, so a card controlled by someone
        // else first goes back to its owner's battlefield (as on concede), then to the owner's
        // zone. Moving to another player gives the card a new id, so ids are read at each move.
        if (battlefield != owner) {
            moveCards(ges, battlefield, battlefield->getZones().value(ZoneNames::TABLE), it.value(),
                      owner->getZones().value(ZoneNames::TABLE), 0);
        }
        moveCards(ges, owner, owner->getZones().value(ZoneNames::TABLE), it.value(),
                  owner->getZones().value(step.destination), step.x);
        // Record each surviving card's post-move id on its owner's destination zone.
        for (const auto &entry : snapped) {
            ResolveSnapshotCard &snap = undoStep.leftBattlefield[entry.first];
            if (!snap.wasToken && step.destination != QLatin1String(ZoneNames::DECK)) {
                snap.movedCardId = entry.second->getId();
            }
        }
    }
    if (!undoStep.leftBattlefield.isEmpty()) {
        undoSteps.append(undoStep);
        if (step.redirector) {
            notices.append(redirectNotice(step.redirector, step.destination, undoStep.leftBattlefield));
        }
        // Shuffled into a library: the old order is gone, so undo refuses (the Shuffle handler says why) instead of
        // pulling the wrong card back.
        if (step.shuffle && step.destination == QLatin1String(ZoneNames::DECK)) {
            QList<Server_Player *> shuffled;
            for (auto it = step.cards.cbegin(); it != step.cards.cend(); ++it) {
                if (it.key().second && !shuffled.contains(it.key().second)) {
                    shuffled.append(it.key().second);
                }
            }
            for (Server_Player *owner : shuffled) {
                Command_Shuffle shuffle;
                shuffle.set_zone_name(ZoneNames::DECK);
                ResponseContainer rc(0);
                owner->cmdShuffle(shuffle, rc, ges);
                ResolveUndoStep shuffleStep;
                shuffleStep.kind = ResolveUndoStep::Handler;
                shuffleStep.handler = QStringLiteral("Shuffle");
                shuffleStep.playerId = owner->getPlayerId();
                undoSteps.append(shuffleStep);
            }
        }
        // S2a1: the links after the move (they undo before the move, which is the step before them in the record).
        for (const auto &followUp : step.followUps) {
            followUp->execute(ges, undoSteps);
            followUp->finish();
        }
    }
}

CardEffectResolver::CardEffectResolver(Server_Game *_game,
                                       Server_Player *_caster,
                                       const rules::CardScriptLibrary &_library)
    : game(_game), caster(_caster), library(_library)
{
}

/// Whether the face is a permanent card (anything but an instant or sorcery).
static bool isPermanentFace(const rules::CardFace &face)
{
    const QStringList types = face.types.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (types.contains(QLatin1String("Instant")) || types.contains(QLatin1String("Sorcery"))) {
        return false;
    }
    for (const char *type : {"Creature", "Artifact", "Enchantment", "Planeswalker", "Battle", "Land"}) {
        if (types.contains(QLatin1String(type))) {
            return true;
        }
    }
    return false;
}

class CommitTokenEnterEffect : public PlannedEffect
{
public:
    CommitTokenEnterEffect(Server_Game *_game,
                           const rules::CardScriptLibrary *_library,
                           int _createStepCount,
                           QList<EnterPlan> _plans)
        : game(_game), library(_library), createStepCount(_createStepCount), plans(std::move(_plans))
    {
    }

    void execute(GameEventStorage &ges, QList<ResolveUndoStep> &undoSteps) override
    {
        if (!game || !library || createStepCount <= 0) {
            return;
        }
        QList<int> stepIndices;
        for (int i = undoSteps.size() - 1; i >= 0 && stepIndices.size() < createStepCount; --i) {
            const ResolveUndoStep &st = undoSteps.at(i);
            if (st.kind == ResolveUndoStep::CreateTokens) {
                stepIndices.prepend(i);
            } else if (st.kind != ResolveUndoStep::EotBuff) {
                break;
            }
        }
        QList<Server_Card *> createdCards;
        QList<Server_Player *> controllers;
        for (int idx : stepIndices) {
            const ResolveUndoStep &st = undoSteps.at(idx);
            Server_Player *owner = qobject_cast<Server_Player *>(game->getPlayers().value(st.playerId, nullptr));
            Server_CardZone *table = owner ? owner->getZones().value(ZoneNames::TABLE) : nullptr;
            for (int tokenId : st.createdTokenIds) {
                if (Server_Card *token = table ? table->getCard(tokenId) : nullptr) {
                    createdCards.append(token);
                    controllers.append(owner);
                }
            }
        }
        if (createdCards.isEmpty()) {
            return;
        }
        {
            serverrules::BoardEvalScope evalScope(game, *library);
            for (Server_Card *token : createdCards) {
                if (!game->enteredCards().contains(token)) {
                    game->noteEntered(token);
                }
            }
        }
        while (plans.size() < createdCards.size() && !plans.isEmpty()) {
            plans.append(plans.last());
        }
        EnterBatch::commitPreMove(game, *library, createdCards, controllers, plans, ges, undoSteps);
    }

private:
    Server_Game *game;
    const rules::CardScriptLibrary *library;
    int createStepCount = 0;
    QList<EnterPlan> plans;
};

QString resolvePermanentSpellImpl(Server_Game *game,
                                  const rules::CardScriptLibrary &library,
                                  Server_Player *caster,
                                  Server_Card *card,
                                  Server_CardZone *stack,
                                  GameEventStorage &ges,
                                  ResolveRecord *recordOut,
                                  PromptCursor *cursor)
{
    if (card->getDestroyOnZoneChange()) {
        return QStringLiteral("a copy of a permanent spell is put onto the battlefield by hand");
    }
    PromptCursor noPrompts;
    PromptCursor &prompts = cursor ? *cursor : noPrompts;
    auto ask = [&](const PromptSpec &spec, QStringList &keys) {
        if (prompts.ask(spec, keys)) {
            return true;
        }
        if (!cursor && prompts.refusal.isEmpty()) {
            prompts.refusal = QStringLiteral("this spell needs a choice, which this command can't ask");
        }
        return false;
    };
    QList<EnterPlan> plans;
    QString staleError;
    if (game->getAutomateCardEffects()) {
        PreMoveEnterItem item;
        item.card = card;
        item.controller = caster;
        item.displayName = card->getName();
        item.token = false;
        item.faceDown = card->getFaceDown();
        if (!EnterBatch::planPreMove(game, library, {item}, ask, plans, {}, &staleError)) {
            return staleError.isEmpty() ? prompts.refusal : staleError;
        }
        if (cursor && cursor->hasUnusedAnswers()) {
            return QStringLiteral("a buffered answer is no longer needed; resolve it by hand");
        }
    }

    ResolveRecord record;
    record.casterPlayerId = caster->getPlayerId();
    record.spellCardId = card->getId();
    record.spellName = card->getName();
    record.spellPlaced = true;
    record.originalStackIndex = qMax(0, int(stack->getCards().indexOf(card)));
    record.globalStackIndex = game->globalStackIndexOf(caster->getPlayerId(), card->getId());
    record.spellSnapshot = snapshotCard(card, caster->getPlayerId(), caster->getPlayerId(), ZoneNames::TABLE, 0);
    const QSet<int> blessingBefore = game->getCitysBlessingHolders();
    if (!effecthandlers::enterPermanentSpell(game, caster, card, ges, record.steps)) {
        return QStringLiteral("the spell could not be put onto the battlefield; use Play on it");
    }
    if (!plans.isEmpty()) {
        EnterBatch::commitPreMove(game, library, {card}, {caster}, plans, ges, record.steps, &record);
    }
    serverrules::checkPermanentAscend(game, library, ges);
    for (int pid : game->getCitysBlessingHolders()) {
        if (!blessingBefore.contains(pid) && !record.citysBlessingGrantedTo.contains(pid)) {
            record.citysBlessingGrantedTo.append(pid);
        }
    }
    if (recordOut) {
        *recordOut = std::move(record);
    }
    return {};
}

QString CardEffectResolver::resolvePermanentSpell(Server_Card *card,
                                                  Server_CardZone *stack,
                                                  GameEventStorage &ges,
                                                  ResolveRecord *recordOut,
                                                  QString *warningOut)
{
    Q_UNUSED(warningOut);
    return resolvePermanentSpellImpl(game, library, caster, card, stack, ges, recordOut, nullptr);
}

Server_Arrow::DrawnLegality arrowLegalityAtDraw(Server_Game *game,
                                                Server_AbstractPlayer *startPlayer,
                                                Server_Card *startCard,
                                                Server_ArrowTarget *target)
{
    using Drawn = Server_Arrow::DrawnLegality;
    Server_Player *caster = dynamic_cast<Server_Player *>(startPlayer);
    const rules::CardScriptLibrary *library =
        game && game->getRoom() ? game->getRoom()->getServer()->getCardScriptLibrary() : nullptr;
    if (!library || !caster || !startCard || !target || startCard->isOfferedTrigger() || startCard->getFaceDown()) {
        return Drawn::Unknown;
    }
    serverrules::BoardEvalScope evalScope(game, *library);
    const FaceChoice choice = chooseFace(*library, startCard);
    if (!choice) {
        return Drawn::Unknown;
    }
    const rules::CardFace &face = choice.script->faces[choice.face];
    rules::ScriptAbility first;
    Server_Card *sourcePermanent = nullptr;
    if (startCard->isOfferedAbility()) {
        if (!rules::AttachSpec::activatedAbility(face, startCard->getOfferedAbility(), first) ||
            first.kind != QLatin1String("AB")) {
            return Drawn::Unknown;
        }
        sourcePermanent = startCard->getOfferedTriggerSource();
    } else {
        int spell = -1;
        for (int i = 0; i < face.abilities.size(); ++i) {
            if (face.abilities[i].kind == QLatin1String("SP")) {
                if (spell != -1) {
                    return Drawn::Unknown; // several modes
                }
                spell = i;
            }
        }
        if (spell == -1) {
            // An Aura spell targets what its `K:Enchant:<restriction>` keyword says (303.4a).
            QString restriction;
            if (face.types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(QLatin1String("Aura"))) {
                for (const QString &keyword : face.keywords) {
                    if (keyword.startsWith(QLatin1String("Enchant:"))) {
                        restriction = keyword.section(QLatin1Char(':'), 1, 1).trimmed();
                        break;
                    }
                }
            }
            if (restriction.isEmpty() || restriction.contains(QLatin1Char(' '))) {
                return Drawn::Unknown;
            }
            first = rules::ScriptAbility::parse(QStringLiteral("SP$ Attach | ValidTgts$ %1").arg(restriction));
        } else {
            first = face.abilities[spell];
        }
    }
    // The links that take targets: the first link and its SubAbility chain. Anything modal reads as unknown.
    bool anyLegal = false;
    bool allIllegal = false;
    bool sawTargeted = false;
    rules::ScriptAbility link = first;
    for (int depth = 0; depth < 8 && link.isValid(); ++depth) {
        if (link.api == QLatin1String("Charm") || link.api == QLatin1String("GenericChoice")) {
            return Drawn::Unknown;
        }
        if (link.has(QStringLiteral("ValidTgts"))) {
            QStringList otherZones;
            if (const EffectHandler *handler = EffectHandlerRegistry::instance().find(link.api)) {
                otherZones = handler->targetZonesFor(link);
            }
            Server_Arrow probe(-1, startCard, target, color(), 0, 0);
            Target read;
            QString reason;
            const Legality legality = readTarget(*library, caster, startCard, sourcePermanent, link, &probe, read,
                                                 otherZones, reason, hasComputableX(face.svars));
            allIllegal = (!sawTargeted || allIllegal) && legality == Legality::Illegal;
            anyLegal = anyLegal || legality == Legality::Legal;
            sawTargeted = true;
        }
        const QString sub = link.param(QStringLiteral("SubAbility")).trimmed();
        if (sub.isEmpty() || !face.svars.contains(sub)) {
            break;
        }
        link = rules::ScriptAbility::parse(face.svars.value(sub));
    }
    if (!sawTargeted) {
        return Drawn::Unknown;
    }
    return anyLegal ? Drawn::Legal : allIllegal ? Drawn::Illegal : Drawn::Unknown;
}

namespace
{

struct BranchTag
{
    int group;
    bool trueArm;
};

struct PreCardSnap
{
    const Server_Card *ptr = nullptr;
    int playerId = -1;
    int ownerId = -1;
    QString zone;
    int cardId = -1;
};

Server_Card *findCardByRef(Server_Game *game, const resolvepause::SavedCardRef &ref)
{
    if (ref.playerId < 0 || ref.cardId < 0 || ref.zone.isEmpty()) {
        return nullptr;
    }
    Server_Player *owner = qobject_cast<Server_Player *>(game->getPlayers().value(ref.playerId, nullptr));
    Server_CardZone *zone = owner && !owner->getConceded() ? owner->getZones().value(ref.zone, nullptr) : nullptr;
    return zone ? zone->getCard(ref.cardId) : nullptr;
}

resolvepause::SavedCardRef cardRefOf(const Server_Card *card)
{
    if (!card || !card->getZone() || !card->getZone()->getPlayer()) {
        return {};
    }
    return {card->getZone()->getPlayer()->getPlayerId(), card->getZone()->getName(), card->getId()};
}

PreCardSnap snapPreCard(Server_Game *game, const Server_Card *card)
{
    PreCardSnap s;
    s.ptr = card;
    if (card && card->getZone() && card->getZone()->getPlayer()) {
        s.playerId = card->getZone()->getPlayer()->getPlayerId();
        s.zone = card->getZone()->getName();
        s.cardId = card->getId();
        Server_Player *owner = nullptr;
        auto *ctrl = qobject_cast<Server_Player *>(card->getZone()->getPlayer());
        if (ctrl && effectsupport::findOwner(game, card, ctrl, owner).isEmpty() && owner) {
            s.ownerId = owner->getPlayerId();
        }
    }
    return s;
}

resolvepause::SavedCardRef resolveMovedSnap(Server_Game *game,
                                            const PreCardSnap &pre,
                                            const QList<ResolveUndoStep> &newSteps,
                                            const QHash<const Server_Card *, resolvepause::SavedCardRef> &stepRemaps)
{
    resolvepause::SavedCardRef cur{pre.playerId, pre.zone, pre.cardId};
    bool moved = false;
    if (const auto it = stepRemaps.constFind(pre.ptr); it != stepRemaps.constEnd()) {
        cur = *it;
        moved = true;
    }
    for (const ResolveUndoStep &undoStep : newSteps) {
        if (undoStep.kind == ResolveUndoStep::LeaveBattlefield) {
            for (const ResolveSnapshotCard &snap : undoStep.leftBattlefield) {
                if (snap.playerId == cur.playerId && snap.cardId == cur.cardId && cur.zone == ZoneNames::TABLE) {
                    cur = {snap.ownerId, snap.destinationZone, snap.movedCardId};
                    moved = true;
                    break;
                }
            }
        } else if (undoStep.kind == ResolveUndoStep::Draw) {
            // S4c2: a remembered drawn card, noted in the library when the draw was planned, is in the hand now.
            if (undoStep.playerId == cur.playerId && cur.zone == ZoneNames::DECK &&
                undoStep.drawnCardIds.contains(cur.cardId)) {
                cur.zone = ZoneNames::HAND;
                moved = true;
            }
        } else if (undoStep.kind == ResolveUndoStep::Handler) {
            const QString destZone = undoStep.data.value(QStringLiteral("zone")).toString();
            if (destZone.isEmpty()) {
                continue;
            }
            if (undoStep.data.contains(QStringLiteral("fromId"))) {
                const int originPlayer = undoStep.data.value(QStringLiteral("originPlayer"), undoStep.playerId).toInt();
                const QString originZone = undoStep.data.value(QStringLiteral("origin")).toString();
                const int fromId = undoStep.data.value(QStringLiteral("fromId")).toInt();
                if (originPlayer == cur.playerId && originZone == cur.zone && fromId == cur.cardId) {
                    cur = {undoStep.data.value(QStringLiteral("holder"), undoStep.playerId).toInt(), destZone,
                           undoStep.cardId};
                    moved = true;
                }
            } else if (undoStep.handler == QLatin1String("ChangeZone") && undoStep.playerId == cur.playerId &&
                       undoStep.cardId == cur.cardId && cur.zone == ZoneNames::GRAVE) {
                cur = {undoStep.data.value(QStringLiteral("holder"), undoStep.playerId).toInt(), destZone,
                       undoStep.cardId};
                moved = true;
            } else if (undoStep.handler == QLatin1String("ChangeZoneAll") &&
                       undoStep.data.value(QStringLiteral("mode")).toString() == QLatin1String("cards") &&
                       undoStep.data.value(QStringLiteral("from")).toString() == cur.zone) {
                const QVariantList cards = undoStep.data.value(QStringLiteral("cards")).toList();
                const bool gainControl = undoStep.data.value(QStringLiteral("gainControl")).toBool();
                for (int i = 0; i + 2 < cards.size(); i += 3) {
                    if (cards.at(i).toInt() == cur.playerId && cards.at(i + 1).toInt() == cur.cardId) {
                        cur = {gainControl ? undoStep.playerId : cur.playerId, destZone, cards.at(i + 1).toInt()};
                        moved = true;
                        break;
                    }
                }
            }
        }
    }
    if (moved) {
        return cur;
    }
    if (pre.playerId >= 0 && pre.cardId >= 0) {
        if (Server_Card *still = findCardByRef(game, {pre.playerId, pre.zone, pre.cardId})) {
            return cardRefOf(still);
        }
        if (pre.ptr) {
            for (Server_AbstractPlayer *p : game->getPlayers()) {
                auto *player = qobject_cast<Server_Player *>(p);
                if (!player || player->getConceded()) {
                    continue;
                }
                for (const Server_CardZone *zone : player->getZones()) {
                    for (const Server_Card *card : zone->getCards()) {
                        if (card == pre.ptr) {
                            return cardRefOf(card);
                        }
                    }
                }
            }
        }
    }
    return {};
}

Target restoreSavedTarget(Server_Game *game, const resolvepause::SavedTarget &saved)
{
    Target out;
    if (saved.cardId < 0) {
        if (saved.playerId >= 0) {
            out.player = effecthandlers::findLivePlayer(game, saved.playerId);
        }
        return out;
    }
    Server_Player *ctrl = effecthandlers::findLivePlayer(game, saved.controllerId);
    Server_CardZone *zone = ctrl && !saved.zone.isEmpty() ? ctrl->getZones().value(saved.zone, nullptr) : nullptr;
    if (Server_Card *c = zone ? zone->getCard(saved.cardId) : nullptr) {
        out.card = c;
        out.controller = ctrl;
        out.zone = saved.zone;
    }
    return out;
}

resolvepause::SavedTarget saveTargetValue(Server_Game *game, const Target &t)
{
    resolvepause::SavedTarget out;
    if (t.card && t.controller) {
        out.controllerId = t.controller->getPlayerId();
        out.zone = t.zone.isEmpty() && t.card->getZone() ? t.card->getZone()->getName() : t.zone;
        out.cardId = t.card->getId();
        Server_Player *owner = nullptr;
        if (effectsupport::findOwner(game, t.card, t.controller, owner).isEmpty() && owner) {
            out.ownerId = owner->getPlayerId();
        }
    } else if (t.player) {
        out.playerId = t.player->getPlayerId();
    }
    return out;
}

void moveSpellOffStack(Server_Game *game,
                       const rules::CardScriptLibrary &library,
                       Server_Card *card,
                       Server_CardZone *stack,
                       Server_Player *caster,
                       Server_Player *spellOwner,
                       const QString &resolvedDungeonScript,
                       bool flashbackExile,
                       bool adventureExile,
                       bool buybackToHand,
                       bool spellToExile,
                       const rules::ZoneMoveSpec &exileCounters,
                       const effectsupport::MoveVerdict &spellVerdict,
                       ResolveRecord &record,
                       GameEventStorage &ges,
                       const QList<std::shared_ptr<PlannedEffect>> &followUps)
{
    const Server_AbstractPlayer::CrossOwnerMoves cross(caster);
    // G1a: a grouped trigger offer resolved one member: the token stays for the next one, where it already is in the
    // stack order.
    if (card->isOfferedTrigger() && !card->isOfferedAbility() && !card->getOfferedQueue().isEmpty()) {
        record.groupMember = card->currentOfferedMember();
        record.spellGroupAdvanced = true;
        card->advanceOfferedMember();
        effectsupport::refreshOfferGroupText(caster, card, ges);
        return;
    }
    if (flashbackExile) {
        const QString name = nameOf(card);
        moveCards(ges, caster, stack, {card}, spellOwner->getZones().value(ZoneNames::EXILE), 0);
        const int spellId = card->getId();
        record.spellMovedCardId = spellId;
        record.spellZone = ZoneNames::EXILE;
        Event_GameLogNotice exiled;
        exiled.set_notice_type(Event_GameLogNotice::ALT_CAST_EXILED);
        exiled.set_card_id(spellId);
        exiled.set_card_name(name.toStdString());
        exiled.set_zone_name(ZoneNames::EXILE);
        exiled.set_reason("flashback");
        ges.enqueueGameEvent(exiled, caster->getPlayerId());
    } else if (adventureExile) {
        const QString name = nameOf(card);
        Server_CardZone *exile = spellOwner->getZones().value(ZoneNames::EXILE);
        const QList<Server_Card *> exiledBefore = exile->getCards();
        moveCards(ges, caster, stack, {card}, exile, 0);
        Server_Card *exiled = nullptr;
        for (Server_Card *candidate : exile->getCards()) {
            if (!exiledBefore.contains(candidate)) {
                exiled = candidate;
            }
        }
        const int spellId = exiled ? exiled->getId() : -1;
        record.spellMovedCardId = spellId;
        record.spellZone = ZoneNames::EXILE;
        if (exiled) {
            exiled->setAnnotation(QStringLiteral("On an adventure"));
            Event_SetCardAttr annotated;
            annotated.set_zone_name(ZoneNames::EXILE);
            annotated.set_card_id(spellId);
            annotated.set_attribute(AttrAnnotation);
            annotated.set_attr_value("On an adventure");
            ges.enqueueGameEvent(annotated, caster->getPlayerId());
        }
        Event_GameLogNotice exiledNotice;
        exiledNotice.set_notice_type(Event_GameLogNotice::ALT_CAST_EXILED);
        exiledNotice.set_card_id(spellId);
        exiledNotice.set_card_name(name.toStdString());
        exiledNotice.set_zone_name(ZoneNames::EXILE);
        exiledNotice.set_reason("adventure");
        ges.enqueueGameEvent(exiledNotice, caster->getPlayerId());
    } else if (buybackToHand) {
        moveCards(ges, caster, stack, {card}, spellOwner->getZones().value(ZoneNames::HAND), 0);
        record.spellMovedCardId = card->getId();
        record.spellZone = ZoneNames::HAND;
    } else if (spellToExile) {
        moveCards(ges, caster, stack, {card}, spellOwner->getZones().value(ZoneNames::EXILE), 0);
        record.spellMovedCardId = card->getId();
        record.spellZone = ZoneNames::EXILE;
        if (exileCounters.withCountersAmount > 0) {
            Server_CardZone *exile = spellOwner->getZones().value(ZoneNames::EXILE);
            (void)mutators::setCardCounterByType(ges, spellOwner->getPlayerId(), exile, card,
                                                 exileCounters.withCountersType, exileCounters.withCountersAmount);
        }
    } else if (spellVerdict.redirector) {
        const QString name = nameOf(card);
        moveCards(ges, caster, stack, {card}, spellOwner->getZones().value(spellVerdict.zone), 0);
        record.spellMovedCardId = card->getId();
        record.spellZone = spellVerdict.zone;
        QList<ResolveSnapshotCard> named{record.spellSnapshot};
        named.first().name = name;
        ges.enqueueGameEvent(redirectNotice(spellVerdict.redirector, spellVerdict.zone, named), caster->getPlayerId());
    } else {
        CardToMove spellMove;
        spellMove.set_card_id(card->getId());
        mutators::moveCard(caster, ges, stack, {&spellMove}, spellOwner->getZones().value(ZoneNames::GRAVE), 0, 0);
        if (spellOwner != caster) {
            record.spellMovedCardId = card->getId();
        }
    }
    // S2a1: the links after the move (their undo steps follow the move's, so undo takes them back first).
    for (const auto &followUp : followUps) {
        followUp->execute(ges, record.steps);
        followUp->finish();
    }
    if (!resolvedDungeonScript.isEmpty()) {
        effecthandlers::completeDungeonIfDone(game, library, caster, resolvedDungeonScript, ges, record.steps);
    }
}

struct SegmentContext
{
    Server_Game *game = nullptr;
    Server_Player *caster = nullptr;
    const rules::CardScriptLibrary &library;
    Server_Card *card = nullptr;
    Server_CardZone *stack = nullptr;
    QString faceName;
    rules::CardFace face;
    int choiceFaceIndex = 0;
    QString choiceAlternateMode;
    bool syntheticInitiativeOffer = false;
    Server_Card *sourcePermanent = nullptr;
    rules::ScriptAbility firstLink;
    QList<Server_Player *> players;
    rules::FaceSupport support;
    QStringList fullReasons;
    bool wardOffer = false;
    Server_Card *wardedSpell = nullptr;
    bool auraSpell = false;
    bool charmModeChosen = false;
    bool typeCyclingOffer = false;
    bool spellAscends = false;
    int readAheadChapter = 0;
    int resolvedLimitPlayerId = -1;
    QString resolvedLimitZone;
    int resolvedLimitCardId = -1;
    int resolvedLimitKey = 0;
    QList<rules::ScriptAbility> supportedLinks;
    QList<rules::ScriptAbility> linkGates;
    QHash<int, QList<Target>> linkTargets;
    QList<bool> skippedTargetedBefore;
    QStringList droppedTargets;
    QHash<int, BranchTag> branchTags;
    QHash<int, std::pair<int, int>> repeatPass;
    QList<std::shared_ptr<guardedeffect::BranchGate>> branchGates;
    QList<std::pair<Server_Player *, rules::ManaPool>> unlessPayments;
    QStringList skippedWarnings;

    int startLinkIndex = 0;
    QList<Target> latestTargets;
    QList<Target> parentTargets;
    Server_Player *targetedController = nullptr;
    Server_Player *targetedOwner = nullptr;
    Server_Player *chosenPlayer = nullptr;
    bool playerWasChosen = false;
    bool choiceResolvedToNoOp = false;
    bool fizzled = false;
    bool conditionLapsed = false;
    int supportedEffects = 0;
    bool handChangedByOther = false;
    QString handChangedBy;
    QString boardChangedBy;
    bool nonDrawStepPlanned = false;
    int nextTokenGroup = 0;
    bool spellSelfExile = false;
    bool retireOfferedEffect = false; ///< P3b: the static chain of an Effect trigger exiles the Effect itself
    rules::ZoneMoveSpec exileCounters;
    RememberedCards remembered;
    QHash<int, QList<Server_Card *>> tokenGroupCards;
    QList<QPair<QPointer<Server_Card>, int>> priorDealt;
    bool chapterResolvedNoted = false;

    bool hasCursor = false;
    QString definedRefusal;
    bool isResume = false;
    bool planOnly = false;
    bool pausedOut = false;
    int answersUsed = 0;
    std::shared_ptr<resolvepause::PausedResolve> paused;
    ResolveRecord *existingRecord = nullptr;
};

QString runResolveSegment(SegmentContext &seg,
                          GameEventStorage &ges,
                          ResolveRecord *recordOut,
                          QString *warningOut,
                          PromptCursor &prompts);

/// F3-4: writes the cards a chain remembered together with the tokens its Token links make, which exist only once the
/// plan runs. The resolver binds the groups of tokens made so far just before it runs this step.
class RememberWithTokensEffect : public PlannedEffect
{
public:
    RememberWithTokensEffect(Server_Card *_source,
                             QList<Server_Card *> _cards,
                             QList<int> _players,
                             QList<int> _groups,
                             effecthandlers::RememberMode _mode)
        : source(_source), cards(std::move(_cards)), players(std::move(_players)), groups(std::move(_groups)),
          mode(_mode)
    {
    }

    void bind(const QHash<int, QList<Server_Card *>> *made)
    {
        tokens = made;
    }

    void execute(GameEventStorage &ges, QList<ResolveUndoStep> &undoSteps) override
    {
        QList<Server_Card *> all = cards;
        for (int group : groups) {
            for (Server_Card *token : tokens ? tokens->value(group) : QList<Server_Card *>()) {
                if (token && token->getZone() && token->getZone()->getName() == QLatin1String(ZoneNames::TABLE) &&
                    !all.contains(token)) {
                    all.append(token);
                }
            }
        }
        effecthandlers::makeRememberEffect(source, all, players, mode)->execute(ges, undoSteps);
    }

private:
    Server_Card *source;
    QList<Server_Card *> cards;
    QList<int> players;
    QList<int> groups;
    effecthandlers::RememberMode mode;
    const QHash<int, QList<Server_Card *>> *tokens = nullptr;
};

/// F3-4: the first link of the chain an offered token @p card stands for, or an invalid link. Reads the face the
/// resolver reads: the grantor's face for a granted ability, the source's face for every other offer.
rules::ScriptAbility offeredRoot(Server_Game *game,
                                 const rules::CardScriptLibrary &library,
                                 const Server_Card *card,
                                 const QString &faceName,
                                 const rules::CardFace *&faceOut)
{
    rules::ScriptAbility root;
    faceOut = nullptr;
    if (card->isOfferedAbility() && card->getOfferedAbility() == rules::kGrantedAbilityOffer) {
        const GrantedAbilityLine granted = grantedAbilityLineOf(library, card);
        if (granted.face) {
            faceOut = granted.face;
            root = granted.line;
        }
        return root;
    }
    const FaceChoice choice = chooseFace(library, card, faceName);
    if (!choice) {
        return root;
    }
    const rules::CardFace &face = choice.script->faces[choice.face];
    faceOut = &face;
    if (card->isOfferedAbility()) { // first: isOfferedTrigger() is true for an activated ability too
        const int index = card->getOfferedAbility();
        if (index >= 0 && index < face.abilities.size()) {
            root = face.abilities[index];
        }
        return root;
    }
    const int index = card->getOfferedTrigger();
    const auto chainOf = [&face](const rules::ScriptAbility &triggerLine) {
        const QString execute = triggerLine.param(QStringLiteral("Execute")).trimmed();
        return face.svars.contains(execute) ? rules::ScriptAbility::parse(face.svars.value(execute))
                                            : rules::ScriptAbility();
    };
    if (index == rules::kImmediateTriggerOffer) {
        const QString execute = card->getOfferedTriggerSvar().trimmed();
        if (face.svars.contains(execute)) {
            root = rules::ScriptAbility::parse(face.svars.value(execute));
        }
    } else if (index == rules::kGrantedTriggerOffer) {
        const QString svar = card->getOfferedTriggerSvar().trimmed();
        if (face.svars.contains(svar)) {
            root = chainOf(rules::effectTriggerLine(face.svars.value(svar)));
        }
    } else if (rules::isEffectTriggerOffer(index)) {
        for (const EffectStatic &candidate : game->getEffectStatics()) {
            if (candidate.id != rules::effectIdOfOffer(index)) {
                continue;
            }
            const QString svar = candidate.triggers.value(rules::effectOrdinalOfOffer(index));
            if (face.svars.contains(svar)) {
                root = chainOf(rules::effectTriggerLine(face.svars.value(svar), true));
            }
        }
    } else if (rules::isSagaOffer(index)) {
        rules::sagaOfferLink(face, index, &root);
    } else if (index >= 0 && index < face.triggers.size()) {
        root = face.triggers[index];
    }
    return root;
}

/// F3-4: the offered trigger or ability @p card was refused. When it is a chain that remembers on a permanent that
/// keeps its memory for another ability, a player resolves it by hand and the server cannot know what was remembered:
/// the permanent's memory is unknown from now on. Changes no visible state.
void noteRefusedRemember(Server_Game *game,
                         const rules::CardScriptLibrary &library,
                         Server_Card *card,
                         const QString &faceName)
{
    Server_Card *source = card->getOfferedTriggerSource();
    if (!source || !source->getZone() || source->getZone()->getName() != QLatin1String(ZoneNames::TABLE) ||
        !(card->isOfferedTrigger() || card->isOfferedAbility())) {
        return;
    }
    const rules::CardFace *face = nullptr;
    const rules::ScriptAbility root = offeredRoot(game, library, card, faceName, face);
    if (!face) {
        return;
    }
    if (root.isValid() && rules::chainRemembers(*face, root) && rules::memoryUseOf(*face).persistsRemembered) {
        source->markRememberedMissed();
    }
}

} // namespace

QString CardEffectResolver::resolve(Server_Card *card,
                                    Server_CardZone *stack,
                                    GameEventStorage &ges,
                                    ResolveRecord *recordOut,
                                    QString *warningOut,
                                    PromptCursor *cursor,
                                    const QString &faceName)
{
    // Q1b: the offered trigger's objects, so `TriggeredCard` / `TriggeredAttacker` / `TriggeredNewCard` /
    // `TriggeredTarget` in any selector this resolve reads name the trigger's own card. The scope is a copy of the
    // pointers: the offer may move while it resolves.
    std::optional<serverrules::TriggeredObjectsScope> triggeredObjects;
    if (card->isOfferedTrigger()) {
        const TriggerEventRecord &event = card->getOfferedEvent();
        // The target is known when the event aimed at a player or at a card: a DamageDone trigger that hit a
        // permanent carries damagedCard and leaves damagedPlayer at -1.
        // Q7a: the trigger's count value (X for `cmcEQX`-style tests) and its ChangesZoneAll batch (`TriggeredCards`).
        const QList<Server_Card *> batch = event.batchPtrs();
        std::optional<int> xValue = event.amount >= 0 ? std::optional<int>(event.amount) : std::nullopt;
        if (!xValue && !batch.isEmpty()) {
            xValue = static_cast<int>(batch.size()); // TriggerCount$Amount of a batch trigger
        }
        triggeredObjects.emplace(event.cardPtr(), event.attackerPtr(), event.newCardPtr(), event.damagedCardPtr(),
                                 event.damagedPlayer >= 0 || event.damagedCardPtr() != nullptr, batch, !batch.isEmpty(),
                                 xValue);
    }
    // GAP-LOG: every refusal and partial resolve passes through here. Reasons recorded with codes further in are
    // not repeated as free text.
    gaplog::GapScope scope(game, card->getName(), card->isOfferedTrigger() ? QStringLiteral("T") : QStringLiteral("SP"),
                           {}, card->getZone() ? card->getZone()->getPlayer() : nullptr);
    const int before = game->gapRecorder().total();
    const Server_AbstractPlayer *resolving = card->getZone() ? card->getZone()->getPlayer() : nullptr;
    const int actorBefore = game->setCounterActor(resolving ? resolving->getPlayerId() : -1);
    const QString refusal = resolveImpl(card, stack, ges, recordOut, warningOut, cursor, faceName);
    game->setCounterActor(actorBefore);
    if (!refusal.isEmpty()) {
        noteRefusedRemember(game, library, card, faceName);
    }
    if (!refusal.isEmpty() && game->gapRecorder().total() == before) {
        gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {}, {}, refusal,
                          QStringLiteral("resolve"));
    }
    return refusal;
}

QString CardEffectResolver::resolveImpl(Server_Card *card,
                                        Server_CardZone *stack,
                                        GameEventStorage &ges,
                                        ResolveRecord *recordOut,
                                        QString *warningOut,
                                        PromptCursor *cursor,
                                        const QString &faceName)
{
    if (warningOut) {
        warningOut->clear();
    }
    // The token leaving the stack while it resolves is not a decline (its activation stays counted).
    struct ResolvingGuard
    {
        QPointer<Server_Card> card;
        explicit ResolvingGuard(Server_Card *c) : card(c)
        {
            c->setResolving(true);
        }
        ~ResolvingGuard()
        {
            if (card) {
                card->setResolving(false);
            }
        }
    } resolvingGuard(card);
    std::optional<serverrules::BoardEvalScope> evalScope;
    evalScope.emplace(game, library);
    if (card->getFaceDown()) {
        return QStringLiteral("face-down spells are resolved by hand");
    }
    const QString immediateSvar =
        (card->isOfferedTrigger() && card->getOfferedTrigger() == rules::kImmediateTriggerOffer)
            ? card->getOfferedTriggerSvar().trimmed()
            : QString();
    const bool syntheticInitiativeOffer =
        immediateSvar == effecthandlers::kInitiativeUpkeepSvar ||
        immediateSvar == effecthandlers::kInitiativeStealSvar || immediateSvar == effecthandlers::kMonarchStealSvar ||
        immediateSvar == effecthandlers::kCyclingDrawSvar || immediateSvar == effecthandlers::kMonarchDrawSvar;
    // KW-MORPH: the Ward {2} offer of a face-down Disguise permanent is named "a face-down card" (the hidden name must
    // not leak), so it has no script of its own: its keyword is read from the permanent, not from a face.
    // Even if the source leaves or turns face-up before resolution, the Ward branch handles it cleanly.
    const bool anonymousWardOffer = card->isOfferedTrigger() && rules::isWardOffer(card->getOfferedTrigger());
    const FaceChoice choice =
        syntheticInitiativeOffer || anonymousWardOffer ? FaceChoice{} : chooseFace(library, card, faceName);
    if (!syntheticInitiativeOffer && !anonymousWardOffer && !choice.script) {
        return QStringLiteral("no card script for this card");
    }
    if (!syntheticInitiativeOffer && !anonymousWardOffer && !choice) {
        return QStringLiteral("split card: resolve the half you cast by hand");
    }
    // CONT-ADDABILITY: a granted ability's line and chain are SVars of the grantor's face, not of the token's own.
    GrantedAbilityLine grantedLine;
    if (card->isOfferedAbility() && card->getOfferedAbility() == rules::kGrantedAbilityOffer) {
        grantedLine = grantedAbilityLineOf(library, card);
        if (!grantedLine.face || grantedLine.line.kind != QLatin1String("AB")) {
            return QStringLiteral("the ability this came from is no longer on its card; move it away");
        }
    }
    rules::CardFace syntheticFace;
    if (syntheticInitiativeOffer || anonymousWardOffer) {
        syntheticFace.name = card->getName();
    }
    const rules::CardFace &face = syntheticInitiativeOffer || anonymousWardOffer
                                      ? syntheticFace
                                      : (grantedLine.face ? *grantedLine.face : choice.script->faces[choice.face]);
    const rules::FaceSupport support = rules::checkSupport(face);

    rules::ScriptAbility firstLink;
    rules::TriggerScope triggerScope;
    QStringList fullReasons;
    Server_Card *sourcePermanent = nullptr; // the card an offered trigger came from, if it is still around
    bool delayedRemembers = false;          // DELAY-S1: the offered trigger is a delayed one that carries cards
    QList<Server_Card *> delayedCards;
    QList<int> delayedPlayers;          // DR2j: the players a reflexive trigger carries
    QList<Server_Card *> delayedChosen; // DR2j: the `RememberObjects$ ChosenCard` cards a reflexive trigger carries
    std::optional<int> delayedAmount;   // RememberNumber$: the number a delayed trigger carries
    bool typeCyclingOffer = false;
    bool conditionLapsed = false; // TRIG-RECHECK: the trigger's intervening-if is false now; it does nothing
    bool wardOffer = false;
    bool auraSpell = false; // an Aura with only `K:Enchant:`: with no arrow its target is picked
    QString wardCost;
    int resolvedLimitPlayerId = -1; // ResolvedLimit$: identity of the watcher whose count this resolution adds to
    QString resolvedLimitZone;
    int resolvedLimitCardId = -1;
    int resolvedLimitKey = 0;
    if (grantedLine.face) {
        if (const QStringList why = rules::checkAbilityChain(face, grantedLine.line); !why.isEmpty()) {
            return QStringLiteral("not automated yet (%1)").arg(why.join(QStringLiteral(", ")));
        }
        firstLink = grantedLine.line;
        sourcePermanent = card->getOfferedTriggerSource();
    } else if (card->isOfferedAbility()) {
        const int index = card->getOfferedAbility();
        // Numbers past the `A:` lines are the Equip keywords (ATT-S3), whose attach does not depend on the rest of the
        // face.
        const bool equipKeyword = index >= face.abilities.size();
        if (support.abilitiesVetoed && !equipKeyword) {
            return QStringLiteral("this card has effects the server does not automate (%1)")
                .arg(support.vetoReasons.join(QStringLiteral(", ")));
        }
        rules::ScriptAbility offered;
        if (!rules::AttachSpec::activatedAbility(face, index, offered) || offered.kind != QLatin1String("AB")) {
            return QStringLiteral("this ability is no longer on the card; move it away");
        }
        const QString source = QStringLiteral("A:%1").arg(index);
        for (const rules::AbilitySupport &a : support.abilities) {
            if (a.source == source && !a.supported) {
                return QStringLiteral("not automated yet (%1)").arg(a.reasons.join(QStringLiteral(", ")));
            }
        }
        firstLink = offered;
        sourcePermanent = card->getOfferedTriggerSource();
        // Count$ResolvedThisTurn: count this activated ability's resolution on its source, as for triggers.
        if (sourcePermanent && sourcePermanent->getZone() && sourcePermanent->getZone()->getPlayer()) {
            resolvedLimitPlayerId = sourcePermanent->getZone()->getPlayer()->getPlayerId();
            resolvedLimitZone = sourcePermanent->getZone()->getName();
            resolvedLimitCardId = sourcePermanent->getId();
            resolvedLimitKey = rules::TriggerSpec::resolvedAbilityKey(index);
        }
    } else if (card->isOfferedTrigger() && rules::isWardOffer(card->getOfferedTrigger())) {
        // A Ward trigger (TARGET-KW): the permanent's keyword, not a line of its face. The spell that targeted it is
        // countered unless its controller pays.
        wardOffer = true;
        sourcePermanent = card->getOfferedTriggerSource();
        const Server_Card *warded = card->getOfferedEventCard();
        if (!sourcePermanent || !sourcePermanent->getZone() ||
            sourcePermanent->getZone()->getName() != QLatin1String(ZoneNames::TABLE)) {
            return QStringLiteral("the permanent with Ward has left the battlefield; move this away");
        }
        if (!warded || !warded->getZone() || warded->getZone()->getName() != QLatin1String(ZoneNames::STACK) ||
            warded->isOfferedTrigger()) {
            return QStringLiteral("the spell that targeted %1 is no longer on the stack; move this away")
                .arg(nameOf(sourcePermanent));
        }
        int ordinal = card->getOfferedTrigger() - rules::kWardOfferBase;
        bool found = false;
        for (const QString &keyword : combatKeywordsOf(library, sourcePermanent)) {
            QString cost;
            if (rules::wardCostOf(keyword, cost) && ordinal-- == 0) {
                wardCost = cost;
                found = true;
                break;
            }
        }
        if (!found) {
            return QStringLiteral("this Ward is no longer on the permanent; move it away");
        }
        const rules::UnlessSpec wardSpec = rules::UnlessSpec::parse(
            rules::ScriptAbility::parse(QStringLiteral("DB$ GainLife | UnlessCost$ %1").arg(wardCost)));
        // Ward {N} is paid from the mana pool; PayLife, Discard, Sac and Blight go through the ordinary Unless payment
        // links (UnlessSpec::paymentLinks). Anything else, or a cost mixing mana with those, stays by hand.
        if (!wardSpec.isSupported() || (!wardSpec.manaOnly() && (wardSpec.hasMana || wardSpec.variable))) {
            gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(sourcePermanent),
                              QStringLiteral("K:Ward"), QStringLiteral("Ward"),
                              QStringLiteral("Ward cost %1").arg(wardCost), QStringLiteral("resolve"));
            return QStringLiteral("Ward %1 is not a cost the server pays; the controller of %2 pays it or %2 is "
                                  "countered by hand")
                .arg(wardCost, nameOf(warded));
        }
        firstLink = rules::ScriptAbility::parse(QStringLiteral("DB$ Counter | ValidTgts$ Card | TargetType$ Spell"));
    } else if (card->isOfferedTrigger() && rules::isTypeCyclingOffer(card->getOfferedTrigger())) {
        // The search a TypeCycling card put on the stack when it was cycled (TRIG-CYCLE). It stands for the keyword,
        // not for anything else on the face, so the rest of the face is not judged.
        typeCyclingOffer = true;
        int ordinal = card->getOfferedTrigger() - rules::kTypeCyclingOfferBase;
        rules::AltCastSpec found;
        // A TypeCycling a static gave the card in hand is carried on the offer: the card has left the hand by now.
        const QString carried = card->getOfferedTriggerSvar().trimmed();
        if (!carried.isEmpty()) {
            found = rules::AltCastSpec::parse(carried);
        }
        for (const QString &keyword : face.keywords) {
            if (!carried.isEmpty()) {
                break;
            }
            const rules::AltCastSpec spec = rules::AltCastSpec::parse(keyword);
            if (spec.kind == rules::AltCastSpec::TypeCycling && ordinal-- == 0) {
                found = spec;
                break;
            }
        }
        if (found.kind != rules::AltCastSpec::TypeCycling || !found.isSupported()) {
            return QStringLiteral("this typecycling is no longer on the card; move it away");
        }
        firstLink = found.typeCyclingLink();
    } else if (card->isOfferedTrigger()) {
        if (support.abilitiesVetoed) {
            gaplog::recordGaps(game, support.vetoReasons, card->getName(), QStringLiteral("veto"), {},
                               QStringLiteral("resolve"));
            return QStringLiteral("this card has effects the server does not automate (%1)")
                .arg(support.vetoReasons.join(QStringLiteral(", ")));
        }
        const int index = card->getOfferedTrigger();
        if (index == rules::kImmediateTriggerOffer) {
            const QString execute = card->getOfferedTriggerSvar().trimmed();
            if (execute == effecthandlers::kInitiativeUpkeepSvar) {
                firstLink = rules::ScriptAbility::parse(QStringLiteral("DB$ Venture | Undercity$ True"));
            } else if (execute == effecthandlers::kInitiativeStealSvar) {
                firstLink = rules::ScriptAbility::parse(QStringLiteral("DB$ TakeInitiative"));
            } else if (execute == effecthandlers::kMonarchStealSvar) {
                firstLink = rules::ScriptAbility::parse(QStringLiteral("DB$ BecomeMonarch"));
            } else if (execute == effecthandlers::kCyclingDrawSvar || execute == effecthandlers::kMonarchDrawSvar) {
                firstLink = rules::ScriptAbility::parse(QStringLiteral("DB$ Draw | Defined$ You | NumCards$ 1"));
            } else if (execute.isEmpty() || !face.svars.contains(execute)) {
                return QStringLiteral("this trigger's effect (%1) is missing from the card").arg(execute);
            } else {
                firstLink = rules::ScriptAbility::parse(face.svars.value(execute));
                if (card->isRememberedKnown()) { // RememberObjects$: the objects the offer carries are its Remembered
                    delayedRemembers = true;
                    delayedCards = card->getRememberedCards();
                    delayedPlayers = card->getRememberedPlayers();
                    delayedChosen = card->getChosenCards();
                }
            }
            // TriggerAmount$: the reflexive trigger's event carries the number its chain reads as
            // `TriggerCount$Amount`.
            if (card->getOfferedEventAmount() >= 0) {
                triggerScope.hasTriggerAmount = true;
            }
        } else if (index == rules::kAttackCostOffer) {
            // OPT-ATTACK-COST: exert the attacker (the cost), then run the static's Trigger$ chain ("when you do").
            rules::OptionalAttackCost cost;
            for (const rules::ScriptAbility &line : face.statics) {
                const rules::OptionalAttackCost parsed = rules::OptionalAttackCost::parse(line);
                if (parsed.isSupported() && parsed.triggerSvar == card->getOfferedTriggerSvar().trimmed()) {
                    cost = parsed;
                    break;
                }
            }
            if (!cost.isSupported() || (!cost.triggerSvar.isEmpty() && !face.svars.contains(cost.triggerSvar))) {
                return QStringLiteral("this exert is no longer on the card; move it away");
            }
            firstLink = cost.resolveLink();
            triggerScope = rules::triggerScopeFor(rules::TriggerSpec::Event::Attacks);
        } else if (index == rules::kGrantedTriggerOffer) {
            // ANIM-TRIG: a trigger an Animate granted to a permanent; the token is the granting card, and its SVar
            // holds the trigger line and (through Execute$) the chain. It resolves even if the grant has ended.
            const QString triggerSvar = card->getOfferedTriggerSvar().trimmed();
            if (triggerSvar.isEmpty() || !face.svars.contains(triggerSvar)) {
                return QStringLiteral("the trigger this came from is no longer on the card; move it away");
            }
            const rules::ScriptAbility triggerLine = rules::effectTriggerLine(face.svars.value(triggerSvar));
            if (const QStringList why = rules::checkTriggerLine(face, triggerLine); !why.isEmpty()) {
                return QStringLiteral("not automated yet (%1)").arg(why.join(QStringLiteral(", ")));
            }
            const QString execute = triggerLine.param(QStringLiteral("Execute")).trimmed();
            if (execute.isEmpty() || !face.svars.contains(execute)) {
                return QStringLiteral("this trigger's effect (%1) is missing from the card").arg(execute);
            }
            firstLink = rules::ScriptAbility::parse(face.svars.value(execute));
            triggerScope = rules::triggerScopeFor(triggerLine);
        } else if (rules::isEffectTriggerOffer(index)) {
            // A trigger of a resolved Effect (FX-S3): the game's effect list says which SVar, the face holds the chain.
            const EffectStatic *entry = nullptr;
            for (const EffectStatic &candidate : game->getEffectStatics()) {
                if (candidate.id == rules::effectIdOfOffer(index)) {
                    entry = &candidate;
                }
            }
            const QString triggerSvar = entry ? entry->triggers.value(rules::effectOrdinalOfOffer(index)) : QString();
            if (triggerSvar.isEmpty() || !face.svars.contains(triggerSvar)) {
                return QStringLiteral("the effect this trigger came from has ended; move it away");
            }
            const rules::ScriptAbility triggerLine = rules::effectTriggerLine(face.svars.value(triggerSvar), true);
            // DELAY-S1: a delayed trigger carries the cards it remembered; the chain reads them as Remembered.
            if (entry->delayed && entry->rememberedNumber) {
                delayedRemembers = true; // RememberNumber$: the number the setting-up resolve recorded
                delayedAmount = *entry->rememberedNumber;
            }
            // P3c: a resolved Effect's own trigger reads the cards the Effect remembers the same way.
            if (entry->remembers) {
                delayedRemembers = true;
                for (const RememberedObject &object : entry->remembered) {
                    Server_Card *live = serverrules::rememberedCard(game, object);
                    if (!live) {
                        continue;
                    }
                    // The same object only (CR 400.7): where it was remembered, or one move on from there when the
                    // trigger follows it ("when it dies, return it"; a spell that resolved).
                    const bool onTable = live->getZone()->getName() == QLatin1String(ZoneNames::TABLE);
                    const int moves = object.zoneChanges < 0 ? 0 : live->getZoneChanges() - object.zoneChanges;
                    if (moves == 0 || (moves == 1 && ((object.zone == QLatin1String(ZoneNames::TABLE) && !onTable) ||
                                                      object.zone == QLatin1String(ZoneNames::STACK)))) {
                        delayedCards.append(live);
                    }
                }
            }
            if (const QStringList why = rules::checkEffectTriggerLine(
                    face, triggerLine, rules::effectTriggerRemembers(face.svars.value(triggerSvar)));
                !why.isEmpty()) {
                return QStringLiteral("not automated yet (%1)").arg(why.join(QStringLiteral(", ")));
            }
            const QString execute = triggerLine.param(QStringLiteral("Execute")).trimmed();
            if (execute.isEmpty() || !face.svars.contains(execute)) {
                return QStringLiteral("this trigger's effect (%1) is missing from the card").arg(execute);
            }
            firstLink = rules::ScriptAbility::parse(face.svars.value(execute));
            triggerScope = rules::triggerScopeFor(triggerLine);
        } else if (rules::isSagaOffer(index)) {
            // A Saga's lore counter or chapter: its link comes from the K:Chapter line, not from a T: line.
            if (const QString why = rules::sagaOfferLink(face, index, &firstLink); !why.isEmpty()) {
                return why;
            }
        } else {
            if (index >= face.triggers.size()) {
                return QStringLiteral("this trigger is no longer on the card; move it away");
            }
            const QString source = QStringLiteral("T:%1").arg(index);
            for (const rules::AbilitySupport &a : support.abilities) {
                if (a.source == source && !a.supported) {
                    return QStringLiteral("not automated yet (%1)").arg(a.reasons.join(QStringLiteral(", ")));
                }
            }
            // Rule 603.4: the intervening-if gate (the one the offer tested) is tested again as the trigger resolves;
            // when it has turned false the ability does nothing. Unknown (a condition the server can't read) runs on.
            // NoResolvingCheck$ True: the gate is a condition of triggering only, so it is not tested again.
            const rules::TriggerSpec offeredSpec = rules::cachedTriggerSpec(face, face.triggers[index]);
            if (offeredSpec.gate.conditional && offeredSpec.supported() && !offeredSpec.noResolvingCheck) {
                const rules::Match gate = serverrules::phaseGateHolds(
                    game, library, offeredSpec, face, qobject_cast<Server_Player *>(card->getZone()->getPlayer()),
                    card->getOfferedTriggerSource());
                if (gate == rules::Match::No) {
                    conditionLapsed = true;
                }
            }
            // ResolvedLimit$ N: this trigger already resolved N times this turn (offers made together), so it does
            // nothing; otherwise capture watcher identity by value so this resolution is counted safely after effects
            // run. Every trigger is counted, for Count$ResolvedThisTurn.
            if (card->getOfferedTriggerSource()) {
                Server_Card *watcher = card->getOfferedTriggerSource();
                Server_CardZone *watcherZone = watcher->getZone();
                Server_AbstractPlayer *watcherOwner = watcherZone ? watcherZone->getPlayer() : nullptr;
                const int key = rules::TriggerSpec::resolvedKey(index);
                if (offeredSpec.resolvedLimit > 0 &&
                    watcher->getActivationCount(key, game->getTurnEpoch()) >= offeredSpec.resolvedLimit) {
                    conditionLapsed = true;
                } else if (watcherZone && watcherOwner) {
                    resolvedLimitPlayerId = watcherOwner->getPlayerId();
                    resolvedLimitZone = watcherZone->getName();
                    resolvedLimitCardId = watcher->getId();
                    resolvedLimitKey = key;
                }
            }
            const QString execute = face.triggers[index].param(QStringLiteral("Execute")).trimmed();
            if (execute.isEmpty() || !face.svars.contains(execute)) {
                return QStringLiteral("this trigger's effect (%1) is missing from the card").arg(execute);
            }
            firstLink = rules::ScriptAbility::parse(face.svars.value(execute));
            triggerScope = rules::triggerScopeFor(face.triggers[index]);
        }
        sourcePermanent = card->getOfferedTriggerSource();
    } else {
        int spell = -1;
        for (int i = 0; i < face.abilities.size(); ++i) {
            if (face.abilities[i].kind == QLatin1String("SP")) {
                if (spell != -1) {
                    return QStringLiteral("this spell has several modes; resolve it by hand");
                }
                spell = i;
            }
        }
        if (cursor && cursor->castProbe && (spell == -1 || face.abilities[spell].api != QLatin1String("Charm"))) {
            return QString(); // MODES-AT-CAST: nothing to ask; a probe never resolves anything
        }
        const bool auraLostTarget =
            spell == -1 && face.types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(QLatin1String("Aura")) &&
            card->getVanishedTargets() > 0 && arrowsFrom(caster, card).isEmpty();
        // W10-AURA-ATTACH: an Aura with only `K:Enchant:` and a target resolves as `SP$ Attach` (303.4a): it attaches,
        // or fizzles to the graveyard when its target is gone or can't be enchanted (608.3b). With no arrow the caster
        // picks the target; a restriction the server can't read stays by hand.
        rules::ScriptAbility auraLink;
        const bool auraAttach =
            spell == -1 && effecthandlers::auraSpellLink(face, auraLink) &&
            (auraLostTarget || !arrowsFrom(caster, card).isEmpty() ||
             rules::TargetSpec::parse(auraLink.param(QStringLiteral("ValidTgts")), false).isSupported());
        auraSpell = auraAttach;
        if (auraAttach) {
            firstLink = auraLink;
        } else if (auraLostTarget) {
            // 608.3b: an Aura spell whose target is gone is not put onto the battlefield; it fizzles to the graveyard.
            // A stand-in targeted link sends it down the fizzle path below (no arrow is left, so it reads as lost).
            firstLink = rules::ScriptAbility::parse(QStringLiteral("SP$ Destroy | ValidTgts$ Card"));
        } else if (spell == -1 && isPermanentFace(face)) {
            // A permanent spell has no effect to run: Resolve puts it onto the battlefield, as Play does.
            return resolvePermanentSpellImpl(game, library, caster, card, stack, ges, recordOut, cursor);
        }
        if (spell == -1 && !auraLostTarget && !auraAttach) {
            if (support.vetoed) {
                gaplog::recordGaps(game, support.vetoReasons, card->getName(), QStringLiteral("veto"), {},
                                   QStringLiteral("resolve"));
                return QStringLiteral("this card has effects the server does not automate (%1)")
                    .arg(support.vetoReasons.join(QStringLiteral(", ")));
            }
            return QStringLiteral("not a spell with an effect to resolve");
        }
        if (!auraLostTarget && !auraAttach) {
            const QString source = QStringLiteral("A:%1").arg(spell);
            for (const rules::AbilitySupport &a : support.abilities) {
                if (a.source == source) {
                    fullReasons = a.reasons;
                    gaplog::recordGaps(game, a.reasons, card->getName(), QStringLiteral("SP"), a.api,
                                       QStringLiteral("resolve"));
                    break;
                }
            }
            firstLink = face.abilities[spell];
            // KW-OVERLOAD (CR 702.96): cast for its overload cost, the spell does its "each" text instead; it has no
            // targets, so it can't fizzle for lack of them.
            if (card->isOverloaded() && face.svars.contains(rules::kOverloadSpellSVar)) {
                firstLink = rules::ScriptAbility::parse(face.svars.value(rules::kOverloadSpellSVar));
            }
        }
    }

    // Plan every step before changing anything. Links that are not automated yet are skipped and
    // reported as a partial-resolve warning as long as at least one non-Cleanup link can run.
    const QList<Server_Player *> players = livePlayers(game);
    const bool spellAscends = !card->isOfferedTrigger() && face.keywords.contains(QStringLiteral("Ascend")) &&
                              !game->hasCitysBlessing(caster->getPlayerId()) &&
                              serverrules::countControlledPermanents(caster) >= 10;
    Server_Player *chosenPlayer = nullptr;
    Server_Player *targetedController = nullptr;
    Server_Player *targetedOwner = nullptr; // DIG-TARGETED-OWNER: the owner of the latest link's single targeted card
    // PLAYER-SUBJECTS S1: definedresolver::resolvePlayers does the reading; this shim hands it the planning state. A
    // form it refuses acts on nobody and is reported once planning reaches the next link (definedRefusal).
    QString definedRefusal;
    auto definedPlayers = [&](const QString &defined) {
        EffectPlanContext playersContext;
        playersContext.game = game;
        playersContext.caster = caster;
        playersContext.spell = card;
        playersContext.sourcePermanent = sourcePermanent; // EnchantedController and kin read the host
        playersContext.players = players;
        playersContext.chosenPlayer = chosenPlayer;
        playersContext.targetedController = targetedController;
        playersContext.targetedOwner = targetedOwner;
        QList<Server_Player *> result;
        const QString refusal =
            definedresolver::resolvePlayers(rules::PlayerSpec::parse(defined), playersContext, result);
        if (!refusal.isEmpty() && definedRefusal.isEmpty()) {
            definedRefusal = refusal;
        }
        return result;
    };

    triggerScope.hasGift = !card->isOfferedAbility() && !card->isOfferedTrigger() && rules::hasGiftKeyword(face);
    QStringList skippedWarnings;
    if (support.vetoed && !typeCyclingOffer && !wardOffer && !card->isOfferedAbility() && !card->isOfferedTrigger()) {
        skippedWarnings.append(support.vetoReasons);
        gaplog::recordGaps(game, support.vetoReasons, card->getName(), QStringLiteral("veto"), {},
                           QStringLiteral("resolve"));
    }

    // Expand the ability into the links that will run, asking the caster every choice on the way:
    // optional links (yes/no), Charm modes (their SVar chains are spliced in) and ChoosePlayer.
    // Answers come from the cursor; a missing one stops here, before anything has changed.
    // Once an unsupported link is reached, stop expanding prompts and record the remaining tail as-is.
    PromptCursor noPrompts;
    PromptCursor &prompts = cursor ? *cursor : noPrompts;
    QList<rules::ScriptAbility> chain;
    // S3a2: `UnlessResolveSubs$` on a link whose payer answers after the targets are read (UnlessPayer$
    // TargetedController): the chain indexes {link, first sub, sub count} of its SubAbility$ links, which the answer
    // then keeps or drops.
    QList<std::tuple<int, int, int>> unlessSubRanges;
    bool halted = false;
    bool stoppedExpand = false;
    bool retireOfferedEffect = false; // P3b: the Effect's static chain exiles the Effect itself
    bool playerWasChosen = false;
    bool expandedHasTarget = false;
    bool choiceResolvedToNoOp = false;
    int rollsPlanned =
        0; // DICE-AND-COINS: rolls made so far in this plan (their results are kept on the spell by number)
    QMap<QString, QString> expandedSvars = face.svars;
    bool charmModeChosen = false; // a Charm answer spliced its mode chain in (its targets can't have had arrows yet)
    // F1-5: a Branch whose condition an earlier link may change is planned in both arms and measured once, when the
    // first of its steps is reached. Each chain link of an arm is tagged with its gate and arm.
    QHash<int, BranchTag> branchTags;           // chain index -> the Branch gate it belongs to
    QHash<int, std::pair<int, int>> repeatPass; // chain index -> its RepeatEach and the pass: all passes are one part
    int repeatGroups = 0;
    const auto tagPass = [&](int from, int to, int group, int pass) {
        for (int i = from; i < to; ++i) {
            repeatPass.insert(i, {group, pass});
        }
    };
    QList<std::shared_ptr<guardedeffect::BranchGate>> branchGates;
    QList<std::pair<Server_Player *, rules::ManaPool>> unlessPayments; // UnlessCost$ payments, in plan order
    QMap<int, rules::ManaPool> unlessPoolLeft; // payer id -> pool after the payments planned so far
    auto ask = [&](const PromptSpec &spec, QStringList &keys) {
        if (prompts.ask(spec, keys)) {
            return true;
        }
        halted = true;
        if (!cursor && prompts.refusal.isEmpty()) {
            prompts.refusal = QStringLiteral("this spell needs a choice, which this command can't ask");
        }
        return false;
    };
    auto expand = [&](auto &&self, const rules::ScriptAbility &rawLink, int depth) -> void {
        if (halted) {
            return;
        }
        if (depth > 16) {
            skippedWarnings.append(QStringLiteral("remaining chained effects (chain too deep)"));
            return;
        }
        if (!rawLink.isValid()) {
            halted = true;
            prompts.refusal = QStringLiteral("this spell's effect chain can't be read; resolve it by hand");
            return;
        }
        auto followSubAbility = [&](const rules::ScriptAbility &fromLink) {
            const QString sub = fromLink.param(QStringLiteral("SubAbility"));
            if (!sub.isEmpty() && !halted) {
                if (!face.svars.contains(sub)) {
                    skippedWarnings.append(QStringLiteral("missing SubAbility %1").arg(sub));
                    return;
                }
                const rules::ScriptAbility next = rules::ScriptAbility::parse(face.svars.value(sub));
                if (!next.isValid()) {
                    skippedWarnings.append(QStringLiteral("unparsed SubAbility %1").arg(sub));
                    return;
                }
                self(self, next, depth + 1);
            }
        };
        if (stoppedExpand) {
            chain.append(rawLink);
            followSubAbility(rawLink);
            return;
        }
        // GIFT: `ConditionPresent$ Card.Self+PromisedGift` runs (EQ1) or skips (EQ0) the link by the recorded promise.
        if (const rules::GiftGate giftGate = rules::giftGateOf(rawLink); giftGate != rules::GiftGate::None) {
            const bool promised = card->getGiftPromisedTo() >= 0;
            if (giftGate == rules::GiftGate::Unreadable || card->getGiftPromisedTo() == -2) {
                halted = true;
                prompts.refusal =
                    QStringLiteral("whether the gift was promised isn't known (gift:unknown); resolve it by hand");
                return;
            }
            if (promised != (giftGate == rules::GiftGate::IfPromised)) {
                followSubAbility(rawLink);
                return;
            }
            self(self, rules::withoutGiftGate(rawLink), depth);
            return;
        }
        // STATIC-OPTIONAL-COST: `Condition$ OptionalCost | ConditionOptionalPaid$ True|False` runs the link by the
        // answer the caster gave as the spell resolved; an unanswered one is manual.
        if (const rules::OptionalPaidGate paidGate = rules::optionalPaidGateOf(rawLink);
            paidGate != rules::OptionalPaidGate::None) {
            if (paidGate == rules::OptionalPaidGate::Unreadable || card->getOptionalCostPaid() < 0) {
                halted = true;
                prompts.refusal = QStringLiteral("whether this spell's additional cost was paid isn't known "
                                                 "(optionalcost:unknown); resolve it by hand");
                return;
            }
            if ((card->getOptionalCostPaid() > 0) != (paidGate == rules::OptionalPaidGate::IfPaid)) {
                followSubAbility(rawLink);
                return;
            }
            self(self, rules::withoutOptionalPaidGate(rawLink), depth);
            return;
        }
        // ALT-S3: `Condition$ Kicked` runs the link only when the server recorded a kick; an unknown count is manual.
        const bool kickedGate = rules::hasKickedCondition(rawLink);
        const rules::ScriptAbility link =
            kickedGate || rules::hasEvokedCondition(rawLink) ? rules::withoutKickedCondition(rawLink) : rawLink;
        if (kickedGate) {
            if (card->getTimesKicked() < 0) {
                halted = true;
                prompts.refusal =
                    QStringLiteral("whether this spell was kicked isn't known (kicked:unknown); resolve it by hand");
                return;
            }
            if (card->getTimesKicked() == 0) {
                followSubAbility(rawLink);
                return;
            }
        }
        // KW-EVOKE: `Condition$ Evoked` runs the link only when the permanent was cast for its evoke cost. A trigger's
        // token stands for its source card.
        if (rules::hasEvokedCondition(rawLink)) {
            const Server_Card *evokeSource =
                card->isOfferedTrigger() && card->getOfferedTriggerSource() ? card->getOfferedTriggerSource() : card;
            if (!evokeSource->isEvoked()) {
                followSubAbility(rawLink);
                return;
            }
        }
        // P3b: an Effect's static trigger that exiles the Effect itself retires it instead of moving a card; the
        // retirement is planned as a step after the chain.
        if (card->isOfferedTrigger() && rules::isEffectTriggerOffer(card->getOfferedTrigger()) &&
            rules::effectExileLink(link)) {
            retireOfferedEffect = true;
            followSubAbility(link);
            return;
        }
        QStringList keys;
        bool stopChain = false; // G9a: a trigger's own cost was declined: the SubAbility links don't run either
        bool deferSubs = false; // S3a2: UnlessResolveSubs$ decided once the targeted payer answers
        const QStringList linkCheck =
            rules::checkAbilityLink(link, playerWasChosen, &face.svars, triggerScope, expandedHasTarget);
        if (!linkCheck.isEmpty()) {
            stoppedExpand = true;
            chain.append(link);
            followSubAbility(link);
            return;
        }
        // H4a: a RepeatEach or GenericChoice splices other links in (and a GenericChoice asks first), so its own
        // ConditionCheckSVar$ is measured here, before either happens; a condition that fails runs nothing of it.
        if ((link.api == QLatin1String("RepeatEach") || link.api == QLatin1String("GenericChoice") ||
             link.api == QLatin1String("Repeat")) &&
            link.has(QStringLiteral("ConditionCheckSVar"))) {
            EffectPlanContext gateContext;
            gateContext.game = game;
            gateContext.caster = caster;
            gateContext.library = &library;
            gateContext.spell = card;
            gateContext.svars = &expandedSvars;
            gateContext.sourcePermanent = sourcePermanent;
            gateContext.players = players;
            rules::ConditionCompare cmp; // Forge default: GE 1
            int left = 0;
            int right = 0;
            if ((link.has(QStringLiteral("ConditionSVarCompare")) &&
                 !rules::ConditionCompare::parse(link.param(QStringLiteral("ConditionSVarCompare")), cmp)) ||
                !effectsupport::amountOf(link, QStringLiteral("ConditionCheckSVar"), gateContext, &left) ||
                (right = cmp.value,
                 !cmp.operandSVar.isEmpty() && !effectsupport::evalAmount(cmp.operandSVar, gateContext, &right))) {
                halted = true;
                prompts.refusal = QStringLiteral("this effect's condition can't be counted; resolve it by hand");
                return;
            }
            if (!cmp.test(left, right)) {
                // The failed link does nothing, but the spell still counts as automated; its SubAbility$ goes on.
                rules::ScriptAbility nothing = rules::ScriptAbility::parse(QStringLiteral("DB$ Nothing"));
                if (link.has(QStringLiteral("SubAbility"))) {
                    nothing.params.append({QStringLiteral("SubAbility"), link.param(QStringLiteral("SubAbility"))});
                }
                self(self, nothing, depth + 1);
                return;
            }
        }
        if (link.api == QLatin1String("RepeatEach") && linkCheck.isEmpty()) {
            // REPEAT-EACH: the sub-ability chain once for each player, the player standing in for Player.IsRemembered.
            const rules::RepeatEachPlan plan = rules::RepeatEachPlan::parse(link, face.svars);
            if (plan.deferred) {
                // REPEAT-TARGETED: the cards are the earlier link's targets, read after this expansion; the link stays
                // in the chain as a marker and is spliced once the arrows are read (spliceDeferredRepeats below).
                chain.append(link);
                followSubAbility(link);
                return;
            }
            if (plan.over != rules::RepeatEachPlan::Over::Players) {
                // REPEAT-CARDS: the chain once for each card, its controller standing in for RememberedController.
                QList<std::pair<Server_Card *, Server_Player *>> eachCard;
                if (plan.over == rules::RepeatEachPlan::Over::DefinedCards) {
                    Server_Card *selfCard = sourcePermanent ? sourcePermanent : card;
                    Server_Player *owner =
                        selfCard->getZone() ? dynamic_cast<Server_Player *>(selfCard->getZone()->getPlayer()) : nullptr;
                    if (!owner) {
                        halted = true;
                        prompts.refusal = QStringLiteral("%1 has no controller to repeat for; resolve it by hand")
                                              .arg(nameOf(selfCard));
                        return;
                    }
                    eachCard.append({selfCard, owner});
                } else {
                    const rules::ValidSelector selector = rules::ValidSelector::parse(plan.cardsValid);
                    for (Server_Player *p : players) {
                        const Server_CardZone *zone = p->getZones().value(plan.zone);
                        for (Server_Card *each : zone ? zone->getCards() : QList<Server_Card *>()) {
                            if (!serverrules::exists(each)) {
                                continue; // PHASING
                            }
                            const rules::Match m = selector.matches(
                                factsOf(library, each, p == caster, sourcePermanent && each == sourcePermanent));
                            if (m == rules::Match::Unknown) {
                                halted = true;
                                prompts.refusal = QStringLiteral("can't tell whether %1 is %2; resolve it by hand")
                                                      .arg(nameOf(each), plan.cardsValid);
                                return;
                            }
                            if (m == rules::Match::Yes) {
                                eachCard.append({each, p});
                            }
                        }
                    }
                }
                if (eachCard.size() * plan.chain.size() > 64) {
                    halted = true;
                    prompts.refusal = QStringLiteral("this repeats too many effects to plan; resolve it by hand");
                    return;
                }
                if (plan.damageFromCard) {
                    // The damage is dealt by each iteration's card, so what that card has matters; the server only
                    // plans damage from the spell, so a card whose keywords it can't read, or that changes damage,
                    // stays manual.
                    for (const auto &entry : eachCard) {
                        const rules::CardFacts facts = factsOf(library, entry.first, entry.second == caster, false);
                        if (!facts.keywordsKnown) {
                            halted = true;
                            prompts.refusal =
                                QStringLiteral("can't tell what %1 does when it deals damage; resolve it by hand")
                                    .arg(nameOf(entry.first));
                            return;
                        }
                        for (const QString &keyword : facts.keywords) {
                            const QString name = keyword.section(QLatin1Char(':'), 0, 0).trimmed();
                            for (const QString &banned :
                                 {QStringLiteral("Lifelink"), QStringLiteral("Infect"), QStringLiteral("Wither"),
                                  QStringLiteral("Deathtouch"), QStringLiteral("Protection")}) {
                                if (name == banned) {
                                    halted = true;
                                    prompts.refusal =
                                        QStringLiteral(
                                            "%1 has %2, which changes the damage it deals; resolve it by hand")
                                            .arg(nameOf(entry.first), banned);
                                    return;
                                }
                            }
                        }
                    }
                }
                if (plan.chooseOrder && eachCard.size() > 1) {
                    PromptSpec spec;
                    spec.kind = PromptSpec::OrderCards;
                    spec.min = int(eachCard.size());
                    spec.max = int(eachCard.size());
                    spec.text =
                        QStringLiteral("Choose the order to repeat the effect for these cards (first happens first)");
                    for (const auto &entry : eachCard) {
                        PromptOption o;
                        o.key = QStringLiteral("c%1_%2")
                                    .arg(entry.second->getPlayerId())
                                    .arg(entry.first->getId()); // ids repeat across players
                        o.label = nameOf(entry.first);
                        o.playerId = entry.second->getPlayerId();
                        o.zoneName = plan.zone.isEmpty() ? QString(ZoneNames::TABLE) : plan.zone;
                        o.cardId = entry.first->getId();
                        spec.options.append(o);
                    }
                    QStringList order;
                    if (!ask(spec, order)) {
                        return;
                    }
                    QList<std::pair<Server_Card *, Server_Player *>> ordered;
                    for (const QString &key : order) {
                        for (const auto &entry : eachCard) {
                            if (key ==
                                QStringLiteral("c%1_%2").arg(entry.second->getPlayerId()).arg(entry.first->getId())) {
                                ordered.append(entry);
                            }
                        }
                    }
                    if (ordered.size() != eachCard.size()) {
                        halted = true;
                        prompts.refusal =
                            QStringLiteral("the order given doesn't cover every card; resolve it by hand");
                        return;
                    }
                    eachCard = ordered;
                }
                const int repeatGroup = repeatGroups++;
                int pass = 0;
                for (const auto &entry : eachCard) {
                    const int passFrom = int(chain.size());
                    rules::CardFacts cardFacts;
                    bool wantsPower = false;
                    bool wantsCmc = false;
                    for (const rules::RepeatEachPlan::Amount &amount : plan.amounts) {
                        if (amount.card) {
                            (amount.stat == QLatin1String("CardManaCost") ? wantsCmc : wantsPower) = true;
                        }
                    }
                    if (wantsPower || wantsCmc) {
                        // The amount reads this iteration's card (Remembered$CardPower and kin).
                        cardFacts = factsOf(library, entry.first, entry.second == caster, false);
                        if ((wantsPower && !cardFacts.powerKnown) || (wantsCmc && !cardFacts.cmcKnown)) {
                            halted = true;
                            prompts.refusal =
                                QStringLiteral("can't tell the power or mana value of %1; resolve it by hand")
                                    .arg(nameOf(entry.first));
                            return;
                        }
                    }
                    const auto cardStat = [&cardFacts](const QString &stat) {
                        return stat == QLatin1String("CardPower")       ? cardFacts.power
                               : stat == QLatin1String("CardToughness") ? cardFacts.toughness
                                                                        : cardFacts.cmc;
                    };
                    for (const rules::ScriptAbility &each_link :
                         plan.instantiateCard(entry.second->getPlayerId(), cardStat)) {
                        self(self, each_link, depth + 1);
                        if (halted) {
                            return;
                        }
                    }
                    tagPass(passFrom, int(chain.size()), repeatGroup, pass++);
                }
            } else {
                QList<Server_Player *> each;
                for (Server_Player *p : players) {
                    if (plan.who == rules::RepeatEachPlan::Who::Players || p != caster) {
                        each.append(p);
                    }
                }
                if (!plan.startingWith.isEmpty()) {
                    each = effectsupport::inTurnOrderFrom(game, each, caster,
                                                          plan.startingWith == QLatin1String("Opponent"));
                }
                if (each.size() * plan.chain.size() > 64) {
                    halted = true;
                    prompts.refusal = QStringLiteral("this repeats too many effects to plan; resolve it by hand");
                    return;
                }
                if (plan.countsDisturbedBy(chain)) {
                    halted = true;
                    prompts.refusal = QStringLiteral(
                        "this counts cards an earlier part of the effect may change; resolve it by hand");
                    return;
                }
                const int repeatGroup = repeatGroups++;
                int pass = 0;
                for (Server_Player *p : each) {
                    const int passFrom = int(chain.size());
                    const auto stat = [&](const QString &name) {
                        if (name.contains(QLatin1Char('$'))) {
                            // REPEAT-COUNTS: a count of this player's cards, read with them as the targeted player.
                            EffectPlanContext countContext;
                            countContext.game = game;
                            countContext.caster = caster;
                            countContext.library = &library;
                            countContext.spell = card;
                            countContext.svars = &face.svars;
                            countContext.sourcePermanent = sourcePermanent;
                            countContext.players = players;
                            countContext.targetPlayer = p;
                            rules::ScriptAbility counted;
                            counted.params.append({QStringLiteral("Amount"), name});
                            int value = 0;
                            if (!effectsupport::amountOf(counted, QStringLiteral("Amount"), countContext, &value)) {
                                halted = true;
                                prompts.refusal = QStringLiteral("can't count the cards of %1 this effect asks about; "
                                                                 "resolve it by hand")
                                                      .arg(QString::fromStdString(p->getUserInfo()->name()));
                            }
                            return qMax(0, value);
                        }
                        if (name == QLatin1String("LifeTotal")) {
                            return p->getLifeTotal();
                        }
                        const char *zoneName = name == QLatin1String("CardsInHand")      ? ZoneNames::HAND
                                               : name == QLatin1String("CardsInLibrary") ? ZoneNames::DECK
                                                                                         : ZoneNames::GRAVE;
                        const Server_CardZone *zone = p->getZones().value(zoneName);
                        return zone ? int(zone->getCards().size()) : 0;
                    };
                    for (const rules::ScriptAbility &each_link : plan.instantiate(p->getPlayerId(), stat)) {
                        self(self, each_link, depth + 1);
                        if (halted) {
                            return;
                        }
                    }
                    tagPass(passFrom, int(chain.size()), repeatGroup, pass++);
                }
            }
        } else if (link.api == QLatin1String("Repeat") && linkCheck.isEmpty()) { // ALTER-REPEAT
            const qsizetype passStart = chain.size();
            bool lazy = false;
            effectsupport::repeatPasses(
                link, {game, caster, &library, card, &expandedSvars, sourcePermanent}, players, &halted,
                &prompts.refusal, [&](const rules::ScriptAbility &pass) { self(self, pass, depth + 1); }, &lazy);
            if (lazy && !halted && chain.size() > passStart) {
                // RP1: later passes are spliced raw from the SVars, so the first must have expanded as written (no
                // pick, confirm, branch or gate rewrote it).
                QList<rules::ScriptAbility> raw;
                for (QString key = link.param(QStringLiteral("RepeatSubAbility")).trimmed(); !key.isEmpty();) {
                    const rules::ScriptAbility one = rules::ScriptAbility::parse(expandedSvars.value(key));
                    raw.append(one);
                    key = one.param(QStringLiteral("SubAbility")).trimmed();
                }
                const qsizetype lead = link.has(QStringLiteral("ValidTgts")) ? 1 : 0;
                bool same = chain.size() - passStart == lead + raw.size();
                for (qsizetype i = 0; same && i < raw.size(); ++i) {
                    same = chain.at(passStart + lead + i).api == raw.at(i).api &&
                           chain.at(passStart + lead + i).params == raw.at(i).params;
                }
                if (!same) {
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {},
                                      QStringLiteral("Repeat"), QStringLiteral("repeat:until.spliced-pass"),
                                      QStringLiteral("resolve"));
                    halted = true;
                    prompts.refusal = QStringLiteral("this repeated effect can't be planned; resolve it by hand");
                    return;
                }
                rules::ScriptAbility marker = link;
                for (const char *key : {"ValidTgts", "TargetMin", "TargetMax", "TgtPrompt", "ConditionCheckSVar",
                                        "ConditionSVarCompare"}) {
                    marker.params.removeIf([&](const auto &pair) { return pair.first == QLatin1String(key); });
                }
                marker.params.append({QStringLiteral("__RepeatPass"), QStringLiteral("1")});
                marker.params.append({QStringLiteral("__RepeatLinks"), QString::number(chain.size() - passStart)});
                chain.append(marker);
            }
        } else if (link.api == QLatin1String("Branch") && linkCheck.isEmpty()) {
            // BRANCH-SUB: both sides join the chain tagged with the condition; the plan loop below keeps the side that
            // holds.
            // F1-2: it stands when no earlier link writes a fact the count reads (link_facts.h, as the support check).
            rules::linkfacts::Writes earlierWrites;
            for (const rules::ScriptAbility &earlier : chain) {
                earlierWrites.add(earlier);
            }
            // LINK-FACTS-FIX: a count of types is only as good as the board's types; when a static ability may change
            // them, any earlier effect disturbs it (the same rule as the guarded effects, link_condition_gate.cpp).
            rules::linkfacts::Reads branchReads = rules::linkfacts::branchReads(link, face.svars);
            if (branchReads.facts.types && earlierWrites.any && serverrules::anyTypeChangingStatic(players, library)) {
                branchReads.facts = rules::linkfacts::Facts::everything();
            }
            const bool disturbed = rules::linkfacts::conflicts(branchReads, earlierWrites);
            const rules::BranchPlan branch = rules::BranchPlan::parse(link, face.svars);
            // F1-5: an arm planned now but measured later: only when the count can be read again when the step runs,
            // every link of both arms is a plain built-in form a guard can wrap, and every link after the Branch is
            // neutral (so a skipped arm leaves nothing built on it).
            bool guardedBranch = false;
            QString earlierApi;
            for (const rules::ScriptAbility &earlier : chain) {
                if (disturbed && !rules::linkfacts::Writes::isNeutral(earlier.api)) {
                    earlierApi = earlier.api;
                    break;
                }
            }
            if (!earlierApi.isEmpty()) {
                static const QRegularExpression chainState(
                    QStringLiteral("[Rr]emembered|[Ii]mprinted|[Cc]hosen|[Tt]argeted|[Pp]arent"));
                const QString checkName = link.param(QStringLiteral("BranchConditionSVar")).trimmed();
                guardedBranch = branch.reasons.isEmpty() && !branch.links.isEmpty() &&
                                !chainState.match(face.svars.value(checkName, checkName)).hasMatch();
                for (const rules::ScriptAbility &sideLink : branch.links) {
                    guardedBranch = guardedBranch && guardedeffect::canGuardArm(sideLink, &face.svars);
                }
                QString nextName = link.param(QStringLiteral("SubAbility")).trimmed();
                for (int hops = 0; hops < 16 && guardedBranch && !nextName.isEmpty(); ++hops) {
                    const rules::ScriptAbility later = rules::ScriptAbility::parse(face.svars.value(nextName));
                    guardedBranch = later.isValid() && rules::linkfacts::Writes::isNeutral(later.api);
                    nextName = later.param(QStringLiteral("SubAbility")).trimmed();
                }
                if (!guardedBranch) {
                    halted = true;
                    prompts.refusal =
                        QStringLiteral(
                            "this condition depends on what %1 did first (branch:after-%2); resolve it by hand")
                            .arg(earlierApi, earlierApi.toLower());
                    return;
                }
            }
            std::shared_ptr<guardedeffect::BranchGate> gate;
            const QString trueCompare =
                link.param(QStringLiteral("BranchConditionSVarCompare"), QStringLiteral("GE1")).trimmed();
            if (guardedBranch) {
                gate = std::make_shared<guardedeffect::BranchGate>();
                gate->check = link.param(QStringLiteral("BranchConditionSVar")).trimmed();
                gate->compare = trueCompare;
                branchGates.append(gate);
            }
            for (const rules::ScriptAbility &sideLink : branch.links) {
                const int before = int(chain.size());
                self(self, sideLink, depth + 1);
                if (halted) {
                    return;
                }
                if (gate) {
                    const bool trueArm =
                        sideLink.param(QStringLiteral("ConditionSVarCompare")).trimmed() == trueCompare;
                    for (int i = before; i < int(chain.size()); ++i) {
                        branchTags.insert(i, {int(branchGates.size()) - 1, trueArm});
                    }
                }
            }
        } else if (link.api == QLatin1String("Charm") && linkCheck.isEmpty()) {
            const QStringList modes = link.param(QStringLiteral("Choices")).split(',', Qt::SkipEmptyParts);
            if (card->getCastModesChosen() && !card->isOfferedAbility() && !card->isOfferedTrigger()) {
                // MODES-AT-CAST: the caster chose the modes when casting (CR 601.2b); they are fixed while the spell
                // is on the stack, so resolving uses them and asks nothing (a target that became illegal fizzles it).
                QStringList chosen;
                if (link.param(QStringLiteral("CanRepeatModes"))
                        .trimmed()
                        .compare(QLatin1String("True"), Qt::CaseInsensitive) == 0) {
                    // CHARM-REPEAT: the same mode may be picked more than once; each pick runs in the order it was
                    // made.
                    for (const QString &mode : card->getCastModes()) {
                        if (modes.contains(mode) && face.svars.contains(mode)) {
                            chosen.append(mode);
                        }
                    }
                } else {
                    for (const QString &mode : modes) {
                        if (card->getCastModes().contains(mode.trimmed()) && face.svars.contains(mode.trimmed())) {
                            chosen.append(mode.trimmed());
                        }
                    }
                }
                if (chosen.isEmpty()) {
                    choiceResolvedToNoOp = true;
                }
                charmModeChosen = charmModeChosen || !chosen.isEmpty();
                for (const QString &key : chosen) {
                    const rules::ScriptAbility parsed = rules::ScriptAbility::parse(face.svars.value(key));
                    self(self, link.kind == QLatin1String("SP") ? rules::stripModeCost(parsed) : parsed, depth + 1);
                }
                return;
            }
            // CHARM-NUM: CharmNum$ / MinCharmNum$ may be an SVar or Count$ expression (Count$Kicked, Count$Compare
            // ...), worked out now from the board and the spell's recorded kick count; one that can't be is manual.
            EffectPlanContext charmContext;
            charmContext.game = game;
            charmContext.caster = caster;
            charmContext.library = &library;
            charmContext.spell = card;
            charmContext.svars = &expandedSvars;
            charmContext.readLibraryCards = &prompts.readLibraryCards;
            charmContext.sourcePermanent = sourcePermanent;
            charmContext.players = players;
            int most = 1;
            if (!effectsupport::amountOf(link, QStringLiteral("CharmNum"), charmContext, &most, QStringLiteral("1"))) {
                halted = true;
                prompts.refusal = QStringLiteral("can't work out how many modes this spell takes (CharmNum$ %1); "
                                                 "resolve it by hand")
                                      .arg(link.param(QStringLiteral("CharmNum")).trimmed());
                return;
            }
            int least = most;
            if (!effectsupport::amountOf(link, QStringLiteral("MinCharmNum"), charmContext, &least,
                                         QString::number(most))) {
                halted = true;
                prompts.refusal = QStringLiteral("can't work out the fewest modes this spell takes (MinCharmNum$ %1); "
                                                 "resolve it by hand")
                                      .arg(link.param(QStringLiteral("MinCharmNum")).trimmed());
                return;
            }
            most = qMax(0, most);
            least = qBound(0, least, most);
            PromptSpec spec;
            spec.kind = PromptSpec::PickMode;
            spec.text = QStringLiteral("Choose %1")
                            .arg(most == 1 && least == 1 ? QStringLiteral("a mode") : QStringLiteral("modes"));
            bool readable = !modes.isEmpty();
            // A4 Charm Pawprint: each mode weighs `Pawprint$`; the picks' weights may add up to the budget at most.
            const int pawprintBudget = link.param(QStringLiteral("Pawprint")).trimmed().toInt();
            for (const QString &mode : modes) {
                int weight = 0;
                const QString key = mode.trimmed();
                const rules::ScriptAbility modeLink = rules::ScriptAbility::parse(face.svars.value(key));
                readable = readable && modeLink.isValid();
                if (!readable) {
                    break;
                }
                if (modeLink.has(QStringLiteral("ModeCost")) &&
                    (link.kind != QLatin1String("SP") || !rules::ModeCostSpec::parse(modeLink).valid)) {
                    readable = false;
                    break;
                }
                // A mode can't be chosen when one of its targeted effects has nothing legal to target (rule 700.2a).
                bool legal = !effecthandlers::charmModeBarred(sourcePermanent, game, caster->getPlayerId(), link, key);
                rules::ScriptAbility step = modeLink;
                for (int hops = 0; hops < 8 && legal && step.isValid(); ++hops) {
                    if (step.has(QStringLiteral("ValidTgts")) &&
                        step.param(QStringLiteral("TargetMin")).trimmed() != QLatin1String("0")) {
                        QStringList otherZones;
                        if (const EffectHandler *targetHandler = EffectHandlerRegistry::instance().find(step.api)) {
                            otherZones = targetHandler->targetZonesFor(step);
                        }
                        QList<Target> candidates;
                        bool unknownSeen = false;
                        collectLegalTargets(library, caster, card, sourcePermanent, step, otherZones, players,
                                            hasComputableX(face.svars), std::nullopt, candidates, unknownSeen);
                        legal = !candidates.isEmpty() || unknownSeen;
                    }
                    const QString next = step.param(QStringLiteral("SubAbility")).trimmed();
                    if (next.isEmpty() || !face.svars.contains(next)) {
                        break;
                    }
                    step = rules::ScriptAbility::parse(face.svars.value(next));
                }
                if (legal) {
                    QString label = modeLink.param(QStringLiteral("SpellDescription"), key);
                    if (pawprintBudget > 0) {
                        weight = modeLink.param(QStringLiteral("Pawprint")).trimmed().toInt();
                        label = QStringLiteral("(%1 pawprint) %2").arg(weight).arg(label);
                    }
                    const QString modeCost = modeLink.param(QStringLiteral("ModeCost")).trimmed();
                    const QString precost = modeLink.param(QStringLiteral("PrecostDesc")).trimmed();
                    if (!modeCost.isEmpty()) {
                        label = precost.isEmpty() ? QStringLiteral("+%1 — %2").arg(modeCost, label)
                                                  : QStringLiteral("%1 (+%2) — %3").arg(precost, modeCost, label);
                    }
                    PromptOption option;
                    option.key = key;
                    option.label = label;
                    option.weight = weight;
                    spec.options.append(option);
                }
            }
            if (!readable) {
                halted = true;
                prompts.refusal = QStringLiteral("this spell's modes can't be read; resolve it by hand");
                return;
            }
            const bool repeatModes = link.param(QStringLiteral("CanRepeatModes"))
                                         .trimmed()
                                         .compare(QLatin1String("True"), Qt::CaseInsensitive) == 0;
            if (repeatModes ? (spec.options.isEmpty() && least > 0) : int(spec.options.size()) < least) {
                halted = true;
                prompts.refusal =
                    QStringLiteral("this spell has no legal choice of modes (it needs %1, %2 can be chosen); "
                                   "resolve it by hand")
                        .arg(least)
                        .arg(spec.options.size());
                return;
            }
            // CHARM-REPEAT (CanRepeatModes$): the same mode may be picked more than once, up to CharmNum$ picks in all.
            spec.repeatable = repeatModes && !spec.options.isEmpty();
            spec.max = spec.repeatable ? most : qMin(most, int(spec.options.size()));
            spec.min = qMin(least, spec.max);
            spec.budget = qMax(0, pawprintBudget);
            spec.charmMode = true;
            if (!ask(spec, keys)) {
                return;
            }
            if (keys.isEmpty()) {
                choiceResolvedToNoOp = true;
            }
            charmModeChosen = charmModeChosen || !keys.isEmpty();
            self(self, effecthandlers::charmMemoryLink(link, keys), depth + 1);
            if (spec.repeatable) {
                for (const QString &picked : keys) { // each pick runs, in the order made
                    const rules::ScriptAbility parsed = rules::ScriptAbility::parse(face.svars.value(picked));
                    self(self, link.kind == QLatin1String("SP") ? rules::stripModeCost(parsed) : parsed, depth + 1);
                    if (halted) {
                        return;
                    }
                }
            } else {
                for (const PromptOption &o : spec.options) {
                    if (keys.contains(o.key)) {
                        const rules::ScriptAbility parsed = rules::ScriptAbility::parse(face.svars.value(o.key));
                        self(self, link.kind == QLatin1String("SP") ? rules::stripModeCost(parsed) : parsed, depth + 1);
                    }
                }
            }
        } else if (link.api == QLatin1String("GenericChoice") && linkCheck.isEmpty()) {
            // GENERIC-CHOICE: each chooser (the controller, or the players Defined$ names) picks one Choices$ SVar; the
            // picked sub-ability chain is spliced in, once per chooser, exactly as a Charm mode is. Nothing has changed
            // on the board until every answer is in, so cancel and undo need no cleanup.
            const QStringList choiceNames = link.param(QStringLiteral("Choices")).split(',', Qt::SkipEmptyParts);
            const QString whoChooses = link.param(QStringLiteral("Defined")).trimmed();
            QList<Server_Player *> choosers;
            const bool ownTarget = link.has(QStringLiteral("ValidTgts"));
            const QString ownValid = link.param(QStringLiteral("ValidTgts")).trimmed();
            if (ownTarget && whoChooses.isEmpty() &&
                rules::TargetSpec::parse(ownValid).players != rules::TargetSpec::None) {
                // L6a: "target opponent chooses": the targeted player makes the pick. The arrow is read now, because
                // the choice is asked before the targets of the resolve are read.
                QList<Target> read;
                QStringList dropped;
                QString why;
                const QList<Server_Arrow *> drawn = arrowsFrom(caster, card);
                if (!drawn.isEmpty()) {
                    why =
                        readLinkTargets(library, caster, card, sourcePermanent, link, drawn, read, dropped, {}, false);
                } else {
                    bool unknownSeen = false;
                    collectLegalTargets(library, caster, card, sourcePermanent, link, {}, players, false, std::nullopt,
                                        read, unknownSeen);
                    if (unknownSeen || read.size() != 1) {
                        why = QStringLiteral("this choice is made by a target player; draw an arrow to that player");
                    }
                }
                if (why.isEmpty() && (read.size() != 1 || !read.first().player)) {
                    why = QStringLiteral("this choice needs one targeted player; resolve it by hand");
                }
                if (!why.isEmpty()) {
                    halted = true;
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, why,
                                      QStringLiteral("resolve"));
                    prompts.refusal = why;
                    return;
                }
                choosers.append(read.first().player);
            } else if (whoChooses.isEmpty()) {
                choosers.append(caster);
            } else {
                choosers = definedPlayers(whoChooses);
                if (!definedRefusal.isEmpty()) {
                    halted = true;
                    prompts.refusal = definedRefusal;
                    return;
                }
            }
            QList<std::pair<QString, QString>> choiceOptions;
            bool readable = !choiceNames.isEmpty();
            for (const QString &name : choiceNames) {
                const QString key = name.trimmed();
                const rules::ScriptAbility choiceLink = rules::ScriptAbility::parse(face.svars.value(key));
                readable = readable && choiceLink.isValid();
                if (!readable) {
                    break;
                }
                choiceOptions.append({key, choiceLink.param(QStringLiteral("SpellDescription"), key)});
            }
            if (!readable) {
                halted = true;
                prompts.refusal = QStringLiteral("this effect's choices can't be read; resolve it by hand");
                return;
            }
            if (choosers.isEmpty()) {
                choiceResolvedToNoOp = true;
            }
            if (ownTarget) {
                // L6a: the choice's own target rides on a TargetOnly link ahead of the picked choice, so it is read
                // with the other arrows and the choice reads it as Defined$ Targeted. It changes nothing itself.
                QString carrier = QStringLiteral("DB$ TargetOnly | ValidTgts$ %1").arg(ownValid);
                for (const QString &key : {QStringLiteral("TargetMin"), QStringLiteral("TargetMax")}) {
                    if (link.has(key)) {
                        carrier += QStringLiteral(" | %1$ %2").arg(key, link.param(key).trimmed());
                    }
                }
                chain.append(rules::ScriptAbility::parse(carrier));
                expandedHasTarget = true;
            }
            // DR2h: TempRemember$ Chooser: the picked branch (and the fallback) read the chooser as `Remembered`. The
            // binding is written into the spliced link, so it lives and is undone with the chain.
            const bool tempRemember = link.has(QStringLiteral("TempRemember"));
            const QString fallbackName = link.param(QStringLiteral("FallbackAbility")).trimmed();
            const auto boundBranch = [&](const QString &svarName, const Server_Player *chooser) {
                const rules::ScriptAbility parsed = rules::ScriptAbility::parse(face.svars.value(svarName));
                return tempRemember ? rules::bindTempRememberedChooser(parsed, chooser->getPlayerId()) : parsed;
            };
            if (!fallbackName.isEmpty() && (!tempRemember || !face.svars.contains(fallbackName))) {
                halted = true;
                const QString why = QStringLiteral("this choice's fallback can't be read; resolve it by hand");
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, why,
                                  QStringLiteral("resolve"));
                prompts.refusal = why;
                return;
            }
            for (Server_Player *chooser : choosers) {
                PromptSpec spec;
                spec.kind = PromptSpec::PickMode;
                spec.responderId = chooser->getPlayerId();
                spec.text =
                    link.param(QStringLiteral("ChoicePrompt"), QStringLiteral("Choose one for %1").arg(nameOf(card)));
                for (const auto &[key, label] : choiceOptions) {
                    if (!fallbackName.isEmpty()) {
                        // FallbackAbility$: a choice whose UnlessCost$ parts the chooser cannot pay is not offered.
                        const rules::UnlessSpec unless = rules::UnlessSpec::parse(
                            rules::ScriptAbility::parse(face.svars.value(key)), &expandedSvars);
                        if (unless.isSupported() && unless.hasPart &&
                            !unlessPartPayable(unless, library, chooser, caster, sourcePermanent)) {
                            continue;
                        }
                    }
                    spec.options.append({key, label});
                }
                if (spec.options.isEmpty() && !fallbackName.isEmpty()) {
                    // No choice can be done: the fallback runs for this chooser instead.
                    charmModeChosen = true;
                    self(self, boundBranch(fallbackName, chooser), depth + 1);
                    if (halted) {
                        return;
                    }
                    continue;
                }
                spec.min = 1;
                spec.max = 1;
                if (!ask(spec, keys)) {
                    return;
                }
                charmModeChosen = true;
                if (link.param(QStringLiteral("SetChosenMode")).compare(QLatin1String("True"), Qt::CaseInsensitive) ==
                    0) {
                    // E3: the picked choice becomes the source's chosen mode (`ChosenMode<Name>`); the link records
                    // it with its own undo step.
                    self(self,
                         rules::ScriptAbility::parse(
                             QStringLiteral("DB$ ChosenModeRecord | Mode$ %1").arg(keys.first())),
                         depth + 1);
                }
                self(self, boundBranch(keys.first(), chooser), depth + 1);
                if (halted) {
                    return;
                }
            }
        } else if ((link.api == QLatin1String("RollDice") || link.api == QLatin1String("FlipCoin")) &&
                   linkCheck.isEmpty()) {
            // DICE-AND-COINS: roll now, because the result picks the sub-ability that is spliced in (like a Charm
            // mode). The result is kept on the spell, so planning again after a prompt answer reads the same roll
            // instead of rolling anew.
            const rules::DiceSpec dice = rules::DiceSpec::parse(link, &expandedSvars);
            const auto refuseRoll = [&](const QString &reason) {
                halted = true;
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, reason,
                                  QStringLiteral("resolve"));
                prompts.refusal = reason;
            };
            // A coin flipped Amount$ times (or until a loss) announces and runs the branch of each flip; dice roll
            // together, add Modifier$ and run the branch of the total.
            const int rounds = dice.isCoin ? dice.amount : 1;
            // FlipUntilYouLose$ is capped so a bad RNG can't loop forever; running out of flips is recorded as a gap.
            const int maxFlips = dice.untilLose ? 100 : rounds;
            // Amount$ and Modifier$ may be counts (`X`, `Count$...`), worked out as the dice are rolled.
            EffectPlanContext rollContext;
            rollContext.game = game;
            rollContext.caster = caster;
            rollContext.library = &library;
            rollContext.spell = card;
            rollContext.svars = &expandedSvars;
            rollContext.sourcePermanent = sourcePermanent;
            rollContext.players = players;
            int diceCount = dice.amount;
            int modifier = dice.modifier;
            if (!dice.amountText.isEmpty() && !effectsupport::evalAmount(dice.amountText, rollContext, &diceCount)) {
                refuseRoll(QStringLiteral("how many dice to roll (%1) can't be counted; resolve it by hand")
                               .arg(dice.amountText));
                return;
            }
            if (!dice.modifierText.isEmpty() && !effectsupport::evalAmount(dice.modifierText, rollContext, &modifier)) {
                refuseRoll(QStringLiteral("the roll's modifier (%1) can't be counted; resolve it by hand")
                               .arg(dice.modifierText));
                return;
            }
            if (diceCount < 0 || diceCount > 20 || qAbs(modifier) > 1000) {
                refuseRoll(QStringLiteral("this roll's dice count or modifier is out of range; resolve it by hand"));
                return;
            }
            // Grant an Advantage: each such line on the roller's battlefield adds one die and ignores the lowest.
            int extraDice = 0;
            if (!dice.isCoin && diceCount > 0) {
                const Server_CardZone *table = caster->getZones().value(ZoneNames::TABLE);
                for (const Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
                    if (permanent->getFaceDown() || permanent->getPhasedOut()) {
                        continue;
                    }
                    const rules::CardFace *heldFace = serverrules::faceOf(library, permanent);
                    for (const rules::ScriptAbility &line :
                         heldFace ? heldFace->replacements : QList<rules::ScriptAbility>()) {
                        if (line.api != QLatin1String("RollDice")) {
                            continue;
                        }
                        const rules::ReplacementSpec held = rules::cachedReplacementSpec(*heldFace, line);
                        if (held.kind == rules::ReplacementSpec::RollDiceAdvantageLine) {
                            ++extraDice;
                        } else if (held.kind != rules::ReplacementSpec::Inert) {
                            refuseRoll(QStringLiteral("%1 changes how dice are rolled in a way that isn't automated; "
                                                      "resolve it by hand")
                                           .arg(nameOf(permanent)));
                            return;
                        }
                    }
                }
            }
            if (diceCount + extraDice > 40) {
                refuseRoll(QStringLiteral("this roll has too many dice; resolve it by hand"));
                return;
            }
            for (int flip = 0; flip < maxFlips; ++flip) {
                int result = 0;
                QStringList diceValues;
                QList<int> kept; // the dice that count (an Advantage line's ignored die is left out)
                const int count = dice.isCoin ? 1 : diceCount + extraDice;
                QList<int> rolledDice;
                for (int die = 0; die < count; ++die) {
                    const int rollNumber = rollsPlanned++;
                    int one = 0;
                    if (const std::optional<int> keptRoll = card->getRolledResult(rollNumber)) {
                        one = *keptRoll;
                    } else {
                        one = static_cast<int>(rng->rand(1, dice.sides));
                        card->setRolledResult(rollNumber, one);
                    }
                    rolledDice.append(one);
                    diceValues.append(QString::number(one));
                }
                if (dice.isCoin || diceCount == 0) {
                    kept = rolledDice;
                } else {
                    QList<int> order(rolledDice.size());
                    std::iota(order.begin(), order.end(), 0);
                    std::stable_sort(order.begin(), order.end(),
                                     [&](int x, int y) { return rolledDice.at(x) < rolledDice.at(y); });
                    QList<bool> ignored(rolledDice.size(), false);
                    for (int i = 0; i < extraDice; ++i) {
                        ignored[order.at(i)] = true;
                    }
                    for (int i = 0; i < rolledDice.size(); ++i) {
                        if (!ignored.at(i)) {
                            kept.append(rolledDice.at(i));
                        }
                    }
                }
                if (!dice.isCoin && diceCount == 0) {
                    // Rolling no dice: nothing is announced (the handler sees an empty RolledDice) and no result
                    // picks a branch, but the roll's stores (ResultSVar, even/odd counts) are all zero.
                    QStringList zeros;
                    if (dice.evenOdd) {
                        expandedSvars.insert(rules::evenResultsName(), QStringLiteral("Number$0"));
                        expandedSvars.insert(rules::oddResultsName(), QStringLiteral("Number$0"));
                        zeros << rules::evenResultsName() + QStringLiteral("=0")
                              << rules::oddResultsName() + QStringLiteral("=0");
                    }
                    if (!dice.resultSVar.isEmpty()) {
                        expandedSvars.insert(dice.resultSVar, QStringLiteral("Number$0"));
                    }
                    rules::ScriptAbility none = link;
                    none.params.append({rules::rolledParam(), QStringLiteral("0")});
                    none.params.append({rules::rolledDiceParam(), QString()});
                    if (!zeros.isEmpty()) {
                        none.params.append({rules::rolledStoreParam(), zeros.join(',')});
                    }
                    chain.append(none);
                    break;
                }
                for (const int one : std::as_const(kept)) {
                    result += one;
                }
                result += modifier;
                QStringList stores; // `name=value` pairs the handler stores for the links planned after the roll
                if (!dice.chosenSVar.isEmpty()) {
                    // "Roll two dice and choose one result": the roller keeps one; the rest add up to OtherSVar$.
                    int pick = 0;
                    if (kept.size() > 1) {
                        PromptSpec spec;
                        spec.kind = PromptSpec::PickMode;
                        spec.text = QStringLiteral("Choose one result for %1").arg(nameOf(card));
                        for (int i = 0; i < kept.size(); ++i) {
                            spec.options.append({QStringLiteral("d%1").arg(i), QString::number(kept.at(i))});
                        }
                        spec.min = 1;
                        spec.max = 1;
                        if (!ask(spec, keys)) {
                            return;
                        }
                        pick = qBound(0, keys.first().mid(1).toInt(), int(kept.size()) - 1);
                    }
                    int others = 0;
                    for (int i = 0; i < kept.size(); ++i) {
                        others += i == pick ? 0 : kept.at(i);
                    }
                    expandedSvars.insert(dice.chosenSVar, QStringLiteral("Number$%1").arg(kept.at(pick)));
                    stores.append(QStringLiteral("%1=%2").arg(dice.chosenSVar).arg(kept.at(pick)));
                    if (!dice.otherSVar.isEmpty()) {
                        expandedSvars.insert(dice.otherSVar, QStringLiteral("Number$%1").arg(others));
                        stores.append(QStringLiteral("%1=%2").arg(dice.otherSVar).arg(others));
                    }
                }
                if (dice.evenOdd) {
                    int evens = 0;
                    for (const int one : std::as_const(kept)) {
                        evens += one % 2 == 0 ? 1 : 0;
                    }
                    expandedSvars.insert(rules::evenResultsName(), QStringLiteral("Number$%1").arg(evens));
                    expandedSvars.insert(rules::oddResultsName(),
                                         QStringLiteral("Number$%1").arg(int(kept.size()) - evens));
                    stores.append(QStringLiteral("%1=%2").arg(rules::evenResultsName()).arg(evens));
                    stores.append(QStringLiteral("%1=%2").arg(rules::oddResultsName()).arg(int(kept.size()) - evens));
                }
                rules::ScriptAbility rolled = link;
                rolled.params.append({rules::rolledParam(), QString::number(result)});
                if (!dice.isCoin) {
                    rolled.params.append({rules::rolledDiceParam(), diceValues.join(',')});
                }
                if (!stores.isEmpty()) {
                    rolled.params.append({rules::rolledStoreParam(), stores.join(',')});
                }
                if (!dice.resultSVar.isEmpty()) {
                    expandedSvars.insert(dice.resultSVar, QStringLiteral("Number$%1").arg(result));
                }
                chain.append(rolled);
                if (link.has(QStringLiteral("ValidTgts"))) {
                    expandedHasTarget = true; // L6a: the branch reads the flip's target (Defined$ Targeted)
                }
                const QString branch = dice.branchFor(result);
                if (!branch.isEmpty()) {
                    const rules::ScriptAbility branchLink = rules::ScriptAbility::parse(face.svars.value(branch));
                    if (!branchLink.isValid()) {
                        halted = true;
                        const QString reason =
                            QStringLiteral("this roll's result effect (%1) can't be read; resolve it by hand")
                                .arg(branch);
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, reason,
                                          QStringLiteral("resolve"));
                        prompts.refusal = reason;
                        return;
                    }
                    if (branchLink.has(QStringLiteral("ValidTgts"))) {
                        expandedHasTarget = true;
                    }
                    self(self, branchLink, depth + 1);
                    if (halted) {
                        return;
                    }
                }
                if (dice.untilLose && result == 2) {
                    break; // tails is the loss that ends the flipping
                }
                if (dice.untilLose && flip + 1 == maxFlips) {
                    gaplog::recordGap(
                        game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api,
                        QStringLiteral("flipped %1 times without a loss; the flipping stopped there").arg(maxFlips),
                        QStringLiteral("resolve"));
                }
            }
        } else if (linkCheck.isEmpty() &&
                   minigames::expand(
                       link, face, library, caster, players, chain, ask,
                       [&](const auto &b) { self(self, b, depth + 1); }, definedPlayers, halted, prompts.refusal)) {
        } else if (voteexpand::splice(
                       link, face, caster, players, ask, [&](const auto &b) { self(self, b, depth + 1); }, halted,
                       prompts.refusal)) {
        } else if (link.api == QLatin1String("ChoosePlayer") && linkCheck.isEmpty()) {
            PromptSpec spec;
            spec.kind = PromptSpec::PickPlayer;
            spec.text = link.param(QStringLiteral("ChoiceTitle"), QStringLiteral("Choose a player"));
            const bool opponentsOnly = rules::PlayerSpec::parse(link.param(QStringLiteral("Choices"))).kind ==
                                       rules::PlayerSpec::Kind::Opponents;
            for (Server_Player *p : players) {
                if (!opponentsOnly || p != caster) {
                    spec.options.append({QStringLiteral("p%1").arg(p->getPlayerId()),
                                         QString::fromStdString(p->getUserInfo()->name()), p->getPlayerId()});
                }
            }
            if (spec.options.isEmpty()) {
                halted = true;
                prompts.refusal = QStringLiteral("there is no player to choose");
                return;
            }
            if (!ask(spec, keys)) {
                return;
            }
            chosenPlayer = findLivePlayer(game, keys.first().mid(1).toInt());
            playerWasChosen = true;
        } else {
            bool run = true;
            // LKI-PAID: an Optional$ Sacrifice with SacValid$ asks its own "up to Amount" pick instead.
            // KW-SUSPEND: an Optional$ Play gated by ConditionCheckSVar$ asks in PlayHandler::plan, once the condition
            // is known to hold (the suspend cast is offered only when the last time counter was removed).
            // FORGET-PLAYED: a ForgetPlayed$ Play, and a conditional move of the remembered library card behind it,
            // also ask in their handlers: after the card was revealed, and only if it can be cast or moved.
            const bool askedByHandler =
                (link.api == QLatin1String("Play") &&
                 (link.has(QStringLiteral("ConditionCheckSVar")) || link.has(QStringLiteral("ForgetPlayed")) ||
                  link.has(QStringLiteral("RememberPlayed")) ||
                  // PLAY-CONTROLLER: the player who casts it is the one asked, in PlayHandler::plan.
                  (link.has(QStringLiteral("Controller")) &&
                   link.param(QStringLiteral("Controller")).trimmed() != QLatin1String("You")))) ||
                (link.api == QLatin1String("ChangeZone") && link.has(QStringLiteral("ConditionPresent")) &&
                 link.param(QStringLiteral("Defined")).trimmed() == QLatin1String("Remembered") &&
                 link.param(QStringLiteral("Origin")).trimmed() == QLatin1String("Library") &&
                 !link.has(QStringLiteral("ValidTgts")));
            if (linkCheck.isEmpty() && link.param(QStringLiteral("Optional")).trimmed() == QLatin1String("True") &&
                // G9a: a trigger's own cost is the one question ("you may pay ..."), not asked twice.
                !link.has(QStringLiteral("UnlessTriggerCost")) &&
                !(link.api == QLatin1String("Sacrifice") && link.has(QStringLiteral("SacValid"))) && !askedByHandler &&
                // An Optional$ Dig's (or DigMultiple's) "may" is its pick, which can take none; declining must not
                // drop the rest.
                !((link.api == QLatin1String("Dig") || link.api == QLatin1String("DigMultiple")) &&
                  link.param(QStringLiteral("ChangeNum")) != QLatin1String("All"))) {
                PromptSpec spec;
                spec.kind = PromptSpec::Confirm;
                const bool forTargetCtrl =
                    link.param(QStringLiteral("DefinedPlayer")).trimmed() == QLatin1String("TargetedController") ||
                    link.param(QStringLiteral("Defined")).trimmed() == QLatin1String("TargetedController");
                if (forTargetCtrl) {
                    Server_Player *responder = nullptr;
                    for (const rules::ScriptAbility &prev : chain) {
                        if (!prev.has(QStringLiteral("ValidTgts"))) {
                            continue;
                        }
                        QStringList otherZones;
                        if (const EffectHandler *targetHandler = EffectHandlerRegistry::instance().find(prev.api)) {
                            otherZones = targetHandler->targetZonesFor(prev);
                        }
                        int earlyMin = 1;
                        int earlyMax = 1;
                        targetRange(prev, earlyMin, earlyMax);
                        const QList<Server_Arrow *> earlyArrows = arrowsFrom(caster, card);
                        QString why = arrowCountReason(prev, earlyMin, earlyMax, earlyArrows.size());
                        QList<Target> earlyTargets;
                        if (why.isEmpty()) {
                            QStringList earlyDropped;
                            why = readLinkTargets(library, caster, card, sourcePermanent, prev, earlyArrows,
                                                  earlyTargets, earlyDropped, otherZones, false);
                        }
                        if (!why.isEmpty()) {
                            halted = true;
                            prompts.refusal = why;
                            return;
                        }
                        if (earlyTargets.size() == 1) {
                            responder = earlyTargets.first().controller;
                        }
                        break;
                    }
                    if (!responder) {
                        halted = true;
                        prompts.refusal =
                            QStringLiteral("this effect needs a targeted permanent or spell's controller");
                        return;
                    }
                    if (responder->getConceded()) {
                        run = false;
                        choiceResolvedToNoOp = true;
                    } else {
                        spec.responderId = responder->getPlayerId();
                    }
                }
                if (run) {
                    QString desc = link.param(QStringLiteral("SpellDescription")).trimmed();
                    if (desc.isEmpty() && link.api == QLatin1String("ChangeZone") &&
                        link.param(QStringLiteral("Origin")).trimmed() == QLatin1String("Library")) {
                        const QString what =
                            link.param(QStringLiteral("ChangeTypeDesc"), QStringLiteral("a card")).trimmed();
                        desc = QStringLiteral("search your library for %1").arg(what);
                    }
                    spec.text = QStringLiteral("Do you want to %1?").arg(desc.isEmpty() ? link.api : desc);
                    spec.options = {{QStringLiteral("yes"), QStringLiteral("Yes")},
                                    {QStringLiteral("no"), QStringLiteral("No")}};
                    if (!ask(spec, keys)) {
                        return;
                    }
                    run = keys.first() == QLatin1String("yes");
                    if (!run) {
                        choiceResolvedToNoOp = true;
                    }
                }
            }
            rules::ScriptAbility toRun = link;
            rules::UnlessSpec unless = rules::UnlessSpec::parse(link, &expandedSvars);
            // UnlessPayer$ TargetedController (COUNTER-UNLESS) is asked once the targets are read, further down.
            if (run && linkCheck.isEmpty() && unless.isSupported() &&
                unless.payer != rules::UnlessSpec::Payer::Targeted) {
                // UnlessCost$ (PROMPT-S6): the payer may pay; the effect then does not happen (UnlessSwitched$: it
                // happens only if they do). A payer who has left the game never pays.
                toRun = rules::UnlessSpec::stripped(link);
                Server_Player *singlePayer = caster;
                if (unless.payer == rules::UnlessSpec::Payer::Triggering) {
                    singlePayer = card->getOfferedEventPlayer() >= 0
                                      ? findLivePlayer(game, card->getOfferedEventPlayer())
                                      : nullptr;
                }
                QList<Server_Player *> payers;
                if (unless.payer == rules::UnlessSpec::Payer::Any ||
                    unless.payer == rules::UnlessSpec::Payer::Defined) {
                    // UnlessPayer$ Player: any player may pay, asked in turn order from the active player (rule 101.4),
                    // stopping at the first who pays. L1a: a Defined payer is the players that form names, in the same
                    // order (Opponent: each opponent in turn until one pays).
                    // Seat order (backwards while turn order is reversed), starting at the active player's seat; a
                    // player who has conceded is skipped, so the next live player in turn order is asked first.
                    QList<int> seats = game->getSeatOrder();
                    if (game->isTurnOrderReversed()) {
                        std::reverse(seats.begin(), seats.end());
                    }
                    for (Server_Player *p : std::as_const(players)) {
                        if (!seats.contains(p->getPlayerId())) {
                            seats.append(p->getPlayerId());
                        }
                    }
                    QList<Server_Player *> named = players;
                    if (unless.payer == rules::UnlessSpec::Payer::Defined) {
                        const QString earlierRefusal = definedRefusal;
                        definedRefusal.clear();
                        named = definedPlayers(unless.payerText);
                        QString payerRefusal = definedRefusal;
                        definedRefusal = earlierRefusal;
                        if (payerRefusal.isEmpty() &&
                            rules::PlayerSpec::parse(unless.payerText).kind ==
                                rules::PlayerSpec::Kind::RememberedPlayer &&
                            rules::PlayerSpec::parse(unless.payerText).rememberedId < 0) {
                            // L1a: a RepeatEach card whose controller the server never worked out names no payer.
                            payerRefusal = QStringLiteral("can't tell who controls the card this effect is on; "
                                                          "resolve it by hand");
                        }
                        if (!payerRefusal.isEmpty()) {
                            // A payer that can't be worked out is a refusal, never a skipped question.
                            halted = true;
                            const QString reason = payerRefusal;
                            gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api,
                                              reason, QStringLiteral("resolve"));
                            prompts.refusal = reason;
                            return;
                        }
                    }
                    const int start = qMax(0, int(seats.indexOf(game->getActivePlayer())));
                    for (int i = 0; i < seats.size(); ++i) {
                        const int id = seats.at((start + i) % seats.size());
                        for (Server_Player *p : std::as_const(named)) {
                            if (p->getPlayerId() == id) {
                                payers.append(p);
                            }
                        }
                    }
                } else if (singlePayer) {
                    payers.append(singlePayer);
                }
                bool paid = false;
                int paidBy = -1;
                for (Server_Player *payer : std::as_const(payers)) {
                    if (payer->getConceded()) {
                        continue;
                    }
                    // UNLESS-VARIABLE-MANA: `UnlessCost$ X` is worked out now, from the spell as it was cast.
                    EffectPlanContext unlessContext;
                    unlessContext.game = game;
                    unlessContext.caster = caster;
                    unlessContext.library = &library;
                    unlessContext.spell = card;
                    unlessContext.svars = &expandedSvars;
                    unlessContext.readLibraryCards = &prompts.readLibraryCards;
                    unlessContext.sourcePermanent = sourcePermanent;
                    unlessContext.triggeredCard =
                        card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventCard() : nullptr;
                    unlessContext.triggeredSpell =
                        card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventSpell() : nullptr;
                    unlessContext.players = players;
                    rules::Cost owedCost;
                    QString costText;
                    bool owedFree = false;
                    // KW-CUMULATIVE-UPKEEP: counters of the type on the source now, plus those earlier links of this
                    // resolve put on it (the age counter goes on first, and counts, after counter replacements).
                    int perCounterTimes = 0;
                    if (!unless.perCounter.isEmpty() && !sourcePermanent) {
                        halted = true;
                        const QString reason =
                            QStringLiteral("this permanent is no longer on the battlefield; resolve it by hand");
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, reason,
                                          QStringLiteral("resolve"));
                        prompts.refusal = reason;
                        return;
                    }
                    if (!unless.perCounter.isEmpty()) {
                        const int counterId = sourcePermanent->counterIdForType(unless.perCounter);
                        perCounterTimes = counterId >= 0 ? sourcePermanent->getCounter(counterId) : 0;
                        Server_Player *sourceController =
                            sourcePermanent->getZone()
                                ? qobject_cast<Server_Player *>(sourcePermanent->getZone()->getPlayer())
                                : nullptr;
                        if (!sourceController) {
                            sourceController = caster;
                        }
                        for (const rules::ScriptAbility &earlier : std::as_const(chain)) {
                            if (earlier.api == QLatin1String("PutCounter") &&
                                earlier.param(QStringLiteral("Defined"), QStringLiteral("Self")).trimmed() ==
                                    QLatin1String("Self") &&
                                Server_Card::normalizeCounterType(earlier.param(QStringLiteral("CounterType"))) ==
                                    Server_Card::normalizeCounterType(unless.perCounter)) {
                                if (counterId < 0) {
                                    halted = true;
                                    const QString reason =
                                        QStringLiteral("%1 can't hold another kind of counter (%2); resolve it by hand")
                                            .arg(nameOf(sourcePermanent), unless.perCounter);
                                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {},
                                                      earlier.api, reason, QStringLiteral("resolve"));
                                    prompts.refusal = reason;
                                    return;
                                }
                                if (const effectsupport::EventGateResult gate = effectsupport::eventGate(
                                        game, library, players, rules::ReplacementSpec::AddCounterEvent, nullptr, {},
                                        {}, false, false, nameOf(card), earlier.api, QStringLiteral("resolve"));
                                    !gate.allowed()) {
                                    halted = true;
                                    prompts.refusal = gate.reason;
                                    return;
                                }
                                int rawAdded = 0;
                                if (!effectsupport::amountOf(earlier, QStringLiteral("CounterNum"), unlessContext,
                                                             &rawAdded, QStringLiteral("1")) ||
                                    rawAdded <= 0) {
                                    halted = true;
                                    const QString reason =
                                        QStringLiteral("this effect has no counter amount the server can read");
                                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {},
                                                      earlier.api, reason, QStringLiteral("resolve"));
                                    prompts.refusal = reason;
                                    return;
                                }
                                const int landing = effectsupport::replacedCounterCount(
                                    library, players, sourcePermanent, sourceController,
                                    earlier.param(QStringLiteral("CounterType")).trimmed(), rawAdded, caster);
                                perCounterTimes += qMax(0, landing);
                            }
                        }
                    }
                    // G9c: an amount named by an SVar (`PayLife<X>`, `Sac<X/Creature>`) is worked out now. A free X
                    // (`Count$xPaid`) is asked below, once the payer has said they pay, up to what they can pay.
                    bool askedBefore = false;
                    bool amountsKnown = true;
                    const auto isFreeX = [&](const rules::CostPart &each) {
                        return rules::UnlessSpec::isVariableAmount(each) && each.amountText == unless.xText;
                    };
                    const auto resolveAmount = [&](rules::CostPart &each) {
                        int amount = 0;
                        if (!rules::UnlessSpec::isVariableAmount(each)) {
                            return true;
                        }
                        if (!effectsupport::evalAmount(each.amountText, unlessContext, &amount)) {
                            return false;
                        }
                        each.amount = qMax(0, amount);
                        return true;
                    };
                    if (unless.hasPart) {
                        if (unless.xText.isEmpty()) {
                            amountsKnown = resolveAmount(unless.part);
                            for (rules::CostPart &each : unless.extraParts) {
                                amountsKnown = amountsKnown && resolveAmount(each);
                            }
                        } else {
                            // The counted parts now; the free X parts keep amount 0 until it is chosen.
                            bool others = resolveAmount(unless.part) || isFreeX(unless.part);
                            for (rules::CostPart &each : unless.extraParts) {
                                others = others && (resolveAmount(each) || isFreeX(each));
                            }
                            amountsKnown = others;
                        }
                    }
                    if (!unless.perCounter.isEmpty() && unless.hasPart) {
                        // S3a1: a life cost per counter (`PayLife<N>`) is owed once for each counter; none owes
                        // nothing.
                        unless.part.amount = qMax(0, unless.part.amount) * perCounterTimes;
                    }
                    if (amountsKnown && !unless.xText.isEmpty()) {
                        if (!unlessPoolLeft.contains(payer->getPlayerId())) {
                            unlessPoolLeft.insert(payer->getPlayerId(), CostPayer::poolOf(payer));
                        }
                        int capacity = unless.variable ? unlessPoolLeft[payer->getPlayerId()].total() : INT_MAX;
                        for (const rules::CostPart &each : unless.allParts()) {
                            if (isFreeX(each)) {
                                capacity =
                                    qMin(capacity, unlessPartCapacity(each, library, payer, caster, sourcePermanent));
                            }
                        }
                        const QString raw = link.param(QStringLiteral("UnlessCost")).trimmed();
                        bool othersPayable = unlessPartPayable(unless, library, payer, caster, sourcePermanent);
                        if (unless.hasMana) {
                            othersPayable =
                                othersPayable && unlessPayment(unless.cost, unlessPoolLeft[payer->getPlayerId()],
                                                               unlessConv(payer, library))
                                                         .total() >= unless.cost.mana.manaValue();
                        }
                        if (capacity < 1 || !othersPayable) {
                            keys = QStringList{QStringLiteral("decline")}; // nothing can be paid: nothing asked
                        } else {
                            PromptSpec whole;
                            whole.kind = PromptSpec::UnlessPay;
                            whole.responderId = payer->getPlayerId();
                            whole.text =
                                unless.switched
                                    ? QStringLiteral("Pay %1 to get the effect of %2?").arg(raw, nameOf(card))
                                    : QStringLiteral("Pay %1, or the effect of %2 happens?").arg(raw, nameOf(card));
                            whole.options = {{QStringLiteral("pay"), QStringLiteral("Pay %1").arg(raw)},
                                             {QStringLiteral("decline"), QStringLiteral("Don't pay")}};
                            if (unless.mandatory) {
                                keys = QStringList{QStringLiteral("pay")}; // G9b: a payable Mandatory cost isn't asked
                            } else if (!ask(whole, keys)) {
                                return;
                            }
                            if (keys.first() == QLatin1String("pay")) {
                                PromptSpec number;
                                number.kind = PromptSpec::PickAmounts;
                                number.responderId = payer->getPlayerId();
                                number.min = unless.mandatory ? 1 : 0;
                                number.max = capacity;
                                number.text =
                                    QStringLiteral("Choose X for %1 (at most %2)").arg(nameOf(card)).arg(capacity);
                                PromptOption option;
                                option.key = QStringLiteral("x");
                                option.label = QStringLiteral("X");
                                option.max = capacity;
                                option.suggested = 0;
                                number.options.append(option);
                                QStringList amounts;
                                if (!ask(number, amounts)) {
                                    return;
                                }
                                const int chosen = amounts.isEmpty() ? 0 : qBound(0, amounts.first().toInt(), capacity);
                                card->setXPaid(chosen);
                                bool all = resolveAmount(unless.part);
                                for (rules::CostPart &each : unless.extraParts) {
                                    all = all && resolveAmount(each);
                                }
                                amountsKnown = all;
                            }
                        }
                        askedBefore = true;
                    }
                    if (amountsKnown && !(askedBefore && keys.first() == QLatin1String("decline")) &&
                        !unlessOwed(unless, link.param(QStringLiteral("UnlessCost")).trimmed(), unlessContext, owedCost,
                                    costText, owedFree, perCounterTimes)) {
                        amountsKnown = false;
                    }
                    if (!amountsKnown) {
                        halted = true;
                        const QString reason = QStringLiteral("can't work out what the payer owes (UnlessCost$ %1); "
                                                              "resolve it by hand")
                                                   .arg(link.param(QStringLiteral("UnlessCost")).trimmed());
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, reason,
                                          QStringLiteral("resolve"));
                        prompts.refusal = reason;
                        return;
                    }
                    PromptSpec spec;
                    spec.kind = PromptSpec::UnlessPay;
                    spec.responderId = payer->getPlayerId();
                    spec.text =
                        unless.switched
                            ? QStringLiteral("Pay %1 to get the effect of %2?").arg(costText, nameOf(card))
                            : QStringLiteral("Pay %1, or the effect of %2 happens?").arg(costText, nameOf(card));
                    spec.options = {{QStringLiteral("pay"), QStringLiteral("Pay %1").arg(costText)},
                                    {QStringLiteral("decline"), QStringLiteral("Don't pay")}};
                    if (askedBefore) {
                        // G9c: a free X was asked above; keys hold the answer.
                    } else if (owedFree || (unless.hasPart && !unless.hasMana && unless.paymentLinks().isEmpty())) {
                        keys = QStringList{QStringLiteral("pay")}; // nothing is owed: no question, the payer has paid
                        owedFree = true;
                    } else if (!unlessPartPayable(unless, library, payer, caster, sourcePermanent) ||
                               (unless.hasPart && unless.hasMana &&
                                unlessPayment(owedCost,
                                              unlessPoolLeft.contains(payer->getPlayerId())
                                                  ? unlessPoolLeft[payer->getPlayerId()]
                                                  : CostPayer::poolOf(payer),
                                              unlessConv(payer, library))
                                        .total() < owedCost.mana.manaValue())) {
                        keys = QStringList{QStringLiteral("decline")}; // UNLESS-COSTS: they can't pay; nothing asked
                    } else if (unless.mandatory) {
                        keys = QStringList{QStringLiteral("pay")}; // G9b: `Mandatory <part>` that can be paid is paid
                    } else if (!ask(spec, keys)) {
                        return;
                    }
                    paid = keys.first() == QLatin1String("pay");
                    if (paid && !owedFree) {
                        if (!unlessPoolLeft.contains(payer->getPlayerId())) {
                            unlessPoolLeft.insert(payer->getPlayerId(), CostPayer::poolOf(payer));
                        }
                        rules::ManaPool &pool = unlessPoolLeft[payer->getPlayerId()];
                        const rules::ManaPool spend = unlessPayment(owedCost, pool, unlessConv(payer, library));
                        if (!spend.isEmpty()) {
                            for (int i = 0; i < rules::ManaPool::TypeCount; ++i) {
                                pool.at(i) -= spend.at(i);
                            }
                            unlessPayments.append({payer, spend});
                        }
                    }
                    if (paid) {
                        paidBy = payer->getPlayerId();
                        break;
                    }
                }
                if (paid && unless.hasPart) {
                    // UNLESS-COSTS: each part is paid through its own effect link, first; G9c: all of them, so the
                    // whole cost is undone as one unit with the effect. L1a: a Defined payer names the one who paid, so
                    // they pick and pay only their own cards.
                    const int named = unless.payer == rules::UnlessSpec::Payer::Defined ||
                                              unless.payer == rules::UnlessSpec::Payer::Any
                                          ? paidBy
                                          : -1;
                    for (const rules::ScriptAbility &payment : unless.paymentLinks(named)) {
                        chain.append(payment);
                    }
                }
                run = unless.switched ? paid : !paid;
                if (!run) {
                    choiceResolvedToNoOp = true;
                    stopChain = unless.stopsChain;
                }
                // S3a2: UnlessResolveSubs$ WhenPaid / WhenNotPaid: the SubAbility$ links follow only that answer.
                stopChain = stopChain || !unless.subsRunWhen(paid);
            }
            if (run && linkCheck.isEmpty() && unless.isSupported() &&
                unless.payer == rules::UnlessSpec::Payer::Targeted &&
                unless.resolveSubs != rules::UnlessSpec::SubsRun::Always) {
                deferSubs = true;
            }
            if (run) {
                chain.append(toRun);
                if (toRun.has(QStringLiteral("ValidTgts"))) {
                    expandedHasTarget = true;
                }
            }
        }
        if (!stopChain) {
            const int owner = int(chain.size()) - 1;
            const int firstSub = int(chain.size());
            followSubAbility(link);
            if (deferSubs && chain.size() > firstSub) {
                unlessSubRanges.append({owner, firstSub, int(chain.size()) - firstSub});
            }
        }
    };
    // A Read ahead Saga's entry offer: the caster picks the chapter to start on, and that many lore counters go on.
    int readAheadChapter = 0; // 1-based, 0 when this is not a read ahead offer
    if (card->isOfferedTrigger() && card->getOfferedTrigger() == rules::kReadAheadOffer) {
        const rules::SagaSpec saga = rules::SagaSpec::parse(face);
        PromptSpec spec;
        spec.kind = PromptSpec::PickMode;
        spec.text = QStringLiteral("Read ahead: choose a chapter to start on");
        for (int chapter = 0; chapter < saga.chapterCount; ++chapter) {
            spec.options.append(
                {QStringLiteral("c%1").arg(chapter + 1),
                 rules::chapterText(face, saga, chapter, nameOf(sourcePermanent ? sourcePermanent : card))});
        }
        QStringList keys;
        if (spec.options.isEmpty() || !sourcePermanent) {
            return QStringLiteral("this Saga is no longer on the battlefield; move it away");
        }
        if (!ask(spec, keys)) {
            return prompts.refusal;
        }
        readAheadChapter = keys.first().mid(1).toInt();
        firstLink = rules::ScriptAbility::parse(
            QStringLiteral("DB$ PutCounter | Defined$ Self | CounterType$ LORE | CounterNum$ %1")
                .arg(readAheadChapter));
    }
    // G9a: a trigger's or chapter's own `Cost$` is "you may pay it; if you do, the whole chain": charged through the
    // Unless prompt and payment. An activated ability offer was charged when it was activated, so it is left alone.
    if (card->isOfferedTrigger() && !card->isOfferedAbility() && !grantedLine.face && !wardOffer) {
        firstLink = rules::UnlessSpec::fromTriggerCost(firstLink);
    }
    Server_Card *wardedSpell = wardOffer ? card->getOfferedEventCard() : nullptr;
    if (wardOffer) {
        Server_Player *payer = findLivePlayer(game, card->getOfferedEventPlayer());
        if (!payer || cantBeCountered(library, wardedSpell)) {
            // The payer has left the game, or the spell can't be countered: Ward has nothing to do.
            choiceResolvedToNoOp = true;
        } else {
            const rules::UnlessSpec wardSpec = rules::UnlessSpec::parse(
                rules::ScriptAbility::parse(QStringLiteral("DB$ GainLife | UnlessCost$ %1").arg(wardCost)));
            QStringList keys;
            PromptSpec spec;
            spec.kind = PromptSpec::UnlessPay;
            spec.responderId = payer->getPlayerId();
            const QString costWords = wardSpec.manaOnly() ? wardCost : wardSpec.partText();
            spec.text = QStringLiteral("Pay %1, or %2 is countered (Ward of %3)?")
                            .arg(costWords, nameOf(wardedSpell), nameOf(sourcePermanent));
            spec.options = {{QStringLiteral("pay"), QStringLiteral("Pay %1").arg(costWords)},
                            {QStringLiteral("decline"), QStringLiteral("Don't pay")}};
            // The payer is the spell's controller: "you" in the cost is them, so their own cards are counted.
            if (!wardSpec.manaOnly() && !unlessPartPayable(wardSpec, library, payer, payer, sourcePermanent)) {
                keys = QStringList{QStringLiteral("decline")}; // rule 118.3: they can't pay, so nothing is asked
            } else if (!ask(spec, keys)) {
                return prompts.refusal;
            }
            if (keys.first() == QLatin1String("pay")) {
                if (wardSpec.manaOnly()) {
                    rules::ManaPool pool = CostPayer::poolOf(payer);
                    const rules::ManaPool spend = unlessPayment(wardSpec.cost, pool, unlessConv(payer, library));
                    if (!spend.isEmpty()) {
                        unlessPayments.append({payer, spend});
                    }
                } else {
                    // The payer's own picks and moves, as links in this resolve, so one undo reverses them with the
                    // outcome. Paying means the spell is not countered, so no Counter link follows.
                    for (const rules::ScriptAbility &payment : wardSpec.paymentLinks(payer->getPlayerId())) {
                        chain.append(payment);
                    }
                }
                choiceResolvedToNoOp = true; // paid: the spell is not countered
            }
        }
    }
    if (!(wardOffer && choiceResolvedToNoOp)) {
        // STATIC-OPTIONAL-COST: the payer paid an optional additional cost by hand, so the server asks whether it was
        // as the spell resolves; the links read the answer (rules::optionalPaidGateOf, Count$OptionalGenericCostPaid).
        if (!card->isOfferedAbility() && !card->isOfferedTrigger() && !prompts.castProbe &&
            rules::readsOptionalCostPaid(face)) {
            PromptSpec spec;
            spec.kind = PromptSpec::PickMode;
            spec.text = QStringLiteral("Was the additional cost of %1 paid?").arg(nameOf(card));
            spec.options = {{QStringLiteral("paid"), QStringLiteral("Paid")},
                            {QStringLiteral("unpaid"), QStringLiteral("Not paid")}};
            QStringList keys;
            if (!ask(spec, keys)) {
                return prompts.refusal;
            }
            card->setOptionalCostPaid(keys.first() == QLatin1String("paid") ? 1 : 0);
        }
        // GIFT: the promise CostPayer recorded as the spell was cast. The gift happens first, to the promised opponent,
        // and the spell's own links read the answer through their gift gates (rules::giftGateOf).
        if (!card->isOfferedAbility() && !card->isOfferedTrigger() && rules::hasGiftKeyword(face)) {
            if (card->getGiftPromisedTo() == -2) {
                return QStringLiteral("whether the gift was promised isn't known (gift:unknown); resolve it by hand");
            }
            if (card->getGiftPromisedTo() >= 0) {
                if (!findLivePlayer(game, card->getGiftPromisedTo())) {
                    return QStringLiteral("the player the gift was promised to has left; resolve it by hand");
                }
                expand(expand, rules::ScriptAbility::parse(face.svars.value(QStringLiteral("GiftAbility"))), 0);
            }
        }
        expand(expand, firstLink, 0);
    }
    if (halted) {
        return prompts.refusal; // empty when cursor->needed holds the question to ask
    }
    if (prompts.castProbe) {
        return QString(); // MODES-AT-CAST: only the questions were wanted; nothing has changed
    }

    // Partition chain into a supported prefix to run and a manual tail to finish by hand.
    // Once an unsupported link is encountered, stop running links so hidden-zone ordering,
    // Remembered/ParentTarget dependencies, and target legality cannot desync.
    QList<rules::ScriptAbility> supportedLinks;
    QList<rules::ScriptAbility> linkGates; // CONDITION-GATE: each supported link as written, with its gate
    QList<int> targetedIdx;                // indexes into supportedLinks of the links with ValidTgts$
    // Kept for TargetDamageSource planning; always false under prefix-stop.
    QList<bool> skippedTargetedBefore;
    bool stoppedAtUnsupported = false;
    bool skippedHasTarget = false;
    const QString spellDisplayName = nameOf(card);
    for (const rules::ScriptAbility &link : chain) {
        const QStringList linkReasons =
            rules::checkAbilityLink(link, playerWasChosen, &face.svars, triggerScope, !targetedIdx.isEmpty());
        if (stoppedAtUnsupported) {
            skippedHasTarget = skippedHasTarget || link.has(QStringLiteral("ValidTgts"));
            if (link.api != QLatin1String("Cleanup") && link.api != QLatin1String("DamageResolve") &&
                link.api != QLatin1String("Nothing")) {
                skippedWarnings.append(describeSkippedLink(link, linkReasons, spellDisplayName));
                if (!linkReasons.isEmpty()) {
                    gaplog::recordGaps(game, linkReasons, card->getName(), QStringLiteral("SP"), link.api,
                                       QStringLiteral("resolve"));
                }
            }
            continue;
        }
        if (!linkReasons.isEmpty()) {
            stoppedAtUnsupported = true;
            skippedHasTarget = skippedHasTarget || link.has(QStringLiteral("ValidTgts"));
            skippedWarnings.append(describeSkippedLink(link, linkReasons, spellDisplayName));
            gaplog::recordGaps(game, linkReasons, card->getName(), QStringLiteral("SP"), link.api,
                               QStringLiteral("resolve"));
            continue;
        }
        if (link.has(QStringLiteral("ValidTgts"))) {
            targetedIdx.append(supportedLinks.size());
        }
        skippedTargetedBefore.append(false);
        linkGates.append(link);
        supportedLinks.append(rules::LinkGate::without(link));
    }
    if (stoppedAtUnsupported && skippedHasTarget && !supportedLinks.isEmpty()) {
        return QStringLiteral("an unautomated part of this spell takes targets (%1); resolve it by hand")
            .arg(skippedWarnings.join(QStringLiteral("; ")));
    }

    // Targets come from the caster's arrows. Arrows are deleted as soon as their cards move, so the targets are
    // read once, here. Each targeted link gets its own set (TGT-LINKS): one link takes every arrow, several links
    // split them by declaration order or, when the split is open, by a PICK_MODE question per link.
    Target target;            // the first target of the link being planned; single-target effects use only this
    QList<Target> allTargets; // every target of that link, in arrow order
    QHash<int, QList<Target>> linkTargets; // supportedLinks index -> that link's legal targets
    QStringList droppedTargets;            // why arrows were dropped as illegal
    bool fizzled = conditionLapsed;        // every arrow was illegal, or the trigger's condition is no longer true
    if (!targetedIdx.isEmpty() && !conditionLapsed) {
        if (wardOffer) {
            // Ward counters the spell that targeted the permanent; no arrow says so.
            Target warded;
            warded.card = wardedSpell;
            warded.controller =
                wardedSpell ? qobject_cast<Server_Player *>(wardedSpell->getZone()->getPlayer()) : nullptr;
            warded.zone = QString::fromLatin1(ZoneNames::STACK);
            if (!warded.controller) {
                return QStringLiteral("the controller of %1 has left the game; resolve it by hand")
                    .arg(nameOf(wardedSpell));
            }
            allTargets.append(warded);
            target = warded;
            targetedController = warded.controller;
            linkTargets[targetedIdx.first()] = allTargets;
        } else {
            struct LinkRange
            {
                int index = 0;
                int min = 1;
                int max = 1;
                QStringList otherZones;
            };
            QList<LinkRange> ranges;
            for (const int index : targetedIdx) {
                const rules::ScriptAbility &link = supportedLinks.at(index);
                LinkRange range;
                range.index = index;
                // A handler can accept cards from zones other than the battlefield.
                if (const EffectHandler *targetHandler = EffectHandlerRegistry::instance().find(link.api)) {
                    range.otherZones = targetHandler->targetZonesFor(link);
                }
                // TargetMax$ X, TargetMin$ X and the like: an amount worked out from the board as the spell resolves.
                int maxOverride = -1;
                int minOverride = -1;
                for (const QString &key : {QStringLiteral("TargetMax"), QStringLiteral("TargetMin")}) {
                    const QString text = link.param(key).trimmed();
                    if (text.isEmpty()) {
                        continue;
                    }
                    bool plain = false;
                    text.toInt(&plain);
                    if (plain) {
                        continue;
                    }
                    EffectPlanContext rangeContext;
                    rangeContext.game = game;
                    rangeContext.caster = caster;
                    rangeContext.library = &library;
                    rangeContext.spell = card;
                    rangeContext.svars = &expandedSvars;
                    rangeContext.readLibraryCards = &prompts.readLibraryCards;
                    rangeContext.sourcePermanent = sourcePermanent;
                    rangeContext.players = players;
                    rangeContext.plannedAscend = spellAscends;
                    int computed = 0;
                    if (!effectsupport::amountOf(link, key, rangeContext, &computed, QStringLiteral("1"))) {
                        return QStringLiteral("can't work out how many targets this spell takes (%1$ %2); "
                                              "resolve it by hand")
                            .arg(key, text);
                    }
                    (key == QLatin1String("TargetMax") ? maxOverride : minOverride) = qMax(0, computed);
                }
                targetRange(link, range.min, range.max, maxOverride, minOverride);
                ranges.append(range);
            }
            const bool allowX = hasComputableX(expandedSvars);
            std::optional<int> targetX;
            if (allowX) {
                EffectPlanContext xCtx;
                xCtx.game = game;
                xCtx.caster = caster;
                xCtx.library = &library;
                xCtx.spell = card;
                xCtx.svars = &expandedSvars;
                xCtx.readLibraryCards = &prompts.readLibraryCards;
                xCtx.sourcePermanent = sourcePermanent;
                xCtx.players = players;
                xCtx.plannedAscend = spellAscends;
                int xVal = 0;
                gaplog::QuietProbe probe; // a probe: an unreadable X just leaves the pick open
                if (effectsupport::evalAmount(QStringLiteral("X"), xCtx, &xVal)) {
                    targetX = xVal;
                }
            }
            QList<Server_Arrow *> arrows = arrowsFrom(caster, card);
            bool hasStackTargetLink = false; // a Counter link's targets are spells, which a pick doesn't list
            for (const int index : targetedIdx) {
                hasStackTargetLink = hasStackTargetLink || supportedLinks.at(index).api == QLatin1String("Counter");
            }
            // S1a2: `TargetingPlayer$` links are picked by that player through the pick prompt, never from arrows.
            bool anyChosen = false;
            bool allChosen = true;
            for (const int index : targetedIdx) {
                const bool chosen = supportedLinks.at(index).has(QStringLiteral("TargetingPlayer"));
                anyChosen = anyChosen || chosen;
                allChosen = allChosen && chosen;
            }
            const bool pickContext = card->isOfferedTrigger() || charmModeChosen || auraSpell;
            if (anyChosen && !hasStackTargetLink && !allChosen && (!pickContext || !arrows.isEmpty())) {
                const QString why = QStringLiteral(
                    "another player picks some of this spell's targets and you pick the rest; resolve it by hand");
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, {}, why,
                                  QStringLiteral("resolve"));
                return why;
            }
            if (arrows.isEmpty() && card->getVanishedTargets() > 0 && !card->isOfferedTrigger() && !charmModeChosen &&
                !anyChosen) {
                // FIZZLE-SINGLE-TARGET (608.2b): every target the spell had was legal when it was drawn and has since
                // left (bounced, killed, taken by another player), which deleted its arrow. Nothing is left to act on.
                fizzled = true;
            } else if (((pickContext && arrows.isEmpty()) || anyChosen) && !hasStackTargetLink) {
                // An Aura spell (303.4a), an offered trigger or chapter with no arrow, or a spell whose chosen Charm
                // mode needs targets (the mode is only known now, so no arrow could have been drawn): the controller
                // picks each link's targets from what is legal, so nobody has to know to draw one. An arrow, when there
                // is one, wins (the branch below).
                int legalTotal = 0;
                for (const LinkRange &range : ranges) {
                    const rules::ScriptAbility &link = supportedLinks.at(range.index);
                    const QString valid = link.param(QStringLiteral("ValidTgts")).trimmed();
                    const bool allowXHere = hasComputableX(expandedSvars);
                    QList<Target> candidates;
                    bool unknownSeen = false;
                    collectLegalTargets(library, caster, card, sourcePermanent, link, range.otherZones, players,
                                        allowXHere, targetX, candidates, unknownSeen);
                    if (wantsUniqueTargets(link)) {
                        // TargetUnique$: leave out what an earlier link already targets.
                        QList<Target> taken;
                        for (const LinkRange &before : ranges) {
                            if (before.index >= range.index) {
                                break;
                            }
                            taken.append(linkTargets.value(before.index));
                        }
                        for (int c = int(candidates.size()) - 1; c >= 0; --c) {
                            if (targetedEarlier(candidates.at(c), taken)) {
                                candidates.removeAt(c);
                            }
                        }
                    }
                    Server_Player *picker = nullptr; // S1a2: who answers the pick; null is the caster
                    if (link.has(QStringLiteral("TargetingPlayer"))) {
                        const QList<Server_Player *> choosers =
                            definedPlayers(link.param(QStringLiteral("TargetingPlayer")).trimmed());
                        if (choosers.isEmpty()) {
                            const QString why =
                                definedRefusal.isEmpty()
                                    ? QStringLiteral("there is no player to pick the target of %1").arg(nameOf(card))
                                    : definedRefusal;
                            gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, why,
                                              QStringLiteral("resolve"));
                            return why;
                        }
                        picker = choosers.first();
                        if (choosers.size() > 1) {
                            PromptSpec who;
                            who.kind = PromptSpec::PickMode;
                            who.min = 1;
                            who.max = 1;
                            who.text = QStringLiteral("Choose who picks the target of %1").arg(nameOf(card));
                            for (Server_Player *each : choosers) {
                                who.options.append({QString::number(each->getPlayerId()), each->getPlayerName()});
                            }
                            QStringList whoKeys;
                            if (!ask(who, whoKeys)) {
                                return prompts.refusal;
                            }
                            for (Server_Player *each : choosers) {
                                if (whoKeys.contains(QString::number(each->getPlayerId()))) {
                                    picker = each;
                                    break;
                                }
                            }
                        }
                        if (link.param(QStringLiteral("TargetingPlayerControls")).trimmed() == QLatin1String("True")) {
                            // The picker may choose only what they control.
                            for (int c = int(candidates.size()) - 1; c >= 0; --c) {
                                if (candidates.at(c).controller != picker) {
                                    candidates.removeAt(c);
                                }
                            }
                        }
                    }
                    if (candidates.isEmpty() && unknownSeen) {
                        return QStringLiteral("can't tell which targets are legal (%1); resolve it by hand").arg(valid);
                    }
                    QList<Target> picked;
                    const int lo = qMin(range.min, int(candidates.size()));
                    const int hi = qMin(range.max, int(candidates.size()));
                    if (hi == 0 && auraSpell) {
                        // Nothing was ever targeted, so nothing fizzles: refuse and leave the Aura on the stack.
                        return QStringLiteral("nothing here can be enchanted; draw an arrow to the target or move the "
                                              "Aura by hand");
                    }
                    if (hi > 0) {
                        PromptSpec spec;
                        spec.kind = PromptSpec::PickCards;
                        spec.min = lo;
                        spec.max = hi;
                        spec.declinesOffer = card->isOfferedTrigger() && !picker;
                        if (picker) {
                            spec.responderId = picker->getPlayerId();
                        }
                        const QString tgtPrompt = link.param(QStringLiteral("TgtPrompt")).trimmed();
                        spec.text = tgtPrompt.isEmpty() ? QStringLiteral("Choose a target for %1").arg(nameOf(card))
                                                        : tgtPrompt;
                        for (const Target &each : candidates) {
                            PromptOption option;
                            if (each.card) {
                                option.key = QStringLiteral("c%1").arg(each.card->getId());
                                option.label = nameOf(each.card);
                                option.playerId = each.controller ? each.controller->getPlayerId() : -1;
                                option.zoneName = each.zone;
                                option.cardId = each.card->getId();
                            } else {
                                option.key = QStringLiteral("p%1").arg(each.player->getPlayerId());
                                option.label = each.player->getPlayerName();
                                option.playerId = each.player->getPlayerId();
                            }
                            spec.options.append(option);
                        }
                        QStringList keys;
                        if (!ask(spec, keys)) {
                            return prompts.refusal; // empty when cursor->needed holds the question to ask
                        }
                        for (const Target &each : candidates) {
                            const QString key = each.card ? QStringLiteral("c%1").arg(each.card->getId())
                                                          : QStringLiteral("p%1").arg(each.player->getPlayerId());
                            if (keys.contains(key)) {
                                picked.append(each);
                            }
                        }
                    } else if (range.min > 0) {
                        droppedTargets.append(QStringLiteral("no legal target for %1").arg(valid));
                    }
                    legalTotal += int(picked.size());
                    linkTargets[range.index] = picked;
                }
                if (legalTotal == 0) {
                    fizzled = true;
                }
            } else {
                std::sort(arrows.begin(), arrows.end(),
                          [](const Server_Arrow *a, const Server_Arrow *b) { return a->getId() < b->getId(); });
                QList<QList<Server_Arrow *>> assigned(ranges.size());
                if (ranges.size() == 1) {
                    const LinkRange &range = ranges.first();
                    if (const QString reason =
                            arrowCountReason(supportedLinks.at(range.index), range.min, range.max, arrows.size());
                        !reason.isEmpty()) {
                        return reason;
                    }
                    assigned[0] = arrows;
                } else {
                    int sumMin = 0;
                    int sumMax = 0;
                    bool allFixed = true;
                    for (const LinkRange &range : ranges) {
                        sumMin += range.min;
                        sumMax += range.max;
                        allFixed = allFixed && range.min == range.max;
                    }
                    if (arrows.isEmpty() && sumMax > 0) {
                        return QStringLiteral(
                            "draw an arrow from this spell on the stack to each of its targets, then resolve");
                    }
                    if (arrows.size() < sumMin || arrows.size() > sumMax) {
                        return QStringLiteral(
                                   "this spell needs %1 targets across its effects, but has %2 arrows; draw or "
                                   "remove arrows")
                            .arg(sumMin == sumMax ? QString::number(sumMin)
                                                  : QStringLiteral("%1 to %2").arg(sumMin).arg(sumMax))
                            .arg(arrows.size());
                    }
                    QList<Server_Arrow *> rest = arrows;
                    int minAfter = sumMin;
                    int maxAfter = sumMax;
                    for (int i = 0; i < ranges.size(); ++i) {
                        const LinkRange &range = ranges.at(i);
                        minAfter -= range.min;
                        maxAfter -= range.max;
                        if (i == ranges.size() - 1) {
                            assigned[i] = rest;
                            break;
                        }
                        const int lo = qMax(range.min, int(rest.size()) - maxAfter);
                        const int hi = qMin(range.max, int(rest.size()) - minAfter);
                        if (allFixed || (lo == hi && lo == int(rest.size()))) {
                            // Unambiguous: each link takes the next arrows in the order they were declared.
                            assigned[i] = rest.mid(0, hi);
                            rest = rest.mid(hi);
                            continue;
                        }
                        PromptSpec spec;
                        spec.kind = PromptSpec::PickMode;
                        spec.min = lo;
                        spec.max = hi;
                        spec.text =
                            QStringLiteral("Choose the targets of %1 (%2)")
                                .arg(supportedLinks.at(range.index).api,
                                     lo == hi ? QString::number(lo) : QStringLiteral("%1 to %2").arg(lo).arg(hi));
                        for (Server_Arrow *arrow : rest) {
                            Server_ArrowTarget *item = arrow->getTargetItem();
                            QString label = QStringLiteral("target");
                            if (auto *pickedCard = dynamic_cast<Server_Card *>(item)) {
                                label = nameOf(pickedCard);
                            } else if (auto *pickedPlayer = dynamic_cast<Server_Player *>(item)) {
                                label = pickedPlayer->getPlayerName();
                            }
                            spec.options.append({QString::number(arrow->getId()), label});
                        }
                        QStringList keys;
                        if (!ask(spec, keys)) {
                            return prompts.refusal;
                        }
                        for (Server_Arrow *arrow : rest) {
                            if (keys.contains(QString::number(arrow->getId()))) {
                                assigned[i].append(arrow);
                            }
                        }
                        for (Server_Arrow *arrow : assigned[i]) {
                            rest.removeOne(arrow);
                        }
                    }
                }
                const bool dropIllegal = arrows.size() > 1;
                int legalTotal = 0;
                for (int i = 0; i < ranges.size(); ++i) {
                    QList<Target> found;
                    if (const QString reason =
                            readLinkTargets(library, caster, card, sourcePermanent,
                                            supportedLinks.at(ranges.at(i).index), assigned.at(i), found,
                                            droppedTargets, ranges.at(i).otherZones, dropIllegal, allowX, targetX);
                        !reason.isEmpty()) {
                        return reason;
                    }
                    if (wantsUniqueTargets(supportedLinks.at(ranges.at(i).index))) {
                        QList<Target> taken;
                        for (int before = 0; before < i; ++before) {
                            taken.append(linkTargets.value(ranges.at(before).index));
                        }
                        for (const Target &each : found) {
                            if (targetedEarlier(each, taken)) {
                                return QStringLiteral(
                                    "this spell needs another target: an earlier effect already targets "
                                    "it; change an arrow");
                            }
                        }
                    }
                    legalTotal += int(found.size());
                    linkTargets[ranges.at(i).index] = found;
                }
                // A spell whose amounts worked out to no targets at all has nothing to fizzle on.
                bool anyTargetsWanted = false;
                for (const LinkRange &range : ranges) {
                    anyTargetsWanted = anyTargetsWanted || range.max > 0;
                }
                if (legalTotal == 0 && anyTargetsWanted) {
                    fizzled = true;
                }
            }
        }
    }

    // REPEAT-TARGETED: a RepeatEach over `DefinedCards$ Targeted | DirectRemembered` was kept as a marker; now the
    // targets are read it becomes one pass of its chain per target card, tagged like any other repeat so the passes
    // undo as one unit. Every index-keyed table after the marker moves with it.
    for (int marker = 0; marker < supportedLinks.size(); ++marker) {
        if (supportedLinks.at(marker).api != QLatin1String("RepeatEach")) {
            continue;
        }
        const rules::RepeatEachPlan plan = rules::RepeatEachPlan::parse(supportedLinks.at(marker), face.svars);
        const auto refuseRepeat = [&](const QString &key, const QString &why) {
            gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {},
                              QStringLiteral("RepeatEach"), key, QStringLiteral("resolve"));
            return why;
        };
        if (!plan.deferred) {
            continue;
        }
        int producer = -1;
        for (const int index : targetedIdx) {
            if (index < marker) {
                producer = index;
            }
        }
        const auto remembersCards = [](const rules::ScriptAbility &link) {
            return link.api == QLatin1String("ChangeZone") &&
                   (link.param(QStringLiteral("RememberLKI")).trimmed() == QLatin1String("True") ||
                    link.param(QStringLiteral("RememberChanged")).trimmed() == QLatin1String("True") ||
                    link.param(QStringLiteral("RememberTargets")).trimmed() == QLatin1String("True"));
        };
        // REPEAT-REMEMBERED: `Remembered`, or a `DirectRemembered` that isn't the targeted producer's own list, reads
        // the cards the planner remembers (Destroy/DestroyAll/Discard/Sacrifice). The marker stays in the chain and
        // is spliced when the planning loop reaches it; here only the one-pass chain is checked.
        bool inPlanningLoop = plan.fromRemembered && !plan.directRemembered;
        if (plan.directRemembered) {
            // The cards are the ones the nearest remembering link before the marker remembered; it must be the
            // targeted producer, or the targets read would belong to a different link.
            int remembering = -1;
            for (int i = marker - 1; i >= 0 && remembering < 0; --i) {
                if (remembersCards(supportedLinks.at(i))) {
                    remembering = i;
                }
            }
            // A link between the producer and the marker that adds to or clears the same Remembered list (a
            // Destroy/DestroyAll, any Remember*/Forget*/ClearRemembered param) makes the list wider than the targets.
            for (int i = producer + 1; i < marker && producer >= 0 && remembering == producer; ++i) {
                const rules::ScriptAbility &between = supportedLinks.at(i);
                bool touches = between.api == QLatin1String("Destroy") || between.api == QLatin1String("DestroyAll");
                for (const auto &param : between.params) {
                    touches = touches || param.first.startsWith(QLatin1String("Remember")) ||
                              param.first.startsWith(QLatin1String("Forget")) ||
                              param.first.startsWith(QLatin1String("ClearRemembered"));
                }
                if (touches) {
                    remembering = -1;
                }
            }
            inPlanningLoop = producer < 0 || remembering != producer;
        }
        if (inPlanningLoop) {
            for (const rules::ScriptAbility &eachLink : plan.instantiateCard(-1)) {
                const QStringList reasons =
                    rules::checkAbilityLink(eachLink, playerWasChosen, &face.svars, triggerScope, true);
                if (!reasons.isEmpty()) {
                    gaplog::recordGaps(game, reasons, card->getName(), QStringLiteral("SP"), eachLink.api,
                                       QStringLiteral("resolve"));
                    return QStringLiteral("part of this repeated effect isn't automated (%1); resolve it by hand")
                        .arg(reasons.first());
                }
            }
            continue;
        }
        if (producer < 0) {
            return refuseRepeat(QStringLiteral("repeat:RepeatEach.no-earlier-target"),
                                QStringLiteral("this effect repeats for the earlier effect's targets, but none was "
                                               "taken; resolve it by hand"));
        }
        const rules::ScriptAbility &producerLink = supportedLinks.at(producer);
        const QList<Target> found = linkTargets.value(producer);
        QList<rules::ScriptAbility> spliced;
        QList<std::pair<int, int>> passOf; // for each spliced link, its pass
        int pass = 0;
        for (const Target &each : found) {
            if (!each.card || !each.controller) {
                return refuseRepeat(QStringLiteral("repeat:RepeatEach.target-not-card"),
                                    QStringLiteral("this effect repeats for cards, but a target isn't one; resolve it "
                                                   "by hand"));
            }
            for (const rules::ScriptAbility &eachLink : plan.instantiateCard(each.controller->getPlayerId())) {
                const QStringList reasons =
                    rules::checkAbilityLink(eachLink, playerWasChosen, &face.svars, triggerScope, true);
                if (!reasons.isEmpty()) {
                    gaplog::recordGaps(game, reasons, card->getName(), QStringLiteral("SP"), eachLink.api,
                                       QStringLiteral("resolve"));
                    return QStringLiteral("part of this repeated effect isn't automated (%1); resolve it by hand")
                        .arg(reasons.first());
                }
                spliced.append(eachLink);
                passOf.append({0, pass});
            }
            ++pass;
        }
        if (spliced.size() > 64) {
            return refuseRepeat(QStringLiteral("repeat:RepeatEach.too-many"),
                                QStringLiteral("this repeats too many effects to plan; resolve it by hand"));
        }
        const int shift = int(spliced.size()) - 1;
        const int group = repeatGroups++;
        const auto moved = [&](int index) { return index > marker ? index + shift : index; };
        QList<int> newTargeted;
        for (const int index : targetedIdx) {
            newTargeted.append(moved(index));
        }
        targetedIdx = newTargeted;
        for (auto &range : unlessSubRanges) {
            // S3a2: a splice at the marker grows the sub range it sits in and moves the ones after it.
            auto &[owner, first, count] = range;
            const int last = first + count - 1;
            owner = owner == marker ? -1 : moved(owner);
            first = moved(first);
            count = (last == marker ? last + shift : moved(last)) - first + 1;
        }
        QHash<int, QList<Target>> newTargets;
        for (auto it = linkTargets.cbegin(); it != linkTargets.cend(); ++it) {
            newTargets.insert(moved(it.key()), it.value());
        }
        linkTargets = newTargets;
        QHash<int, BranchTag> newBranch;
        for (auto it = branchTags.cbegin(); it != branchTags.cend(); ++it) {
            newBranch.insert(moved(it.key()), it.value());
        }
        branchTags = newBranch;
        QHash<int, std::pair<int, int>> newPass;
        for (auto it = repeatPass.cbegin(); it != repeatPass.cend(); ++it) {
            newPass.insert(moved(it.key()), it.value());
        }
        for (int i = 0; i < spliced.size(); ++i) {
            newPass.insert(marker + i, {group, passOf.at(i).second});
        }
        repeatPass = newPass;
        supportedLinks.removeAt(marker);
        linkGates.removeAt(marker);
        skippedTargetedBefore.removeAt(marker);
        for (int i = 0; i < spliced.size(); ++i) {
            supportedLinks.insert(marker + i, spliced.at(i));
            linkGates.insert(marker + i, spliced.at(i));
            skippedTargetedBefore.insert(marker + i, false);
        }
        marker += int(spliced.size()) - 1; // the spliced links aren't markers
    }

    // COUNTER-UNLESS: "counter target spell unless its controller pays" (and any targeted link with UnlessPayer$
    // TargetedController): the controller of the link's own target answers an UNLESS_PAY prompt now that the targets
    // are read. Paying drops the link (UnlessSwitched$: declining does); the rest of the spell still happens. A payer
    // who has left the game never pays.
    QList<int> droppedSubIdx; // S3a2: UnlessResolveSubs$ links dropped; leave targetedIdx once its loop is done
    for (const int index : targetedIdx) {
        if (fizzled || wardOffer) {
            break;
        }
        const rules::ScriptAbility withUnless = supportedLinks.at(index);
        rules::UnlessSpec unless = rules::UnlessSpec::parse(withUnless, &expandedSvars);
        if (!unless.isSupported() || unless.payer != rules::UnlessSpec::Payer::Targeted) {
            continue;
        }
        supportedLinks[index] = rules::UnlessSpec::stripped(withUnless);
        const QList<Target> found = linkTargets.value(index);
        if (found.isEmpty()) {
            continue; // no legal target left: the link does nothing anyway
        }
        if (found.size() != 1) {
            return QStringLiteral("each target's controller may pay for this effect; resolve it by hand");
        }
        const Target &paidFor = found.first();
        Server_Player *payer = paidFor.card ? paidFor.controller : paidFor.player;
        if (!payer) {
            return QStringLiteral("can't tell who may pay for this effect; resolve it by hand");
        }
        bool paid = false;
        if (!payer->getConceded()) {
            EffectPlanContext unlessContext;
            unlessContext.game = game;
            unlessContext.caster = caster;
            unlessContext.library = &library;
            unlessContext.spell = card;
            unlessContext.svars = &expandedSvars;
            unlessContext.readLibraryCards = &prompts.readLibraryCards;
            unlessContext.sourcePermanent = sourcePermanent;
            unlessContext.triggeredCard =
                card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventCard() : nullptr;
            unlessContext.triggeredSpell =
                card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventSpell() : nullptr;
            unlessContext.players = players;
            unlessContext.targetPlayer = paidFor.player;
            unlessContext.targetCard = paidFor.card;
            unlessContext.targetController = paidFor.controller;
            if (unless.hasPart) {
                // L1d: an amount named by an SVar (`DamageYou<X>`) is worked out now, from the read targets.
                const auto resolveAmount = [&](rules::CostPart &each) {
                    int amount = 0;
                    if (!rules::UnlessSpec::isVariableAmount(each)) {
                        return true;
                    }
                    if (!effectsupport::evalAmount(each.amountText, unlessContext, &amount)) {
                        return false;
                    }
                    each.amount = qMax(0, amount);
                    return true;
                };
                bool known = resolveAmount(unless.part);
                for (rules::CostPart &each : unless.extraParts) {
                    known = known && resolveAmount(each);
                }
                if (!known) {
                    return QStringLiteral("can't work out what the payer owes (UnlessCost$ %1); resolve it by hand")
                        .arg(withUnless.param(QStringLiteral("UnlessCost")).trimmed());
                }
            }
            rules::Cost owedCost;
            QString costText;
            bool owedFree = false;
            if (!unlessOwed(unless, withUnless.param(QStringLiteral("UnlessCost")).trimmed(), unlessContext, owedCost,
                            costText, owedFree)) {
                return QStringLiteral("can't work out what the payer owes (UnlessCost$ %1); resolve it by hand")
                    .arg(withUnless.param(QStringLiteral("UnlessCost")).trimmed());
            }
            const QString what = paidFor.card ? nameOf(paidFor.card) : payer->getPlayerName();
            PromptSpec spec;
            spec.kind = PromptSpec::UnlessPay;
            spec.responderId = payer->getPlayerId();
            if (withUnless.api == QLatin1String("Counter")) {
                spec.text = unless.switched
                                ? QStringLiteral("Pay %1 to have %2 countered (%3)?").arg(costText, what, nameOf(card))
                                : QStringLiteral("Pay %1, or %2 is countered (%3)?").arg(costText, what, nameOf(card));
            } else {
                spec.text =
                    unless.switched
                        ? QStringLiteral("Pay %1 to get the effect of %2 on %3?").arg(costText, nameOf(card), what)
                        : QStringLiteral("Pay %1, or the effect of %2 happens to %3?")
                              .arg(costText, nameOf(card), what);
            }
            spec.options = {{QStringLiteral("pay"), QStringLiteral("Pay %1").arg(costText)},
                            {QStringLiteral("decline"), QStringLiteral("Don't pay")}};
            QStringList keys;
            if (owedFree || (unless.hasPart && !unless.hasMana && unless.paymentLinks().isEmpty())) {
                keys = QStringList{QStringLiteral("pay")}; // nothing is owed: no question, the payer has paid
                owedFree = true;
            } else if (unless.hasPart && !unlessPartPayable(unless, library, payer, caster, sourcePermanent)) {
                keys = QStringList{QStringLiteral("decline")}; // L1c: they can't pay it (rule 118.3): nothing asked
            } else if (!ask(spec, keys)) {
                return prompts.refusal; // empty when cursor->needed holds the question to ask
            }
            paid = keys.first() == QLatin1String("pay");
            if (paid && unless.hasPart) {
                // L1c: the targeted payer's own sacrifices, picked by them, run as links after the planned ones so
                // the whole cost undoes with the effect.
                for (const rules::ScriptAbility &payment : unless.paymentLinks(payer->getPlayerId())) {
                    skippedTargetedBefore.append(false);
                    linkGates.append(payment);
                    supportedLinks.append(payment);
                }
            }
            if (paid && !owedFree) {
                if (!unlessPoolLeft.contains(payer->getPlayerId())) {
                    unlessPoolLeft.insert(payer->getPlayerId(), CostPayer::poolOf(payer));
                }
                rules::ManaPool &pool = unlessPoolLeft[payer->getPlayerId()];
                const rules::ManaPool spend = unlessPayment(owedCost, pool, unlessConv(payer, library));
                if (!spend.isEmpty()) {
                    for (int i = 0; i < rules::ManaPool::TypeCount; ++i) {
                        pool.at(i) -= spend.at(i);
                    }
                    unlessPayments.append({payer, spend});
                }
            }
        }
        if (unless.switched ? !paid : paid) {
            linkTargets[index].clear(); // the link is skipped like one whose targets all became illegal
            choiceResolvedToNoOp = true;
        }
        if (!unless.subsRunWhen(paid)) {
            // S3a2: UnlessResolveSubs$: the SubAbility$ links planned behind this link do not happen after this answer.
            for (const auto &[owner, first, count] : std::as_const(unlessSubRanges)) {
                for (int sub = first; owner == index && sub < first + count && sub < int(supportedLinks.size());
                     ++sub) {
                    const rules::ScriptAbility none = rules::ScriptAbility::parse(QStringLiteral("DB$ Nothing"));
                    supportedLinks[sub] = none;
                    linkGates[sub] = none;
                    linkTargets.remove(sub);
                    droppedSubIdx.append(sub);
                }
            }
        }
    }
    for (const int sub : std::as_const(droppedSubIdx)) {
        targetedIdx.removeAll(sub);
    }

    SegmentContext seg{game,
                       caster,
                       library,
                       card,
                       stack,
                       faceName,
                       face,
                       choice.face,
                       choice.script ? choice.script->alternateMode : QString(),
                       syntheticInitiativeOffer,
                       sourcePermanent,
                       firstLink,
                       players,
                       support,
                       fullReasons,
                       wardOffer,
                       wardedSpell,
                       auraSpell,
                       charmModeChosen,
                       typeCyclingOffer,
                       spellAscends,
                       readAheadChapter,
                       resolvedLimitPlayerId,
                       resolvedLimitZone,
                       resolvedLimitCardId,
                       resolvedLimitKey,
                       std::move(supportedLinks),
                       std::move(linkGates),
                       std::move(linkTargets),
                       std::move(skippedTargetedBefore),
                       std::move(droppedTargets),
                       std::move(branchTags),
                       std::move(repeatPass),
                       std::move(branchGates),
                       std::move(unlessPayments),
                       std::move(skippedWarnings)};
    seg.chosenPlayer = chosenPlayer;
    seg.playerWasChosen = playerWasChosen;
    seg.choiceResolvedToNoOp = choiceResolvedToNoOp;
    seg.fizzled = fizzled;
    seg.conditionLapsed = conditionLapsed;
    seg.remembered.cards = delayedCards;
    seg.remembered.produced = delayedRemembers;
    seg.remembered.amount = delayedAmount;
    // DR2j: the players and chosen cards a reflexive trigger carried, read by later links as `Remembered` /
    // `ChosenCard`.
    for (const int id : std::as_const(delayedPlayers)) {
        if (Server_Player *p = effecthandlers::findLivePlayer(game, id)) {
            seg.remembered.players.append(p);
        }
    }
    seg.remembered.playersProduced = !delayedPlayers.isEmpty();
    seg.remembered.chosen = delayedChosen;
    seg.remembered.chosenProduced = !delayedChosen.isEmpty();
    seg.definedRefusal = definedRefusal;
    seg.hasCursor = (cursor != nullptr);
    seg.retireOfferedEffect = retireOfferedEffect;
    evalScope.reset();
    return runResolveSegment(seg, ges, recordOut, warningOut, prompts);
}

namespace
{

QString runResolveSegment(SegmentContext &seg,
                          GameEventStorage &ges,
                          ResolveRecord *recordOut,
                          QString *warningOut,
                          PromptCursor &prompts)
{
    Server_Game *game = seg.game;
    Server_Player *caster = seg.caster;
    const rules::CardScriptLibrary &library = seg.library;
    std::optional<serverrules::BoardEvalScope> evalScope;
    evalScope.emplace(game, library);
    Server_Card *card = seg.card;
    Server_CardZone *stack = seg.stack;
    const QString &faceName = seg.faceName;
    const rules::CardFace &face = seg.face;
    const bool syntheticInitiativeOffer = seg.syntheticInitiativeOffer;
    Server_Card *sourcePermanent = seg.sourcePermanent;
    const rules::ScriptAbility &firstLink = seg.firstLink;
    const QList<Server_Player *> &players = seg.players;
    const rules::FaceSupport &support = seg.support;
    const QStringList &fullReasons = seg.fullReasons;
    const bool wardOffer = seg.wardOffer;
    Server_Card *wardedSpell = seg.wardedSpell;
    const bool auraSpell = seg.auraSpell;
    const bool charmModeChosen = seg.charmModeChosen;
    const bool spellAscends = seg.spellAscends;
    const int readAheadChapter = seg.readAheadChapter;
    const int resolvedLimitPlayerId = seg.resolvedLimitPlayerId;
    const QString &resolvedLimitZone = seg.resolvedLimitZone;
    const int resolvedLimitCardId = seg.resolvedLimitCardId;
    const int resolvedLimitKey = seg.resolvedLimitKey;
    const QList<rules::ScriptAbility> &supportedLinks = seg.supportedLinks;
    const QList<rules::ScriptAbility> &linkGates = seg.linkGates;
    const QHash<int, QList<Target>> &linkTargets = seg.linkTargets;
    QStringList droppedTargets = seg.droppedTargets;
    const QHash<int, BranchTag> &branchTags = seg.branchTags;
    const QHash<int, std::pair<int, int>> &repeatPass = seg.repeatPass;
    const QList<std::shared_ptr<guardedeffect::BranchGate>> &branchGates = seg.branchGates;
    const QList<std::pair<Server_Player *, rules::ManaPool>> &unlessPayments = seg.unlessPayments;
    const QList<bool> &skippedTargetedBefore = seg.skippedTargetedBefore;
    QStringList skippedWarnings = seg.skippedWarnings;

    Server_Player *chosenPlayer = seg.chosenPlayer;
    Server_Player *targetedController = seg.targetedController;
    Server_Player *targetedOwner = seg.targetedOwner;
    Target target = seg.latestTargets.isEmpty() ? Target() : seg.latestTargets.first();
    QList<Target> allTargets = seg.latestTargets;
    bool fizzled = seg.fizzled;
    const bool conditionLapsed = seg.conditionLapsed;
    bool choiceResolvedToNoOp = seg.choiceResolvedToNoOp;
    QString definedRefusal = seg.definedRefusal;
    RememberedCards *rememberedForPlayers = nullptr; // W23-6: set once the segment's remembered cards exist
    auto definedPlayers = [&](const QString &defined) {
        EffectPlanContext playersContext;
        playersContext.game = game;
        playersContext.caster = caster;
        playersContext.spell = card;
        playersContext.sourcePermanent = sourcePermanent;
        playersContext.players = players;
        playersContext.remembered = rememberedForPlayers;
        playersContext.chosenPlayer = chosenPlayer;
        playersContext.targetedController = targetedController;
        playersContext.targetedOwner = targetedOwner;
        playersContext.targetPlayer = target.player;
        playersContext.targetCard = target.card;
        playersContext.targetController = target.controller;
        for (const Target &each : allTargets) {
            playersContext.targets.append({each.player, each.card, each.controller});
        }
        QList<Server_Player *> result;
        const QString refusal =
            definedresolver::resolvePlayers(rules::PlayerSpec::parse(defined), playersContext, result);
        if (!refusal.isEmpty() && definedRefusal.isEmpty()) {
            definedRefusal = refusal;
        }
        return result;
    };
    // A4: every player the link's arrows name, in arrow order; false when one of the arrows names a card.
    auto targetedPlayers = [&allTargets](QList<Server_Player *> &out) {
        out.clear();
        for (const Target &each : allTargets) {
            if (!each.player) {
                return false;
            }
            out.append(each.player);
        }
        return true;
    };
    bool halted = false;
    auto ask = [&](const PromptSpec &spec, QStringList &keys) {
        if (prompts.ask(spec, keys)) {
            ++seg.answersUsed;
            if (!spec.options.isEmpty() && spec.kind != PromptSpec::Divide && spec.kind != PromptSpec::PickAmounts) {
                for (const QString &k : keys) {
                    const bool found = std::any_of(spec.options.cbegin(), spec.options.cend(),
                                                   [&](const PromptOption &o) { return o.key == k; });
                    if (!found) {
                        prompts.refusal = QStringLiteral("that choice is no longer on the table");
                        halted = true;
                        return false;
                    }
                }
            }
            return true;
        }
        halted = true;
        if (!seg.hasCursor && prompts.refusal.isEmpty()) {
            prompts.refusal = QStringLiteral("this spell needs a choice, which this command can't ask");
        }
        return false;
    };

    QList<Step> steps;
    QSet<const Server_Card *> leaving; // a card can only leave the battlefield once
    const auto leaveRunner = std::make_shared<std::function<void(const Step &)>>(); // set before the steps run
    QMap<Server_Card *, int> plannedDamage;
    QMap<Server_Card *, int> plannedPrevented;         // REPL-S4: damage the shields already stop in this plan
    QMap<Server_Player *, int> plannedPlayerPrevented; // the same for shields on players (card id -1)
    QMap<Server_Card *, int> plannedCounterLoss;       // F2-7: +1/+1 counters lost to prevented damage in this plan
    QList<Server_Card *> damageOrder;
    QMap<Server_Card *, Server_Player *> damageController;
    bool lethalPhase = false;
    QSet<const Server_Card *> regenerating;              // cards a shield saves in this resolve (once each)
    QList<Step> regenerateSteps;                         // run after the lethal pass
    QMap<std::pair<QString, int>, Step> redirectedSteps; // leaving cards a graveyard redirect sends elsewhere
    // F2-5: with @p mayAsk, a move that two replacement lines change in different ways asks the permanent's controller
    // which applies (before anything changes). Not when an earlier step of this resolve has already changed the board:
    // the lines judged now may not be the ones in force then, so it stays manual.
    auto leaveStep = [&](Server_Card *permanent, Server_Player *battlefield, Step &step, bool mayAsk) {
        if (leaving.contains(permanent)) {
            return QStringLiteral("%1 would leave the battlefield twice; resolve it by hand").arg(nameOf(permanent));
        }
        if (!lethalPhase && plannedDamage.contains(permanent)) {
            return QStringLiteral("%1 is damaged and would also leave the battlefield; resolve it by hand")
                .arg(nameOf(permanent));
        }
        Server_Player *owner = nullptr;
        const QString reason = findOwner(game, permanent, battlefield, owner);
        QList<std::shared_ptr<PlannedEffect>> followUp;
        const effectsupport::MoveFollowUpPlanner planFollowUp = [&](const effectsupport::MoveFollowUp &body) {
            return effecthandlers::planMoveBodyFollowUp(game, library, players, ask, body, battlefield, owner,
                                                        followUp);
        };
        effectsupport::MoveVerdict verdict =
            moveVerdict(library, players, permanent, battlefield, owner, QStringLiteral("Battlefield"),
                        forgeZone(step.destination), effectsupport::DiscardCause::Unknown, false, planFollowUp);
        if (verdict.blocker && mayAsk && reason.isEmpty() && steps.isEmpty() && !verdict.choices.isEmpty() &&
            step.destination == QLatin1String(ZoneNames::GRAVE)) {
            if (!effectsupport::askMoveChoice(verdict, permanent, battlefield->getPlayerId(), false, ask)) {
                return QStringLiteral("asking");
            }
            effectsupport::planMoveFollowUp(verdict, planFollowUp);
        }
        if (verdict.blocker) {
            return QStringLiteral("%1 changes where cards go; resolve it by hand").arg(nameOf(verdict.blocker));
        }
        if (reason.isEmpty()) {
            leaving.insert(permanent);
            if (verdict.redirector) {
                // An automated move to a graveyard that a replacement sends elsewhere: its own step per
                // destination, so the notice and the undo name where the cards actually went.
                const std::pair<QString, int> key{verdict.zone, verdict.libraryPosition};
                auto it = redirectedSteps.find(key);
                if (it == redirectedSteps.end()) {
                    Step redirected{Step::LeaveBattlefield, {}, 0};
                    redirected.destination = verdict.zone;
                    redirected.x = verdict.libraryPosition;
                    redirected.shuffle = verdict.shuffle;
                    redirected.redirector = verdict.redirector;
                    redirected.sacrificed = step.sacrificed;
                    redirected.exploiter = step.exploiter;
                    it = redirectedSteps.insert(key, redirected);
                } else if (step.sacrificed) {
                    it->sacrificed = true;
                }
                it->cards[{battlefield, owner}].append(permanent);
                it->followUps.append(followUp);
            } else {
                step.cards[{battlefield, owner}].append(permanent);
            }
        }
        return reason;
    };
    auto leave = [&](Server_Card *permanent, Server_Player *battlefield, Step &step) {
        return leaveStep(permanent, battlefield, step, false);
    };
    // The same, for the planners that stop for a question: they check `halted` after it and return prompts.refusal
    // (empty while the question waits for its answer).
    auto leaveAsking = [&](Server_Card *permanent, Server_Player *battlefield, Step &step) {
        return leaveStep(permanent, battlefield, step, true);
    };
    // Damage: creatures are marked (and, below, destroyed when it is lethal), planeswalkers and battles lose
    // their one loyalty or defense counter. Nothing in the chain moves the damaged cards before the end.
    // @p source: the permanent a link's DamageSource$ names, whose own keywords change the damage (null: the
    // spell/ability).
    auto damageRefusal = [&](const Server_Card *source = nullptr, bool sourceMine = true,
                             const QString &damageApi = {}) {
        QStringList sourceKeywords = face.keywords;
        if (!source) {
            // STACK-LIFELINK: an `AffectedZone$ Stack` static can give the spell Lifelink (or another banned keyword)
            // the printed face doesn't have; read it the same way, live.
            sourceKeywords.append(grantedStackKeywordsOf(game, library, card).keywords);
        }
        if (source) {
            const rules::CardFacts facts = serverrules::factsOf(library, source, sourceMine, false);
            if (!facts.keywordsKnown) {
                return QStringLiteral("can't tell what %1 does when it deals damage; resolve it by hand")
                    .arg(nameOf(source));
            }
            sourceKeywords = facts.keywords;
        }
        for (const QString &keyword : sourceKeywords) {
            const QString name = keyword.section(QLatin1Char(':'), 0, 0).trimmed();
            for (const QString &banned : {QStringLiteral("Lifelink"), QStringLiteral("Infect"),
                                          QStringLiteral("Wither"), QStringLiteral("Deathtouch")}) {
                if (name == banned) {
                    return QStringLiteral("this spell has %1; resolve it by hand").arg(banned);
                }
            }
        }
        if (const effectsupport::EventGateResult gate =
                effectsupport::eventGate(game, library, players, rules::ReplacementSpec::DamageEvent, nullptr, {}, {},
                                         true, true, nameOf(card), damageApi, QStringLiteral("resolve"));
            !gate.allowed()) {
            return gate.reason;
        }
        return QString();
    };
    // FX-PREVENT: damage a resolved Effect prevents is not planned; its notices go out when the steps run.
    Server_Card *effectDamageSource = card->isOfferedTrigger() ? sourcePermanent : card;
    int effectDamageSourceController = caster->getPlayerId();
    if (effectDamageSource && effectDamageSource != card) {
        auto *sourceOwner = effectDamageSource->getZone() ? effectDamageSource->getZone()->getPlayer() : nullptr;
        effectDamageSourceController = sourceOwner ? sourceOwner->getPlayerId() : -1;
    }
    QList<std::tuple<Server_Card *, int, QString>> effectPrevented;
    // RX1: a once-only Effect line is used up by the damage it prevents, in this resolve's steps; the Effects used up
    // already are not asked again, and a competing prevention is refused (the order is the player's to choose).
    QList<int> retiredEffects;
    QString effectRefusal;
    auto preventedByEffect = [&](Server_Player *victim, Server_Card *victimCard, int amount) {
        QString by;
        effectsupport::PreventingEffect once;
        once.spent = retiredEffects;
        if (!effectsupport::effectPreventsDamage(game, library, effectDamageSource, effectDamageSourceController,
                                                 victim, victimCard, amount, false, &by, &once)) {
            return false;
        }
        if (once.contested) {
            gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, {},
                              QStringLiteral("once-effect:order"), QStringLiteral("resolve"));
            effectRefusal = QStringLiteral("%1 and another prevention would both stop this damage; resolve it by "
                                           "hand")
                                .arg(by);
        } else if (once.effectId >= 0) {
            retiredEffects.append(once.effectId);
            Step retire{Step::Handler, {}, 0};
            retire.effect = std::make_shared<RetireEffectEffect>(game, once.effectId);
            steps.append(retire);
            if (once.gainLifePlayerId >= 0) {
                Step gain{Step::Handler, {}, 0};
                gain.effect = std::make_shared<GainPreventedLifeEffect>(game, once.gainLifePlayerId, amount);
                steps.append(gain);
            }
        }
        effectPrevented.append({victimCard, amount, by});
        return true;
    };
    // DAMAGE-AMOUNT: what is left of @p amount after face-up permanents' doubling and "prevent N" lines and the
    // victim's prevention shield. A prevented part gets its notice like an Effect's prevention; the doubling needs
    // none (the Step carries the final amount). F2-2: the shield is ordered with the other lines (it comes off before
    // any doubling), so the Prevent step for what it stops is planned here, not by the caller.
    // F2-7: @p keepShield leaves the shield out of it (the victim's controller chose to lose counters instead).
    auto replacedByPermanents = [&](Server_Player *victim, Server_Card *victimCard, int amount,
                                    bool keepShield = false) {
        int stopped = 0;
        int counters = 0;
        int shieldUsed = 0;
        QString by;
        QString counterType;
        const int shield =
            keepShield ? 0
                       : game->preventShieldOf(victim->getPlayerId(), victimCard ? victimCard->getId() : -1,
                                               effectDamageSource) -
                             (victimCard ? plannedPrevented.value(victimCard) : plannedPlayerPrevented.value(victim));
        const int result = effectsupport::replacedDamageAmount(
            game, library, effectDamageSource, effectDamageSourceController, victim, victimCard, amount, false,
            &stopped, &by, &counters, &counterType, shield, &shieldUsed);
        if (shieldUsed > 0) {
            (victimCard ? plannedPrevented[victimCard] : plannedPlayerPrevented[victim]) += shieldUsed;
            Step prevent{Step::Prevent, {}, shieldUsed};
            prevent.card = victimCard;
            prevent.controller = victim;
            prevent.source = effectDamageSource;
            steps.append(prevent);
        }
        if (stopped > 0) {
            effectPrevented.append({victimCard, stopped, by});
        }
        if (counters > 0 && victimCard) {
            // "Put that many counters on it instead": the victim's own line turns the damage into counters.
            // COUNTER-REPLACE: they are put on, so "that many plus one" / doubling lines apply (CR 614.5).
            const int landing = effectsupport::replacedCounterCount(library, players, victimCard, victim, counterType,
                                                                    counters, caster);
            Step put{Step::NamedCounter, {}, landing};
            put.card = victimCard;
            put.controller = victim;
            put.counterType = counterType == QLatin1String("+1/+1") ? QStringLiteral("P1P1") : QStringLiteral("M1M1");
            steps.append(put);
        }
        return result;
    };
    // Divided amounts (damage, counters): the caster splits @p total among the targets, at least 1 each, through a
    // DIVIDE prompt. One target takes it all without asking. False: the prompt is pending or refused (prompts.refusal).
    auto divideAmong = [&](const QList<Target> &hit, int total, const QString &what, QList<int> &split) {
        if (hit.size() == 1) {
            split.append(total);
        } else if (hit.size() > 1) {
            PromptSpec spec;
            spec.kind = PromptSpec::Divide;
            spec.min = 1; // the least any one target may get
            spec.max = total;
            spec.total = total;
            spec.text = QStringLiteral("Divide %1 %2 among the targets").arg(total).arg(what);
            for (int i = 0; i < hit.size(); ++i) {
                PromptOption o;
                o.suggested = total / hit.size() + (i < total % hit.size() ? 1 : 0);
                if (hit[i].card) {
                    o.key = QStringLiteral("c%1").arg(hit[i].card->getId());
                    o.label = hit[i].card->getName();
                    o.playerId = hit[i].controller ? hit[i].controller->getPlayerId() : -1;
                    o.zoneName = hit[i].zone.isEmpty() ? QString(ZoneNames::TABLE) : hit[i].zone;
                    o.cardId = hit[i].card->getId();
                } else {
                    o.key = QStringLiteral("p%1").arg(hit[i].player->getPlayerId());
                    o.label = hit[i].player->getPlayerName();
                    o.playerId = hit[i].player->getPlayerId();
                }
                spec.options.append(o);
            }
            QStringList amounts;
            if (!ask(spec, amounts)) {
                return false;
            }
            for (const QString &each : amounts) {
                split.append(each.toInt());
            }
        }
        return true;
    };
    QList<Server_Card *> damagedByLink; // DR2g: the permanents the current DealDamage / DamageAll link really damages
    auto damageCardDirect = [&](Server_Card *permanent, Server_Player *battlefield, int amount) {
        if (leaving.contains(permanent)) {
            return QStringLiteral("%1 would be damaged after leaving the battlefield; resolve it by hand")
                .arg(nameOf(permanent));
        }
        // FX-PREVENT: a resolved Effect that prevents all of this damage.
        if (amount > 0 && preventedByEffect(battlefield, permanent, amount)) {
            return effectRefusal;
        }
        // F2-7: "prevent that damage and remove a +1/+1 counter". Each link is its own damage event.
        damagecounters::Outcome removal;
        if (amount > 0) {
            removal = damagecounters::decide(game, library, battlefield, permanent,
                                             {{effectDamageSource, effectDamageSourceController, amount}}, false,
                                             game->preventShieldOf(battlefield->getPlayerId(), permanent->getId()) -
                                                 plannedPrevented.value(permanent),
                                             plannedCounterLoss.value(permanent), ask);
            if (!removal.refusal.isEmpty()) {
                return removal.refusal;
            }
            if (removal.asking) {
                return QStringLiteral("asking"); // `halted` is set; the callers return prompts.refusal
            }
        }
        amount = replacedByPermanents(battlefield, permanent, amount, removal.applies && !removal.useShield);
        if (removal.applies) {
            if (amount > 0 && !effectsupport::damageCantBePrevented(game, library, effectDamageSource,
                                                                    effectDamageSourceController, false)) {
                effectPrevented.append({permanent, amount, permanent->getName()});
                amount = 0;
            }
            if (removal.removed > 0) {
                Step lose{Step::NamedCounter, {}, -removal.removed};
                lose.card = permanent;
                lose.controller = battlefield;
                lose.counterType = QStringLiteral("P1P1");
                steps.append(lose);
                plannedCounterLoss[permanent] += removal.removed;
                if (permanent->getDamage() > 0 && !plannedDamage.contains(permanent)) {
                    // Damage it already has may be lethal without the counter.
                    plannedDamage.insert(permanent, 0);
                    damageOrder.append(permanent);
                    damageController.insert(permanent, battlefield);
                }
            }
        }
        // REPL-S4: prevention shields on the permanent were used above, ordered with the other lines.
        int counterId = 0;
        if (isCreature(library, permanent)) {
            if (amount > 0) {
                if (!plannedDamage.contains(permanent)) {
                    damageOrder.append(permanent);
                    damageController.insert(permanent, battlefield);
                }
                plannedDamage[permanent] += amount;
                if (!damagedByLink.contains(permanent)) {
                    damagedByLink.append(permanent);
                }
                Step step{Step::Damage, {}, amount};
                step.card = permanent;
                step.controller = battlefield;
                step.dealsDamage = true;
                steps.append(step);
            }
            return QString();
        }
        if (loyaltyCounterOf(library, permanent, counterId)) {
            if (amount > 0 && !damagedByLink.contains(permanent)) {
                damagedByLink.append(permanent);
            }
            Step step{Step::CardCounter, {}, amount};
            step.card = permanent;
            step.controller = battlefield;
            step.counterId = counterId;
            step.dealsDamage = true;
            steps.append(step);
            return QString();
        }
        const rules::CardFace *permanentFace =
            permanent->getFaceDown() ? nullptr : serverrules::printedFaceOf(library, permanent);
        if (permanentFace && (hasType(permanentFace, QStringLiteral("Planeswalker")) ||
                              hasType(permanentFace, QStringLiteral("Battle")))) {
            return QStringLiteral("%1 needs exactly one kind of counter to take damage; resolve it by hand")
                .arg(nameOf(permanent));
        }
        return QStringLiteral("%1 is not a creature, planeswalker or battle; resolve it by hand")
            .arg(nameOf(permanent));
    };
    // C3a: "damage that would be dealt to you is dealt to CARDNAME instead" is applied before anything else on the
    // victim; the holder then takes it like any other damage to a permanent.
    // RX3: a once-only Effect line that sent the damage elsewhere is used up in these steps; the damage is dealt to
    // the card or player it names (what else changes it there was ruled out by damageRedirect).
    auto dealRedirected = [&](const effectsupport::DamageRedirect &redirect, int amount) {
        if (redirect.effectId >= 0) {
            retiredEffects.append(redirect.effectId);
            Step retire{Step::Handler, {}, 0};
            retire.effect = std::make_shared<RetireEffectEffect>(game, redirect.effectId);
            steps.append(retire);
        }
        if (redirect.holder) {
            return damageCardDirect(redirect.holder, redirect.holderController, amount);
        }
        if (!redirect.player->hasLifeCounter()) {
            return QStringLiteral("%1 has no life counter").arg(redirect.player->getPlayerName());
        }
        Step hurt{Step::Life, {redirect.player}, -amount};
        hurt.dealsDamage = true;
        steps.append(hurt);
        return QString();
    };
    auto damageCard = [&](Server_Card *permanent, Server_Player *battlefield, int amount) {
        if (amount > 0) {
            const effectsupport::DamageRedirect redirect =
                effectsupport::damageRedirect(game, library, effectDamageSource, effectDamageSourceController,
                                              battlefield, permanent, amount, false, retiredEffects);
            if (!redirect.refusal.isEmpty()) {
                return redirect.refusal;
            }
            if (redirect.applies()) {
                return dealRedirected(redirect, amount);
            }
        }
        return damageCardDirect(permanent, battlefield, amount);
    };
    int tokensPlanned = 0;
    int nextTokenGroup =
        seg.nextTokenGroup; // TOKEN-ATEOT: ids of the token groups a RememberTokens link files its tokens under
    QList<rules::CardFacts> plannedTokenFacts; // one per token the Token links so far plan (see EffectPlanContext)
    int supportedEffects = seg.supportedEffects;
    bool spellPlaced = false; // a handler moves the spell itself (EffectPlan::placesSpell)
    QString firstUnmodelledReason;
    // Picks are asked against the board/hands as they stand at the start of this segment (prior resumed segments
    // have already committed).
    QString handChangedBy;
    QString boardChangedBy;
    EffectPlanContext handlerContext;
    handlerContext.game = game;
    handlerContext.caster = caster;
    handlerContext.library = &library;
    handlerContext.spell = card;
    handlerContext.svars = &face.svars;
    handlerContext.readLibraryCards = &prompts.readLibraryCards;
    handlerContext.sourcePermanent = sourcePermanent;
    handlerContext.plannedAscend = spellAscends;
    handlerContext.triggeredCard = card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventCard() : nullptr;
    handlerContext.triggeredSpell = card->isOfferedTrigger() && !wardOffer ? card->getOfferedEventSpell() : nullptr;
    handlerContext.players = players;
    handlerContext.definedPlayers = definedPlayers;
    handlerContext.targetPlayer = target.player;
    handlerContext.targetCard = target.card;
    handlerContext.targetController = target.controller;
    handlerContext.targetZone = target.zone;
    handlerContext.arrows = arrowsFrom(caster, card);
    for (const Target &each : allTargets) {
        handlerContext.targets.append({each.player, each.card, each.controller});
    }
    handlerContext.isLeaving = [&leaving](const Server_Card *c) { return leaving.contains(c); };
    handlerContext.markLeaving = [&leaving](const Server_Card *c) { leaving.insert(c); };
    handlerContext.isDamaged = [&plannedDamage](const Server_Card *c) {
        return plannedDamage.contains(const_cast<Server_Card *>(c));
    };
    // A creature a handler damages joins the lethal-damage pass at the end, like one DealDamage hit.
    handlerContext.markDamaged = [&plannedDamage, &damageOrder, &damageController](Server_Card *c, int amount) {
        if (!plannedDamage.contains(c)) {
            if (auto *battlefield = qobject_cast<Server_Player *>(c->getZone() ? c->getZone()->getPlayer() : nullptr)) {
                damageOrder.append(c);
                damageController.insert(c, battlefield);
            }
        }
        plannedDamage[c] += amount;
    };
    bool shownDraw = false; // a hand pick offered a planned draw: later questions of this plan keep it revealed
    handlerContext.ask = [&](const PromptSpec &spec, QStringList &keys) {
        if (ask(spec, keys)) {
            return true;
        }
        prompts.revealsDraw = shownDraw && prompts.needed.valid;
        return false;
    };
    handlerContext.askRevealingDraw = [&](const PromptSpec &spec, QStringList &keys) {
        if (prompts.truncateAtReveal && prompts.wouldAsk()) {
            prompts.truncated = true; // the caster never answered: keep the draw, leave the rest to the players
            halted = true;
            return false;
        }
        shownDraw = true;
        return handlerContext.ask(spec, keys);
    };
    // F1-5: the steps of a Branch's true arm are invisible to the planning of its false arm (only one of them runs).
    int hiddenFrom = -1;
    int hiddenTo = -1;
    // TARGET-DAMAGE-SOURCE: +1/+1 and -1/-1 counters the chain plans to put on a card change the power an amount reads.
    handlerContext.plannedPowerDelta = [&steps, &hiddenFrom, &hiddenTo](const Server_Card *c) {
        int delta = 0;
        for (int i = 0; i < int(steps.size()); ++i) {
            const Step &s = steps.at(i);
            if (i >= hiddenFrom && i < hiddenTo) {
                continue;
            }
            if (s.kind == Step::NamedCounter && s.card == c) {
                const QString type = s.counterType.toUpper();
                delta += type == QLatin1String("P1P1") ? s.amount : type == QLatin1String("M1M1") ? -s.amount : 0;
            }
        }
        return delta;
    };
    handlerContext.plannedSourceCounters = [&steps, &hiddenFrom, &hiddenTo, sourcePermanent]() {
        QMap<QString, int> planned;
        for (int i = 0; i < int(steps.size()); ++i) {
            const Step &s = steps.at(i);
            if (i >= hiddenFrom && i < hiddenTo) {
                continue;
            }
            if (s.kind == Step::NamedCounter && s.card && s.card == sourcePermanent) {
                planned[s.counterType.toUpper()] += s.amount;
            }
        }
        return planned;
    };
    RememberedCards remembered = seg.remembered; // planning-time / segment-local; serialized by ID across pauses
    handlerContext.remembered = &remembered;
    rememberedForPlayers = &remembered;
    // Q1b: the resolve's memory for `shares...With Remembered|Sacrificed|Discarded|TriggeredCards|TriggeredAttacker`.
    // The scope turns off the facts fast path, so it is opened only when the chain can name one of those references
    // (the lists are held by pointer and grow as links are planned, so factsOf reads them live).
    const auto usesResolveRefs = [&]() {
        static const char *const words[] = {"Remembered", "Sacrificed",     "Discarded",
                                            "Exiled",     "TriggeredCards", "TriggeredAttacker"};
        const auto namesOne = [](const QString &text) {
            for (const char *word : words) {
                if (text.contains(QLatin1String(word))) {
                    return true;
                }
            }
            return false;
        };
        for (auto it = face.svars.cbegin(); it != face.svars.cend(); ++it) {
            if (namesOne(it.value())) {
                return true;
            }
        }
        for (const rules::ScriptAbility &link : supportedLinks) {
            for (const auto &param : link.params) {
                if (namesOne(param.second)) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto &paidSacrificed = card->getPaidSacrificed();
    const auto &paidDiscarded = card->getPaidDiscarded();
    std::optional<serverrules::RefCardsScope> sharesRefs;
    if (paidSacrificed || paidDiscarded || usesResolveRefs()) {
        sharesRefs.emplace(nullptr, false, nullptr, false, &remembered.cards,
                           paidSacrificed ? &*paidSacrificed : nullptr, paidDiscarded ? &*paidDiscarded : nullptr,
                           nullptr);
    }
    handlerContext.chosenPlayer = chosenPlayer;
    handlerContext.targetedController = targetedController;
    handlerContext.targetedOwner = targetedOwner;
    handlerContext.tokensPlanned = &tokensPlanned;
    handlerContext.nextTokenGroup = &nextTokenGroup;
    handlerContext.plannedTokenFacts = &plannedTokenFacts;
    QHash<const Server_Player *, int>
        milledSoFar; // cards earlier Mill and Draw links of this plan take off each library
    // PROMPT-AFTER: the cards earlier Draw links of this plan will put into each hand, in draw order, so a later
    // Discard can ask about them before anything has moved (the library's top cards are known to the server).
    QHash<const Server_Player *, QList<Server_Card *>> plannedDrawn;
    QSet<const Server_Player *> libraryBodyRan; // C1-6: players whose draw an earlier body replaced (see Dig)
    handlerContext.plannedDrawn = &plannedDrawn;
    // RESOLVER-SPLIT: what the Pump and Discard/Sacrifice plan arms (effects/*_arm.cpp) read and change.
    const std::function<QList<Server_Player *>(const QString &)> definedPlayersFn = definedPlayers;
    const std::function<bool(const PromptSpec &, QStringList &)> askFn = ask;
    const std::function<QString(Server_Card *, Server_Player *, Step &)> leaveFn = leave;
    resolvearms::PlanArmContext armContext{
        library,           card,    caster,           sourcePermanent,  players,
        handlerContext,    target,  allTargets,       definedPlayersFn, askFn,
        leaveFn,           prompts, remembered,       plannedDrawn,     tokensPlanned,
        plannedTokenFacts, steps,   supportedEffects, skippedWarnings};
    bool spellSelfExile = seg.spellSelfExile;              // an `Origin$ Stack | Destination$ Exile` link
    rules::ZoneMoveSpec exileCounters = seg.exileCounters; // CHANGEZONE-V3: its WithCounters* (Arc Blade)
    bool handChangedByOther = false;
    bool nonDrawStepPlanned = false;
    bool nonLifeStepPlanned = false;
    for (const auto &payment : unlessPayments) {
        Step step{Step::Handler, {}, 0};
        step.effect = std::make_shared<UnlessPaymentEffect>(payment.first, payment.second);
        steps.append(step);
    }
    // TARGET-DAMAGE-SOURCE: the targets of the latest targeted link, and of the one before it.
    QList<Target> latestTargets = seg.latestTargets;
    QList<Target> parentTargets = seg.parentTargets;
    // F1-5: a built-in link planned as if it will run, whose condition is read when its steps are reached: the steps it
    // appended from `from` on get the guard (and the amount read late) once the link is planned.
    struct PendingGuard
    {
        int from = -1;
        guardedeffect::Reader reader;
        QString label;
        guardedeffect::AmountReader late;
    } pendingGuard;
    const auto flushGuard = [&]() {
        if (pendingGuard.from >= 0) {
            for (int i = pendingGuard.from; i < int(steps.size()); ++i) {
                steps[i].guard = pendingGuard.reader;
                steps[i].guardLabel = pendingGuard.label;
                const Step::Kind kind = steps.at(i).kind;
                if (pendingGuard.late &&
                    (kind == Step::Draw || kind == Step::Life || kind == Step::Mill || kind == Step::NamedCounter)) {
                    steps[i].lateAmount = pendingGuard.late;
                }
            }
        }
        pendingGuard = PendingGuard();
    };
    // F1-5: planning state a Branch's arms must not share (only one runs), and where each arm's steps are.
    struct ArmSnapshot
    {
        QSet<const Server_Card *> leaving;
        QMap<Server_Card *, int> plannedDamage;
        QHash<const Server_Player *, int> milledSoFar;
        QHash<const Server_Player *, QList<Server_Card *>> plannedDrawn;
        int tokensPlanned = 0;
        QList<rules::CardFacts> plannedTokenFacts;
    };
    std::optional<ArmSnapshot> armSnapshot;
    int armGroup = -1;
    bool armIsTrue = true;
    int armTrueStart = 0;
    const auto restoreArmState = [&]() {
        leaving = armSnapshot->leaving;
        plannedDamage = armSnapshot->plannedDamage;
        milledSoFar = armSnapshot->milledSoFar;
        plannedDrawn = armSnapshot->plannedDrawn;
        tokensPlanned = armSnapshot->tokensPlanned;
        plannedTokenFacts = armSnapshot->plannedTokenFacts;
    };
    int pausedAtLink = -1;
    bool gateMeasuredAtPause = false; // P1a: the paused link's gate was read when the pause was planned
    QString pauseApiName;
    QList<int> linkStarts; // where each link's steps begin
    const bool allowPause = prompts.canPause && skippedWarnings.isEmpty() && branchTags.isEmpty() &&
                            !(card->isOfferedTrigger() && card->getOfferedTrigger() == rules::kImmediateTriggerOffer) &&
                            pausableChain(face, firstLink, supportedLinks);
    // The passes of one RepeatEach that only make tokens enter as one batch (CR 616.1: they are one event), so their
    // enter plans wait here and commit together once the last pass has made its tokens.
    QList<EnterPlan> deferredTokenPlans;
    int deferredCreateSteps = 0;
    int deferredTokenGroup = -1;
    const auto flushDeferredTokens = [&]() {
        if (deferredTokenPlans.isEmpty()) {
            return;
        }
        Step commitStep{Step::Handler, {}, 0};
        commitStep.effect = std::make_shared<CommitTokenEnterEffect>(game, &library, deferredCreateSteps,
                                                                     std::move(deferredTokenPlans));
        steps.append(commitStep);
        deferredTokenPlans.clear();
        deferredCreateSteps = 0;
        deferredTokenGroup = -1;
    };
    const auto onlyMakesTokens = [&](int group) {
        for (auto it = repeatPass.cbegin(); it != repeatPass.cend(); ++it) {
            if (it.value().first == group && supportedLinks.at(it.key()).api != QLatin1String("Token")) {
                return false;
            }
        }
        return true;
    };
    // Replaces the marker link at @p marker with @p spliced, moving every index-keyed table after it. @p passOf tags
    // the spliced links with their RepeatEach pass (null: untagged, as the Repeat passes are).
    const auto spliceAt = [&](int marker, const QList<rules::ScriptAbility> &spliced, const QList<int> *passOf,
                              int group) {
        const int shift = int(spliced.size()) - 1;
        const auto moved = [&](int index) { return index > marker ? index + shift : index; };
        QHash<int, QList<Target>> newTargets;
        for (auto it = seg.linkTargets.cbegin(); it != seg.linkTargets.cend(); ++it) {
            newTargets.insert(moved(it.key()), it.value());
        }
        QHash<int, BranchTag> newBranch;
        for (auto it = seg.branchTags.cbegin(); it != seg.branchTags.cend(); ++it) {
            newBranch.insert(moved(it.key()), it.value());
        }
        QHash<int, std::pair<int, int>> newPass;
        for (auto it = seg.repeatPass.cbegin(); it != seg.repeatPass.cend(); ++it) {
            newPass.insert(moved(it.key()), it.value());
        }
        const auto markerBranch = seg.branchTags.constFind(marker);
        const bool skippedBefore = seg.skippedTargetedBefore.at(marker);
        for (int i = 0; i < spliced.size(); ++i) {
            if (passOf) {
                newPass.insert(marker + i, {group, passOf->at(i)});
            }
            if (markerBranch != seg.branchTags.constEnd()) {
                newBranch.insert(marker + i, markerBranch.value()); // a marker inside a Branch arm stays in it
            }
        }
        seg.linkTargets = newTargets;
        seg.branchTags = newBranch;
        seg.repeatPass = newPass;
        seg.supportedLinks.removeAt(marker);
        seg.linkGates.removeAt(marker);
        seg.skippedTargetedBefore.removeAt(marker);
        for (int i = 0; i < spliced.size(); ++i) {
            seg.supportedLinks.insert(marker + i, spliced.at(i));
            seg.linkGates.insert(marker + i, spliced.at(i));
            seg.skippedTargetedBefore.insert(marker + i, skippedBefore);
        }
    };
    for (int linkIndex = seg.startLinkIndex; linkIndex < supportedLinks.size(); ++linkIndex) {
        if (supportedLinks.at(linkIndex).api == QLatin1String("Repeat")) {
            // RP1: the marker of a Repeat with a stop param. The first pass is planned ahead of it, so the planned
            // state is measured now: another pass (and the marker again) is spliced in, or the marker is dropped.
            const rules::ScriptAbility markerLink = supportedLinks.at(linkIndex);
            const int passes = markerLink.param(QStringLiteral("__RepeatPass")).toInt();
            const int links = markerLink.param(QStringLiteral("__RepeatLinks")).toInt();
            QString why;
            effectsupport::RepeatVerdict verdict = effectsupport::RepeatVerdict::Refuse;
            if (passes > 0) {
                verdict = effectsupport::repeatVerdict(markerLink, handlerContext, passes, &why);
            } else {
                why = QStringLiteral("repeat:Repeat.unspliced");
            }
            QList<rules::ScriptAbility> spliced;
            if (verdict == effectsupport::RepeatVerdict::Again) {
                for (QString key = markerLink.param(QStringLiteral("RepeatSubAbility")).trimmed(); !key.isEmpty();) {
                    const rules::ScriptAbility one = rules::ScriptAbility::parse(face.svars.value(key));
                    spliced.append(one);
                    key = one.param(QStringLiteral("SubAbility")).trimmed();
                }
                if (links + spliced.size() > 64) {
                    verdict = effectsupport::RepeatVerdict::Refuse;
                    why = QStringLiteral("repeat:Repeat.too-many");
                } else {
                    rules::ScriptAbility again = markerLink;
                    for (auto &pair : again.params) {
                        if (pair.first == QLatin1String("__RepeatPass")) {
                            pair.second = QString::number(passes + 1);
                        } else if (pair.first == QLatin1String("__RepeatLinks")) {
                            pair.second = QString::number(links + spliced.size());
                        }
                    }
                    spliced.append(again);
                }
            }
            if (verdict == effectsupport::RepeatVerdict::Refuse) {
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {},
                                  QStringLiteral("Repeat"), why, QStringLiteral("resolve"));
                return why == QLatin1String("repeat:Repeat.too-many")
                           ? QStringLiteral("this repeats too many effects to plan; resolve it by hand")
                           : QStringLiteral("when this effect stops repeating can't be worked out before it runs; "
                                            "resolve it by hand");
            }
            spliceAt(linkIndex, spliced, nullptr, 0);
            --linkIndex; // the loop's ++ lands on the first spliced link (or on what followed a dropped marker)
            continue;
        }
        if (supportedLinks.at(linkIndex).api == QLatin1String("RepeatEach")) {
            // REPEAT-REMEMBERED: a RepeatEach over `DefinedCards$ Remembered | DirectRemembered` was left as a marker
            // (see the splice before planning). The cards the earlier links remembered are known now, while those
            // links are planned but not yet run: the marker becomes one pass of its chain per card, and the loop
            // carries on at the first spliced link. Every index-keyed table after the marker moves with it.
            const rules::RepeatEachPlan plan = rules::RepeatEachPlan::parse(supportedLinks.at(linkIndex), face.svars);
            const auto refuseRepeat = [&](const QString &key, const QString &why) {
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {},
                                  QStringLiteral("RepeatEach"), key, QStringLiteral("resolve"));
                return why;
            };
            if (!plan.deferred || !plan.fromRemembered) {
                return refuseRepeat(QStringLiteral("repeat:RepeatEach.unspliced"),
                                    QStringLiteral("this repeated effect can't be planned; resolve it by hand"));
            }
            QString blocker = remembered.pendingTokenGroups.isEmpty()
                                  ? effectsupport::rememberedRepeatBlocker(supportedLinks, linkIndex, remembered.cards)
                                  : QStringLiteral("repeat:RepeatEach.remembered-tokens");
            if (!blocker.isEmpty()) {
                return refuseRepeat(blocker, QStringLiteral("the cards this effect repeats for can't be worked out "
                                                            "before the earlier effects run; resolve it by hand"));
            }
            QList<rules::ScriptAbility> spliced;
            QList<int> passOf; // for each spliced link, its pass
            int pass = 0;
            for (Server_Card *each : remembered.cards) {
                for (const rules::ScriptAbility &eachLink :
                     plan.instantiateCard(each->getZone()->getPlayer()->getPlayerId())) {
                    spliced.append(eachLink);
                    passOf.append(pass);
                }
                ++pass;
            }
            if (spliced.size() > 64) {
                return refuseRepeat(QStringLiteral("repeat:RepeatEach.too-many"),
                                    QStringLiteral("this repeats too many effects to plan; resolve it by hand"));
            }
            int group = 0;
            for (auto it = seg.repeatPass.cbegin(); it != seg.repeatPass.cend(); ++it) {
                group = qMax(group, it.value().first + 1);
            }
            spliceAt(linkIndex, spliced, &passOf, group);
            --linkIndex; // the loop's ++ lands on the first spliced link (or on what followed an empty marker)
            continue;
        }
        if (const auto grp = repeatPass.constFind(linkIndex);
            deferredTokenGroup >= 0 && (grp == repeatPass.constEnd() || grp->first != deferredTokenGroup)) {
            flushDeferredTokens();
        }
        flushGuard();
        linkStarts.append(int(steps.size()));
        {
            const auto tagIt = branchTags.constFind(linkIndex);
            const int group = tagIt == branchTags.constEnd() ? -1 : tagIt->group;
            if (armGroup != -1 && group != armGroup) {
                restoreArmState(); // after the Branch: planned as before it (what follows is neutral)
                hiddenFrom = hiddenTo = -1;
                armGroup = -1;
            }
            if (group != -1) {
                if (armGroup != group) {
                    armGroup = group;
                    armSnapshot = ArmSnapshot{leaving,      plannedDamage, milledSoFar,
                                              plannedDrawn, tokensPlanned, plannedTokenFacts};
                    armIsTrue = tagIt->trueArm;
                    armTrueStart = int(steps.size());
                } else if (armIsTrue && !tagIt->trueArm) {
                    restoreArmState(); // the false arm starts from the board as the Branch found it
                    hiddenFrom = armTrueStart;
                    hiddenTo = int(steps.size());
                    armIsTrue = false;
                }
            }
        }
        if (fizzled) {
            break; // every target was illegal: the spell does nothing
        }
        if (!definedRefusal.isEmpty()) {
            return definedRefusal;
        }
        const rules::ScriptAbility &link = supportedLinks.at(linkIndex);
        const QString api = link.api;
        const int stepsBeforeLink = int(steps.size());
        if (!steps.isEmpty()) {
            for (const Step &s : steps) {
                if (s.kind != Step::Draw) {
                    nonDrawStepPlanned = true;
                }
                if (s.kind != Step::Life) {
                    nonLifeStepPlanned = true;
                }
                if (nonDrawStepPlanned && nonLifeStepPlanned) {
                    break;
                }
            }
        }
        const bool isNoOpLink = api == QLatin1String("Nothing") || api == QLatin1String("DamageResolve") ||
                                api == QLatin1String("Cleanup") || link.isSpellSelfExile();
        if (!steps.isEmpty() && allowPause && !isNoOpLink) {
            const QString definedParam = link.param(QStringLiteral("Defined"), QStringLiteral("You")).trimmed();
            const bool targetedLink = link.has(QStringLiteral("ValidTgts"));
            const bool hasGate = link.has(QStringLiteral("ConditionCheckSVar")) ||
                                 rules::LinkGate::parse(linkGates.at(linkIndex)).present;
            bool shouldPause = false;
            if (api == QLatin1String("Scry") || api == QLatin1String("Surveil")) {
                shouldPause = hasGate || !handChangedBy.isEmpty() || !boardChangedBy.isEmpty() ||
                              !milledSoFar.isEmpty() || nonLifeStepPlanned;
            } else if (api == QLatin1String("Connive") && link.has(QStringLiteral("ConniveStage"))) {
                shouldPause =
                    true; // CY3: the discard half of a connive whose draw was replaced, asked on the live hand
            } else if ((api == QLatin1String("Discard") || api == QLatin1String("Sacrifice")) &&
                       rules::pausedPick(link, &face.svars)) {
                if (api == QLatin1String("Discard")) {
                    shouldPause = handChangedByOther || !boardChangedBy.isEmpty() || hasGate || nonDrawStepPlanned;
                } else {
                    shouldPause = true;
                }
                if (shouldPause && !targetedLink && !hasGate) {
                    // Temporarily inspect players using the latest target context if this link has no targets of its
                    // own.
                    const QList<Target> savedParent = parentTargets;
                    Server_Player *savedCtrl = targetedController;
                    Server_Player *savedOwn = targetedOwner;
                    if (!link.has(QStringLiteral("ValidTgts"))) {
                        parentTargets = latestTargets;
                    }
                    const QString prevRefusal = definedRefusal;
                    const QList<Server_Player *> preview = definedPlayers(definedParam);
                    if (definedRefusal == prevRefusal && preview.isEmpty()) {
                        shouldPause = false;
                        parentTargets = savedParent;
                        targetedController = savedCtrl;
                        targetedOwner = savedOwn;
                        ++supportedEffects;
                        continue;
                    } else {
                        definedRefusal = prevRefusal;
                    }
                    parentTargets = savedParent;
                    targetedController = savedCtrl;
                    targetedOwner = savedOwn;
                }
            }
            if (api == QLatin1String("WinsGame") && hasGate) {
                // C1-5: "draw seven, then if your library has no cards in it, you win": the gate is read after the
                // earlier steps ran, so the concede question is only planned (and asked) when the game really ends.
                shouldPause = true;
            }
            // P1a: a gate on the chain's own target behind an earlier move can't be read when the paused link is
            // reached (the target has left: CR 608.2h). The earlier links are only planned here, so the target is still
            // as it was: measure the gate now, skip the link if it fails, and save the link without its gate otherwise.
            // Only the first segment does this; a resumed one reads the board after earlier links ran and keeps
            // refusing.
            if (shouldPause && !seg.isResume && !targetedLink) {
                const rules::LinkGate pauseGate = rules::LinkGate::parse(linkGates.at(linkIndex));
                if (pauseGate.present && !pauseGate.onBattlefield && !pauseGate.parentTarget &&
                    pauseGate.defined.kind == rules::DefinedSpec::Kind::Targeted) {
                    const QString now = linkgate::check(linkGates, linkIndex, handlerContext);
                    if (now == linkgate::skip()) {
                        // The gate fails as measured now: skip the link here. Never leave it to the reach-time check,
                        // which would read the target after the earlier move (CR 608.2h).
                        ++supportedEffects;
                        continue;
                    } else if (!now.isEmpty()) {
                        return now;
                    } else {
                        gateMeasuredAtPause = true;
                    }
                }
            }
            if (shouldPause) {
                pausedAtLink = linkIndex;
                pauseApiName = api;
                break;
            }
        }
        if (!link.has(QStringLiteral("ValidTgts"))) {
            parentTargets = latestTargets; // an untargeted link's parent is the latest targeted link
        }
        if (link.has(QStringLiteral("ValidTgts"))) {
            // TGT-LINKS: this link acts on its own targets; one with none left does nothing.
            allTargets = linkTargets.value(linkIndex);
            parentTargets = latestTargets;
            latestTargets = allTargets;
            target = allTargets.isEmpty() ? Target() : allTargets.first();
            targetedController =
                allTargets.size() == 1 ? (target.controller ? target.controller : target.player) : nullptr;
            handlerContext.targetedController = targetedController;
            // The owner is read now, before an earlier link moves the card (a permanent shuffled into its owner's
            // library).
            targetedOwner = nullptr;
            if (allTargets.size() == 1 && target.card && target.controller) {
                Server_Player *owner = nullptr;
                if (findOwner(game, target.card, target.controller, owner).isEmpty()) {
                    targetedOwner = owner;
                }
            }
            handlerContext.targetedOwner = targetedOwner;
            handlerContext.targetPlayer = target.player;
            handlerContext.targetCard = target.card;
            handlerContext.targetController = target.controller;
            handlerContext.targetZone = target.zone;
            handlerContext.targets.clear();
            for (const Target &each : allTargets) {
                handlerContext.targets.append({each.player, each.card, each.controller});
            }
            if (allTargets.isEmpty()) {
                choiceResolvedToNoOp = true; // an amount that worked out to no targets: a resolution that does nothing
                continue;
            }
        }
        // TARGET-DAMAGE-SOURCE: the parent's one card target, for ParentTargeted$CardPower; none when the parent took
        // another number of targets or a player.
        handlerContext.parentTargetCard = parentTargets.size() == 1 ? parentTargets.first().card : nullptr;
        handlerContext.parentTargetController = parentTargets.size() == 1 ? parentTargets.first().controller : nullptr;
        handlerContext.parentTargets.clear(); // API-SMALL-2: all of the parent link's targets (EachDamage)
        for (const Target &each : parentTargets) {
            handlerContext.parentTargets.append({each.player, each.card, each.controller});
        }
        const rules::EffectCheck *registeredCheck = rules::EffectRegistry::instance().find(api);
        // A1: Destroy and DealDamage with neither ValidTgts$ nor Defined$ act on the effect's own permanent (Defined$
        // Self); every other effect still reads a missing Defined$ as You.
        QString defined =
            link.param(QStringLiteral("Defined"),
                       (api == QLatin1String("Destroy") || api == QLatin1String("DealDamage")) ? QStringLiteral("Self")
                                                                                               : QStringLiteral("You"))
                .trimmed();
        if (defined == QLatin1String("ParentTarget") && rules::playerDefinedApis().contains(api)) {
            defined = QStringLiteral("Targeted"); // H10a/DR2c: the lone targeting parent is the chain's target
        }
        const bool targeted = link.has(QStringLiteral("ValidTgts"));
        if (api == QLatin1String("Nothing")) {
            choiceResolvedToNoOp = true;
            continue; // an explicit no-op link
        }
        if (api == QLatin1String("DamageResolve")) {
            continue; // DAMAGE-MAP: damage was already dealt link by link inside this resolve
        }
        if (api == QLatin1String("Cleanup")) {
            if (link.param(QStringLiteral("ClearRemembered")).trimmed() == QLatin1String("True")) {
                remembered.cleared = true;
                remembered.cards.clear();
                remembered.amount.reset();
                remembered.produced = false;
                remembered.pendingTokenGroups.clear();
                remembered.highestDiscarded = -1;
            }
            if (link.param(QStringLiteral("ClearImprinted")).trimmed() == QLatin1String("True")) {
                remembered.imprinted.clear(); // RP1: a Repeat pass that starts clean
            }
            continue;
        }
        // F1-3: a registered family's condition behind an earlier effect is read when its step runs (GuardedEffect).
        bool guardCheckSvar = false;
        bool guardGate = false;
        bool expectedToFail = false; // the guarded condition reads false now: its step must ask nothing
        // F1-5: a link of a Branch arm whose condition is measured once for both arms (guardedeffect::BranchGate).
        guardedeffect::Reader armGuard;
        if (const auto tagIt = branchTags.constFind(linkIndex); tagIt != branchTags.constEnd()) {
            const std::shared_ptr<guardedeffect::BranchGate> &gate = branchGates.at(tagIt->group);
            if (!guardedeffect::canGuardArm(link, &face.svars)) {
                return QStringLiteral(
                           "this condition depends on what the spell did first (branch:after-%1); resolve it "
                           "by hand")
                    .arg(api.toLower());
            }
            for (int later = linkIndex + 1; later < supportedLinks.size(); ++later) {
                if (!branchTags.contains(later) && !rules::linkfacts::Writes::isNeutral(supportedLinks.at(later).api)) {
                    return QStringLiteral("this condition depends on what the spell did first (branch:after-%1); "
                                          "resolve it by hand")
                        .arg(api.toLower());
                }
            }
            if (!gate->reader) {
                rules::ScriptAbility probe = link;
                probe.params.clear();
                probe.params.append({QStringLiteral("ConditionCheckSVar"), gate->check});
                probe.params.append({QStringLiteral("ConditionSVarCompare"), gate->compare});
                gate->reader = guardedeffect::checkSvarReader(probe, handlerContext);
            }
            armGuard = guardedeffect::armReader(gate, tagIt->trueArm);
        }
        if (link.has(QStringLiteral("ConditionCheckSVar"))) {
            rules::ConditionCompare cmp; // Forge default: GE 1
            if (link.has(QStringLiteral("ConditionSVarCompare")) &&
                !rules::ConditionCompare::parse(link.param(QStringLiteral("ConditionSVarCompare")), cmp)) {
                return QStringLiteral("this effect has a condition the server can't read; resolve it by hand");
            }
            int left = 0;
            if (!guardedeffect::conditionAmount(link, handlerContext, &left)) {
                return QStringLiteral("this effect's condition can't be counted; resolve it by hand");
            }
            int right = cmp.value;
            if (!cmp.operandSVar.isEmpty() && !effectsupport::evalAmount(cmp.operandSVar, handlerContext, &right)) {
                return QStringLiteral("this effect's condition can't be counted; resolve it by hand");
            }
            if (steps.isEmpty() && !armGuard) {
                if (!cmp.test(left, right)) {
                    ++supportedEffects;
                    continue;
                }
            } else if (armGuard || (guardedeffect::canGuard(link, &face.svars) &&
                                    guardedeffect::earlierLinkWrites(supportedLinks, linkIndex) &&
                                    guardedeffect::laterLinksAgree(supportedLinks, linkIndex, &face.svars))) {
                guardCheckSvar = true; // readable now; measured again when the step runs
                expectedToFail = !cmp.test(left, right);
            } else if (!cmp.test(left, right)) {
                ++supportedEffects;
                continue;
            }
        }
        if (seg.isResume && steps.isEmpty()) {
            const QString now = linkgate::measureNow(linkGates, linkIndex, handlerContext);
            if (now == linkgate::skip()) {
                ++supportedEffects;
                continue;
            }
            if (!now.isEmpty()) {
                return now;
            }
        } else if (const QString gate = linkgate::check(linkGates, linkIndex, handlerContext);
                   gate == linkgate::skip()) {
            ++supportedEffects; // CONDITION-GATE: the condition fails, so the link does nothing
            continue;
        } else if (gate == linkgate::dependsOnEarlier() && guardedeffect::canGuard(link, &face.svars, true) &&
                   guardedeffect::laterLinksAgree(linkGates, linkIndex, &face.svars,
                                                  true)) { // H8: the gates as written; H6: Remembered ones too
            // F1-3: the gate reads what an earlier link changes. It must be readable at all; it is measured when the
            // step runs.
            if (const QString now = linkgate::measureNow(linkGates, linkIndex, handlerContext);
                !now.isEmpty() && now != linkgate::skip()) {
                return now;
            }
            guardGate = true;
        } else if (!gate.isEmpty()) {
            return gate;
        }
        if (link.isSpellSelfExile()) {
            if (card->isOfferedTrigger()) {
                return QStringLiteral(
                    "exiling an ability's source is not resolved by the server yet; resolve it by hand");
            }
            exileCounters = rules::ZoneMoveSpec::parse(link);
            spellSelfExile = true; // applied where the spell leaves the stack
            continue;
        }
        auto blocked = [&](int events) -> QString {
            const effectsupport::EventGateResult gate =
                effectsupport::eventGate(game, library, players, events, nullptr, {}, {}, false, false, nameOf(card),
                                         api, QStringLiteral("resolve"));
            return gate.allowed() ? QString() : gate.reason;
        };
        if ((api == QLatin1String("Discard") && handChangedByOther) ||
            (api == QLatin1String("Sacrifice") && !boardChangedBy.isEmpty())) {
            const QString dependsOn =
                QStringLiteral("%1 depends on what %2 did first (prompt:after-%2); resolve it by hand")
                    .arg(api, api == QLatin1String("Discard") ? handChangedBy : boardChangedBy);
            // F1-4: a pick that asks nobody is made when its step runs, against the board as it is then.
            const bool discardLink = api == QLatin1String("Discard");
            const bool randomLink =
                discardLink && link.param(QStringLiteral("Mode")).trimmed() == QLatin1String("Random");
            const rules::PlayerSpec pickSpec = rules::PlayerSpec::parse(defined);
            if (targeted || !onlyUnpromptedParams(link) ||
                (discardLink && (pickSpec.kind == rules::PlayerSpec::Kind::TargetedPlayer ||
                                 pickSpec.kind == rules::PlayerSpec::Kind::TargetedOrController)) ||
                (!discardLink && (!sourcePermanent || !sourcePermanent->getZone() ||
                                  sourcePermanent->getZone()->getName() != QLatin1String(ZoneNames::TABLE) ||
                                  sourcePermanent->getZone()->getPlayer() != caster))) {
                return dependsOn;
            }
            QList<int> pickPlayers;
            if (discardLink) {
                for (const Server_Player *p : definedPlayers(defined)) {
                    pickPlayers.append(p->getPlayerId());
                }
                if (pickPlayers.isEmpty()) {
                    return dependsOn;
                }
            } else {
                pickPlayers.append(caster->getPlayerId());
                // The same refusals a planned sacrifice gives, judged on the board as planning sees it.
                if (leaving.contains(sourcePermanent) || plannedDamage.contains(sourcePermanent)) {
                    return QStringLiteral("%1 would leave the battlefield twice; resolve it by hand")
                        .arg(nameOf(sourcePermanent));
                }
                Server_Player *sourceOwner = nullptr;
                if (const QString reason = findOwner(game, sourcePermanent, caster, sourceOwner); !reason.isEmpty()) {
                    return reason;
                }
                const effectsupport::MoveVerdict verdict =
                    moveVerdict(library, players, sourcePermanent, caster, sourceOwner, QStringLiteral("Battlefield"),
                                QStringLiteral("Graveyard"));
                if (verdict.blocker || verdict.redirector) {
                    return QStringLiteral("%1 changes where cards go; resolve it by hand")
                        .arg(nameOf(verdict.blocker ? verdict.blocker : verdict.redirector));
                }
                leaving.insert(sourcePermanent);
            }
            int pickAmount = 0;
            if (randomLink) {
                pickAmount = link.param(QStringLiteral("NumCards"), QStringLiteral("1")).trimmed().toInt();
            }
            // Q8a: `RememberDiscarded$ True` remembers the cards this late pick takes. For a discard of the
            // whole hand they are the hand it will have, known here when no earlier step changed that player's
            // hand (steps name their player).
            if (discardLink && !randomLink &&
                link.param(QStringLiteral("RememberDiscarded")).trimmed() == QLatin1String("True")) {
                for (const int id : pickPlayers) {
                    Server_Player *pick = nullptr;
                    for (Server_Player *candidate : players) {
                        pick = candidate->getPlayerId() == id ? candidate : pick;
                    }
                    bool touched = false;
                    for (const Step &earlier : steps) {
                        for (const Server_Player *who : earlier.players) {
                            if (who && who->getPlayerId() == id &&
                                (earlier.kind == Step::Draw || earlier.kind == Step::Discard ||
                                 earlier.kind == Step::Handler)) {
                                touched = true;
                            }
                        }
                    }
                    if (!pick || touched) {
                        continue;
                    }
                    remembered.produced = true;
                    for (Server_Card *each : pick->getZones().value(ZoneNames::HAND)->getCards()) {
                        if (!remembered.cards.contains(each)) {
                            remembered.cards.append(each);
                        }
                    }
                }
            }
            Step late{Step::Handler, {}, 0};
            late.effect = std::make_shared<UnpromptedPickEffect>(
                game, &library,
                !discardLink ? UnpromptedPickEffect::SacrificeSelf
                : randomLink ? UnpromptedPickEffect::DiscardRandom
                             : UnpromptedPickEffect::DiscardHand,
                pickPlayers, pickAmount, sourcePermanent ? sourcePermanent->getId() : -1,
                sourcePermanent ? sourcePermanent->getZoneChanges() : 0, nameOf(card), caster->getPlayerId(),
                leaveRunner);
            steps.append(late);
            if (discardLink) {
                handChangedByOther = true;
                if (handChangedBy.isEmpty() || handChangedBy == QLatin1String("draw")) {
                    handChangedBy = QStringLiteral("discard");
                }
            }
            ++supportedEffects;
            continue;
        }
        const bool prevHandChangedByOther = handChangedByOther;
        const QString prevHandChangedBy = handChangedBy;
        const QString prevBoardChangedBy = boardChangedBy;
        if ((api == QLatin1String("ChangeZone") || api == QLatin1String("Discard") ||
             (registeredCheck && registeredCheck->changesHand))) {
            handChangedByOther = true;
            if (handChangedBy.isEmpty() || handChangedBy == QLatin1String("draw")) {
                handChangedBy = api.toLower();
            }
        }
        if ((api == QLatin1String("Draw") || api == QLatin1String("ChangeZone") || api == QLatin1String("Discard") ||
             (registeredCheck && registeredCheck->changesHand)) &&
            handChangedBy.isEmpty()) {
            handChangedBy = api.toLower();
        }
        if ((api == QLatin1String("ChangeZone") || api == QLatin1String("Destroy") ||
             api == QLatin1String("DestroyAll") || api == QLatin1String("Token") ||
             api == QLatin1String("DealDamage") || api == QLatin1String("DamageAll") ||
             api == QLatin1String("Sacrifice") || (registeredCheck && registeredCheck->changesBoard)) &&
            boardChangedBy.isEmpty()) {
            boardChangedBy = api.toLower();
        }
        const auto restoreChangedIfNoStep = [&]() {
            if (int(steps.size()) == stepsBeforeLink) {
                handChangedByOther = prevHandChangedByOther;
                handChangedBy = prevHandChangedBy;
                boardChangedBy = prevBoardChangedBy;
            }
        };
        // Registered families (effect_handler.h) first; the built-in effects below are the fallback.
        const EffectHandler *handler = EffectHandlerRegistry::instance().find(api);
        if (handler && !handler->handles(link)) {
            handler = nullptr; // the family covers only part of this API; the built-in effect resolves the rest
        }
        if (!handler && (guardCheckSvar || guardGate)) {
            // F1-5: a built-in step is planned as if it will run and carries the guard (checked when it is reached).
            pendingGuard.from = int(steps.size());
            pendingGuard.label = QStringLiteral("the %1 step").arg(api);
            const guardedeffect::Reader checkReader = armGuard ? armGuard
                                                      : guardCheckSvar
                                                          ? guardedeffect::checkSvarReader(link, handlerContext)
                                                          : guardedeffect::Reader();
            const guardedeffect::Reader gateReaderNow =
                guardGate ? guardedeffect::gateReader(linkGates, linkIndex, handlerContext) : guardedeffect::Reader();
            pendingGuard.reader = [checkReader, gateReaderNow](GameEventStorage &ges) {
                // the condition of the link itself first, then its gate (the gate reads the board as it is then)
                guardedeffect::Verdict verdict = checkReader ? checkReader(ges) : guardedeffect::Verdict::Run;
                if (verdict == guardedeffect::Verdict::Run && gateReaderNow) {
                    verdict = gateReaderNow(ges);
                }
                return verdict;
            };
            int sign = 1;
            const QString amountKey = guardedeffect::lateAmountKey(api, sign);
            const QString amountText = amountKey.isEmpty() ? QString() : link.param(amountKey).trimmed();
            bool literal = false;
            amountText.toInt(&literal);
            if (!amountText.isEmpty() && !literal && guardedeffect::earlierLinkWrites(supportedLinks, linkIndex)) {
                // The amount counts something an earlier link changes: work it out when the step is reached.
                const bool lateOk = api == QLatin1String("Draw") || api == QLatin1String("GainLife") ||
                                    api == QLatin1String("LoseLife") || api == QLatin1String("Mill") ||
                                    api == QLatin1String("PutCounter");
                if (!lateOk) {
                    return QStringLiteral("%1 counts something an earlier effect changes (amount:after-%2); resolve "
                                          "it by hand")
                        .arg(api, api.toLower());
                }
                pendingGuard.late = guardedeffect::amountReader(
                    link, amountKey, amountKey == QLatin1String("NumCards") ? QStringLiteral("1") : QString(), sign,
                    handlerContext);
            }
        }
        if (targeted && allTargets.size() > 1 && !(handler ? handler->multipleTargets() : isMultiTargetBuiltin(api))) {
            return QStringLiteral("%1 takes one target here, but this spell has %2 arrows; resolve it by hand")
                .arg(api)
                .arg(allTargets.size());
        }
        if (handler) {
            handlerContext.targeted = targeted;
            // C1-10: a handler that plans a replaced draw (learn, life/end Draw) can't see the other links itself.
            bool libraryMovedAlready = !plannedDrawn.isEmpty() || !libraryBodyRan.isEmpty();
            for (auto it = milledSoFar.constBegin(); it != milledSoFar.constEnd(); ++it) {
                libraryMovedAlready = libraryMovedAlready || it.value() > 0;
            }
            handlerContext.libraryChangedBefore = libraryMovedAlready;
            handlerContext.libraryTouchedLater = false;
            handlerContext.canPauseAfter = allowPause && !guardCheckSvar && !guardGate && seg.repeatPass.isEmpty();
            for (int earlier = 0; earlier < linkIndex && earlier < supportedLinks.size(); ++earlier) {
                handlerContext.libraryChangedBefore =
                    handlerContext.libraryChangedBefore || linkTouchesLibrary(supportedLinks.at(earlier));
            }
            for (int later = linkIndex + 1; later < supportedLinks.size(); ++later) {
                handlerContext.libraryTouchedLater =
                    handlerContext.libraryTouchedLater || linkTouchesLibrary(supportedLinks.at(later));
            }
            EffectPlan plan;
            bool askedAnyway = false;
            QString planReason;
            const int rememberedBefore = int(remembered.cards.size());
            if (expectedToFail && guardCheckSvar) {
                // The step is expected to be skipped: plan with a copy whose questions are only noted, so nothing is
                // asked, queued or halted. The shared context keeps its normal callbacks for later links.
                EffectPlanContext quiet = handlerContext;
                quiet.ask = [&askedAnyway](const PromptSpec &, QStringList &) {
                    askedAnyway = true;
                    return false;
                };
                quiet.askRevealingDraw = quiet.ask;
                planReason = handler->plan(link, quiet, plan);
            } else {
                planReason = handler->plan(link, handlerContext, plan);
            }
            if (expectedToFail && guardCheckSvar && (askedAnyway || !planReason.isEmpty())) {
                // Guard it with nothing inside: if the condition unexpectedly holds, the step is reported as
                // "do it by hand" and never skipped silently.
                plan = EffectPlan();
                plan.counts = true;
                plan.effects = {std::make_shared<GuardedEffect>(
                    [reader = armGuard ? armGuard
                                       : guardedeffect::checkSvarReader(link, handlerContext)](GameEventStorage &ges) {
                        return reader(ges) == guardedeffect::Verdict::Skip ? guardedeffect::Verdict::Skip
                                                                           : guardedeffect::Verdict::Unreadable;
                    },
                    QList<std::shared_ptr<PlannedEffect>>(), caster->getPlayerId(), nameOf(card),
                    QStringLiteral("the %1 step").arg(api), game)};
                for (const std::shared_ptr<PlannedEffect> &effect : plan.effects) {
                    Step step{Step::Handler, {}, 0};
                    step.effect = effect;
                    steps.append(step);
                }
                ++supportedEffects;
                continue;
            }
            if (!planReason.isEmpty()) {
                return planReason;
            }
            if (!plan.continuation.isEmpty() &&
                (!allowPause || guardCheckSvar || guardGate || !seg.repeatPass.isEmpty())) {
                gaplog::recordGap(game, QStringLiteral("refused:resolve"), card->getName(), {}, api,
                                  plan.continuationRefusal, QStringLiteral("resolve"));
                return plan.continuationRefusal;
            }
            if (prompts.truncated) {
                break;
            }
            if (halted) {
                return prompts.refusal; // the handler asked a question; empty when cursor->needed holds it
            }
            if (api == QLatin1String("Draw") && link.has(QStringLiteral("RememberDrawn"))) {
                // S4c2: a handler's remembered draw puts those cards into the hand like a built-in Draw does, so a
                // later hand pick (the discard of the drawn cards) is asked against the hand as the draw leaves it.
                QHash<const Server_Player *, int> drawnFrom;
                for (int i = rememberedBefore; i < remembered.cards.size(); ++i) {
                    Server_Card *drawnCard = remembered.cards.at(i);
                    const Server_CardZone *from = drawnCard ? drawnCard->getZone() : nullptr;
                    const Server_Player *owner =
                        from ? qobject_cast<const Server_Player *>(from->getPlayer()) : nullptr;
                    if (owner && from->getName() == ZoneNames::DECK) {
                        plannedDrawn[owner].append(drawnCard);
                        ++drawnFrom[owner];
                    }
                }
                for (auto it = drawnFrom.constBegin(); it != drawnFrom.constEnd(); ++it) {
                    milledSoFar[it.key()] += it.value();
                }
            }
            if (!plan.effects.isEmpty() && (guardCheckSvar || guardGate)) {
                const QString what = QStringLiteral("the %1 step").arg(api);
                if (guardCheckSvar) {
                    plan.effects = {std::make_shared<GuardedEffect>(
                        armGuard ? armGuard : guardedeffect::checkSvarReader(link, handlerContext), plan.effects,
                        caster->getPlayerId(), nameOf(card), what, game)};
                }
                if (guardGate) {
                    plan.effects = {
                        std::make_shared<GuardedEffect>(guardedeffect::gateReader(linkGates, linkIndex, handlerContext),
                                                        plan.effects, caster->getPlayerId(), nameOf(card), what, game)};
                }
            }
            for (const std::shared_ptr<PlannedEffect> &effect : plan.effects) {
                Step step{Step::Handler, {}, 0};
                step.effect = effect;
                steps.append(step);
            }
            if (plan.counts) {
                ++supportedEffects;
            }
            if (plan.placesSpell) {
                spellPlaced = true;
            }
            if (!plan.continuation.isEmpty()) {
                // CY3: the handler's second half becomes the next link; the loop pauses before it. `link` is not read
                // again, so the list may move.
                const int at = linkIndex + 1;
                const rules::ScriptAbility next = rules::ScriptAbility::parse(plan.continuation);
                QHash<int, QList<Target>> shifted;
                for (auto it = seg.linkTargets.cbegin(); it != seg.linkTargets.cend(); ++it) {
                    shifted.insert(it.key() >= at ? it.key() + 1 : it.key(), it.value());
                }
                const bool skippedBefore = seg.skippedTargetedBefore.at(linkIndex);
                seg.linkTargets = shifted;
                seg.supportedLinks.insert(at, next);
                seg.linkGates.insert(at, next);
                seg.skippedTargetedBefore.insert(at, skippedBefore);
            }
            continue;
        }
        if (api == QLatin1String("Draw")) {
            QList<Server_Player *> targetedDrawers;
            if (targeted && !targetedPlayers(targetedDrawers)) {
                return QStringLiteral("this spell targets a card, not a player");
            }
            int drawn = 0;
            if (!effectsupport::amountOf(link, QStringLiteral("NumCards"), handlerContext, &drawn,
                                         QStringLiteral("1"))) {
                return QStringLiteral("this spell has no draw amount the server can work out; resolve it by hand");
            }
            QList<Server_Player *> drawers = targeted ? targetedDrawers : definedPlayers(defined);
            if (targeted && defined == QLatin1String("TargetedAndYou") && caster && caster != target.player) {
                drawers.prepend(caster); // "you and target opponent each draw"
            }
            const bool drawUpto = link.param(QStringLiteral("Upto")).trimmed() == QLatin1String("True");
            // S4c2: OptionalDecider$ True / Opponent: each drawer answers its own "may draw", one answer per player.
            const QString mayDrawDecider = link.param(QStringLiteral("OptionalDecider")).trimmed();
            for (Server_Player *p : drawers) {
                int drawnHere = drawn;
                if (!mayDrawDecider.isEmpty()) {
                    if (mayDrawDecider == QLatin1String("Opponent") && p == caster) {
                        const QString why = QStringLiteral("this draw is up to an opponent, but you would draw; draw "
                                                           "by hand");
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, why,
                                          QStringLiteral("resolve"));
                        return why;
                    }
                    PromptSpec may;
                    may.kind = PromptSpec::Confirm;
                    may.responderId = p->getPlayerId();
                    may.text = QStringLiteral("Do you want to draw a card for %1?").arg(nameOf(card));
                    may.options = {{QStringLiteral("yes"), QStringLiteral("Yes")},
                                   {QStringLiteral("no"), QStringLiteral("No")}};
                    QStringList mayKeys;
                    if (!handlerContext.ask(may, mayKeys)) {
                        return prompts.refusal; // empty when the cursor holds the question
                    }
                    if (mayKeys.value(0) != QLatin1String("yes")) {
                        continue; // declined: this player draws nothing, no step
                    }
                }
                if (drawUpto) {
                    // DRAW-UPTO: the drawer picks how many of the NumCards$ cards to draw, 0 included.
                    PromptSpec howMany;
                    howMany.kind = PromptSpec::PickMode;
                    howMany.min = 1;
                    howMany.max = 1;
                    howMany.responderId = p->getPlayerId();
                    howMany.text = QStringLiteral("Draw up to %1 cards for %2").arg(drawn).arg(nameOf(card));
                    for (int n = 0; n <= drawn; ++n) {
                        howMany.options.append({QString::number(n), QString::number(n)});
                    }
                    QStringList howKeys;
                    if (!handlerContext.ask(howMany, howKeys)) {
                        return prompts.refusal; // empty when the cursor holds the question
                    }
                    bool howOk = false;
                    drawnHere = howKeys.value(0).toInt(&howOk);
                    if (!howOk || drawnHere < 0 || drawnHere > drawn) {
                        const QString badPick = QStringLiteral("the number chosen is not on offer; draw by hand");
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, badPick,
                                          QStringLiteral("resolve"));
                        return badPick;
                    }
                    if (drawnHere == 0) {
                        continue; // draws nothing: no step, nothing to undo
                    }
                }
                effectsupport::DrawCheckContext dctx;
                dctx.isCycling = card->isOfferedTrigger() &&
                                 card->getOfferedTrigger() == rules::kImmediateTriggerOffer &&
                                 card->getOfferedTriggerSvar().trimmed() == effecthandlers::kCyclingDrawSvar;
                dctx.handSizeDelta = int(plannedDrawn.value(p).size());
                dctx.librarySizeDelta = -milledSoFar.value(p);
                dctx.drawnThisTurnDelta = int(plannedDrawn.value(p).size());
                const effectsupport::DrawReplacementPlan drawPlan = effectsupport::planDrawReplacement(
                    game, library, p, drawnHere, dctx, effectsupport::DrawBodies::Allow);
                if (drawPlan.refusedBy) {
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, drawPlan.gapApi,
                                      drawPlan.refusalReason, QStringLiteral("resolve"));
                    return drawPlan.refusalReason;
                }
                // PROMPT-AFTER: the cards this draw will take, as the plan sees the library.
                Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                const auto planDrawBy = [&](Server_Player *who, int amount) {
                    Server_CardZone *whoDeck = who == p ? deck : who->getZones().value(ZoneNames::DECK);
                    const int already = milledSoFar.value(who);
                    const int size = whoDeck ? int(whoDeck->getCards().size()) : 0;
                    const int taken = qMax(0, qMin(amount, size - already));
                    for (int i = 0; i < taken; ++i) {
                        plannedDrawn[who].append(whoDeck->getCards().at(already + i));
                    }
                    milledSoFar[who] = already + taken;
                    steps.append({Step::Draw, {who}, amount});
                };
                const auto planDraw = [&](int amount) { planDrawBy(p, amount); };
                // C1-5: a replaced draw is a list of outcomes in order: cards drawn, or a permanent's body run once.
                // The body is planned after the draws before it, so it sees the library they leave.
                if (drawPlan.outcomes.isEmpty()) {
                    planDraw(drawPlan.draws);
                }
                for (const effectsupport::DrawOutcome &outcome : drawPlan.outcomes) {
                    if (!outcome.body) {
                        // C1-9: a replacing body can make another player draw.
                        Server_Player *drawerOfOutcome = p;
                        if (outcome.drawer) {
                            drawerOfOutcome = nullptr;
                            for (Server_Player *candidate : players) {
                                if (candidate == outcome.drawer) {
                                    drawerOfOutcome = candidate;
                                }
                            }
                        }
                        if (!drawerOfOutcome) {
                            const QString reason = QStringLiteral("this draw is replaced by a player the server can't "
                                                                  "find; draw by hand");
                            gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api,
                                              reason, QStringLiteral("resolve"));
                            return reason;
                        }
                        planDrawBy(drawerOfOutcome, outcome.draws);
                        continue;
                    }
                    Server_Card *bodyCard = const_cast<Server_Card *>(outcome.body);
                    Server_Player *bodyController = nullptr;
                    for (Server_Player *candidate : players) {
                        if (candidate == outcome.bodyController) {
                            bodyController = candidate;
                        }
                    }
                    const rules::CardFace *bodyFace = faceOf(library, bodyCard);
                    if (!bodyController || !bodyFace || outcome.lineIndex < 0 ||
                        outcome.lineIndex >= bodyFace->replacements.size()) {
                        const QString reason =
                            QStringLiteral("%1 may change this draw; draw by hand").arg(nameOf(bodyCard));
                        gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, reason,
                                          QStringLiteral("resolve"));
                        return reason;
                    }
                    // C1-7: "you may": the decider is asked once per replaced draw, in order, before the body is
                    // planned. "No" is a real draw (the line is used up for it, and only one body line can apply).
                    if (outcome.optional) {
                        PromptSpec may;
                        may.kind = PromptSpec::Confirm;
                        may.responderId = bodyController->getPlayerId();
                        may.text =
                            QStringLiteral("Apply %1 to this draw instead of drawing normally?").arg(nameOf(bodyCard));
                        may.options = {{QStringLiteral("yes"), QStringLiteral("Yes")},
                                       {QStringLiteral("no"), QStringLiteral("No")}};
                        QStringList mayKeys;
                        if (!handlerContext.ask(may, mayKeys)) {
                            return prompts.refusal; // empty when the cursor holds the question
                        }
                        if (mayKeys.value(0) != QLatin1String("yes")) {
                            planDraw(1);
                            continue;
                        }
                    }
                    const rules::ReplacementSpec bodySpec =
                        rules::cachedReplacementSpec(*bodyFace, bodyFace->replacements.at(outcome.lineIndex));
                    effecthandlers::ReplacementBodyRequest request{handlerContext, bodyCard, bodyController, p,
                                                                   *bodyFace,      bodySpec};
                    // C1-6: a Dig body reads the real top of the library, so it needs the plan to leave it alone.
                    request.libraryChangedBefore =
                        milledSoFar.value(p) > 0 || !plannedDrawn.value(p).isEmpty() || libraryBodyRan.contains(p);
                    // Earlier links are only planned (steps queued), not run, so a library change by one is invisible
                    // to the body's read of the real top cards: refuse rather than plan from stale cards.
                    for (int earlier = 0; earlier < linkIndex && earlier < supportedLinks.size(); ++earlier) {
                        if (linkTouchesLibrary(supportedLinks.at(earlier))) {
                            request.libraryChangedBefore = true;
                        }
                    }
                    for (int later = linkIndex + 1; later < supportedLinks.size(); ++later) {
                        if (linkTouchesLibrary(supportedLinks.at(later))) {
                            request.libraryTouchedLater = true;
                        }
                    }
                    libraryBodyRan.insert(p);
                    QList<std::shared_ptr<PlannedEffect>> bodyEffects;
                    if (const QString reason = effecthandlers::planReplacementBody(request, bodyEffects);
                        !reason.isEmpty()) {
                        return reason; // planReplacementBody recorded the gap itself (refuse())
                    }
                    for (const std::shared_ptr<PlannedEffect> &effect : bodyEffects) {
                        Step step{Step::Handler, {}, 0};
                        step.effect = effect;
                        steps.append(step);
                    }
                    if (halted) {
                        return prompts.refusal; // the body asked a question; empty when the cursor holds it
                    }
                }
                if (drawPlan.loseLife > 0) {
                    steps.append({Step::Life, {p}, -drawPlan.loseLife});
                }
            }
            ++supportedEffects;
        } else if (api == QLatin1String("Mill")) {
            QList<Server_Player *> targetedMillers;
            if (targeted && !targetedPlayers(targetedMillers)) {
                return QStringLiteral("this spell targets a player, not a card");
            }
            int amount = 0;
            if (!effectsupport::amountOf(link, QStringLiteral("NumCards"), handlerContext, &amount) || amount < 0) {
                return QStringLiteral("this spell has no mill amount the server can read");
            }
            const QList<Server_Player *> milling = targeted ? targetedMillers : definedPlayers(defined);
            const bool rememberMilled = link.param(QStringLiteral("RememberMilled")).trimmed() == QLatin1String("True");
            if (rememberMilled && !handChangedBy.isEmpty()) {
                return QStringLiteral("remembering the milled cards depends on what %1 did first "
                                      "(prompt:after-%1); resolve it by hand")
                    .arg(handChangedBy);
            }
            bool fetchesFromGraveyardLater =
                false; // a later link takes cards out of a graveyard to somewhere not exile
            for (auto later = linkIndex + 1; later < supportedLinks.size(); ++later) {
                const rules::ScriptAbility &next = supportedLinks.at(later);
                fetchesFromGraveyardLater =
                    fetchesFromGraveyardLater ||
                    (next.param(QStringLiteral("Origin")).contains(QLatin1String("Graveyard")) &&
                     next.param(QStringLiteral("Destination")).trimmed() != QLatin1String("Exile"));
            }
            for (Server_Player *p : milling) {
                // The cards a Mill takes are the library's top ones as the plan sees it; one Mill link after another
                // continues below the cards the earlier ones take.
                Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                const int already = milledSoFar.value(p);
                const int size = deck ? int(deck->getCards().size()) : 0;
                const int taken = qMax(0, qMin(amount, size - already));
                // A redirect to exile, hand or the library's bottom is applied when the step runs; a replacer the
                // server can't apply, or a redirect to the library's top (the card would still be there to be taken by
                // the next link), leaves the mill to the player.
                for (int i = 0; i < taken; ++i) {
                    Server_Card *top = deck->getCards().at(already + i);
                    const effectsupport::MoveVerdict verdict = moveVerdict(
                        library, players, top, p, p, QStringLiteral("Library"), QStringLiteral("Graveyard"));
                    const bool toTop = verdict.zone == QLatin1String(ZoneNames::DECK) && verdict.libraryPosition != -1;
                    if (const Server_Card *replacer = verdict.blocker ? verdict.blocker
                                                      : toTop         ? verdict.redirector
                                                                      : nullptr) {
                        return QStringLiteral("%1 changes where cards go; resolve it by hand").arg(nameOf(replacer));
                    }
                    const bool toExile = verdict.zone == QLatin1String(ZoneNames::EXILE);
                    if (verdict.zone == QLatin1String(ZoneNames::HAND)) {
                        // The planned hand doesn't hold this card yet, so later hand picks can't be asked.
                        handChangedByOther = true;
                        handChangedBy = QStringLiteral("mill");
                    }
                    if (!rememberMilled) {
                        continue;
                    }
                    if (toExile && fetchesFromGraveyardLater) {
                        // CR 701.17c: the later link could find the card in exile, but only looks in the graveyard.
                        return QStringLiteral("%1 changes where cards go; resolve it by hand")
                            .arg(nameOf(verdict.redirector));
                    }
                    // CR 701.17c: a milled card is still found in a public zone, not in a hand or library.
                    if (!verdict.redirector || toExile) {
                        remembered.cards.append(top);
                    }
                }
                milledSoFar[p] = already + taken;
            }
            if (rememberMilled) {
                remembered.produced = true;
            }
            steps.append({Step::Mill, milling, amount});
            ++supportedEffects;
        } else if (api == QLatin1String("BecomeMonarch") || api == QLatin1String("TakeInitiative")) {
            QList<Server_Player *> holders;
            if (targeted) {
                // S1b: `ValidTgts$ Player|Opponent`: the targeted player, not the caster, takes the designation.
                if (!targetedPlayers(holders)) {
                    return QStringLiteral("this spell targets a player, not a card");
                }
            } else {
                holders = definedPlayers(defined);
            }
            if (holders.size() != 1) {
                return QStringLiteral("%1 must name exactly one player; resolve it by hand").arg(api);
            }
            Step step{Step::Designation, holders, 0};
            step.designation = api == QLatin1String("BecomeMonarch") ? int(Command_SetDesignation::MONARCH)
                                                                     : int(Command_SetDesignation::INITIATIVE);
            steps.append(step);
            ++supportedEffects;
        } else if (api == QLatin1String("GainLife") || api == QLatin1String("LoseLife")) {
            QList<Server_Player *> affected;
            if (targeted && !targetedPlayers(affected)) {
                return QStringLiteral("this spell targets a player, not a card");
            }
            if (!targeted && api == QLatin1String("GainLife") && defined == QLatin1String("RememberedController")) {
                // S4c2: each player who owns a card the earlier Draw remembered gains the life, once. The drawn
                // cards are still in their owner's library while the chain is planned, so the zone names the owner.
                if (!remembered.produced) {
                    const QString why = QStringLiteral("this gains life by what was remembered, which the server "
                                                       "doesn't have; resolve it by hand");
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, link.api, why,
                                      QStringLiteral("resolve"));
                    return why;
                }
                for (const Server_Card *rc : remembered.cards) {
                    Server_Player *owner =
                        (rc && rc->getZone()) ? qobject_cast<Server_Player *>(rc->getZone()->getPlayer()) : nullptr;
                    if (owner && !affected.contains(owner)) {
                        affected.append(owner);
                    }
                }
            } else if (!targeted && !earliertargets::names(defined)) {
                affected = definedPlayers(defined);
            } else if (!targeted) {
                if (const QString why = earliertargets::players(handlerContext, affected); !why.isEmpty()) {
                    return why;
                }
            }
            if (const QString reason =
                    blocked(api == QLatin1String("GainLife") ? rules::ReplacementSpec::LifeGainEvent
                                                             : rules::ReplacementSpec::LifeLossEvent);
                !reason.isEmpty()) {
                return reason;
            }
            int amount = 0;
            if (!effectsupport::amountOf(link, QStringLiteral("LifeAmount"), handlerContext, &amount,
                                         QStringLiteral("1"))) {
                return QStringLiteral("this spell has no life amount the server can work out; resolve it by hand");
            }
            amount = qMax(0, amount);
            for (const Server_Player *p : affected) {
                if (!p->hasLifeCounter()) {
                    return QStringLiteral("%1 has no life counter")
                        .arg(QString::fromStdString(p->getUserInfo()->name()));
                }
            }
            const int sign = api == QLatin1String("GainLife") ? 1 : -1;
            steps.append({Step::Life, affected, sign * amount});
            steps.last().lateAmount = guardedeffect::afterEnteringReader(
                supportedLinks, linkIndex, QStringLiteral("LifeAmount"), sign, handlerContext);
            steps.last().guardLabel = QStringLiteral("the %1 step").arg(api);
            ++supportedEffects;
        } else if (api == QLatin1String("DestroyAll")) {
            // L6a: "all <cards> target player controls": the one targeted player's permanents only.
            Server_Player *onlyPlayer = nullptr;
            if (targeted) {
                if (allTargets.size() != 1 || !allTargets.first().player || allTargets.first().card) {
                    return QStringLiteral("DestroyAll needs one targeted player; resolve it by hand");
                }
                onlyPlayer = allTargets.first().player;
            }
            const QString valid = link.param(QStringLiteral("ValidCards"));
            rules::ValidSelector selector = rules::ValidSelector::parse(valid, true, true, true, true);
            if (const QString why = effectsupport::bindSelectorX(selector, valid, handlerContext); !why.isEmpty()) {
                return why;
            }
            Step step{Step::LeaveBattlefield, {}, 0};
            const bool rememberDestroyed =
                link.param(QStringLiteral("RememberDestroyed")).trimmed() == QLatin1String("True");
            remembered.produced = remembered.produced || rememberDestroyed;
            // F2-5: players who must choose a replacement are asked in turn order from the active player (CR 616.1).
            Server_Player *activeSeat = nullptr;
            for (Server_Player *p : players) {
                activeSeat = p->getPlayerId() == game->getActivePlayer() ? p : activeSeat;
            }
            for (Server_Player *p :
                 activeSeat ? effectsupport::inTurnOrderFrom(game, players, activeSeat, false) : players) {
                if (onlyPlayer && p != onlyPlayer) {
                    continue;
                }
                Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
                for (Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
                    if (!serverrules::exists(permanent)) {
                        continue; // PHASING
                    }
                    rules::CardFacts facts =
                        factsOf(library, permanent, p == caster, sourcePermanent && permanent == sourcePermanent, false,
                                sourcePermanent);
                    if (onlyPlayer) {
                        facts.targetPlayerKnown = true;
                        facts.controlledByTarget = true;
                    }
                    effectsupport::applySpellChosenType(facts, &remembered); // E7: a name chosen earlier in this chain
                    serverrules::fillCombatRelations(facts, permanent, sourcePermanent, nullptr, game->getCombat(),
                                                     caster, &remembered.cards);
                    if (!remembered.pendingTokenGroups.isEmpty()) {
                        // W16-REMEMBER-TOKENS: the remembered tokens aren't made yet, so nothing here is one of them.
                        facts.rememberedKnown = true;
                        facts.isRemembered = remembered.cards.contains(permanent);
                    }
                    const rules::Match m = selector.matches(facts);
                    if (m == rules::Match::Unknown) {
                        return QStringLiteral("can't tell whether %1 is %2; resolve it by hand")
                            .arg(nameOf(permanent), valid);
                    }
                    if (m == rules::Match::Yes && !isIndestructible(library, permanent) && !cantRegenerate(link) &&
                        wouldRegenerate(game, library, p, permanent)) {
                        if (regenerating.contains(permanent) || plannedDamage.contains(permanent)) {
                            return QStringLiteral("%1 would regenerate twice; resolve it by hand")
                                .arg(nameOf(permanent));
                        }
                        regenerating.insert(permanent);
                        Step regen{Step::Regenerate, {}, 0};
                        regen.card = permanent;
                        regen.controller = p;
                        steps.append(regen);
                    } else if (m == rules::Match::Yes && !isIndestructible(library, permanent)) {
                        const QString reason = leaveAsking(permanent, p, step);
                        if (halted) {
                            return prompts.refusal; // F2-5: a replacement choice is asked; empty while it waits
                        }
                        if (!reason.isEmpty()) {
                            return reason;
                        }
                        if (rememberDestroyed) {
                            remembered.cards.append(permanent); // REMEMBER-DESTROYED
                        }
                    }
                }
            }
            steps.append(step);
            ++supportedEffects;
        } else if (((api == QLatin1String("Destroy") || api == QLatin1String("ChangeZone")) && targeted) ||
                   (api == QLatin1String("Destroy") && !targeted)) {
            QList<Target> subjects = allTargets;
            if (!targeted) {
                // DEFINED-S1: the permanent(s) come from Defined$ instead of an arrow.
                QList<EffectTarget> named;
                if (const QString reason = definedresolver::resolveCards(rules::DefinedSpec::parse(defined),
                                                                         handlerContext, ZoneNames::TABLE, named);
                    !reason.isEmpty()) {
                    return reason;
                }
                subjects.clear();
                for (const EffectTarget &each : named) {
                    Target t;
                    t.card = each.card;
                    t.controller = each.controller;
                    t.zone = ZoneNames::TABLE;
                    subjects.append(t);
                }
            }
            Step step{Step::LeaveBattlefield, {}, 0};
            if (api == QLatin1String("ChangeZone")) {
                step.destination = zoneFor(link.param(QStringLiteral("Destination")).trimmed());
                if (step.destination.isEmpty()) {
                    return QStringLiteral("ChangeZone to %1 is not resolved by the server yet")
                        .arg(link.param(QStringLiteral("Destination")));
                }
                // Forge's library positions: 0 is the top, -1 the bottom.
                step.x = link.param(QStringLiteral("LibraryPosition")).trimmed() == QLatin1String("-1") ? -1 : 0;
            }
            bool anyLeaves = false;
            const bool rememberDestroyedTargets =
                api == QLatin1String("Destroy") &&
                link.param(QStringLiteral("RememberDestroyed")).trimmed() == QLatin1String("True");
            remembered.produced = remembered.produced || rememberDestroyedTargets;
            for (const Target &each : subjects) {
                if (!each.card) {
                    return QStringLiteral("this spell targets a card, not a player");
                }
                if (api == QLatin1String("Destroy") && isIndestructible(library, each.card)) {
                    continue; // the spell still resolves; the target survives
                }
                if (api == QLatin1String("Destroy") && !cantRegenerate(link) &&
                    wouldRegenerate(game, library, each.controller, each.card)) {
                    if (regenerating.contains(each.card) || plannedDamage.contains(each.card)) {
                        return QStringLiteral("%1 would regenerate twice; resolve it by hand").arg(nameOf(each.card));
                    }
                    regenerating.insert(each.card);
                    Step regen{Step::Regenerate, {}, 0};
                    regen.card = each.card;
                    regen.controller = each.controller;
                    steps.append(regen);
                    continue; // tapped and healed instead of destroyed
                }
                const QString reason = leaveAsking(each.card, each.controller, step);
                if (halted) {
                    return prompts.refusal; // F2-5: a replacement choice is asked; empty while it waits
                }
                if (!reason.isEmpty()) {
                    return reason;
                }
                anyLeaves = true;
                if (rememberDestroyedTargets && !remembered.cards.contains(each.card)) {
                    remembered.cards.append(
                        each.card); // W23-6: only cards that really leave (not regenerated/indestructible)
                }
            }
            if (anyLeaves) {
                steps.append(step);
            }
            ++supportedEffects;
        } else if (api == QLatin1String("Counter") && (targeted || link.has(QStringLiteral("Defined")))) {
            // S1b: every arrow of a `TargetMax$` above 1 is countered; one that became illegal was dropped when the
            // targets were read (CR 608.2b).
            QList<Target> counterSet = allTargets;
            if (!targeted) {
                // A2: `Defined$ TriggeredSpellAbility` counters the spell the SpellCast trigger is about; no arrow.
                Server_Card *named = handlerContext.triggeredSpell;
                if (defined != QLatin1String("TriggeredSpellAbility") || !named || !named->getZone() ||
                    named->getZone()->getName() != QLatin1String(ZoneNames::STACK)) {
                    const QString why = QStringLiteral("the spell this counters is no longer on the stack; resolve it "
                                                       "by hand");
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, api, why,
                                      QStringLiteral("resolve"));
                    return why;
                }
                const rules::CounterKinds spellOnly = rules::CounterKinds::parse(QStringLiteral("Spell"));
                QString why;
                Server_Player *namedController = nullptr;
                const Legality namedLegality = stackTargetLegality(
                    library, caster, rules::TargetSpec::parse(QStringLiteral("Card")), QStringLiteral("Card"), named,
                    card, namedController, why, std::nullopt, &spellOnly);
                if (namedLegality == Legality::Unknown) {
                    gaplog::recordGap(game, QStringLiteral("refused:resolve"), nameOf(card), {}, api, why,
                                      QStringLiteral("resolve"));
                    return why;
                }
                if (namedLegality == Legality::Illegal) {
                    ++supportedEffects;
                    continue; // a spell that can't be countered is left alone; the rest of the ability still happens
                }
                Target namedTarget;
                namedTarget.card = named;
                namedTarget.controller = namedController;
                namedTarget.zone = QString::fromLatin1(ZoneNames::STACK);
                counterSet = {namedTarget};
            }
            for (const Target &ctr : counterSet) {
                if (!ctr.card) {
                    return QStringLiteral("this spell targets a spell, not a player");
                }
                if (const effectsupport::EventGateResult gate =
                        effectsupport::eventGate(game, library, players, rules::ReplacementSpec::CounterEvent, ctr.card,
                                                 {}, {}, false, false, nameOf(card), api, QStringLiteral("resolve"));
                    !gate.allowed()) {
                    return gate.reason;
                }
                const QString destination = link.has(QStringLiteral("Destination"))
                                                ? link.param(QStringLiteral("Destination")).trimmed()
                                                : QStringLiteral("Graveyard");
                Step step{Step::Counter, {}, 0};
                if (link.param(QStringLiteral("RememberCounteredCMC")).trimmed() == QLatin1String("True")) {
                    // The countered spell's mana value, read while it is still on the stack, for
                    // `Count$RememberedNumber`. An ability on the stack has none, so the number stays unrecorded and a
                    // later read refuses.
                    remembered.amount.reset();
                    if (!ctr.card->isOfferedTrigger()) {
                        const rules::CardFacts countered =
                            serverrules::factsOf(library, ctr.card, ctr.controller == caster);
                        if (countered.cmcKnown) {
                            remembered.amount = countered.cmc;
                        }
                    }
                }
                if (ctr.card->isOfferedTrigger()) {
                    // CR 701.6a: a countered ability just ceases to exist. Its token leaves the stack and is destroyed;
                    // it never reaches a graveyard, so Destination$ and the graveyard replacers don't apply, and undo
                    // brings the token back from its snapshot.
                    step.destination = QString::fromLatin1(ZoneNames::GRAVE);
                    step.card = ctr.card;
                    step.controller = ctr.controller;
                    steps.append(step);
                    ++supportedEffects;
                } else {
                    step.destination = zoneFor(destination);
                    if (step.destination.isEmpty()) {
                        return QStringLiteral("Counter to %1 is not resolved by the server yet").arg(destination);
                    }
                    step.x = link.param(QStringLiteral("LibraryPosition")).trimmed() == QLatin1String("-1") ? -1 : 0;
                    // CAST-OTHERS: a spell cast from another player's zone goes to its owner's zone.
                    Server_Player *owner = nullptr;
                    const QString reason = findOwner(game, ctr.card, ctr.controller, owner);
                    if (!reason.isEmpty()) {
                        return reason;
                    }
                    // A graveyard redirect (Rest in Peace) sends a countered spell to its owner's exile instead; a
                    // replacer the server can't apply, or a redirect into the library (undo can't find the new id), is
                    // manual.
                    const effectsupport::MoveVerdict counterVerdict =
                        moveVerdict(library, players, ctr.card, ctr.controller, owner, QStringLiteral("Stack"),
                                    forgeZone(step.destination));
                    if (const Server_Card *replacer = counterVerdict.blocker ? counterVerdict.blocker
                                                      : counterVerdict.zone == QLatin1String(ZoneNames::DECK)
                                                          ? counterVerdict.redirector
                                                          : nullptr) {
                        return QStringLiteral("%1 changes where cards go; resolve it by hand").arg(nameOf(replacer));
                    }
                    if (counterVerdict.redirector) {
                        step.destination = counterVerdict.zone;
                        step.x = counterVerdict.libraryPosition;
                        step.redirector = counterVerdict.redirector;
                    }
                    step.card = ctr.card;
                    step.controller = ctr.controller;
                    steps.append(step);
                    ++supportedEffects;
                }
            }
        } else if (api == QLatin1String("DealDamage") || api == QLatin1String("DamageAll")) {
            // DAMAGE-SOURCE: the permanent that set an Entered trigger off deals the damage instead of the ability's
            // source. It is read live, so it must still be on a battlefield (a source that left would need last-known
            // information the server doesn't keep, so that stays manual).
            effectDamageSource = card->isOfferedTrigger() ? sourcePermanent : card;
            effectDamageSourceController = caster->getPlayerId();
            if (effectDamageSource && effectDamageSource != card) {
                auto *ownerZonePlayer =
                    effectDamageSource->getZone() ? effectDamageSource->getZone()->getPlayer() : nullptr;
                effectDamageSourceController = ownerZonePlayer ? ownerZonePlayer->getPlayerId() : -1;
            }
            const Server_Card *namedSource = nullptr;
            bool namedSourceMine = true;
            if (const QString from = link.param(QStringLiteral("DamageSource")).trimmed();
                from == QLatin1String("TriggeredCard") || from == QLatin1String("TriggeredCardLKICopy")) {
                Server_Card *entered = handlerContext.triggeredCard;
                Server_CardZone *enteredZone = entered ? entered->getZone() : nullptr;
                auto *enteredController =
                    enteredZone ? qobject_cast<Server_Player *>(enteredZone->getPlayer()) : nullptr;
                if (!enteredController || enteredZone->getName() != QLatin1String(ZoneNames::TABLE) ||
                    !serverrules::exists(entered)) {
                    return QStringLiteral(
                        "the permanent that entered is no longer on a battlefield; deal the damage by hand");
                }
                effectDamageSource = entered;
                effectDamageSourceController = enteredController->getPlayerId();
                namedSource = entered;
                namedSourceMine = enteredController == caster;
            } else if (from == QLatin1String("Targeted") || from == QLatin1String("ParentTarget")) {
                // TARGET-DAMAGE-SOURCE: a card an earlier targeted link chose deals the damage. Its own keywords,
                // protection and prevention apply, not the spell's. A source that is no longer a legal target
                // deals no damage (608.2b), and the rest of the spell still happens. A Targeted link with its own
                // arrows and no earlier targeted link names its own target (a creature damaging itself).
                if ((from == QLatin1String("Targeted") && targeted &&
                     (!parentTargets.isEmpty() || skippedTargetedBefore.at(linkIndex))) ||
                    (from == QLatin1String("ParentTarget") && skippedTargetedBefore.at(linkIndex))) {
                    return QStringLiteral("damage from %1 is not read by the server here; resolve it by hand")
                        .arg(from);
                }
                const QList<Target> &sourceSet = from == QLatin1String("Targeted") ? allTargets : parentTargets;
                if (sourceSet.isEmpty()) {
                    ++supportedEffects;
                    continue;
                }
                Server_Card *chosen = sourceSet.size() == 1 ? sourceSet.first().card : nullptr;
                Server_CardZone *chosenZone = chosen ? chosen->getZone() : nullptr;
                auto *chosenController = chosenZone ? qobject_cast<Server_Player *>(chosenZone->getPlayer()) : nullptr;
                if (!chosen || !chosenController || chosenZone->getName() != QLatin1String(ZoneNames::TABLE)) {
                    return QStringLiteral(
                        "the damage source must be one permanent on a battlefield; deal the damage by hand");
                }
                if (!serverrules::exists(chosen) || leaving.contains(chosen)) {
                    ++supportedEffects;
                    continue; // phased out or gone before the damage: nothing deals it
                }
                effectDamageSource = chosen;
                effectDamageSourceController = chosenController->getPlayerId();
                namedSource = chosen;
                namedSourceMine = chosenController == caster;
            } else if (const rules::DefinedSpec spec = rules::DefinedSpec::parse(from);
                       spec.kind == rules::DefinedSpec::Enchanted || spec.kind == rules::DefinedSpec::Equipped ||
                       spec.kind == rules::DefinedSpec::TriggeredTarget ||
                       spec.kind == rules::DefinedSpec::TriggeredAttacker) {
                // The attached-to permanent, or the damaged or attacking creature of the trigger. One that can't be
                // identified now (unattached, moved, phased out) leaves the damage to the players.
                QList<EffectTarget> named;
                if (const QString unread =
                        definedresolver::resolveCards(spec, handlerContext, QLatin1String(ZoneNames::TABLE), named);
                    !unread.isEmpty()) {
                    return unread;
                }
                if (named.size() != 1 || !serverrules::exists(named.first().card)) {
                    return QStringLiteral("the damage source can't be identified; deal the damage by hand");
                }
                effectDamageSource = named.first().card;
                effectDamageSourceController = named.first().controller->getPlayerId();
                namedSource = named.first().card;
                namedSourceMine = named.first().controller == caster;
            } else if (!from.isEmpty() && from != QLatin1String("Self") && from != QLatin1String("EffectSource") &&
                       from != QLatin1String("OriginalHost")) {
                return QStringLiteral("damage from %1 is not read by the server; resolve it by hand").arg(from);
            }
            const QString refusal = damageRefusal(namedSource, namedSourceMine, api);
            if (!refusal.isEmpty()) {
                return refusal;
            }
            damagedByLink.clear();
            int amount = 0;
            if (!effectsupport::amountOf(link, QStringLiteral("NumDmg"), handlerContext, &amount)) {
                return QStringLiteral("this spell has no damage amount the server can read");
            }
            auto damagePlayers = [&](const QList<Server_Player *> &affected) {
                for (const Server_Player *p : affected) {
                    if (!p->hasLifeCounter()) {
                        return QStringLiteral("%1 has no life counter")
                            .arg(QString::fromStdString(p->getUserInfo()->name()));
                    }
                }
                QList<Server_Player *> hurtNow;
                for (Server_Player *p : affected) {
                    const effectsupport::DamageRedirect redirect =
                        effectsupport::damageRedirect(game, library, effectDamageSource, effectDamageSourceController,
                                                      p, nullptr, amount, false, retiredEffects);
                    if (!redirect.refusal.isEmpty()) {
                        return redirect.refusal;
                    }
                    if (redirect.applies()) {
                        const QString reason = dealRedirected(redirect, amount);
                        if (!reason.isEmpty()) {
                            return reason;
                        }
                        continue;
                    }
                    // FX-PREVENT: a resolved Effect that prevents all of this damage.
                    if (preventedByEffect(p, nullptr, amount)) {
                        if (!effectRefusal.isEmpty()) {
                            return effectRefusal;
                        }
                        continue;
                    }
                    const int replaced = replacedByPermanents(p, nullptr, amount);
                    if (replaced <= 0) {
                        continue;
                    }
                    const int rest = replaced; // the player's shield was used with the other lines
                    if (rest == amount) {
                        hurtNow.append(p);
                    } else if (rest > 0) {
                        Step hurt{Step::Life, {p}, -rest};
                        hurt.dealsDamage = true;
                        steps.append(hurt);
                    }
                }
                if (hurtNow.isEmpty()) {
                    return QString();
                }
                Step hurt{Step::Life, hurtNow, -amount};
                hurt.dealsDamage = true;
                steps.append(hurt);
                return QString();
            };
            QString reason;
            if (api == QLatin1String("DamageAll")) {
                // L6a: "each <card> target player controls": the one targeted player's permanents only.
                Server_Player *onlyPlayer = nullptr;
                if (targeted) {
                    if (allTargets.size() != 1 || !allTargets.first().player || allTargets.first().card) {
                        return QStringLiteral("DamageAll needs one targeted player; resolve it by hand");
                    }
                    onlyPlayer = allTargets.first().player;
                }
                if (link.has(QStringLiteral("ValidCards"))) {
                    const QString valid = link.param(QStringLiteral("ValidCards"));
                    const rules::ValidSelector selector = rules::ValidSelector::parse(valid);
                    for (Server_Player *p : players) {
                        if (onlyPlayer && p != onlyPlayer) {
                            continue;
                        }
                        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
                        for (Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
                            if (!serverrules::exists(permanent)) {
                                continue; // PHASING
                            }
                            rules::CardFacts permanentFacts = factsOf(library, permanent, p == caster,
                                                                      sourcePermanent && permanent == sourcePermanent);
                            if (onlyPlayer) {
                                permanentFacts.targetPlayerKnown = true;
                                permanentFacts.controlledByTarget = true;
                            }
                            if (caster && caster->getGame()) {
                                // Q1c: `blockingSource` / `blockedBySource` read the source's combat entry.
                                serverrules::fillCombatRelations(permanentFacts, permanent, sourcePermanent, nullptr,
                                                                 caster->getGame()->getCombat(), caster,
                                                                 &remembered.cards);
                            }
                            const rules::Match m = selector.matches(permanentFacts);
                            if (m == rules::Match::Unknown) {
                                return QStringLiteral("can't tell whether %1 is %2; resolve it by hand")
                                    .arg(nameOf(permanent), valid);
                            }
                            if (m == rules::Match::Yes) {
                                reason = damageCard(permanent, p, amount);
                                if (!reason.isEmpty()) {
                                    return halted ? prompts.refusal : reason;
                                }
                            }
                        }
                    }
                }
                if (link.has(QStringLiteral("ValidPlayers"))) {
                    reason = damagePlayers(definedPlayers(link.param(QStringLiteral("ValidPlayers")).trimmed()));
                }
            } else if (targeted && link.has(QStringLiteral("DividedAsYouChoose"))) {
                // Divided damage: the caster splits the total among the targets (at least 1 each) through a DIVIDE
                // prompt. One target takes it all without asking. Answers are replayed like any other prompt.
                int total = 0;
                if (!effectsupport::amountOf(link, QStringLiteral("DividedAsYouChoose"), handlerContext, &total) ||
                    total < 0) {
                    return QStringLiteral("this spell has no divided amount the server can read");
                }
                QList<Target> hit;
                for (const Target &each : allTargets) {
                    if (each.card || each.player) {
                        hit.append(each);
                    }
                }
                if (hit.size() > total) {
                    return QStringLiteral(
                               "%1 targets share only %2 damage, but each needs at least 1; resolve it by hand")
                        .arg(hit.size())
                        .arg(total);
                }
                QList<int> split;
                if (!divideAmong(hit, total, QStringLiteral("damage"), split)) {
                    return prompts.refusal; // empty when cursor->needed holds the question to ask
                }
                for (int i = 0; i < hit.size() && i < split.size(); ++i) {
                    if (hit[i].card) {
                        reason = damageCard(hit[i].card, hit[i].controller, split[i]);
                        if (!reason.isEmpty()) {
                            return halted ? prompts.refusal : reason;
                        }
                    } else if (split[i] > 0) {
                        if (!hit[i].player->hasLifeCounter()) {
                            return QStringLiteral("%1 has no life counter").arg(hit[i].player->getPlayerName());
                        }
                        const effectsupport::DamageRedirect redirect = effectsupport::damageRedirect(
                            game, library, effectDamageSource, effectDamageSourceController, hit[i].player, nullptr,
                            split[i], false, retiredEffects);
                        if (!redirect.refusal.isEmpty()) {
                            return redirect.refusal;
                        }
                        if (redirect.applies()) {
                            reason = dealRedirected(redirect, split[i]);
                            if (!reason.isEmpty()) {
                                return halted ? prompts.refusal : reason;
                            }
                            continue;
                        }
                        if (preventedByEffect(hit[i].player, nullptr, split[i])) {
                            if (!effectRefusal.isEmpty()) {
                                return effectRefusal;
                            }
                            continue;
                        }
                        const int replaced = replacedByPermanents(hit[i].player, nullptr, split[i]);
                        if (replaced <= 0) {
                            continue;
                        }
                        const int rest = replaced; // the player's shield was used with the other lines
                        if (rest <= 0) {
                            continue;
                        }
                        Step hurt{Step::Life, {hit[i].player}, -rest};
                        hurt.dealsDamage = true;
                        steps.append(hurt);
                    }
                }
            } else if (targeted || earliertargets::names(defined)) {
                // Every arrow's target takes the damage (Defined$ Targeted: the earlier link's, still in allTargets):
                // cards one by one, then the players together.
                QList<Server_Player *> hurtPlayers;
                for (const Target &each : allTargets) {
                    if (each.card) {
                        reason = damageCard(each.card, each.controller, amount);
                        if (!reason.isEmpty()) {
                            return halted ? prompts.refusal : reason;
                        }
                    } else if (each.player) {
                        hurtPlayers.append(each.player);
                    }
                }
                if (!hurtPlayers.isEmpty()) {
                    reason = damagePlayers(hurtPlayers);
                }
            } else if (Target hit; resolvearms::triggeredTargetPermanent(armContext, defined, hit)) {
                if (hit.card) {
                    reason = damageCard(hit.card, hit.controller, amount);
                }
            } else {
                // DAMAGE-DEFINED: Self, Enchanted, Equipped, Remembered, TriggeredCard, TriggeredAttacker; false
                // falls back to the player-named forms (You, Opponent, ...).
                QList<EffectTarget> definedCards;
                QString definedReason;
                if (resolvearms::resolveDamageDefinedCards(armContext, defined, definedCards, definedReason)) {
                    if (!definedReason.isEmpty()) {
                        return definedReason;
                    }
                    for (const EffectTarget &each : definedCards) {
                        reason = damageCard(each.card, each.controller, amount);
                        if (!reason.isEmpty()) {
                            return halted ? prompts.refusal : reason;
                        }
                    }
                } else {
                    reason = damagePlayers(definedPlayers(defined));
                }
            }
            if (!reason.isEmpty()) {
                return halted ? prompts.refusal : reason;
            }
            if (const QString dying = resolvearms::planDyingExile(armContext, link); !dying.isEmpty()) {
                return dying;
            }
            resolvearms::rememberDamaged(armContext, link, damagedByLink);
            ++supportedEffects;
        } else if (api == QLatin1String("PutCounter") || api == QLatin1String("RemoveCounter") ||
                   api == QLatin1String("PutCounterAll")) {
            const QString type = link.param(QStringLiteral("CounterType")).trimmed();
            int count = 0;
            if (!effectsupport::amountOf(link, QStringLiteral("CounterNum"), handlerContext, &count,
                                         QStringLiteral("1")) ||
                count <= 0) {
                return QStringLiteral("this effect has no counter amount the server can read");
            }
            const int signedCount = api == QLatin1String("RemoveCounter") ? -count : count;
            if (api != QLatin1String("RemoveCounter")) {
                // COUNTER-REPLACE: a line the server can't read (a player's counters, another amount) keeps this by
                // hand.
                if (const QString reason = blocked(rules::ReplacementSpec::AddCounterEvent); !reason.isEmpty()) {
                    return reason;
                }
            }
            auto addCounters = [&](Server_Card *permanent, Server_Player *battlefield, int share = 0) {
                const int shareSigned = share > 0 ? share : signedCount; // a divided share replaces the whole amount
                if (leaving.contains(permanent)) {
                    return QStringLiteral("%1 would get counters after leaving the battlefield; resolve it by hand")
                        .arg(nameOf(permanent));
                }
                if (permanent->counterIdForType(type) < 0) {
                    return QStringLiteral("%1 can't hold another kind of counter (%2); resolve it by hand")
                        .arg(nameOf(permanent), type);
                }
                // COUNTER-REPLACE: "that many plus one", doubling and the like, per permanent that gets the counters.
                const int landing = shareSigned > 0
                                        ? effectsupport::replacedCounterCount(library, players, permanent, battlefield,
                                                                              type, shareSigned, caster)
                                        : shareSigned;
                Step step{Step::NamedCounter, {}, landing};
                step.card = permanent;
                step.controller = battlefield;
                step.counterType = type;
                steps.append(step);
                return QString();
            };
            QString reason;
            if (api == QLatin1String("PutCounterAll")) {
                const QString valid = link.param(QStringLiteral("ValidCards"));
                const rules::ValidSelector selector = rules::ValidSelector::parse(valid);
                if (targeted && (!target.player || target.card || allTargets.size() != 1)) {
                    return QStringLiteral("this spell targets a card, not a player");
                }
                for (Server_Player *p : players) {
                    if (targeted && p != target.player) {
                        continue; // "each creature target player controls"
                    }
                    Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
                    for (Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
                        if (!serverrules::exists(permanent)) {
                            continue; // PHASING
                        }
                        rules::CardFacts facts =
                            factsOf(library, permanent, p == caster, sourcePermanent && permanent == sourcePermanent);
                        if (caster && caster->getGame()) {
                            // Q1c: `blockingSource` / `blockedBySource` read the source's combat entry.
                            serverrules::fillCombatRelations(facts, permanent, sourcePermanent, nullptr,
                                                             caster->getGame()->getCombat(), caster, &remembered.cards);
                        }
                        if (!remembered.pendingTokenGroups.isEmpty()) {
                            // W16-REMEMBER-TOKENS: the remembered tokens aren't made yet, so nothing here is one of
                            // them.
                            facts.rememberedKnown = true;
                            facts.isRemembered = remembered.cards.contains(permanent);
                        }
                        const rules::Match m = selector.matches(facts);
                        if (m == rules::Match::Unknown) {
                            return QStringLiteral("can't tell whether %1 is %2; resolve it by hand")
                                .arg(nameOf(permanent), valid);
                        }
                        if (m == rules::Match::Yes) {
                            reason = addCounters(permanent, p);
                            if (!reason.isEmpty()) {
                                return reason;
                            }
                        }
                    }
                }
            } else if (targeted) {
                if (!target.card) {
                    return QStringLiteral("this spell targets a card, not a player");
                }
                // FIGHT-DIVIDED: DividedAsYouChoose$ splits the counters among the targets through the same DIVIDE
                // prompt as divided damage.
                const bool divided =
                    api == QLatin1String("PutCounter") && link.has(QStringLiteral("DividedAsYouChoose"));
                QList<int> split;
                if (divided) {
                    int total = 0;
                    if (!effectsupport::amountOf(link, QStringLiteral("DividedAsYouChoose"), handlerContext, &total) ||
                        total <= 0) {
                        return QStringLiteral("this spell has no divided amount the server can read");
                    }
                    if (allTargets.size() > total) {
                        return QStringLiteral(
                                   "%1 targets share only %2 counters, but each needs at least 1; resolve it by hand")
                            .arg(allTargets.size())
                            .arg(total);
                    }
                    for (const Target &each : allTargets) {
                        if (!each.card) {
                            return QStringLiteral("this spell targets a card, not a player");
                        }
                    }
                    if (!divideAmong(allTargets, total, QStringLiteral("%1 counters").arg(type), split)) {
                        return prompts.refusal; // empty when cursor->needed holds the question to ask
                    }
                }
                for (int i = 0; i < allTargets.size(); ++i) {
                    const Target &each = allTargets[i];
                    if (!each.card) {
                        return QStringLiteral("this spell targets a card, not a player");
                    }
                    reason = addCounters(each.card, each.controller, divided && i < split.size() ? split[i] : 0);
                    if (!reason.isEmpty()) {
                        break;
                    }
                }
            } else if (const QString who = link.param(QStringLiteral("Defined")).trimmed();
                       who == QLatin1String("TriggeredCard") || who == QLatin1String("TriggeredCardLKICopy")) {
                // The permanent whose entering set the trigger off, while it is still on a battlefield.
                Server_Card *entered = card->getOfferedEventCard();
                Server_CardZone *enteredZone = entered ? entered->getZone() : nullptr;
                auto *enteredController =
                    enteredZone ? qobject_cast<Server_Player *>(enteredZone->getPlayer()) : nullptr;
                // Rule 400.7: a card that has since changed zone is a new object (getOfferedEventCard is null then), so
                // this part of the effect does nothing; it never lands on a different object.
                if (enteredController && enteredZone->getName() == QLatin1String(ZoneNames::TABLE)) {
                    reason = addCounters(entered, enteredController);
                }
            } else if (const rules::DefinedSpec named =
                           rules::DefinedSpec::parse(link.param(QStringLiteral("Defined")));
                       named.kind != rules::DefinedSpec::Self && named.kind != rules::DefinedSpec::Unsupported) {
                // COUNTERS-DEFINED: Targeted, Remembered, Enchanted and Equipped through the Defined resolver.
                QList<EffectTarget> subjects;
                if (named.kind == rules::DefinedSpec::Remembered && !remembered.pendingTokenGroups.isEmpty() &&
                    remembered.cards.isEmpty()) {
                    // TOKEN-ATEOT: counters on the tokens an earlier RememberTokens link makes. They do not exist yet,
                    // so each group gets a step that finds its tokens when it runs. A counter-amount replacement would
                    // need the new token's facts, so any on the board keeps this by hand.
                    if (api != QLatin1String("PutCounter")) {
                        return QStringLiteral(
                            "this effect acts on tokens made earlier in this resolve; resolve it by hand");
                    }
                    for (Server_Player *p : players) {
                        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
                        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
                            const rules::CardFace *holderFace =
                                holder->getFaceDown() ? nullptr : faceOf(library, holder);
                            for (const rules::ScriptAbility &r :
                                 holderFace ? holderFace->replacements : QList<rules::ScriptAbility>()) {
                                if (rules::cachedReplacementSpec(*holderFace, r).kind ==
                                    rules::ReplacementSpec::CounterAmountLine) {
                                    return QStringLiteral(
                                        "a replacement effect changes counters; put them on the new tokens by hand");
                                }
                            }
                        }
                    }
                    if (Server_Card::normalizeCounterType(type).isEmpty()) {
                        return QStringLiteral("the new tokens can't hold %1 counters; resolve it by hand").arg(type);
                    }
                    for (int group : remembered.pendingTokenGroups) {
                        Step step{Step::NamedCounter, {}, signedCount};
                        step.tokenGroup = group;
                        step.counterType = type;
                        steps.append(step);
                    }
                } else if (const QString why =
                               definedresolver::resolveCards(named, handlerContext, ZoneNames::TABLE, subjects);
                           !why.isEmpty()) {
                    return why;
                }
                for (const EffectTarget &each : subjects) {
                    reason = addCounters(each.card, each.controller);
                    if (!reason.isEmpty()) {
                        break;
                    }
                }
            } else {
                // Defined$ Self: the permanent an offered trigger came from, while it is still on a battlefield.
                // KW-SUSPEND: RemoveCounter also reaches a source card in exile (a suspended card's time counters).
                Server_CardZone *zone = sourcePermanent ? sourcePermanent->getZone() : nullptr;
                auto *controller = zone ? qobject_cast<Server_Player *>(zone->getPlayer()) : nullptr;
                const bool exiledSource = controller && api == QLatin1String("RemoveCounter") &&
                                          zone->getName() == QLatin1String(ZoneNames::EXILE) &&
                                          !sourcePermanent->getFaceDown();
                if (!controller || (zone->getName() != QLatin1String(ZoneNames::TABLE) && !exiledSource)) {
                    return QStringLiteral("%1 needs its own permanent on the battlefield; resolve it by hand").arg(api);
                }
                reason = addCounters(sourcePermanent, controller);
            }
            if (!reason.isEmpty()) {
                return reason;
            }
            ++supportedEffects;
        } else if (api == QLatin1String("Token") && (!targeted || tokenOwnerReadsTarget(link))) {
            const int baseTokensPlanned = tokensPlanned;
            effectsupport::TokenPlan tokenPlan;
            tokenPlan.total = tokensPlanned;
            if (const QString reason = effectsupport::planTokens(library, link, tokenPlan, &handlerContext);
                !reason.isEmpty()) {
                return reason;
            }
            if (tokenPlan.owner.kind == rules::PlayerSpec::Kind::TargetedController && !targetedController) {
                return QStringLiteral("this effect needs a targeted permanent or spell's controller");
            }
            QList<Server_Player *> tokenOwners;
            if (const QString ownerRefusal =
                    definedresolver::resolvePlayers(tokenPlan.owner, handlerContext, tokenOwners);
                !ownerRefusal.isEmpty()) {
                return ownerRefusal;
            }
            if (tokenPlan.owner.kind == rules::PlayerSpec::Kind::TargetedAndYou && !handlerContext.targetPlayer) {
                return QStringLiteral("the targeted player is not here; create the tokens by hand");
            }
            if (tokenPlan.owner.kind == rules::PlayerSpec::Kind::TargetedPlayer && tokenOwners.isEmpty()) {
                return QStringLiteral("the targeted player is not here; create the tokens by hand");
            }
            if (tokenPlan.owner.kind == rules::PlayerSpec::Kind::Promised && tokenOwners.isEmpty()) {
                return QStringLiteral("the player the gift was promised to is gone; resolve it by hand");
            }
            if (tokenPlan.owner.kind == rules::PlayerSpec::Kind::TriggeredCardController && tokenOwners.isEmpty()) {
                return QStringLiteral(
                    "the event card's controller is not known or has left the game; create the tokens by hand");
            }
            int batchSum = 0;
            for (const auto &made : tokenPlan.tokens) {
                batchSum += made.second;
            }
            int runningTotal = baseTokensPlanned;
            QList<PreMoveEnterItem> tokenEnterItems;
            int createStepCount = 0;
            for (Server_Player *tokenOwner : tokenOwners) {
                effectsupport::TokenPlan perOwnerPlan = tokenPlan;
                perOwnerPlan.total = runningTotal + batchSum;
                // DOUBLE-TOKEN: replacement effects that change how many tokens are created under tokenOwner's control.
                if (const QString reason = effectsupport::applyTokenReplacements(library, handlerContext.players,
                                                                                 tokenOwner, perOwnerPlan);
                    !reason.isEmpty()) {
                    return reason;
                }
                runningTotal = perOwnerPlan.total;
                for (const auto &made : perOwnerPlan.tokens) {
                    for (int n = 0; n < made.second; ++n) {
                        plannedTokenFacts.append(effectsupport::plannedTokenFacts(
                            library, made.first, tokenOwner == caster, perOwnerPlan.tapped, perOwnerPlan.pt));
                    }
                }
                Step step{Step::CreateTokens, {}, 0};
                step.controller = tokenOwner;
                step.endStepAction = static_cast<int>(perOwnerPlan.atEot);
                step.tokenGroup = nextTokenGroup++;
                if (perOwnerPlan.rememberTokens) {
                    remembered.pendingTokenGroups.append(step.tokenGroup);
                }
                step.tapped = perOwnerPlan.tapped;
                if (perOwnerPlan.attacking != rules::TokenEffect::Attacking::None && perOwnerPlan.total > 0 &&
                    game->getActivePlayer() == tokenOwner->getPlayerId() &&
                    game->getActivePhase() >= combat::FIRST_PHASE && game->getActivePhase() <= combat::LAST_PHASE &&
                    game->getCombat().isActive()) {
                    // TOKEN-ATTACKING (rule 508.4): made during combat, the tokens join it attacking, never declared.
                    using Attacking = rules::TokenEffect::Attacking;
                    const CombatState &combatNow = game->getCombat();
                    auto attackOf = [&](const Server_Card *attacker) -> const CombatAttack * {
                        auto *zone = attacker ? attacker->getZone() : nullptr;
                        auto *ctrl = zone ? qobject_cast<Server_Player *>(zone->getPlayer()) : nullptr;
                        return ctrl ? combatNow.findAttack(ctrl->getPlayerId(), attacker->getId()) : nullptr;
                    };
                    int defPlayer = -1;
                    int defCard = -1;
                    if (perOwnerPlan.attacking == Attacking::Player) {
                        Server_Player *rememberedPlayer = findLivePlayer(game, perOwnerPlan.attackPlayerId);
                        if (!rememberedPlayer || rememberedPlayer == tokenOwner) {
                            return QStringLiteral("the player these tokens attack is no longer in the game; put them "
                                                  "into combat by hand");
                        }
                        defPlayer = rememberedPlayer->getPlayerId();
                        if (perOwnerPlan.attackPlaneswalkers) {
                            PromptSpec spec;
                            spec.kind = PromptSpec::PickMode;
                            spec.text = QStringLiteral("Attack the player or a planeswalker they control");
                            spec.options.append(
                                {QStringLiteral("p"), QString::fromStdString(rememberedPlayer->getUserInfo()->name())});
                            if (Server_CardZone *theirTable = rememberedPlayer->getZones().value(ZoneNames::TABLE)) {
                                for (Server_Card *c : theirTable->getCards()) {
                                    if (!serverrules::exists(c)) {
                                        continue; // PHASING
                                    }
                                    const rules::CardFacts facts = serverrules::factsOf(library, c, false);
                                    if (facts.typesKnown && facts.types.contains(QStringLiteral("Planeswalker"))) {
                                        spec.options.append({QStringLiteral("c%1").arg(c->getId()), c->getName()});
                                    }
                                }
                            }
                            if (spec.options.size() > 1) {
                                spec.max = 1;
                                spec.min = 1;
                                QStringList keys;
                                if (!ask(spec, keys)) {
                                    return prompts.refusal;
                                }
                                if (!keys.isEmpty() && keys.first().startsWith(QLatin1Char('c'))) {
                                    defCard = keys.first().mid(1).toInt();
                                }
                            }
                        }
                    } else if (perOwnerPlan.attacking == Attacking::Source) {
                        const CombatAttack *source = attackOf(sourcePermanent ? sourcePermanent : card);
                        if (source) {
                            defPlayer = source->defenderPlayerId;
                            defCard = source->defenderCardId;
                        } else {
                            QList<Server_Player *> opponents;
                            for (Server_Player *p : players) {
                                if (p != tokenOwner) {
                                    opponents.append(p);
                                }
                            }
                            if (opponents.size() == 1) {
                                defPlayer = opponents.first()->getPlayerId();
                            } else if (opponents.size() > 1) {
                                PromptSpec spec;
                                spec.kind = PromptSpec::PickPlayer;
                                spec.text = QStringLiteral("Choose the player the tokens attack");
                                for (Server_Player *p : opponents) {
                                    spec.options.append({QStringLiteral("p%1").arg(p->getPlayerId()),
                                                         QString::fromStdString(p->getUserInfo()->name()),
                                                         p->getPlayerId()});
                                }
                                QStringList keys;
                                if (!ask(spec, keys)) {
                                    return prompts.refusal;
                                }
                                if (!keys.isEmpty()) {
                                    defPlayer = keys.first().mid(1).toInt();
                                }
                            }
                        }
                    } else {
                        const CombatAttack *triggered = attackOf(card->getOfferedEventCard());
                        if (!triggered) {
                            return QStringLiteral("the attacker these tokens follow is no longer attacking; put them "
                                                  "into combat by hand");
                        }
                        defPlayer = triggered->defenderPlayerId;
                        defCard = perOwnerPlan.attacking == Attacking::TriggeredTarget ? triggered->defenderCardId : -1;
                    }
                    if (defPlayer >= 0 && findLivePlayer(game, defPlayer)) {
                        step.attackIn = true;
                        step.attackPlayerId = defPlayer;
                        step.attackCardId = defCard;
                    }
                }
                step.tokens = perOwnerPlan.tokens;
                step.tokenPt = perOwnerPlan.pt;
                if (!perOwnerPlan.pumpKeywords.isEmpty()) {
                    // W11-TOKEN-PUMP: a template buff; the CreateTokens step gives each new token a copy.
                    EndOfTurnBuff grant;
                    grant.addKeywords = perOwnerPlan.pumpKeywords;
                    if (!perOwnerPlan.pumpUntilEndOfTurn) {
                        grant.duration = serverrules::Duration::permanent();
                    }
                    grant.sourceName = nameOf(card);
                    step.buffs.append(grant);
                }
                bool ownerHasTokens = false;
                for (const auto &made : perOwnerPlan.tokens) {
                    if (made.second <= 0) {
                        continue;
                    }
                    ownerHasTokens = true;
                    const auto tokScript = library.findToken(made.first);
                    const QString label = tokScript ? rules::tokenAppearance(tokScript->faces[0]).name : made.first;
                    for (int n = 0; n < made.second; ++n) {
                        PreMoveEnterItem enterItem;
                        enterItem.controller = tokenOwner;
                        enterItem.tokenScript = made.first;
                        enterItem.displayName = label;
                        enterItem.token = true;
                        enterItem.effectTapped = perOwnerPlan.tapped;
                        tokenEnterItems.append(enterItem);
                    }
                }
                if (ownerHasTokens) {
                    ++createStepCount;
                }
                steps.append(step);
            }
            if (!tokenEnterItems.isEmpty()) {
                QList<EnterPlan> tokenPlans;
                QString staleError;
                if (!EnterBatch::planPreMove(game, library, tokenEnterItems, ask, tokenPlans, leaving, &staleError)) {
                    return staleError.isEmpty() ? prompts.refusal : staleError;
                }
                const auto pass = repeatPass.constFind(linkIndex);
                const int group = pass == repeatPass.constEnd() ? -1 : pass->first;
                if (group >= 0 && onlyMakesTokens(group) && (deferredTokenGroup < 0 || deferredTokenGroup == group)) {
                    deferredTokenGroup = group;
                    deferredTokenPlans.append(tokenPlans);
                    deferredCreateSteps += createStepCount;
                } else {
                    flushDeferredTokens();
                    Step commitStep{Step::Handler, {}, 0};
                    commitStep.effect = std::make_shared<CommitTokenEnterEffect>(game, &library, createStepCount,
                                                                                 std::move(tokenPlans));
                    steps.append(commitStep);
                }
            }
            tokensPlanned = runningTotal;
            ++supportedEffects;
        } else if ((api == QLatin1String("Discard") || api == QLatin1String("Sacrifice")) &&
                   (!targeted || target.player)) {
            resolvearms::ArmOutcome outcome;
            const QString armReason =
                resolvearms::planDiscardSacrificeArm(armContext, link, api, defined, targeted, outcome);
            if (outcome == resolvearms::ArmOutcome::Return) {
                return armReason;
            }
            if (outcome == resolvearms::ArmOutcome::Break) {
                restoreChangedIfNoStep();
                break;
            }
        } else if ((api == QLatin1String("Pump") && (targeted || link.has(QStringLiteral("Defined")))) ||
                   (api == QLatin1String("PumpAll"))) {
            resolvearms::ArmOutcome outcome;
            const QString armReason = resolvearms::planPumpArm(armContext, link, api, targeted, outcome);
            if (outcome == resolvearms::ArmOutcome::Return) {
                return halted ? prompts.refusal : armReason; // PUMP-PARAMS: KWChoice asked a question
            }
            if (outcome == resolvearms::ArmOutcome::Break) {
                restoreChangedIfNoStep();
                break;
            }
        } else if (targeted) {
            return QStringLiteral("%1 with a target is not resolved by the server yet").arg(api);
        } else if (api != QLatin1String("Cleanup")) {
            return QStringLiteral("%1 is not resolved by the server yet").arg(api);
        }
        restoreChangedIfNoStep();
    }
    flushDeferredTokens();
    flushGuard(); // F1-5: the last link's steps get their guard
    // P3b: the Effect exiles itself after its static body ran; undo puts the Effect back.
    if (seg.retireOfferedEffect && pausedAtLink < 0) {
        Step retire{Step::Handler, {}, 0};
        retire.effect = std::make_shared<RetireEffectEffect>(game, rules::effectIdOfOffer(card->getOfferedTrigger()));
        steps.append(retire);
        ++supportedEffects;
    }
    // F3-4: a permanent whose other ability reads what this chain remembered keeps it. The write is the last planned
    // step, so the cards are recorded where this resolve left them. Refused chains never get here (see
    // noteRefusedRemember).
    if (!seg.planOnly && pausedAtLink < 0 && !syntheticInitiativeOffer && sourcePermanent &&
        sourcePermanent->getZone() && sourcePermanent->getZone()->getName() == QLatin1String(ZoneNames::TABLE) &&
        !conditionLapsed && !fizzled && !choiceResolvedToNoOp) {
        const rules::MemoryUse use = rules::memoryUseOf(face);
        if (use.persistsRemembered && rules::chainRemembers(face, firstLink)) {
            if (sourcePermanent->isRememberedMissed() || use.writerUnsupported) {
                // already unknown for good: nothing to write
            } else {
                const auto addStep = [&steps](const std::shared_ptr<PlannedEffect> &effect) {
                    Step step{Step::Handler, {}, 0};
                    step.effect = effect;
                    steps.append(step);
                };
                if (remembered.cleared) {
                    addStep(effecthandlers::makeRememberEffect(sourcePermanent, {}, {},
                                                               effecthandlers::RememberMode::Clear));
                }
                if (remembered.produced || !remembered.pendingTokenGroups.isEmpty()) {
                    QList<int> playerIds;
                    for (const Server_Player *each : remembered.players) {
                        playerIds.append(each->getPlayerId());
                    }
                    const bool known = sourcePermanent->isRememberedKnown() || remembered.cleared;
                    const effecthandlers::RememberMode mode =
                        known ? effecthandlers::RememberMode::Append : effecthandlers::RememberMode::Replace;
                    if (remembered.pendingTokenGroups.isEmpty()) {
                        addStep(effecthandlers::makeRememberEffect(sourcePermanent, remembered.cards, playerIds, mode));
                    } else { // the tokens exist only once the plan runs
                        addStep(std::make_shared<RememberWithTokensEffect>(sourcePermanent, remembered.cards, playerIds,
                                                                           remembered.pendingTokenGroups, mode));
                    }
                }
            }
        }
    }
    const int plannedLinkSteps = int(steps.size()); // the lethal pass and what follows it come after these
    const bool pausing = pausedAtLink >= 0;
    seg.pausedOut = pausing;

    if (seg.isResume || seg.planOnly) {
        for (const Step &step : steps) {
            if (step.kind != Step::Discard || step.players.isEmpty()) {
                continue;
            }
            Server_Player *picker = step.players.first();
            for (const Server_Card *c : step.discarded) {
                if (step.discardRedirects.contains(c->getId())) {
                    continue;
                }
                const effectsupport::MoveVerdict verdict = moveVerdict(
                    library, players, c, picker, picker, QStringLiteral("Hand"), QStringLiteral("Graveyard"));
                const bool madness = verdict.redirector == c && verdict.zone == QLatin1String(ZoneNames::EXILE);
                if (verdict.blocker || (verdict.redirector && !madness)) {
                    if (seg.paused) {
                        seg.paused->redirected = true;
                    }
                    return QStringLiteral("a replacement effect changes where discarded cards go");
                }
            }
        }
    }

    if (!definedRefusal.isEmpty()) {
        return definedRefusal;
    }
    if (supportedEffects == 0 && !choiceResolvedToNoOp && !fizzled) {
        if (!firstUnmodelledReason.isEmpty()) {
            return firstUnmodelledReason;
        }
        if (support.vetoed) {
            gaplog::recordGaps(game, support.vetoReasons, card->getName(), QStringLiteral("veto"), {},
                               QStringLiteral("resolve"));
            return QStringLiteral("this card has effects the server does not automate (%1)")
                .arg(support.vetoReasons.join(QStringLiteral(", ")));
        }
        gaplog::recordGaps(game, fullReasons, card->getName(), QStringLiteral("SP"), {}, QStringLiteral("resolve"));
        return QStringLiteral("not automated yet (%1)").arg(fullReasons.join(QStringLiteral(", ")));
    }
    if (pausing && spellPlaced) {
        return QStringLiteral("%1 puts itself onto the battlefield; resolve it by hand").arg(nameOf(card));
    }

    if (seg.planOnly) {
        if (!pausing && !card->isOfferedTrigger() && !spellPlaced) {
            Server_Player *spellOwner = caster;
            if (!card->getDestroyOnZoneChange()) {
                if (const QString reason = findOwner(game, card, caster, spellOwner); !reason.isEmpty()) {
                    return reason;
                }
            }
            const effectsupport::MoveVerdict checkVerdict = moveVerdict(
                library, players, card, caster, spellOwner, QStringLiteral("Stack"), QStringLiteral("Graveyard"));
            if (const Server_Card *replacer = checkVerdict.blocker ? checkVerdict.blocker
                                              : checkVerdict.zone == QLatin1String(ZoneNames::DECK)
                                                  ? checkVerdict.redirector
                                                  : nullptr) {
                return QStringLiteral("%1 changes where cards go; resolve it by hand").arg(nameOf(replacer));
            }
        }
        return {};
    }

    // Lethal damage: state-based actions are only checked once the whole chain is done, so creatures with
    // marked + new damage at or above their toughness leave in one last step, which undo brings back.
    struct Flag
    {
        Server_Card *card;
        QString reason;
    };
    QList<Flag> flags;
    QSet<const Server_Card *> killed;
    if (!pausing) {
        if (seg.isResume) {
            for (const auto &prior : seg.priorDealt) {
                Server_Card *creature = prior.first.data();
                if (!creature || !creature->getZone() ||
                    creature->getZone()->getName() != QLatin1String(ZoneNames::TABLE)) {
                    continue;
                }
                auto *ctrl = qobject_cast<Server_Player *>(creature->getZone()->getPlayer());
                if (ctrl && !damageOrder.contains(creature)) {
                    damageOrder.append(creature);
                    damageController.insert(creature, ctrl);
                }
            }
        }
        lethalPhase = true;
        Step lethal{Step::LeaveBattlefield, {}, 0};
        for (Server_Card *creature : damageOrder) {
            int toughness = 0;
            const int total = creature->getDamage() + plannedDamage.value(creature);
            if (!toughnessOf(library, creature, toughness)) {
                flags.append({creature, QStringLiteral("its toughness is not known")});
            } else if (total > 0 && total >= toughness - plannedCounterLoss.value(creature)) {
                // F2-7: the toughness shown still counts the +1/+1 counters this plan takes off.
                if (isIndestructible(library, creature)) {
                    flags.append({creature, QStringLiteral("it is indestructible")});
                } else if (wouldRegenerate(game, library, damageController.value(creature), creature)) {
                    if (regenerating.contains(creature)) {
                        return QStringLiteral("%1 would regenerate twice; resolve it by hand").arg(nameOf(creature));
                    }
                    regenerating.insert(creature);
                    Step regen{Step::Regenerate, {}, 0};
                    regen.card = creature;
                    regen.controller = damageController.value(creature);
                    regenerateSteps.append(regen);
                } else if (hasRegenerate(library, creature)) {
                    flags.append({creature, QStringLiteral("it can regenerate")});
                } else {
                    const QString reason =
                        resolvearms::leaveOrExile(armContext, creature, damageController.value(creature), lethal);
                    if (reason.isEmpty()) {
                        killed.insert(creature);
                    } else {
                        flags.append({creature, reason});
                    }
                }
            }
        }
        if (!lethal.cards.isEmpty()) {
            steps.append(lethal);
        }
        for (const Step &regen : regenerateSteps) {
            steps.append(regen);
        }
    }

    for (const Step &redirected : redirectedSteps) {
        steps.append(redirected);
    }
    // BOON: the one-shot trigger of a boon Effect has resolved; the Effect is used up with it. The step is last, so
    // undo restores the Effect after the trigger's own steps are taken back.
    if (!pausing && card->isOfferedTrigger() && rules::isEffectTriggerOffer(card->getOfferedTrigger())) {
        const int boonId = rules::effectIdOfOffer(card->getOfferedTrigger());
        for (const EffectStatic &entry : game->getEffectStatics()) {
            if (entry.id == boonId && entry.boon) {
                Step retire{Step::Handler, {}, 0};
                retire.effect = std::make_shared<RetireEffectEffect>(game, boonId);
                steps.append(retire);
                break;
            }
        }
    }

    // The spell itself goes from the stack to the graveyard (offered triggers are ability tokens, not spells).
    effectsupport::MoveVerdict spellVerdict;
    bool flashbackExile = false;
    bool adventureExile = false;        // FACES-S: an adventure half that resolved is exiled "on an adventure"
    Server_Player *spellOwner = caster; // CAST-OTHERS: a card cast from another player's exile goes back to them
    if (!card->isOfferedTrigger() && !spellPlaced && !card->getDestroyOnZoneChange()) {
        if (const QString reason = findOwner(game, card, caster, spellOwner); !reason.isEmpty()) {
            return reason;
        }
    }
    QList<std::shared_ptr<PlannedEffect>> spellFollowUp;
    if (!pausing && !card->isOfferedTrigger()) {
        const effectsupport::MoveFollowUpPlanner planSpellFollowUp = [&](const effectsupport::MoveFollowUp &body) {
            return effecthandlers::planMoveBodyFollowUp(game, library, players, ask, body, caster, spellOwner,
                                                        spellFollowUp);
        };
        spellVerdict = moveVerdict(library, players, card, caster, spellOwner, QStringLiteral("Stack"),
                                   spellPlaced ? QStringLiteral("Battlefield") : QStringLiteral("Graveyard"),
                                   effectsupport::DiscardCause::Unknown, false, planSpellFollowUp);
        // A redirect to the library would give the spell a new id undo can't find: that one stays manual.
        if (const Server_Card *replacer = spellVerdict.blocker ? spellVerdict.blocker
                                          : spellVerdict.zone == QLatin1String(ZoneNames::DECK)
                                              ? spellVerdict.redirector
                                              : nullptr) {
            return QStringLiteral("%1 changes where cards go; resolve it by hand").arg(nameOf(replacer));
        }
        // ALT-S2: a spell cast from the graveyard with Flashback is exiled instead of going to the graveyard. A
        // redirect to exile that already applies stays the one that is announced.
        // PLAY-REPLACE-GRAVEYARD: a spell cast by a Play with `ReplaceGraveyard$ Exile` takes the same exile.
        const bool flashbackCast =
            card->getCastFromZone() == QLatin1String(ZoneNames::GRAVE) && !card->getFaceDown() &&
            rules::AltCastSpec::firstSupported(face, rules::AltCastSpec::Flashback).kind != rules::AltCastSpec::None;
        if (!spellPlaced && (flashbackCast || card->getExileInsteadOfGrave()) &&
            !(spellVerdict.redirector && spellVerdict.zone == QLatin1String(ZoneNames::EXILE))) {
            spellVerdict.redirector = nullptr;
            spellVerdict.zone = ZoneNames::EXILE;
            spellFollowUp.clear();
            flashbackExile = true;
        }
        if (!spellPlaced && !fizzled && !flashbackExile && !card->getDestroyOnZoneChange() && !card->getFaceDown() &&
            seg.choiceAlternateMode == QLatin1String("Adventure") && seg.choiceFaceIndex == 1 &&
            !spellVerdict.redirector) {
            spellVerdict.zone = ZoneNames::EXILE;
            spellFollowUp.clear();
            adventureExile = true;
        }
    }

    // ALT-S3: a spell whose Buyback cost was paid returns to its owner's hand instead of the graveyard. Flashback's
    // exile wins; a spell that is a copy has nothing to return; a replacement that already moves it is left to the
    // player.
    bool buybackToHand = false;
    if (!pausing && !card->isOfferedTrigger() && !spellPlaced && !flashbackExile && !adventureExile && !fizzled &&
        card->isBuybackPaid() && !card->getDestroyOnZoneChange()) {
        if (spellVerdict.redirector) {
            return QStringLiteral("%1 changes where the spell goes and it has Buyback; resolve it by hand")
                .arg(nameOf(spellVerdict.redirector));
        }
        buybackToHand = true;
        spellVerdict.zone = ZoneNames::HAND;
    }

    // TGT-NONE: "Exile CARDNAME" as the last link: the resolved spell goes to exile instead of the graveyard. Flashback
    // already exiles it; Buyback's hand return wins over nothing (the script exiles it, so the two are manual
    // together).
    bool spellToExile = false;
    if (!pausing && spellSelfExile && !card->isOfferedTrigger() && !spellPlaced && !flashbackExile && !adventureExile &&
        !fizzled && !card->getDestroyOnZoneChange()) {
        if (buybackToHand) {
            return QStringLiteral("%1 exiles itself and it has Buyback; resolve it by hand").arg(nameOf(card));
        }
        spellVerdict =
            moveVerdict(library, players, card, caster, spellOwner, QStringLiteral("Stack"), QStringLiteral("Exile"));
        if (spellVerdict.blocker || spellVerdict.redirector) {
            const Server_Card *replacer = spellVerdict.blocker ? spellVerdict.blocker : spellVerdict.redirector;
            return QStringLiteral("%1 changes where the spell goes and it exiles itself; resolve it by hand")
                .arg(nameOf(replacer));
        }
        spellToExile = true;
        spellVerdict.zone = ZoneNames::EXILE;
    }

    // KW-REBOUND (CR 702.88): a spell cast from its caster's hand that resolves is exiled with a REBOUND counter; the
    // card's own upkeep trigger (CardScript::parse) offers the free cast. A countered or fizzled spell, a copy, and a
    // spell cast from another zone take the usual route. Another exile or a Buyback return stays manual.
    if (!pausing && !card->isOfferedTrigger() && !spellPlaced && !flashbackExile && !adventureExile && !fizzled &&
        !card->getDestroyOnZoneChange() && !card->getFaceDown() &&
        card->getCastFromZone() == QLatin1String(ZoneNames::HAND) &&
        face.keywords.contains(QStringLiteral("Rebound"))) {
        if (buybackToHand || spellToExile) {
            return QStringLiteral("%1 has Rebound and also moves itself; resolve it by hand").arg(nameOf(card));
        }
        const effectsupport::MoveVerdict reboundVerdict =
            moveVerdict(library, players, card, caster, spellOwner, QStringLiteral("Stack"), QStringLiteral("Exile"));
        if (reboundVerdict.blocker || reboundVerdict.redirector) {
            const Server_Card *replacer = reboundVerdict.blocker ? reboundVerdict.blocker : reboundVerdict.redirector;
            return QStringLiteral("%1 changes where the spell goes and it has Rebound; resolve it by hand")
                .arg(nameOf(replacer));
        }
        spellVerdict = reboundVerdict;
        spellVerdict.zone = ZoneNames::EXILE;
        spellToExile = true;
        exileCounters = rules::ZoneMoveSpec();
        exileCounters.withCountersType = QStringLiteral("REBOUND");
        exileCounters.withCountersAmount = 1;
    }

    evalScope.reset();
    ResolveRecord localRecord;
    ResolveRecord &record = seg.existingRecord ? *seg.existingRecord : localRecord;
    if (!seg.isResume) {
        record.casterPlayerId = caster->getPlayerId();
        record.spellCardId = card->getId();
        record.spellName = card->getFaceDown() ? QString() : card->getName();
        record.spellWasToken = card->getDestroyOnZoneChange();
        record.spellPlaced = spellPlaced;
        record.originalStackIndex = qMax(0, stack->getCards().indexOf(card));
        record.globalStackIndex = game->globalStackIndexOf(caster->getPlayerId(), card->getId());
        record.spellOwnerPlayerId = spellOwner != caster ? spellOwner->getPlayerId() : -1;
        record.spellSnapshot = snapshotCard(card, caster->getPlayerId(), caster->getPlayerId(), ZoneNames::GRAVE, 0);
        record.tableSlots = undoslots::capture(game);
        record.spellVanishedTargets = card->getVanishedTargets();
        for (const Server_Arrow *arrow : arrowsFrom(caster, card)) {
            ResolveArrowSnapshot arrowSnap;
            arrowSnap.id = arrow->getId();
            arrowSnap.arrowColor = arrow->getColor();
            arrowSnap.phaseCreated = arrow->getPhaseCreated();
            arrowSnap.phaseDeleted = arrow->getPhaseDeleted();
            arrowSnap.drawnLegality = int(arrow->getDrawnLegality());
            if (const auto *targetCard = qobject_cast<const Server_Card *>(arrow->getTargetItem())) {
                if (targetCard->getZone() && targetCard->getZone()->getPlayer()) {
                    arrowSnap.targetPlayerId = targetCard->getZone()->getPlayer()->getPlayerId();
                    arrowSnap.targetZone = targetCard->getZone()->getName();
                    arrowSnap.targetCardId = targetCard->getId();
                }
            } else if (const auto *targetPlayer = qobject_cast<const Server_Player *>(arrow->getTargetItem())) {
                arrowSnap.targetPlayerId = targetPlayer->getPlayerId();
            }
            if (arrowSnap.targetPlayerId >= 0) {
                record.spellArrows.append(arrowSnap);
            }
        }
        if (spellVerdict.redirector || flashbackExile || adventureExile || buybackToHand || spellToExile) {
            record.spellZone = spellVerdict.zone;
        }
    }

    QMap<const Server_Card *, int> dealt; // damage actually marked by this resolve, per card
    for (const auto &prior : seg.priorDealt) {
        if (prior.first) {
            dealt[prior.first.data()] = prior.second;
        }
    }
    QList<Event_GameLogNotice> notices;
    // DamageDone triggers: what dealt the damage (the permanent an offered trigger came from, else the spell) and
    // its controller. An offered trigger whose permanent is gone has no known source: nothing is offered.
    QList<TriggerEvent> damageEvents;
    Server_Card *damageSource = card->isOfferedTrigger() ? sourcePermanent : card;
    int damageSourceController = caster->getPlayerId();
    if (damageSource && damageSource != card) {
        auto *sourceOwner = damageSource->getZone() ? damageSource->getZone()->getPlayer() : nullptr;
        damageSourceController = sourceOwner ? sourceOwner->getPlayerId() : -1;
    }
    auto noteDamage = [&](Server_Player *victim, Server_Card *victimCard, int amount) {
        if (damageSource && damageSourceController != -1 && victim) {
            damageEvents.append(effectsupport::damageEvent(library, damageSource, damageSourceController, victim,
                                                           victimCard, false, false, amount));
        } else if (victim && !victimCard && game->getAutomateCardEffects()) {
            game->notePlayerDamage(victim->getPlayerId(), amount, false); // no known source, still damage
        }
    };
    for (const auto &[preventedCard, preventedAmount, preventedBy] : effectPrevented) {
        effectsupport::noticeEffectPrevented(ges, caster->getPlayerId(), preventedCard, preventedAmount, preventedBy);
    }
    const int stepsBefore = record.steps.size(); // TOKEN-ETB: the tokens this resolve creates are noted below
    QHash<int, QList<Server_Card *>> tokenGroupCards = seg.tokenGroupCards;
    QList<PreCardSnap> preRememberedCards;
    QList<PreCardSnap> preChosenCards;
    QList<PreCardSnap> preImprintedCards;
    QList<PreCardSnap> preMovedFromLib;
    QHash<const Server_Card *, resolvepause::SavedCardRef> stepRemaps;
    if (pausing) {
        for (const Server_Card *c : remembered.cards) {
            preRememberedCards.append(snapPreCard(game, c));
        }
        for (const Server_Card *c : remembered.chosen) {
            preChosenCards.append(snapPreCard(game, c));
        }
        for (const Server_Card *c : remembered.imprinted) {
            preImprintedCards.append(snapPreCard(game, c));
        }
        for (const Server_Card *c : remembered.movedFromLibrary) {
            preMovedFromLib.append(snapPreCard(game, c));
        }
    }
    const QSet<int> blessingBefore = game->getCitysBlessingHolders();
    if (spellAscends && !fizzled) {
        game->setCitysBlessing(caster->getPlayerId(), true, ges);
    }
    // The LeaveBattlefield step, also run by an unprompted sacrifice when its turn comes (F1-4).
    *leaveRunner = [&](const Step &step) {
        const int before = int(record.steps.size());
        resolvearms::runLeaveStep(
            game, library, step, [&](Server_Card *permanent) { return dealt.value(permanent, 0); }, ges, record.steps,
            notices,
            [&](int controllerId, int cardId) {
                return resolvepause::forgetOwnToken(record.steps, controllerId, cardId);
            });
        QList<QPair<int, int>> leftIds;
        for (int i = before; i < int(record.steps.size()); ++i) {
            if (record.steps.at(i).kind == ResolveUndoStep::LeaveBattlefield) {
                for (const ResolveSnapshotCard &snap : record.steps.at(i).leftBattlefield) {
                    leftIds.append({snap.playerId, snap.cardId});
                }
            }
        }
        for (const auto &pair : leftIds) {
            resolvepause::erasePriorDamageSteps(record.steps, pair.first, pair.second);
        }
    };
    int tokensNotedTo = stepsBefore;
    const auto noteCreatedTokens = [&]() {
        bool hasTokens = false;
        for (int i = tokensNotedTo; i < record.steps.size(); ++i) {
            if (record.steps[i].kind == ResolveUndoStep::CreateTokens && !record.steps[i].createdTokenIds.isEmpty()) {
                hasTokens = true;
                break;
            }
        }
        if (!hasTokens) {
            tokensNotedTo = record.steps.size();
            return;
        }
        QSet<const QObject *> alreadyEntered;
        for (const QPointer<QObject> &ptr : game->enteredCards()) {
            if (const QObject *obj = ptr.data()) {
                alreadyEntered.insert(obj);
            }
        }
        serverrules::BoardEvalScope evalScope(game, library);
        for (; tokensNotedTo < record.steps.size(); ++tokensNotedTo) {
            const ResolveUndoStep &created = record.steps[tokensNotedTo];
            if (created.kind != ResolveUndoStep::CreateTokens) {
                continue;
            }
            auto *owner = qobject_cast<Server_Player *>(game->getPlayers().value(created.playerId, nullptr));
            Server_CardZone *table = owner ? owner->getZones().value(ZoneNames::TABLE) : nullptr;
            for (int tokenId : created.createdTokenIds) {
                if (Server_Card *token = table ? table->getCard(tokenId) : nullptr) {
                    if (!alreadyEntered.contains(token)) {
                        alreadyEntered.insert(token);
                        game->noteEntered(token);
                    }
                }
            }
        }
    };
    // What one part of the resolve put onto the battlefield gets its enters replacements before the next part runs.
    // The passes of one RepeatEach are one part. Cards still waiting from before this resolve: all of it waits.
    const bool settlesParts = game->enteredCards().isEmpty();
    int settledEntries = 0;
    int partLink = -1;
    int stepIndex = -1;
    for (const Step &plannedStep : steps) {
        ++stepIndex;
        const auto nextStart = std::upper_bound(linkStarts.cbegin(), linkStarts.cend(), stepIndex);
        const int link = seg.startLinkIndex + int(nextStart - linkStarts.cbegin()) - 1;
        if (settlesParts && link != partLink && stepIndex < plannedLinkSteps) {
            const auto before = repeatPass.constFind(partLink);
            const auto now = repeatPass.constFind(link);
            const bool nextPass = before != repeatPass.constEnd() && now != repeatPass.constEnd() &&
                                  before->first == now->first && before->second != now->second;
            partLink = link;
            if (!nextPass) {
                noteCreatedTokens();
                settleEarlierEntries(game, library, settledEntries, ges);
            }
        }
        Step step = plannedStep; // F1-5: a late amount replaces the planned one for this run only
        {
            // F1-5: the step's own condition and amount are read now, against the board as the earlier steps left it
            // (CR 608.2c, 608.2h); nothing is guessed. A condition that fails does nothing and adds no undo entry.
            bool unreadable = false;
            if (step.guard) {
                const guardedeffect::Verdict verdict = step.guard(ges);
                if (verdict == guardedeffect::Verdict::Skip) {
                    continue;
                }
                unreadable = verdict == guardedeffect::Verdict::Unreadable;
            }
            if (!unreadable && step.lateAmount) {
                int now = 0;
                unreadable = !step.lateAmount(ges, now);
                step.amount = now;
            }
            if (unreadable) {
                gaplog::recordGap(game, QStringLiteral("partial:step-skipped"), nameOf(card), {}, {}, step.guardLabel,
                                  QStringLiteral("resolve"));
                Event_GameLogNotice notice;
                notice.set_notice_type(Event_GameLogNotice::CARD_PARTIALLY_RESOLVED);
                notice.set_card_name(nameOf(card).toStdString());
                notice.set_value(0);
                notice.set_reason(QStringLiteral("%1 could not be checked when it was reached; do it by hand")
                                      .arg(step.guardLabel.isEmpty() ? QStringLiteral("a step") : step.guardLabel)
                                      .toStdString());
                ges.enqueueGameEvent(notice, caster->getPlayerId());
                continue;
            }
        }
        switch (step.kind) {
            case Step::Damage: {
                const int before = step.card->getDamage();
                mutators::setCardDamage(step.controller, ges, step.card->getId(), before + step.amount);
                const int delta = step.card->getDamage() - before;
                dealt[step.card] += delta;
                if (delta > 0 && step.dealsDamage) {
                    noteDamage(step.controller, step.card, delta);
                }
                if (delta > 0 && !killed.contains(step.card)) {
                    ResolveUndoStep undoStep;
                    undoStep.kind = ResolveUndoStep::Damage;
                    undoStep.playerId = step.controller->getPlayerId();
                    undoStep.cardId = step.card->getId();
                    undoStep.delta = delta;
                    record.steps.append(undoStep);
                }
                break;
            }
            case Step::CardCounter: {
                const int before = step.card->getCounter(step.counterId);
                const QString typeBefore = step.card->getCounterType(step.counterId);
                Command_SetCardCounter cmd;
                cmd.set_zone(ZoneNames::TABLE);
                cmd.set_card_id(step.card->getId());
                cmd.set_counter_id(step.counterId);
                cmd.set_counter_value(qMax(0, before - step.amount));
                ResponseContainer rc(0);
                step.controller->cmdSetCardCounter(cmd, rc, ges);
                const int delta = step.card->getCounter(step.counterId) - before;
                if (delta < 0 && step.dealsDamage) {
                    noteDamage(step.controller, step.card, -delta);
                }
                if (delta != 0) {
                    ResolveUndoStep undoStep;
                    undoStep.kind = ResolveUndoStep::CardCounter;
                    undoStep.playerId = step.controller->getPlayerId();
                    undoStep.cardId = step.card->getId();
                    undoStep.counterId = step.counterId;
                    undoStep.counterType = typeBefore;
                    undoStep.delta = delta;
                    record.steps.append(undoStep);
                }
                if (before > 0 && step.card->getCounter(step.counterId) == 0) {
                    Event_GameLogNotice notice;
                    notice.set_notice_type(Event_GameLogNotice::LOYALTY_ZERO);
                    notice.set_card_id(step.card->getId());
                    notice.set_card_name(nameOf(step.card).toStdString());
                    notices.append(notice);
                }
                break;
            }
            case Step::NamedCounter: {
                if (step.tokenGroup >= 0) {
                    // TOKEN-ATEOT: counters on the tokens a RememberTokens link of this resolve made.
                    for (Server_Card *token : tokenGroupCards.value(step.tokenGroup)) {
                        Server_CardZone *tokenZone = token->getZone();
                        auto *holder = tokenZone ? qobject_cast<Server_Player *>(tokenZone->getPlayer()) : nullptr;
                        if (!holder || tokenZone->getName() != QLatin1String(ZoneNames::TABLE)) {
                            continue; // the token already left
                        }
                        const int tokenCounterId = token->counterIdForType(step.counterType);
                        const int tokenBefore = token->getCounter(tokenCounterId);
                        Command_SetCardCounter tokenCmd;
                        tokenCmd.set_zone(ZoneNames::TABLE);
                        tokenCmd.set_card_id(token->getId());
                        tokenCmd.set_counter_type(step.counterType.toStdString());
                        tokenCmd.set_counter_value(qMax(0, tokenBefore + step.amount));
                        ResponseContainer tokenRc(0);
                        holder->cmdSetCardCounter(tokenCmd, tokenRc, ges);
                        const int tokenDelta = token->getCounter(tokenCounterId) - tokenBefore;
                        if (tokenDelta != 0) {
                            ResolveUndoStep tokenUndo;
                            tokenUndo.kind = ResolveUndoStep::CardCounter;
                            tokenUndo.playerId = holder->getPlayerId();
                            tokenUndo.cardId = token->getId();
                            tokenUndo.counterId = tokenCounterId;
                            tokenUndo.counterType = Server_Card::normalizeCounterType(step.counterType);
                            tokenUndo.delta = tokenDelta;
                            record.steps.append(tokenUndo);
                        }
                    }
                    break;
                }
                const int counterId = step.card->counterIdForType(step.counterType);
                const int before = step.card->getCounter(counterId);
                if (Server_CardZone *cardZone = step.card->getZone();
                    cardZone && cardZone->getName() != QLatin1String(ZoneNames::TABLE)) {
                    // KW-SUSPEND / L6c: a card in exile or a graveyard (no coordinates, so no client command): set it
                    // directly.
                    if (cardZone->getPlayer() != step.controller) {
                        break; // the card moved since the plan; nothing to change
                    }
                    (void)mutators::setCardCounterByType(ges, step.controller->getPlayerId(), cardZone, step.card,
                                                         step.counterType, qMax(0, before + step.amount));
                    const int exileDelta = step.card->getCounter(counterId) - before;
                    if (exileDelta != 0) {
                        ResolveUndoStep undoStep;
                        undoStep.kind = ResolveUndoStep::CardCounter;
                        undoStep.playerId = step.controller->getPlayerId();
                        undoStep.cardId = step.card->getId();
                        undoStep.counterId = counterId;
                        undoStep.counterType = Server_Card::normalizeCounterType(step.counterType);
                        undoStep.counterZone = cardZone->getName();
                        undoStep.delta = exileDelta;
                        record.steps.append(undoStep);
                    }
                    break;
                }
                Command_SetCardCounter cmd;
                cmd.set_zone(ZoneNames::TABLE);
                cmd.set_card_id(step.card->getId());
                cmd.set_counter_type(step.counterType.toStdString());
                cmd.set_counter_value(qMax(0, before + step.amount));
                ResponseContainer rc(0);
                step.controller->cmdSetCardCounter(cmd, rc, ges);
                const int delta = step.card->getCounter(counterId) - before;
                if (delta != 0) {
                    ResolveUndoStep undoStep;
                    undoStep.kind = ResolveUndoStep::CardCounter;
                    undoStep.playerId = step.controller->getPlayerId();
                    undoStep.cardId = step.card->getId();
                    undoStep.counterId = counterId;
                    undoStep.counterType = Server_Card::normalizeCounterType(step.counterType);
                    undoStep.delta = delta;
                    record.steps.append(undoStep);
                }
                break;
            }
            case Step::Draw:
                for (Server_Player *p : step.players) {
                    Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                    Server_CardZone *hand = p->getZones().value(ZoneNames::HAND);
                    const QList<Server_Card *> deckTop =
                        deck ? deck->getCards().mid(0, step.amount) : QList<Server_Card *>();
                    QSet<int> beforeIds;
                    if (hand) {
                        for (const Server_Card *c : hand->getCards()) {
                            beforeIds.insert(c->getId());
                        }
                    }
                    p->drawCards(ges, step.amount);
                    ResolveUndoStep undoStep;
                    undoStep.kind = ResolveUndoStep::Draw;
                    undoStep.playerId = p->getPlayerId();
                    if (hand) {
                        for (const Server_Card *c : hand->getCards()) {
                            if (!beforeIds.contains(c->getId())) {
                                undoStep.drawnCardIds.append(c->getId());
                            }
                        }
                    }
                    for (int i = 0; i < qMin(deckTop.size(), undoStep.drawnCardIds.size()); ++i) {
                        stepRemaps.insert(deckTop.at(i), {p->getPlayerId(), QString::fromLatin1(ZoneNames::HAND),
                                                          undoStep.drawnCardIds.at(i)});
                    }
                    if (!undoStep.drawnCardIds.isEmpty()) {
                        record.steps.append(undoStep);
                        // The same Drawn events a hand-made draw raises (offered after the resolve, withdrawn by its
                        // undo).
                        p->noteDrawEvents(undoStep.drawnCardIds.size());
                    }
                }
                break;
            case Step::Life:
                for (Server_Player *p : step.players) {
                    const int before = p->getLifeTotal();
                    mutators::changeLife(p, ges, step.amount);
                    const int delta = p->getLifeTotal() - before;
                    if (step.amount < 0 && step.dealsDamage) {
                        // damage is dealt even to a player whose life total can't change
                        noteDamage(p, nullptr, delta < 0 ? -delta : -step.amount);
                    }
                    if (delta != 0) {
                        ResolveUndoStep undoStep;
                        undoStep.kind = ResolveUndoStep::Life;
                        undoStep.playerId = p->getPlayerId();
                        undoStep.lifeDelta = delta;
                        record.steps.append(undoStep);
                    }
                }
                break;
            case Step::Mill:
                for (Server_Player *p : step.players) {
                    Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                    Server_CardZone *grave = p->getZones().value(ZoneNames::GRAVE);
                    if (!deck || !grave) {
                        continue;
                    }
                    const int n = qMin(step.amount, static_cast<int>(deck->getCards().size()));
                    ResolveUndoStep undoStep;
                    undoStep.playerId = p->getPlayerId();
                    // by redirector and the zone it sends to
                    QMap<std::pair<const Server_Card *, QString>, QList<ResolveSnapshotCard>> redirected;
                    bool shuffleLibrary = false;
                    for (int i = 0; i < n; ++i) {
                        Server_Card *milled = deck->getCards().at(0);
                        // Judged against the board as it is now, card by card.
                        const effectsupport::MoveVerdict verdict = moveVerdict(
                            library, players, milled, p, p, QStringLiteral("Library"), QStringLiteral("Graveyard"));
                        // A blocker that turned up since planning, or a library-top redirect: to the graveyard.
                        const bool toLibrary = verdict.zone == QLatin1String(ZoneNames::DECK);
                        Server_CardZone *to = nullptr;
                        if (!verdict.blocker && verdict.redirector &&
                            (!toLibrary || verdict.libraryPosition == -1 || verdict.shuffle)) {
                            to = p->getZones().value(verdict.zone);
                        }
                        const bool isRedirected = to != nullptr;
                        shuffleLibrary = shuffleLibrary || (isRedirected && verdict.shuffle);
                        CardToMove top;
                        top.set_card_id(0); // the library is addressed by position, not card id
                        if (mutators::moveCard(p, ges, deck, {&top}, isRedirected ? to : grave,
                                               isRedirected && toLibrary && !verdict.shuffle ? -1 : 0,
                                               0) != Response::RespOk) {
                            break; // record only the cards that actually moved
                        }
                        stepRemaps.insert(milled, {p->getPlayerId(),
                                                   isRedirected ? verdict.zone : QString::fromLatin1(ZoneNames::GRAVE),
                                                   milled->getId()});
                        // One undo step per run of cards with the same destination, so undoing them in reverse
                        // order rebuilds the library as it was.
                        const ResolveUndoStep::Kind kind =
                            isRedirected ? ResolveUndoStep::MillExile : ResolveUndoStep::Mill;
                        const QString zoneName = isRedirected ? verdict.zone : QString();
                        if ((undoStep.kind != kind ||
                             undoStep.data.value(QStringLiteral("zone")).toString() != zoneName) &&
                            !undoStep.milledCardIds.isEmpty()) {
                            record.steps.append(undoStep);
                            undoStep.milledCardIds.clear();
                            undoStep.data.clear();
                        }
                        undoStep.kind = kind;
                        if (isRedirected) {
                            undoStep.data.insert(QStringLiteral("zone"), zoneName);
                        }
                        undoStep.milledCardIds.append(milled->getId());
                        if (isRedirected) {
                            ResolveSnapshotCard named;
                            named.name = nameOf(milled);
                            redirected[{verdict.redirector, zoneName}].append(named);
                        }
                    }
                    if (!undoStep.milledCardIds.isEmpty()) {
                        record.steps.append(undoStep);
                    }
                    if (shuffleLibrary) {
                        // The old library order is gone: the Shuffle handler's undo refuses, which keeps the mill
                        // undo from pulling the wrong card back.
                        Command_Shuffle shuffleCmd;
                        shuffleCmd.set_zone_name(ZoneNames::DECK);
                        ResponseContainer shuffleRc(0);
                        p->cmdShuffle(shuffleCmd, shuffleRc, ges);
                        ResolveUndoStep shuffleStep;
                        shuffleStep.kind = ResolveUndoStep::Handler;
                        shuffleStep.handler = QStringLiteral("Shuffle");
                        shuffleStep.playerId = p->getPlayerId();
                        record.steps.append(shuffleStep);
                    }
                    for (auto it = redirected.cbegin(); it != redirected.cend(); ++it) {
                        Event_GameLogNotice notice = redirectNotice(it.key().first, it.key().second, it.value());
                        if (it.key().second != QLatin1String(ZoneNames::EXILE)) {
                            notice.clear_reason(); // cards that went from library to hand or library stay unnamed
                        }
                        notices.append(notice);
                    }
                }
                break;
            case Step::Discard: {
                QVariantList fromIds; // ids the cards had in hand, for undoing an earlier Bounce/Draw in this resolve
                for (const Server_Card *c : step.discarded) {
                    fromIds.append(c->getId());
                }
                const int before = int(record.steps.size());
                resolvearms::executeDiscardStep(game, step, ges, record.steps);
                if (record.steps.size() == before + 1 && record.steps.last().kind == ResolveUndoStep::Discard &&
                    record.steps.last().discardedCardIds.size() == fromIds.size()) {
                    record.steps.last().data.insert(QStringLiteral("fromIds"), fromIds);
                }
                break;
            }
            case Step::Handler: {
                if (auto *late = dynamic_cast<RememberWithTokensEffect *>(step.effect.get())) {
                    late->bind(&tokenGroupCards);
                }
                const int markedBefore = int(record.steps.size());
                step.effect->execute(ges, record.steps);
                // A handler's damage is marked like a DealDamage hit, so it joins the ledger the lethal move's
                // undo reads: bringing the creature back takes that damage with it.
                for (int i = markedBefore; i < int(record.steps.size()); ++i) {
                    const ResolveUndoStep &marked = record.steps.at(i);
                    if (marked.kind != ResolveUndoStep::Damage) {
                        continue;
                    }
                    for (Server_Card *damaged : damageOrder) {
                        if (damaged->getId() == marked.cardId) {
                            dealt[damaged] += marked.delta;
                            break;
                        }
                    }
                }
                if (step.effect->tokenGroup >= 0) {
                    // Q5b: a handler's tokens (a CopyPermanent's) are filed like a Token link's.
                    tokenGroupCards[step.effect->tokenGroup].append(step.effect->madeTokens());
                }
                break;
            }
            case Step::Prevent:
                effectsupport::usePreventShields(game, step.controller, step.card, step.amount, record, ges,
                                                 caster->getPlayerId(), step.source);
                break;
            case Step::Regenerate:
                regenerateCard(game, step.controller, step.card, record, ges, caster->getPlayerId());
                break;
            case Step::Designation: {
                Server_Player *holder = step.players.first();
                const int previous = game->getDesignationHolder(step.designation);
                if (previous != holder->getPlayerId()) {
                    ResolveUndoStep undoStep;
                    undoStep.kind = ResolveUndoStep::Designation;
                    undoStep.playerId = holder->getPlayerId();
                    undoStep.designation = step.designation;
                    undoStep.previousHolder = previous;
                    game->setDesignationHolder(step.designation, holder->getPlayerId(), ges);
                    record.steps.append(undoStep);
                }
                break;
            }
            case Step::CreateTokens: {
                Server_Player *owner = step.controller ? step.controller : caster;
                Server_CardZone *table = owner->getZones().value(ZoneNames::TABLE);
                ResolveUndoStep undoStep;
                undoStep.kind = ResolveUndoStep::CreateTokens;
                undoStep.playerId = owner->getPlayerId();
                for (const auto &[name, amount] : step.tokens) {
                    const rules::TokenAppearance look = rules::tokenAppearance(library.findToken(name)->faces[0]);
                    for (int i = 0; i < amount; ++i) {
                        int x = table->getFreeGridColumn(-1, look.row, look.name, false);
                        x = qMax(0, x);
                        Server_Card *token = owner->createTokenCard(
                            table, {look.name, QString(), name, look.types}, x, look.row, look.annotation, true, ges,
                            false, look.color, step.tokenPt.isEmpty() ? look.pt : step.tokenPt);
                        if (step.tapped) {
                            mutators::setCardTapped(owner, ges, token->getId(), true, false);
                        }
                        undoStep.createdTokenIds.append(token->getId());
                        if (step.tokenGroup >= 0) {
                            tokenGroupCards[step.tokenGroup].append(token);
                        }
                        if (step.endStepAction != 0) {
                            EndStepDuty duty;
                            duty.playerId = owner->getPlayerId();
                            duty.cardId = token->getId();
                            duty.card = token;
                            duty.action = step.endStepAction;
                            duty.source = nameOf(card);
                            game->addEndStepDuty(duty);
                        }
                        if (step.attackIn) {
                            const QString defenderName =
                                combat::enterAttacking(game, ges, owner, token, step.attackPlayerId, step.attackCardId);
                            if (!defenderName.isEmpty()) {
                                Event_GameLogNotice notice;
                                notice.set_notice_type(Event_GameLogNotice::ENTERED_ATTACKING);
                                notice.set_card_id(token->getId());
                                notice.set_card_name(token->getName().toStdString());
                                notice.set_reason(defenderName.toStdString());
                                notices.append(notice);
                            }
                        }
                    }
                }
                if (!undoStep.createdTokenIds.isEmpty()) {
                    record.steps.append(undoStep);
                    if (!step.buffs.isEmpty()) {
                        Step grant{Step::Pump, {}, 0};
                        for (int tokenId : undoStep.createdTokenIds) {
                            EndOfTurnBuff buff = step.buffs.first();
                            buff.targetPlayerId = owner->getPlayerId();
                            buff.targetCardId = tokenId;
                            grant.buffs.append(buff);
                        }
                        resolvearms::executePumpStep(game, grant, record.steps, ges);
                    }
                }
                break;
            }
            case Step::Pump:
                if (step.tokenGroup >= 0) {
                    // W16-REMEMBER-TOKENS & PumpAll after CreateTokens: each matching token still on the battlefield
                    // gets a copy of the template buff.
                    Step grant{Step::Pump, {}, 0};
                    for (Server_Card *token : tokenGroupCards.value(step.tokenGroup)) {
                        Server_CardZone *tokenZone = token->getZone();
                        auto *holder = tokenZone ? qobject_cast<Server_Player *>(tokenZone->getPlayer()) : nullptr;
                        if (!holder || tokenZone->getName() != QLatin1String(ZoneNames::TABLE)) {
                            continue;
                        }
                        if (!step.tokenScripts.isEmpty() && !step.tokenScripts.contains(token->getTokenScript())) {
                            continue;
                        }
                        EndOfTurnBuff buff = step.buffs.first();
                        buff.targetPlayerId = holder->getPlayerId();
                        buff.targetCardId = token->getId();
                        grant.buffs.append(buff);
                    }
                    resolvearms::executePumpStep(game, grant, record.steps, ges);
                    break;
                }
                resolvearms::executePumpStep(game, step, record.steps, ges);
                break;
            case Step::Counter: {
                Server_Player *holder = step.controller;
                Server_CardZone *holderStack = holder->getZones().value(ZoneNames::STACK);
                Server_Card *countered = step.card;
                Server_Player *owner = holder;
                if (!findOwner(game, countered, holder, owner).isEmpty()) {
                    break;
                }
                Server_CardZone *destZone = owner->getZones().value(step.destination);
                if (!holderStack || !destZone) {
                    break;
                }
                ResolveUndoStep undoStep;
                undoStep.kind = ResolveUndoStep::CounterSpell;
                undoStep.playerId = holder->getPlayerId();
                undoStep.countered =
                    snapshotCard(countered, holder->getPlayerId(), owner->getPlayerId(), step.destination, step.x);
                undoStep.counteredStackIndex = qMax(0, int(holderStack->getCards().indexOf(countered)));
                undoStep.counteredGlobalIndex = game->globalStackIndexOf(holder->getPlayerId(), countered->getId());
                Event_GameLogNotice notice;
                notice.set_notice_type(Event_GameLogNotice::SPELL_COUNTERED);
                notice.set_card_id(countered->getId());
                notice.set_card_name(nameOf(countered).toStdString());
                notice.set_zone_name(step.destination.toStdString());
                if (countered->isOfferedAbility()) {
                    // A countered ability stays used for ActivationLimit$ (the snapshot above keeps the flag for undo).
                    countered->setActivationCounted(false);
                }
                {
                    const Server_AbstractPlayer::CrossOwnerMoves cross(holder);
                    moveCards(ges, holder, holderStack, {countered}, destZone, step.x);
                }
                // A token or a card put into the library gets a new id; a card in a visible zone keeps its own.
                if (!undoStep.countered.wasToken && step.destination != QLatin1String(ZoneNames::DECK)) {
                    undoStep.countered.movedCardId = countered->getId();
                }
                notices.append(notice);
                if (step.redirector) {
                    notices.append(redirectNotice(step.redirector, step.destination, {undoStep.countered}));
                }
                record.steps.append(undoStep);
                break;
            }
            case Step::LeaveBattlefield:
                (*leaveRunner)(step);
                break;
        }
    }
    // F3-1: a card a later link moved is still the one this resolve imprinted (CR 400.7 is for later resolves).
    for (const Step &plannedStep : steps) {
        if (plannedStep.kind == Step::Handler && plannedStep.effect) {
            plannedStep.effect->finish();
        }
    }

    for (const Flag &flag : flags) {
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::LETHAL_DAMAGE);
        notice.set_card_id(flag.card->getId());
        notice.set_card_name(nameOf(flag.card).toStdString());
        notice.set_value(flag.card->getDamage());
        notice.set_reason(flag.reason.toStdString());
        notices.append(notice);
    }
    if (fizzled || !droppedTargets.isEmpty()) {
        Event_GameLogNotice dropNotice;
        dropNotice.set_notice_type(Event_GameLogNotice::CARD_PARTIALLY_RESOLVED);
        dropNotice.set_card_name(nameOf(card).toStdString());
        dropNotice.set_value(droppedTargets.size());
        dropNotice.set_reason(QStringLiteral("%1: %2")
                                  .arg(conditionLapsed ? QStringLiteral("condition no longer true")
                                       : fizzled       ? QStringLiteral("fizzled, every target is illegal")
                                                       : QStringLiteral("some targets are illegal and were dropped"),
                                       droppedTargets.join(QStringLiteral("; ")))
                                  .toStdString());
        notices.append(dropNotice);
    }
    for (const Event_GameLogNotice &notice : notices) {
        ges.enqueueGameEvent(notice, caster->getPlayerId());
    }

    const QString resolvedDungeonScript =
        (card->isOfferedTrigger() && card->getOfferedTrigger() == rules::kImmediateTriggerOffer &&
         !syntheticInitiativeOffer)
            ? card->getTokenScript()
            : QString();

    if (prompts.truncated) {
        record.noSpell = true; // the spell stays on the stack for the players to finish by hand
    } else if (!spellPlaced && !pausing && !seg.isResume) { // paused spells wait on the stack (finishPausedResolve)
        moveSpellOffStack(game, library, card, stack, caster, spellOwner, resolvedDungeonScript, flashbackExile,
                          adventureExile, buybackToHand, spellToExile, exileCounters, spellVerdict, record, ges,
                          spellFollowUp);
    }

    // TOKEN-ETB: every token this resolve created (Token, fixed-token and copy APIs all record a CreateTokens step)
    // entered the battlefield, so the command handler offers its enters triggers like a card's (noteEntered does
    // nothing when automation is off).
    noteCreatedTokens();
    if (settledEntries > 0) {
        game->recomputeStatics(ges); // the enters triggers see the battlefield as the whole resolve left it
    }

    // The chosen chapter of a Read ahead Saga: the lore counters just put on it skip the chapters before it.
    if (!seg.isResume && readAheadChapter > 0 && sourcePermanent) {
        game->noteSagaReadAhead(sourcePermanent, readAheadChapter - 1);
    }
    // "Whenever the final chapter ability of a Saga you control resolves": the Saga it came from, if still around.
    if (!seg.chapterResolvedNoted && !seg.isResume && card->isOfferedTrigger() && sourcePermanent &&
        rules::isFinalChapterOffer(face, card->getOfferedTrigger())) {
        TriggerEvent chapterEvent;
        chapterEvent.kind = rules::TriggerSpec::Event::ChapterResolved;
        chapterEvent.subject = sourcePermanent;
        chapterEvent.name = sourcePermanent->getName();
        chapterEvent.activeFace = sourcePermanent->getActiveFace();
        chapterEvent.providerId = sourcePermanent->getProviderId();
        chapterEvent.faceDown = sourcePermanent->getFaceDown();
        chapterEvent.controllerId = caster->getPlayerId();
        damageEvents.append(chapterEvent);
        seg.chapterResolvedNoted = true;
    }
    // Offered last, so the board the triggers see is the one after the spell and what died of the damage.
    if (pausing) {
        if (!seg.paused) {
            seg.paused = std::make_shared<resolvepause::PausedResolve>();
        }
        seg.paused->discard = (pauseApiName == QLatin1String("Discard"));
        seg.paused->pauseApi = pauseApiName;
        seg.paused->pauseNoun = pauseApiName.toLower();
        seg.paused->source = sourcePermanent;
        seg.paused->damageEvents.append(damageEvents);
        seg.paused->dealt.clear();
        for (auto it = dealt.cbegin(); it != dealt.cend(); ++it) {
            seg.paused->dealt.append({const_cast<Server_Card *>(it.key()), it.value()});
        }
        auto resume = seg.paused->resume ? seg.paused->resume : std::make_shared<resolvepause::PauseResumeState>();
        resume->faceName = faceName;
        resume->face = face;
        resume->choiceFaceIndex = seg.choiceFaceIndex;
        resume->choiceAlternateMode = seg.choiceAlternateMode;
        const resolvepause::SavedCardRef srcRef = cardRefOf(sourcePermanent);
        resume->sourcePlayerId = srcRef.playerId;
        resume->sourceZone = srcRef.zone;
        resume->sourceCardId = srcRef.cardId;
        resume->links = supportedLinks;
        resume->gates = linkGates;
        if (gateMeasuredAtPause && pausedAtLink >= 0 && pausedAtLink < resume->gates.size()) {
            resume->gates[pausedAtLink] = rules::LinkGate::without(resume->gates.at(pausedAtLink));
        }
        resume->nextLinkIndex = pausedAtLink;
        resume->segmentAnswers.clear();
        resume->linkTargets.clear();
        for (auto it = linkTargets.cbegin(); it != linkTargets.cend(); ++it) {
            QList<resolvepause::SavedTarget> saved;
            for (const Target &each : it.value()) {
                saved.append(saveTargetValue(game, each));
            }
            resume->linkTargets.insert(it.key(), saved);
        }
        resume->latestTargets.clear();
        for (const Target &each : latestTargets) {
            resume->latestTargets.append(saveTargetValue(game, each));
        }
        resume->parentTargets.clear();
        for (const Target &each : parentTargets) {
            resume->parentTargets.append(saveTargetValue(game, each));
        }
        resume->targetedControllerId = targetedController ? targetedController->getPlayerId() : -1;
        resume->targetedOwnerId = targetedOwner ? targetedOwner->getPlayerId() : -1;
        resume->chosenPlayerId = chosenPlayer ? chosenPlayer->getPlayerId() : -1;
        resume->playerWasChosen = seg.playerWasChosen;
        resume->choiceResolvedToNoOp = choiceResolvedToNoOp;
        resume->fizzled = fizzled;
        resume->conditionLapsed = conditionLapsed;
        resume->supportedEffects = supportedEffects;
        resume->handChangedByOther = handChangedByOther;
        resume->handChangedBy = handChangedBy;
        resume->boardChangedBy = boardChangedBy;
        resume->nonDrawStepPlanned = nonDrawStepPlanned;
        resume->nextTokenGroup = nextTokenGroup;
        resume->spellSelfExile = spellSelfExile;
        resume->exileCounters = exileCounters;
        resume->wardOffer = wardOffer;
        resume->wardedSpell = cardRefOf(wardedSpell);
        resume->auraSpell = auraSpell;
        resume->charmModeChosen = charmModeChosen;
        resume->spellAscends = spellAscends;
        resume->readAheadChapter = readAheadChapter;
        resume->chapterResolvedNoted = seg.chapterResolvedNoted;
        resume->resolvedLimitPlayerId = resolvedLimitPlayerId;
        resume->resolvedLimitZone = resolvedLimitZone;
        resume->resolvedLimitCardId = resolvedLimitCardId;
        resume->resolvedLimitKey = resolvedLimitKey;

        const QList<ResolveUndoStep> newSteps = record.steps.mid(stepsBefore);
        resume->remembered = resolvepause::SavedRemembered{};
        resume->remembered.amount = remembered.amount;
        resume->remembered.produced = remembered.produced;
        resume->remembered.highestDiscarded = remembered.highestDiscarded;
        resume->remembered.cleared = remembered.cleared;
        resume->remembered.revealed = remembered.revealed;
        resume->remembered.chosenProduced = remembered.chosenProduced;
        resume->remembered.pendingTokenGroups = remembered.pendingTokenGroups;
        resume->remembered.chosenRight = remembered.chosenRight;
        resume->remembered.chosenNumber = remembered.chosenNumber;
        for (const PreCardSnap &pre : preRememberedCards) {
            const auto ref = resolveMovedSnap(game, pre, newSteps, stepRemaps);
            if (ref.cardId >= 0) {
                resume->remembered.cards.append(ref);
            }
        }
        for (const PreCardSnap &pre : preChosenCards) {
            const auto ref = resolveMovedSnap(game, pre, newSteps, stepRemaps);
            if (ref.cardId >= 0) {
                resume->remembered.chosen.append(ref);
            }
        }
        for (const PreCardSnap &pre : preImprintedCards) {
            const auto ref = resolveMovedSnap(game, pre, newSteps, stepRemaps);
            if (ref.cardId >= 0) {
                resume->remembered.imprinted.append(ref);
            }
        }
        for (const PreCardSnap &pre : preMovedFromLib) {
            const auto ref = resolveMovedSnap(game, pre, newSteps, stepRemaps);
            if (ref.cardId >= 0) {
                resume->remembered.movedFromLibrary.append(ref);
            }
        }
        for (auto it = tokenGroupCards.cbegin(); it != tokenGroupCards.cend(); ++it) {
            QList<resolvepause::SavedCardRef> refs;
            for (const Server_Card *tok : it.value()) {
                const auto ref = cardRefOf(tok);
                if (ref.cardId >= 0) {
                    refs.append(ref);
                }
            }
            resume->remembered.tokenGroups.insert(it.key(), refs);
        }
        seg.paused->resume = resume;
        prompts.paused = seg.paused;
    } else if (seg.isResume && seg.paused) {
        seg.paused->damageEvents.append(damageEvents);
        seg.paused->dealt.clear();
        for (auto it = dealt.cbegin(); it != dealt.cend(); ++it) {
            seg.paused->dealt.append({const_cast<Server_Card *>(it.key()), it.value()});
        }
    } else {
        record.offeredTokens = effectsupport::offerDamage(game, damageEvents, ges);
    }
    serverrules::checkPermanentAscend(game, library, ges);
    for (int pid : game->getCitysBlessingHolders()) {
        if (!blessingBefore.contains(pid) && !record.citysBlessingGrantedTo.contains(pid)) {
            record.citysBlessingGrantedTo.append(pid);
        }
    }

    if (!seg.isResume && resolvedLimitCardId >= 0 && !fizzled) {
        Server_Player *holder = findLivePlayer(game, resolvedLimitPlayerId);
        Server_CardZone *zone = holder ? holder->getZones().value(resolvedLimitZone) : nullptr;
        Server_Card *watcher = zone ? zone->getCard(resolvedLimitCardId) : nullptr;
        if (watcher && watcher->getZone()) {
            const int epoch = game->getTurnEpoch();
            watcher->addActivation(resolvedLimitKey, epoch);
            ResolvedLimitUse use;
            use.playerId = watcher->getZone()->getPlayer()->getPlayerId();
            use.zone = watcher->getZone()->getName();
            use.cardId = watcher->getId();
            use.key = resolvedLimitKey;
            use.epoch = epoch;
            record.resolvedLimitUses.append(use);
        }
    }
    if (!seg.isResume && recordOut) {
        *recordOut = std::move(record);
    }
    if (warningOut && !skippedWarnings.isEmpty()) {
        *warningOut = QStringLiteral("finish by hand: %1").arg(skippedWarnings.join(QStringLiteral("; ")));
    }
    return {};
}

} // namespace

namespace resolvepause
{

QString resumeSegment(Server_Game *game,
                      const PendingResolve &pending,
                      PausedResolve &paused,
                      const QList<QStringList> &answers,
                      PromptCursor &cursor,
                      GameEventStorage &ges,
                      bool planOnly,
                      bool &stillPaused)
{
    stillPaused = false;
    if (!paused.resume) {
        return QStringLiteral("missing pause continuation state");
    }
    const rules::CardScriptLibrary *libraryPtr = game && game->getRoom() && game->getRoom()->getServer()
                                                     ? game->getRoom()->getServer()->getCardScriptLibrary()
                                                     : nullptr;
    Server_Player *caster = findLivePlayer(game, pending.casterId);
    if (!libraryPtr || !caster) {
        return QStringLiteral("the caster has left the game");
    }
    Server_CardZone *stack = caster->getZones().value(ZoneNames::STACK, nullptr);
    Server_Card *card = stack ? stack->getCard(pending.cardId) : nullptr;
    if (!card) {
        return QStringLiteral("the spell is no longer on the stack");
    }
    const PauseResumeState &st = *paused.resume;
    const QList<Server_Player *> players = livePlayers(game);
    Server_Card *sourcePermanent =
        st.sourceCardId >= 0 ? findCardByRef(game, {st.sourcePlayerId, st.sourceZone, st.sourceCardId}) : nullptr;

    const auto restoreTargetList = [&](const QList<SavedTarget> &saved) {
        QList<Target> out;
        for (const SavedTarget &each : saved) {
            if (const Target restored = restoreSavedTarget(game, each); restored.card || restored.player) {
                out.append(restored);
            }
        }
        return out;
    };
    QHash<int, QList<Target>> restoredTargets;
    for (auto it = st.linkTargets.cbegin(); it != st.linkTargets.cend(); ++it) {
        restoredTargets.insert(it.key(), restoreTargetList(it.value()));
    }
    QList<Target> restoredLatest = restoreTargetList(st.latestTargets);
    QList<Target> restoredParent = restoreTargetList(st.parentTargets);

    SegmentContext seg{game,
                       caster,
                       *libraryPtr,
                       card,
                       stack,
                       st.faceName,
                       st.face,
                       st.choiceFaceIndex,
                       st.choiceAlternateMode,
                       false,
                       sourcePermanent,
                       st.links.isEmpty() ? rules::ScriptAbility() : st.links.first(),
                       players,
                       rules::FaceSupport{},
                       QStringList{},
                       st.wardOffer,
                       findCardByRef(game, st.wardedSpell),
                       st.auraSpell,
                       st.charmModeChosen,
                       false,
                       st.spellAscends,
                       st.readAheadChapter,
                       st.resolvedLimitPlayerId,
                       st.resolvedLimitZone,
                       st.resolvedLimitCardId,
                       st.resolvedLimitKey,
                       st.links,
                       st.gates,
                       restoredTargets,
                       QList<bool>(st.links.size(), false),
                       QStringList{},
                       QHash<int, BranchTag>{},
                       QHash<int, std::pair<int, int>>{},
                       QList<std::shared_ptr<guardedeffect::BranchGate>>{},
                       QList<std::pair<Server_Player *, rules::ManaPool>>{},
                       QStringList{}};
    seg.startLinkIndex = st.nextLinkIndex;
    seg.latestTargets = std::move(restoredLatest);
    seg.parentTargets = std::move(restoredParent);
    seg.targetedController = findLivePlayer(game, st.targetedControllerId);
    seg.targetedOwner = findLivePlayer(game, st.targetedOwnerId);
    seg.chosenPlayer = findLivePlayer(game, st.chosenPlayerId);
    seg.playerWasChosen = st.playerWasChosen;
    seg.choiceResolvedToNoOp = st.choiceResolvedToNoOp;
    seg.fizzled = st.fizzled;
    seg.conditionLapsed = st.conditionLapsed;
    seg.supportedEffects = st.supportedEffects;
    seg.handChangedByOther = st.handChangedByOther;
    seg.handChangedBy = st.handChangedBy;
    seg.boardChangedBy = st.boardChangedBy;
    seg.nonDrawStepPlanned = st.nonDrawStepPlanned;
    seg.nextTokenGroup = st.nextTokenGroup;
    seg.spellSelfExile = st.spellSelfExile;
    seg.exileCounters = st.exileCounters;
    seg.chapterResolvedNoted = st.chapterResolvedNoted;
    seg.priorDealt = paused.dealt;
    seg.hasCursor = true;
    seg.isResume = true;
    seg.planOnly = planOnly;
    seg.paused = std::shared_ptr<PausedResolve>(&paused, [](PausedResolve *) {});
    if (!planOnly) {
        seg.existingRecord = &paused.record;
    }

    seg.remembered.amount = st.remembered.amount;
    seg.remembered.produced = st.remembered.produced;
    seg.remembered.highestDiscarded = st.remembered.highestDiscarded;
    seg.remembered.cleared = st.remembered.cleared;
    seg.remembered.revealed = st.remembered.revealed;
    seg.remembered.chosenProduced = st.remembered.chosenProduced;
    seg.remembered.pendingTokenGroups = st.remembered.pendingTokenGroups;
    seg.remembered.chosenRight = st.remembered.chosenRight;
    seg.remembered.chosenNumber = st.remembered.chosenNumber;
    for (const SavedCardRef &ref : st.remembered.cards) {
        if (Server_Card *c = findCardByRef(game, ref)) {
            seg.remembered.cards.append(c);
        }
    }
    for (const SavedCardRef &ref : st.remembered.chosen) {
        if (Server_Card *c = findCardByRef(game, ref)) {
            seg.remembered.chosen.append(c);
        }
    }
    for (const SavedCardRef &ref : st.remembered.imprinted) {
        if (Server_Card *c = findCardByRef(game, ref)) {
            seg.remembered.imprinted.append(c);
        }
    }
    for (const SavedCardRef &ref : st.remembered.movedFromLibrary) {
        if (Server_Card *c = findCardByRef(game, ref)) {
            seg.remembered.movedFromLibrary.insert(c);
        }
    }
    for (auto it = st.remembered.tokenGroups.cbegin(); it != st.remembered.tokenGroups.cend(); ++it) {
        QList<Server_Card *> toks;
        for (const SavedCardRef &ref : it.value()) {
            if (Server_Card *c = findCardByRef(game, ref)) {
                toks.append(c);
            }
        }
        seg.tokenGroupCards.insert(it.key(), toks);
    }

    cursor = PromptCursor(answers);
    cursor.canPause = true;

    QString error;
    if (planOnly) {
        gaplog::QuietProbe probe;
        GameEventStorage scratchGes;
        error = runResolveSegment(seg, scratchGes, nullptr, nullptr, cursor);
        if (error.isEmpty() && seg.answersUsed != answers.size()) {
            error = QStringLiteral("that choice is no longer on the table");
        }
    } else {
        error = runResolveSegment(seg, ges, nullptr, nullptr, cursor);
    }
    stillPaused = seg.pausedOut;
    return error;
}

void finishSpellOffStack(Server_Game *game, const PendingResolve &pending, GameEventStorage &ges)
{
    Server_Player *caster = findLivePlayer(game, pending.casterId);
    Server_CardZone *stack = caster ? caster->getZones().value(ZoneNames::STACK, nullptr) : nullptr;
    Server_Card *spell = stack ? stack->getCard(pending.cardId) : nullptr;
    if (!spell) {
        return;
    }
    const rules::CardScriptLibrary *libraryPtr = game && game->getRoom() && game->getRoom()->getServer()
                                                     ? game->getRoom()->getServer()->getCardScriptLibrary()
                                                     : nullptr;
    if (!libraryPtr) {
        return;
    }
    Server_Player *spellOwner = caster;
    if (!spell->isOfferedTrigger() && !spell->getDestroyOnZoneChange()) {
        if (const QString ownerReason = findOwner(game, spell, caster, spellOwner);
            !ownerReason.isEmpty() || !spellOwner) {
            pending.paused->record.noSpell = true;
            return;
        }
    }
    pending.paused->record.spellOwnerPlayerId = spellOwner != caster ? spellOwner->getPlayerId() : -1;
    const PauseResumeState *st = pending.paused && pending.paused->resume ? pending.paused->resume.get() : nullptr;
    const QList<Server_Player *> players = livePlayers(game);
    effectsupport::MoveVerdict spellVerdict;
    bool flashbackExile = false;
    bool adventureExile = false;
    bool buybackToHand = false;
    bool spellToExile = false;
    rules::ZoneMoveSpec exileCounters = st ? st->exileCounters : rules::ZoneMoveSpec();
    const bool fizzled = st ? st->fizzled : false;
    QList<std::shared_ptr<PlannedEffect>> spellFollowUp;
    if (!spell->isOfferedTrigger()) {
        const effectsupport::MoveFollowUpPlanner planSpellFollowUp = [&](const effectsupport::MoveFollowUp &body) {
            return effecthandlers::planMoveBodyFollowUp(game, *libraryPtr, players, {}, body, caster, spellOwner,
                                                        spellFollowUp);
        };
        spellVerdict =
            moveVerdict(*libraryPtr, players, spell, caster, spellOwner, QStringLiteral("Stack"),
                        QStringLiteral("Graveyard"), effectsupport::DiscardCause::Unknown, false, planSpellFollowUp);
        const bool flashbackCast = st && spell->getCastFromZone() == QLatin1String(ZoneNames::GRAVE) &&
                                   !spell->getFaceDown() &&
                                   rules::AltCastSpec::firstSupported(st->face, rules::AltCastSpec::Flashback).kind !=
                                       rules::AltCastSpec::None;
        if ((flashbackCast || spell->getExileInsteadOfGrave()) &&
            !(spellVerdict.redirector && spellVerdict.zone == QLatin1String(ZoneNames::EXILE))) {
            spellVerdict.redirector = nullptr;
            spellVerdict.zone = ZoneNames::EXILE;
            spellFollowUp.clear();
            flashbackExile = true;
        }
        if (st && !fizzled && !flashbackExile && !spell->getDestroyOnZoneChange() && !spell->getFaceDown() &&
            st->choiceAlternateMode == QLatin1String("Adventure") && st->choiceFaceIndex == 1 &&
            !spellVerdict.redirector) {
            spellVerdict.zone = ZoneNames::EXILE;
            spellFollowUp.clear();
            adventureExile = true;
        }
        if (!flashbackExile && !adventureExile && !fizzled && spell->isBuybackPaid() &&
            !spell->getDestroyOnZoneChange() && !spellVerdict.redirector) {
            buybackToHand = true;
            spellVerdict.zone = ZoneNames::HAND;
        }
        if (st && st->spellSelfExile && !flashbackExile && !adventureExile && !buybackToHand && !fizzled &&
            !spell->getDestroyOnZoneChange()) {
            const effectsupport::MoveVerdict exileVerdict = moveVerdict(
                *libraryPtr, players, spell, caster, spellOwner, QStringLiteral("Stack"), QStringLiteral("Exile"));
            if (!exileVerdict.blocker && !exileVerdict.redirector) {
                spellToExile = true;
                spellVerdict = exileVerdict;
                spellVerdict.zone = ZoneNames::EXILE;
            }
        }
        // KW-REBOUND on a resume: same exile as the first-pass branch; anything it cannot place goes to the graveyard.
        if (st && !fizzled && !flashbackExile && !adventureExile && !buybackToHand && !spellToExile &&
            !spell->getDestroyOnZoneChange() && !spell->getFaceDown() &&
            spell->getCastFromZone() == QLatin1String(ZoneNames::HAND) &&
            st->face.keywords.contains(QStringLiteral("Rebound"))) {
            const effectsupport::MoveVerdict reboundVerdict = moveVerdict(
                *libraryPtr, players, spell, caster, spellOwner, QStringLiteral("Stack"), QStringLiteral("Exile"));
            if (!reboundVerdict.blocker && !reboundVerdict.redirector) {
                spellToExile = true;
                spellVerdict = reboundVerdict;
                spellVerdict.zone = ZoneNames::EXILE;
                exileCounters.withCountersType = QStringLiteral("REBOUND");
                exileCounters.withCountersAmount = 1;
            }
        }
        if (spellVerdict.blocker || spellVerdict.zone == QLatin1String(ZoneNames::DECK)) {
            spellVerdict.redirector = nullptr;
            spellVerdict.zone = ZoneNames::GRAVE;
            spellFollowUp.clear();
        }
    }
    const QString resolvedDungeonScript =
        (spell->isOfferedTrigger() && spell->getOfferedTrigger() == rules::kImmediateTriggerOffer)
            ? spell->getTokenScript()
            : QString();
    moveSpellOffStack(game, *libraryPtr, spell, stack, caster, spellOwner, resolvedDungeonScript, flashbackExile,
                      adventureExile, buybackToHand, spellToExile, exileCounters, spellVerdict, pending.paused->record,
                      ges, spellFollowUp);
}

} // namespace resolvepause

static bool targetedLinkInChain(const rules::CardFace &face,
                                const rules::ScriptAbility &start,
                                rules::ScriptAbility &link,
                                Response_ValidTargets::Status &status,
                                QString &reason)
{
    int found = 0;
    int length = 0;
    for (rules::ScriptAbility step = start; step.isValid() && length < 16; ++length) {
        if (step.has(QStringLiteral("ValidTgts")) && ++found == 1) {
            link = step;
        }
        const QString sub = step.param(QStringLiteral("SubAbility"));
        if (sub.isEmpty()) {
            break;
        }
        step = rules::ScriptAbility::parse(face.svars.value(sub));
    }
    if (found == 0) {
        status = Response_ValidTargets::NO_TARGETS;
        reason = QStringLiteral("this spell has no target");
        return false;
    }
    if (found > 1) {
        status = Response_ValidTargets::UNSUPPORTED;
        reason = QStringLiteral("only one effect of a spell can have a target");
        return false;
    }
    return true;
}

/// The one link of @p face's spell ability chain that has a target, for the valid-target query.
/// Returns false with @p status and @p reason set when there is none or it can't be told.
static bool targetedLink(const rules::CardFace &face,
                         rules::ScriptAbility &link,
                         Response_ValidTargets::Status &status,
                         QString &reason)
{
    int spell = -1;
    for (int i = 0; i < face.abilities.size(); ++i) {
        if (face.abilities[i].kind == QLatin1String("SP")) {
            if (spell != -1) {
                status = Response_ValidTargets::UNSUPPORTED;
                reason = QStringLiteral("this spell has several modes");
                return false;
            }
            spell = i;
        }
    }
    status = Response_ValidTargets::NO_TARGETS;
    if (spell == -1) {
        // An Aura spell targets what its `K:Enchant:` keyword says (303.4a).
        if (effecthandlers::auraSpellLink(face, link)) {
            return true;
        }
        reason = QStringLiteral("not a spell with an effect");
        return false;
    }
    return targetedLinkInChain(face, face.abilities[spell], link, status, reason);
}

void CardEffectResolver::validTargets(const Server_Card *spell, Response_ValidTargets &out) const
{
    serverrules::BoardEvalScope evalScope(game, library);
    // Q1b: the offered trigger's objects, so a `ValidTgts$ Creature.!TriggeredTarget` style filter can name them
    // while the client picks targets (the same scope the resolve opens).
    std::optional<serverrules::TriggeredObjectsScope> triggeredObjects;
    if (spell->isOfferedTrigger()) {
        const TriggerEventRecord &event = spell->getOfferedEvent();
        // See resolve(): a target card counts as known too, not only a damaged player; Q7a adds the trigger's count
        // value and ChangesZoneAll batch.
        const QList<Server_Card *> batch = event.batchPtrs();
        std::optional<int> xValue = event.amount >= 0 ? std::optional<int>(event.amount) : std::nullopt;
        if (!xValue && !batch.isEmpty()) {
            xValue = static_cast<int>(batch.size());
        }
        triggeredObjects.emplace(event.cardPtr(), event.attackerPtr(), event.newCardPtr(), event.damagedCardPtr(),
                                 event.damagedPlayer >= 0 || event.damagedCardPtr() != nullptr, batch, !batch.isEmpty(),
                                 xValue);
    }
    auto refuse = [&out](Response_ValidTargets::Status status, const QString &reason) {
        out.set_status(status);
        out.set_reason(reason.toStdString());
    };
    if (spell->getFaceDown()) {
        refuse(Response_ValidTargets::UNSUPPORTED, QStringLiteral("face-down spells are resolved by hand"));
        return;
    }
    if (spell->isOfferedTrigger() && spell->getOfferedTrigger() == rules::kImmediateTriggerOffer) {
        const QString svar = spell->getOfferedTriggerSvar().trimmed();
        if (svar == effecthandlers::kInitiativeUpkeepSvar || svar == effecthandlers::kInitiativeStealSvar ||
            svar == effecthandlers::kMonarchStealSvar || svar == effecthandlers::kCyclingDrawSvar ||
            svar == effecthandlers::kMonarchDrawSvar) {
            refuse(Response_ValidTargets::NO_TARGETS, QStringLiteral("this trigger has no target"));
            return;
        }
    }
    const FaceChoice lookup = chooseFace(library, spell);
    if (!lookup.script) {
        refuse(Response_ValidTargets::NO_SCRIPT, QStringLiteral("no card script for this card"));
        return;
    }
    if (lookup.face < 0) {
        refuse(Response_ValidTargets::UNSUPPORTED, QStringLiteral("split card: resolve the half you cast by hand"));
        return;
    }
    const rules::CardFace *svarsFace = &lookup.script->faces[lookup.face];
    const rules::CardFace &face = *svarsFace;
    rules::ScriptAbility link;
    Response_ValidTargets::Status status = Response_ValidTargets::OK;
    QString reason;
    bool hasTargetLink = false;
    if (spell->isOfferedAbility()) {
        const int index = spell->getOfferedAbility();
        if (index == rules::kGrantedAbilityOffer) {
            const GrantedAbilityLine granted = grantedAbilityLineOf(library, spell);
            if (!granted.face || granted.line.kind != QLatin1String("AB")) {
                refuse(Response_ValidTargets::UNSUPPORTED,
                       QStringLiteral("the ability this came from is no longer on its card"));
                return;
            }
            svarsFace = granted.face;
            hasTargetLink = targetedLinkInChain(*svarsFace, granted.line, link, status, reason);
        } else {
            rules::ScriptAbility offered;
            if (!rules::AttachSpec::activatedAbility(face, index, offered) || offered.kind != QLatin1String("AB")) {
                refuse(Response_ValidTargets::UNSUPPORTED, QStringLiteral("this ability is no longer on the card"));
                return;
            }
            hasTargetLink = targetedLinkInChain(face, offered, link, status, reason);
        }
    } else if (spell->isOfferedTrigger()) {
        const int index = spell->getOfferedTrigger();
        auto checkExecute = [&](const QString &execute) {
            if (execute.isEmpty() || !face.svars.contains(execute)) {
                refuse(Response_ValidTargets::NO_TARGETS, QStringLiteral("this trigger has no effect"));
                return false;
            }
            hasTargetLink =
                targetedLinkInChain(face, rules::ScriptAbility::parse(face.svars.value(execute)), link, status, reason);
            return true;
        };
        if (index == rules::kImmediateTriggerOffer) {
            if (!checkExecute(spell->getOfferedTriggerSvar().trimmed())) {
                return;
            }
        } else if (index == rules::kGrantedTriggerOffer) {
            const QString triggerSvar = spell->getOfferedTriggerSvar().trimmed();
            if (triggerSvar.isEmpty() || !face.svars.contains(triggerSvar)) {
                refuse(Response_ValidTargets::NO_TARGETS, QStringLiteral("this trigger has no effect"));
                return;
            }
            const rules::ScriptAbility triggerLine = rules::effectTriggerLine(face.svars.value(triggerSvar));
            if (!checkExecute(triggerLine.param(QStringLiteral("Execute")).trimmed())) {
                return;
            }
        } else if (rules::isEffectTriggerOffer(index)) {
            const EffectStatic *entry = nullptr;
            for (const EffectStatic &candidate : game->getEffectStatics()) {
                if (candidate.id == rules::effectIdOfOffer(index)) {
                    entry = &candidate;
                }
            }
            const QString triggerSvar = entry ? entry->triggers.value(rules::effectOrdinalOfOffer(index)) : QString();
            if (triggerSvar.isEmpty() || !face.svars.contains(triggerSvar)) {
                refuse(Response_ValidTargets::NO_TARGETS, QStringLiteral("this trigger has no effect"));
                return;
            }
            const rules::ScriptAbility triggerLine = rules::effectTriggerLine(face.svars.value(triggerSvar));
            if (!checkExecute(triggerLine.param(QStringLiteral("Execute")).trimmed())) {
                return;
            }
        } else if (rules::isSagaOffer(index)) {
            rules::ScriptAbility sagaLink;
            const QString why = rules::sagaOfferLink(face, index, &sagaLink);
            if (!why.isEmpty()) {
                refuse(Response_ValidTargets::UNSUPPORTED, why);
                return;
            }
            hasTargetLink = targetedLinkInChain(face, sagaLink, link, status, reason);
        } else if (index >= 0 && index < face.triggers.size()) {
            if (!checkExecute(face.triggers[index].param(QStringLiteral("Execute")).trimmed())) {
                return;
            }
        } else {
            refuse(Response_ValidTargets::UNSUPPORTED, QStringLiteral("the target of this trigger is chosen by hand"));
            return;
        }
    } else {
        hasTargetLink = targetedLink(face, link, status, reason);
    }
    if (!hasTargetLink) {
        refuse(status, reason);
        return;
    }
    EffectPlanContext queryContext;
    queryContext.game = game;
    queryContext.caster = caster;
    queryContext.library = &library;
    queryContext.spell = const_cast<Server_Card *>(spell);
    queryContext.svars = &svarsFace->svars;
    queryContext.sourcePermanent = spell->getOfferedTriggerSource();
    queryContext.players = livePlayers(game);
    queryContext.targeted = true;
    queryContext.plannedAscend =
        !spell->isOfferedTrigger() && !spell->isOfferedAbility() && face.keywords.contains(QStringLiteral("Ascend")) &&
        !game->hasCitysBlessing(caster->getPlayerId()) && serverrules::countControlledPermanents(caster) >= 10;
    // U6-S: the range of the first targeted link's targets, for the client's pick mode. An amount (X, Count$) is
    // worked out from the board as resolve() does; one that can't be worked out now keeps the default.
    const rules::TargetCountBounds bounds = rules::targetCountBounds(link);
    int minTargets = bounds.min;
    int maxTargets = bounds.max;
    for (const QString &key : bounds.amounts) {
        int computed = 0;
        if (effectsupport::amountOf(link, key, queryContext, &computed, QStringLiteral("1"))) {
            (key == QLatin1String("TargetMax") ? maxTargets : minTargets) = qMax(0, computed);
        }
    }
    if (link.has(QStringLiteral("DividedAsYouChoose"))) {
        int divided = 0;
        if (effectsupport::amountOf(link, QStringLiteral("DividedAsYouChoose"), queryContext, &divided) &&
            divided > maxTargets) {
            maxTargets = divided; // a divided link needs one target per point it splits
        }
    }
    out.set_min_targets(qMin(minTargets, maxTargets));
    out.set_max_targets(maxTargets);
    // A registered family can answer the query itself, or widen it to other zones.
    QStringList otherZones;
    if (const EffectHandler *handler = EffectHandlerRegistry::instance().find(link.api)) {
        if (handler->legalTargets(link, queryContext, spell, out)) {
            return;
        }
        otherZones = handler->targetZonesFor(link);
    }
    const bool allowX = hasComputableX(svarsFace->svars);
    const QString valid = link.param(QStringLiteral("ValidTgts")).trimmed();
    const rules::TargetSpec spec = rules::TargetSpec::parse(valid, allowX, true);
    if (!spec.isSupported()) {
        refuse(Response_ValidTargets::UNSUPPORTED,
               QStringLiteral("the target %1 is not understood yet").arg(spec.unsupported.join(QStringLiteral(", "))));
        return;
    }
    std::optional<int> targetX;
    if (spec.cards.usesX()) {
        int xVal = 0;
        gaplog::QuietProbe probe; // a probe: an unreadable X just leaves the query open
        if (effectsupport::evalAmount(QStringLiteral("X"), queryContext, &xVal)) {
            targetX = xVal;
        }
    }

    if (link.api == QLatin1String("Counter")) {
        const rules::CounterKinds counterKinds = rules::CounterKinds::parse(link.param(QStringLiteral("TargetType")));
        if (!counterKinds.isSupported()) {
            refuse(Response_ValidTargets::UNSUPPORTED,
                   QStringLiteral("this kind of counter target is resolved by hand"));
            return;
        }
        const QString filter = link.param(QStringLiteral("TargetValidTargeting")).trimmed();
        if (!filter.isEmpty() && !parseCounterTargetFilter(filter).supported) {
            refuse(Response_ValidTargets::UNSUPPORTED,
                   QStringLiteral("the target %1 is not understood yet").arg(filter));
            return;
        }
        // A counterspell targets spells on any player's stack, never a permanent or a player.
        out.set_status(Response_ValidTargets::OK);
        for (Server_Player *player : livePlayers(game)) {
            Server_CardZone *stack = spec.hasCards ? player->getZones().value(ZoneNames::STACK) : nullptr;
            for (const Server_Card *card : stack ? stack->getCards() : QList<Server_Card *>()) {
                Server_Player *controller = nullptr;
                QString ignored;
                const Legality legality = stackTargetLegality(library, caster, spec, valid, card, spell, controller,
                                                              ignored, targetX, &counterKinds);
                if (legality == Legality::Illegal) {
                    continue;
                }
                Legality verdict = legality;
                if (verdict == Legality::Legal) {
                    verdict = counterTargetingLegality(library, caster, link, card, controller, ignored);
                    if (verdict == Legality::Illegal) {
                        continue;
                    }
                }
                Response_ValidTargets::CardRef *ref =
                    verdict == Legality::Legal ? out.add_legal_cards() : out.add_unknown_cards();
                ref->set_player_id(player->getPlayerId());
                ref->set_card_id(card->getId());
                ref->set_zone(ZoneNames::STACK);
            }
        }
        return;
    }

    out.set_status(Response_ValidTargets::OK);
    for (Server_Player *player : livePlayers(game)) {
        QString ignored;
        if (spec.players != rules::TargetSpec::None &&
            playerTargetLegality(spec, valid, caster, player, ignored, &library, spell) == Legality::Legal) {
            out.add_legal_player_ids(player->getPlayerId());
        }
        Server_CardZone *table = player->getZones().value(ZoneNames::TABLE);
        if (!otherZones.isEmpty() && !otherZones.contains(QLatin1String(ZoneNames::TABLE))) {
            table = nullptr; // the link picks its target in another zone only
        }
        for (const Server_Card *card : spec.hasCards &&table ? table->getCards() : QList<Server_Card *>()) {
            Server_Player *controller = nullptr;
            const Legality legality = cardTargetLegality(library, caster, spec, valid, card, controller, ignored,
                                                         nullptr, otherZones, spell, targetX);
            if (legality == Legality::Illegal) {
                continue;
            }
            Response_ValidTargets::CardRef *ref =
                legality == Legality::Legal ? out.add_legal_cards() : out.add_unknown_cards();
            ref->set_player_id(player->getPlayerId());
            ref->set_card_id(card->getId());
        }
        for (const QString &zoneName : otherZones) {
            Server_CardZone *other = zoneName == QLatin1String(ZoneNames::TABLE) || !spec.hasCards
                                         ? nullptr
                                         : player->getZones().value(zoneName);
            for (const Server_Card *card : other ? other->getCards() : QList<Server_Card *>()) {
                Server_Player *controller = nullptr;
                const Legality legality = cardTargetLegality(library, caster, spec, valid, card, controller, ignored,
                                                             nullptr, otherZones, spell, targetX);
                if (legality == Legality::Illegal) {
                    continue;
                }
                Response_ValidTargets::CardRef *ref =
                    legality == Legality::Legal ? out.add_legal_cards() : out.add_unknown_cards();
                ref->set_player_id(player->getPlayerId());
                ref->set_card_id(card->getId());
                ref->set_zone(zoneName.toStdString());
            }
        }
    }
}

QString CardEffectResolver::checkCounterStep(Server_Game *game, const ResolveUndoStep &step)
{
    Server_Player *p = findLivePlayer(game, step.playerId);
    if (!p) {
        return QStringLiteral("an affected player is no longer in the game");
    }
    if (!p->getCounters().contains(step.counterId)) {
        return QStringLiteral("a counter of %1 is gone").arg(p->getPlayerName());
    }
    return {};
}

void CardEffectResolver::undoCounterStep(Server_Game *game, const ResolveUndoStep &step, GameEventStorage &ges)
{
    if (Server_Player *p = findLivePlayer(game, step.playerId)) {
        p->changeCounter(step.counterId, -step.delta, ges, !step.noLifeMirror);
    }
}

namespace
{
/// A card moved twice in one resolve (a remembered card: milled then exiled, exiled then returned) gets a new id at
/// each move. The later move records the id the card had before it ("fromId", in its "origin" zone); undoing it in
/// reverse order puts the card back under a new id, so the earlier step is checked as restored and then pointed at
/// the id the card has by then.
using CardIdKey = QString; ///< "player|zone|id": whose zone it is, zone name, card id

CardIdKey cardKey(int playerId, const QString &zone, int id)
{
    return QStringLiteral("%1|%2|%3").arg(playerId).arg(zone).arg(id);
}

bool movesRememberedCard(const ResolveUndoStep &step)
{
    return step.kind == ResolveUndoStep::Handler && step.data.contains(QStringLiteral("fromId"));
}

/// Whose zone a move step took its card from (CAST-OTHERS: not always the mover's).
int originPlayerOf(const ResolveUndoStep &step)
{
    return step.data.value(QStringLiteral("originPlayer"), step.playerId).toInt();
}

CardIdKey restoredKeyOf(const ResolveUndoStep &step)
{
    return cardKey(originPlayerOf(step), step.data.value(QStringLiteral("origin")).toString(),
                   step.data.value(QStringLiteral("fromId")).toInt());
}

/// Where a Mill or MillExile step's cards are.
QString milledZone(const ResolveUndoStep &step)
{
    if (step.kind != ResolveUndoStep::MillExile) {
        return QString::fromLatin1(ZoneNames::GRAVE);
    }
    // A redirect: exile unless the step names the hand or the library.
    return step.data.value(QStringLiteral("zone"), QString::fromLatin1(ZoneNames::EXILE)).toString();
}

/// Where the milled card @p id sits in @p holder, as a move addresses it: its id, or its position in a library; -1
/// gone.
int milledCardRef(const Server_CardZone *holder, int id)
{
    for (int i = 0; i < int(holder->getCards().size()); ++i) {
        if (holder->getCards().at(i)->getId() == id) {
            return holder->getName() == QLatin1String(ZoneNames::DECK) ? i : id;
        }
    }
    return -1;
}

QString snapZone(const ResolveSnapshotCard &snap)
{
    return snap.destinationZone.isEmpty() ? QString::fromLatin1(ZoneNames::GRAVE) : snap.destinationZone;
}

/// The step without the cards a later step puts back first; false when nothing is left to check.
bool withoutRestored(ResolveUndoStep &step, const QSet<CardIdKey> &restored)
{
    if (restored.isEmpty()) {
        return true;
    }
    switch (step.kind) {
        case ResolveUndoStep::Mill:
        case ResolveUndoStep::MillExile: {
            QList<int> kept;
            for (int id : step.milledCardIds) {
                if (!restored.contains(cardKey(step.playerId, milledZone(step), id))) {
                    kept.append(id);
                }
            }
            const bool any = kept.size() != step.milledCardIds.size();
            step.milledCardIds = kept;
            return !any || !kept.isEmpty();
        }
        case ResolveUndoStep::LeaveBattlefield: {
            QList<ResolveSnapshotCard> kept;
            for (const ResolveSnapshotCard &snap : step.leftBattlefield) {
                if (snap.wasToken || !restored.contains(cardKey(snap.ownerId, snapZone(snap), snap.movedCardId))) {
                    kept.append(snap);
                }
            }
            const bool any = kept.size() != step.leftBattlefield.size();
            step.leftBattlefield = kept;
            return !any || !kept.isEmpty();
        }
        case ResolveUndoStep::Draw: {
            QList<int> kept; // PROMPT-AFTER: a drawn card a later link moved on is put back in hand first
            for (int id : step.drawnCardIds) {
                if (!restored.contains(cardKey(step.playerId, QString::fromLatin1(ZoneNames::HAND), id))) {
                    kept.append(id);
                }
            }
            const bool any = kept.size() != step.drawnCardIds.size();
            step.drawnCardIds = kept;
            return !any || !kept.isEmpty();
        }
        case ResolveUndoStep::Handler: {
            // A Dig's exiled cards that a later Play cast are put back in exile before the Dig is undone.
            if (step.data.contains(QStringLiteral("exile"))) {
                QVariantList kept;
                for (const QVariant &id : step.data.value(QStringLiteral("exile")).toList()) {
                    if (!restored.contains(cardKey(step.playerId, QString::fromLatin1(ZoneNames::EXILE), id.toInt()))) {
                        kept.append(id);
                    }
                }
                step.data.insert(QStringLiteral("exile"), kept);
            }
            // CY3: a Dig's cards that a later discard (a connive's, after a replaced draw) moved on are put back in
            // hand before the Dig is undone.
            if (step.data.contains(QStringLiteral("hand"))) {
                QVariantList kept;
                for (const QVariant &id : step.data.value(QStringLiteral("hand")).toList()) {
                    if (!restored.contains(cardKey(step.playerId, QString::fromLatin1(ZoneNames::HAND), id.toInt()))) {
                        kept.append(id);
                    }
                }
                step.data.insert(QStringLiteral("hand"), kept);
            }
            return !restored.contains(
                cardKey(step.playerId, step.data.value(QStringLiteral("zone")).toString(), step.cardId));
        }
        case ResolveUndoStep::CardCounter:
            // KW-SUSPEND: a suspended card cast later in the same resolve comes back to exile before this is undone.
            return step.counterZone.isEmpty() ||
                   !restored.contains(cardKey(step.playerId, step.counterZone, step.cardId));
        default:
            return true;
    }
}

/// The step with the ids of cards an undone move put back under a new id replaced by the new ones.
void remapRestoredIds(ResolveUndoStep &step, const QHash<CardIdKey, int> &remap)
{
    if (remap.isEmpty()) {
        return;
    }
    switch (step.kind) {
        case ResolveUndoStep::Draw:
            for (int &id : step.drawnCardIds) {
                id = remap.value(cardKey(step.playerId, QString::fromLatin1(ZoneNames::HAND), id), id);
            }
            break;
        case ResolveUndoStep::Mill:
        case ResolveUndoStep::MillExile:
            for (int &id : step.milledCardIds) {
                id = remap.value(cardKey(step.playerId, milledZone(step), id), id);
            }
            break;
        case ResolveUndoStep::LeaveBattlefield:
            for (ResolveSnapshotCard &snap : step.leftBattlefield) {
                if (!snap.wasToken) {
                    snap.movedCardId =
                        remap.value(cardKey(snap.ownerId, snapZone(snap), snap.movedCardId), snap.movedCardId);
                }
            }
            break;
        case ResolveUndoStep::Handler:
            if (step.data.contains(QStringLiteral("exile"))) {
                QVariantList ids = step.data.value(QStringLiteral("exile")).toList();
                for (QVariant &id : ids) {
                    id = remap.value(cardKey(step.playerId, QString::fromLatin1(ZoneNames::EXILE), id.toInt()),
                                     id.toInt());
                }
                step.data.insert(QStringLiteral("exile"), ids);
            }
            step.cardId = remap.value(
                cardKey(step.playerId, step.data.value(QStringLiteral("zone")).toString(), step.cardId), step.cardId);
            break;
        case ResolveUndoStep::CardCounter:
            if (!step.counterZone.isEmpty()) {
                step.cardId = remap.value(cardKey(step.playerId, step.counterZone, step.cardId), step.cardId);
            }
            break;
        default:
            break;
    }
}
} // namespace

QList<ResolveTableSlot> undoslots::capture(Server_Game *game)
{
    QList<ResolveTableSlot> tableSlots;
    for (Server_AbstractPlayer *p : game->getPlayers()) {
        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
        if (!table) {
            continue;
        }
        for (const Server_Card *c : table->getCards()) {
            tableSlots.append({p->getPlayerId(), c->getId(), c->getX(), c->getY()});
        }
    }
    return tableSlots;
}

void undoslots::restore(Server_Game *game, const QList<ResolveTableSlot> &tableSlots, GameEventStorage &ges)
{
    QList<ResolveTableSlot> pending;
    for (const ResolveTableSlot &slot : tableSlots) {
        Server_Player *p = findLivePlayer(game, slot.playerId);
        Server_CardZone *table = p ? p->getZones().value(ZoneNames::TABLE) : nullptr;
        const Server_Card *c = table ? table->getCard(slot.cardId) : nullptr;
        if (c && (c->getX() != slot.x || c->getY() != slot.y)) {
            pending.append(slot);
        }
    }
    // A card moves once its slot is free. A ring of cards that swapped places is broken by parking one of them on a
    // far slot first.
    int parked = 0;
    const int parkLimit = int(pending.size());
    for (bool moved = true; !pending.isEmpty();) {
        if (!moved) {
            if (parked++ >= parkLimit) {
                break;
            }
            const ResolveTableSlot stuck = pending.first();
            Server_Player *p = findLivePlayer(game, stuck.playerId);
            Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
            Server_CardZone::ExactPlacementScope exact(table);
            table->moveCardInRow(ges, table->getCard(stuck.cardId), 3000 + 3 * parked, stuck.y);
        }
        moved = false;
        for (int i = 0; i < pending.size(); ++i) {
            const ResolveTableSlot slot = pending.at(i);
            Server_Player *p = findLivePlayer(game, slot.playerId);
            Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
            bool taken = false;
            for (const Server_Card *other : table->getCards()) {
                taken = taken || (other->getId() != slot.cardId && other->getX() == slot.x && other->getY() == slot.y);
            }
            if (taken) {
                continue;
            }
            Server_Card *card = table->getCard(slot.cardId);
            {
                Server_CardZone::ExactPlacementScope exact(table);
                table->moveCardInRow(ges, card, slot.x, slot.y);
            }
            pending.removeAt(i);
            moved = true;
            break;
        }
    }
}

QString CardEffectResolver::undo(Server_Game *game, const ResolveRecord &record, GameEventStorage &ges)
{
    // Phase 1: check every precondition before mutating anything.
    Server_Player *caster = findLivePlayer(game, record.casterPlayerId);
    if (!caster) {
        return QStringLiteral("the caster is no longer in the game");
    }
    Server_CardZone *casterStack = caster->getZones().value(ZoneNames::STACK);
    // Where the spell went: the graveyard, or the zone a replacement sent it to.
    Server_Player *spellOwner =
        record.spellOwnerPlayerId < 0 ? caster : findLivePlayer(game, record.spellOwnerPlayerId);
    if (!spellOwner) {
        return QStringLiteral("the owner of the spell is no longer in the game");
    }
    Server_CardZone *casterGrave = spellOwner->getZones().value(
        record.spellZone.isEmpty() ? QString::fromLatin1(ZoneNames::GRAVE) : record.spellZone);
    const int spellNowId = record.spellMovedCardId >= 0 ? record.spellMovedCardId : record.spellCardId;
    if (!casterStack || !casterGrave) {
        return QStringLiteral("caster zones are unavailable");
    }
    if (!record.noSpell && !record.spellPlaced && !record.spellWasToken && !casterGrave->getCard(spellNowId)) {
        return QStringLiteral("%1 is no longer in the %2")
            .arg(record.spellName.isEmpty() ? QStringLiteral("the resolved spell") : record.spellName,
                 record.spellZone.isEmpty() || record.spellZone == QLatin1String(ZoneNames::GRAVE)
                     ? QStringLiteral("graveyard")
                     : record.spellZone);
    }

    QSet<CardIdKey> restoredByLater; // cards a later step of this resolve puts back (in reverse order) before this one
    QList<QSet<CardIdKey>> restoredAfter(record.steps.size());
    for (int i = int(record.steps.size()) - 1; i >= 0; --i) {
        restoredAfter[i] = restoredByLater;
        if (movesRememberedCard(record.steps.at(i))) {
            restoredByLater.insert(restoredKeyOf(record.steps.at(i)));
        }
        const ResolveUndoStep &later = record.steps.at(i);
        if (later.kind == ResolveUndoStep::Discard) { // F1-4: a discard of cards an earlier step put in hand
            for (const QVariant &id : later.data.value(QStringLiteral("fromIds")).toList()) {
                restoredByLater.insert(cardKey(later.playerId, QString::fromLatin1(ZoneNames::HAND), id.toInt()));
            }
        }
    }
    for (int stepIndex = 0; stepIndex < record.steps.size(); ++stepIndex) {
        ResolveUndoStep step = record.steps.at(stepIndex);
        if (!withoutRestored(step, restoredAfter.at(stepIndex))) {
            continue; // every card of it is put back by a later step's undo; that step is checked on its own
        }
        switch (step.kind) {
            case ResolveUndoStep::Draw: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                if (!p) {
                    return QStringLiteral("an affected player is no longer in the game");
                }
                Server_CardZone *hand = p->getZones().value(ZoneNames::HAND);
                Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                if (!hand || !deck) {
                    return QStringLiteral("%1's zones are unavailable").arg(p->getPlayerName());
                }
                // A card this resolve drew and then discarded is in the graveyard; the later Discard step's
                // undo puts it back in hand before this step runs (PROMPT-AFTER).
                QSet<int> discardedLater;
                for (int later = stepIndex + 1; later < int(record.steps.size()); ++later) {
                    const ResolveUndoStep &laterStep = record.steps.at(later);
                    if (laterStep.kind == ResolveUndoStep::Discard && laterStep.playerId == step.playerId) {
                        for (int id : laterStep.discardedCardIds) {
                            discardedLater.insert(id);
                        }
                    }
                }
                for (int cardId : step.drawnCardIds) {
                    if (!hand->getCard(cardId) && !discardedLater.contains(cardId)) {
                        return QStringLiteral("a card drawn by %1 is no longer in hand").arg(p->getPlayerName());
                    }
                }
                break;
            }
            case ResolveUndoStep::Discard: {
                const QString problem = resolvearms::checkDiscardUndo(game, step);
                if (!problem.isEmpty()) {
                    return problem;
                }
                break;
            }
            case ResolveUndoStep::EotBuff:
                break; // buffs that already expired or whose card left are simply not there to remove
            case ResolveUndoStep::Counter: {
                const QString problem = checkCounterStep(game, step);
                if (!problem.isEmpty()) {
                    return problem;
                }
                break;
            }
            case ResolveUndoStep::Life: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                if (!p) {
                    return QStringLiteral("an affected player is no longer in the game");
                }
                if (!p->hasLifeCounter()) {
                    return QStringLiteral("%1 has no life counter").arg(p->getPlayerName());
                }
                break;
            }
            case ResolveUndoStep::Mill:
            case ResolveUndoStep::MillExile: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                if (!p) {
                    return QStringLiteral("an affected player is no longer in the game");
                }
                Server_CardZone *holder = p->getZones().value(milledZone(step));
                if (!holder || !p->getZones().value(ZoneNames::DECK)) {
                    return QStringLiteral("%1's zones are unavailable").arg(p->getPlayerName());
                }
                for (int cardId : step.milledCardIds) {
                    if (milledCardRef(holder, cardId) < 0) {
                        const QString zoneName = milledZone(step);
                        return QStringLiteral("a card milled from %1's library is no longer in their %2")
                            .arg(p->getPlayerName(),
                                 zoneName == QLatin1String(ZoneNames::EXILE)  ? QStringLiteral("exile")
                                 : zoneName == QLatin1String(ZoneNames::HAND) ? QStringLiteral("hand")
                                 : zoneName == QLatin1String(ZoneNames::DECK) ? QStringLiteral("library")
                                                                              : QStringLiteral("graveyard"));
                    }
                }
                break;
            }
            case ResolveUndoStep::Damage:
                break; // damage that is gone (turn change, card moved by hand) is skipped, not a refusal
            case ResolveUndoStep::CardCounter: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                if (!step.counterZone.isEmpty()) {
                    // KW-SUSPEND: counters taken off a card in exile.
                    Server_CardZone *holder = p ? p->getZones().value(step.counterZone) : nullptr;
                    if (!holder || !holder->getCard(step.cardId)) {
                        return QStringLiteral("a card whose counters changed has left %1").arg(step.counterZone);
                    }
                    break;
                }
                Server_CardZone *table = p ? p->getZones().value(ZoneNames::TABLE) : nullptr;
                bool leftLater = false; // a later step of this resolve moved it away; its undo puts it back first
                for (int later = stepIndex + 1; later < int(record.steps.size()) && !leftLater; ++later) {
                    const ResolveUndoStep &laterStep = record.steps.at(later);
                    if (laterStep.kind == ResolveUndoStep::LeaveBattlefield) {
                        for (const ResolveSnapshotCard &snap : laterStep.leftBattlefield) {
                            if (snap.playerId == step.playerId && snap.cardId == step.cardId) {
                                leftLater = true;
                            }
                        }
                    }
                }
                if (!leftLater && (!table || !table->getCard(step.cardId))) {
                    return QStringLiteral("a permanent whose counters changed is no longer on the battlefield");
                }
                break;
            }
            case ResolveUndoStep::CreateTokens: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                Server_CardZone *table = p ? p->getZones().value(ZoneNames::TABLE) : nullptr;
                if (!table) {
                    return QStringLiteral("an affected player is no longer in the game");
                }
                for (int cardId : step.createdTokenIds) {
                    if (!table->getCard(cardId)) {
                        return QStringLiteral("a token created by %1 has moved or is gone")
                            .arg(record.spellName.isEmpty() ? QStringLiteral("the resolved spell") : record.spellName);
                    }
                }
                break;
            }
            case ResolveUndoStep::Handler: {
                const EffectHandler *handler = EffectHandlerRegistry::instance().findFamily(step.handler);
                if (!handler) {
                    return QStringLiteral("this resolve used an effect (%1) the server no longer has")
                        .arg(step.handler);
                }
                if (const QString reason = handler->checkUndo(game, step); !reason.isEmpty()) {
                    return reason;
                }
                break;
            }
            case ResolveUndoStep::Designation: {
                if (game->getDesignationHolder(step.designation) != step.playerId) {
                    return QStringLiteral("the monarch or initiative has changed hands since the resolve");
                }
                if (step.previousHolder != -1 && !findLivePlayer(game, step.previousHolder)) {
                    return QStringLiteral("the previous holder is no longer in the game");
                }
                break;
            }
            case ResolveUndoStep::CounterSpell: {
                const ResolveSnapshotCard &snap = step.countered;
                Server_Player *holder = findLivePlayer(game, snap.playerId);
                if (!holder) {
                    return QStringLiteral("the player whose spell was countered is no longer in the game");
                }
                Server_Player *owner = findLivePlayer(game, snap.ownerId);
                Server_CardZone *destZone = owner ? owner->getZones().value(snap.destinationZone) : nullptr;
                if (!destZone || !holder->getZones().value(ZoneNames::STACK)) {
                    return QStringLiteral("%1's zones are unavailable").arg(holder->getPlayerName());
                }
                if (!snap.wasToken) {
                    if (snap.destinationZone == QLatin1String(ZoneNames::DECK)) {
                        const QList<Server_Card *> &deckCards = destZone->getCards();
                        const int idx = snap.destinationX == -1 ? deckCards.size() - 1 : 0;
                        if (deckCards.isEmpty() || idx < 0 || deckCards.at(idx)->getName() != snap.name) {
                            return QStringLiteral("%1 is no longer at its expected position in %2's library")
                                .arg(snap.name, holder->getPlayerName());
                        }
                    } else if (!destZone->getCard(snap.movedCardId)) {
                        return QStringLiteral("%1 is no longer in %2's %3")
                            .arg(snap.name, holder->getPlayerName(), snap.destinationZone);
                    }
                }
                break;
            }
            case ResolveUndoStep::LeaveBattlefield: {
                const QString problem = creaturedamage::checkLeaveStep(game, step);
                if (!problem.isEmpty()) {
                    return problem;
                }
                break;
            }
        }
    }
    for (int pid : record.citysBlessingGrantedTo) {
        if (!findLivePlayer(game, pid) || !game->hasCitysBlessing(pid)) {
            return QStringLiteral("the city's blessing changed since the resolve");
        }
    }

    // Phase 2: apply exact inverse operations in reverse order. The offers this resolve made go first.
    effectsupport::withdrawOffers(game, record.offeredTokens, ges);
    for (int pid : record.citysBlessingGrantedTo) {
        game->setCitysBlessing(pid, false, ges);
    }
    for (const ResolvedLimitUse &use : record.resolvedLimitUses) {
        Server_Player *holder = findLivePlayer(game, use.playerId);
        Server_CardZone *zone = holder ? holder->getZones().value(use.zone) : nullptr;
        Server_Card *watcher = zone ? zone->getCard(use.cardId) : nullptr;
        if (watcher && watcher->getActivationCount(use.key, use.epoch) > 0) {
            watcher->addActivation(use.key, use.epoch, -1);
        }
    }
    Server_Card *spellBack = nullptr;   // the spell once it is back on the stack
    QMap<QPair<int, int>, int> leftIds; // (controller, id) of a permanent that left -> the id it has again
    if (record.noSpell) {
        // A state-based action has no spell. F1-6: one that only ran in part never left the stack, but may have lost
        // the arrows at what its first part moved.
        spellBack = record.spellCardId >= 0 ? casterStack->getCard(record.spellCardId) : nullptr;
    } else if (record.spellPlaced) {
        // The handler that placed the spell brings it back to the stack when its own step is undone.
    } else if (record.spellGroupAdvanced && casterStack->getCard(record.spellCardId) &&
               casterStack->getCard(record.spellCardId)->isOfferedTrigger()) {
        // G1a: the group's token stayed on the stack; the member this resolve took goes back in front of the others.
        Server_Card *group = casterStack->getCard(record.spellCardId);
        group->restoreOfferedMember(record.groupMember);
        effectsupport::refreshOfferGroupText(caster, group, ges);
        spellBack = group;
    } else if (record.spellGroupAdvanced || record.spellWasToken) {
        Server_Card *restoredSpell = recreateToken(caster, ZoneNames::STACK, record.spellSnapshot, ges);
        restoreCardState(caster, ZoneNames::STACK, restoredSpell, record.spellSnapshot, ges);
        spellBack = restoredSpell;
        if (restoredSpell != nullptr) {
            game->setStackSlot(caster->getPlayerId(), restoredSpell->getId(), record.globalStackIndex);
        }
    } else {
        CardToMove spellReturn;
        spellReturn.set_card_id(spellNowId);
        spellReturn.set_face_down(record.spellSnapshot.faceDown);
        const int stackPos = qMin(record.originalStackIndex, casterStack->getCards().size());
        Server_Card *returning = casterGrave->getCard(spellNowId);
        {
            const Server_AbstractPlayer::CrossOwnerMoves cross(caster);
            const Server_AbstractPlayer::RestoringSpell restoring(caster); // G6: an undo is not a second cast
            mutators::moveCard(caster, ges, casterGrave, {&spellReturn}, casterStack, stackPos, 0, false);
        }
        // Coming back from another player's zone gives the card a new id.
        const int backId = record.spellOwnerPlayerId < 0 || !returning ? record.spellCardId : returning->getId();
        restoreCardState(caster, ZoneNames::STACK, casterStack->getCard(backId), record.spellSnapshot, ges);
        spellBack = casterStack->getCard(backId);
        game->setStackSlot(caster->getPlayerId(), backId, record.globalStackIndex);
    }

    QHash<CardIdKey, int> restoredIds; // old id -> id the card has after the later move that took it was undone
    for (int i = record.steps.size() - 1; i >= 0; --i) {
        ResolveUndoStep step = record.steps.at(i);
        remapRestoredIds(step, restoredIds);
        switch (step.kind) {
            case ResolveUndoStep::LeaveBattlefield: {
                const QMap<QPair<int, int>, int> ids = creaturedamage::undoLeaveStep(game, step, ges);
                for (auto it = ids.cbegin(); it != ids.cend(); ++it) {
                    leftIds.insert(it.key(), it.value());
                }
                // D4: a permanent put back by an end-step duty gets its duty back, so ending the step does it again.
                for (const QVariant &entry : step.data.value(QStringLiteral("duties")).toList()) {
                    const QVariantMap data = entry.toMap();
                    const int controllerId = data.value(QStringLiteral("player")).toInt();
                    const int oldId = data.value(QStringLiteral("card")).toInt();
                    Server_Player *holder = findLivePlayer(game, controllerId);
                    Server_CardZone *holderTable = holder ? holder->getZones().value(ZoneNames::TABLE) : nullptr;
                    Server_Card *back =
                        holderTable ? holderTable->getCard(ids.value({controllerId, oldId}, oldId)) : nullptr;
                    if (!back) {
                        continue;
                    }
                    EndStepDuty duty;
                    duty.playerId = controllerId;
                    duty.cardId = back->getId();
                    duty.card = back;
                    duty.action = data.value(QStringLiteral("action")).toInt();
                    duty.source = data.value(QStringLiteral("source")).toString();
                    duty.creatorId = data.value(QStringLiteral("creator")).toInt();
                    duty.madeInEndStep = data.value(QStringLiteral("made")).toBool();
                    duty.zoneChanges = back->getZoneChanges();
                    duty.object = back;
                    game->reinstateEndStepDuty(duty);
                }
                break;
            }
            case ResolveUndoStep::CounterSpell: {
                const ResolveSnapshotCard &snap = step.countered;
                Server_Player *holder = findLivePlayer(game, snap.playerId);
                Server_CardZone *destZone = findLivePlayer(game, snap.ownerId)->getZones().value(snap.destinationZone);
                Server_CardZone *holderStack = holder->getZones().value(ZoneNames::STACK);
                Server_Card *restored = nullptr;
                if (snap.wasToken) {
                    restored = recreateToken(holder, ZoneNames::STACK, snap, ges);
                } else {
                    QSet<int> beforeIds;
                    for (const Server_Card *c : holderStack->getCards()) {
                        beforeIds.insert(c->getId());
                    }
                    CardToMove ret;
                    if (snap.destinationZone == QLatin1String(ZoneNames::DECK)) {
                        ret.set_card_id(snap.destinationX == -1 ? destZone->getCards().size() - 1 : 0);
                    } else {
                        ret.set_card_id(snap.movedCardId);
                    }
                    ret.set_face_down(snap.faceDown);
                    const Server_AbstractPlayer::CrossOwnerMoves cross(holder);
                    mutators::moveCard(holder, ges, destZone, {&ret}, holderStack,
                                       qMin(step.counteredStackIndex, int(holderStack->getCards().size())), 0, false);
                    for (Server_Card *c : holderStack->getCards()) {
                        if (!beforeIds.contains(c->getId())) {
                            restored = c;
                            break;
                        }
                    }
                }
                if (restored) {
                    restoreCardState(holder, ZoneNames::STACK, restored, snap, ges);
                    game->setStackSlot(holder->getPlayerId(), restored->getId(), step.counteredGlobalIndex);
                    if (restored->getId() != snap.cardId) {
                        leftIds.insert({snap.playerId, snap.cardId}, restored->getId()); // arrows follow it
                    }
                }
                break;
            }
            case ResolveUndoStep::CreateTokens: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
                QList<Server_Card *> tokensToRemove;
                tokensToRemove.reserve(step.createdTokenIds.size());
                for (int k = step.createdTokenIds.size() - 1; k >= 0; --k) {
                    game->removeEndStepDuty(step.playerId, step.createdTokenIds.at(k)); // TOKEN-ATEOT
                    if (Server_Card *token = table->getCard(step.createdTokenIds.at(k))) {
                        tokensToRemove.append(token);
                    }
                }
                if (!tokensToRemove.isEmpty()) {
                    // Destroy all created tokens in one batched move so LKI snapshot work shares one BoardEvalScope.
                    moveCards(ges, p, table, tokensToRemove, p->getZones().value(ZoneNames::GRAVE), 0);
                }
                break;
            }
            case ResolveUndoStep::Discard: {
                const QVariantList fromIds = step.data.value(QStringLiteral("fromIds")).toList();
                Server_Player *dp = findLivePlayer(game, step.playerId);
                Server_CardZone *hand = dp ? dp->getZones().value(ZoneNames::HAND) : nullptr;
                QSet<int> handBefore;
                for (const Server_Card *c : hand ? hand->getCards() : QList<Server_Card *>()) {
                    handBefore.insert(c->getId());
                }
                resolvearms::undoDiscardStep(game, step, ges);
                // F1-4: the cards are back in hand under new ids; an earlier step that put them there is undone next.
                // Cards come back last-discarded first, so they are matched by the order they were discarded in.
                if (hand && fromIds.size() == step.discardedCardIds.size()) {
                    QList<int> fresh;
                    for (const Server_Card *c : hand->getCards()) {
                        if (!handBefore.contains(c->getId())) {
                            fresh.append(c->getId());
                        }
                    }
                    if (fresh.size() == fromIds.size()) {
                        for (int k = 0; k < fresh.size(); ++k) {
                            restoredIds.insert(cardKey(step.playerId, QString::fromLatin1(ZoneNames::HAND),
                                                       fromIds.at(fromIds.size() - 1 - k).toInt()),
                                               fresh.at(k));
                        }
                    }
                }
                break;
            }
            case ResolveUndoStep::EotBuff:
                resolvearms::undoPumpStep(game, step, ges);
                break;
            case ResolveUndoStep::Life: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                p->changeLife(-step.lifeDelta, ges);
                break;
            }
            case ResolveUndoStep::Mill:
            case ResolveUndoStep::MillExile: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                Server_CardZone *holder = p->getZones().value(milledZone(step));
                Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                // Last milled goes back first, so the first milled card ends up on top again.
                for (int k = step.milledCardIds.size() - 1; k >= 0; --k) {
                    CardToMove ret;
                    ret.set_card_id(milledCardRef(holder, step.milledCardIds.at(k)));
                    mutators::moveCard(p, ges, holder, {&ret}, deck, 0, 0, false);
                }
                break;
            }
            case ResolveUndoStep::Handler: {
                const bool chained = movesRememberedCard(step);
                Server_Player *mover = chained ? findLivePlayer(game, originPlayerOf(step)) : nullptr;
                Server_CardZone *originZone =
                    mover ? mover->getZones().value(step.data.value(QStringLiteral("origin")).toString()) : nullptr;
                QSet<int> beforeIds;
                for (const Server_Card *c : originZone ? originZone->getCards() : QList<Server_Card *>()) {
                    beforeIds.insert(c->getId());
                }
                Server_Card *controlMovedCard = nullptr;
                if (step.handler == QLatin1String("GainControl") && step.data.value(QStringLiteral("moved")).toBool()) {
                    Server_Player *taker = findLivePlayer(game, step.playerId);
                    Server_CardZone *takerTable = taker ? taker->getZones().value(ZoneNames::TABLE) : nullptr;
                    controlMovedCard = takerTable ? takerTable->getCard(step.cardId) : nullptr;
                }
                EffectHandlerRegistry::instance().findFamily(step.handler)->undo(game, step, ges);
                for (const Server_Card *c : originZone ? originZone->getCards() : QList<Server_Card *>()) {
                    if (!beforeIds.contains(c->getId())) {
                        restoredIds.insert(restoredKeyOf(step), c->getId());
                        break;
                    }
                }
                if (controlMovedCard && step.data.contains(QStringLiteral("fromCardId"))) {
                    const int fromId = step.data.value(QStringLiteral("from")).toInt();
                    const int fromCardId = step.data.value(QStringLiteral("fromCardId")).toInt();
                    if (controlMovedCard->getZone() && controlMovedCard->getZone()->getPlayer() &&
                        controlMovedCard->getZone()->getPlayer()->getPlayerId() == fromId) {
                        leftIds.insert({fromId, fromCardId}, controlMovedCard->getId());
                        restoredIds.insert(cardKey(fromId, QString::fromLatin1(ZoneNames::TABLE), fromCardId),
                                           controlMovedCard->getId());
                    }
                }
                break;
            }
            case ResolveUndoStep::Counter:
                undoCounterStep(game, step, ges);
                break;
            case ResolveUndoStep::Designation:
                game->setDesignationHolder(step.designation, step.previousHolder, ges);
                break;
            case ResolveUndoStep::Damage:
                creaturedamage::undoDamageStep(game, step, ges);
                break;
            case ResolveUndoStep::CardCounter: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                if (!step.counterZone.isEmpty()) {
                    // KW-SUSPEND: a card in exile has no client command for counters; set it directly.
                    Server_CardZone *holder = p ? p->getZones().value(step.counterZone) : nullptr;
                    if (Server_Card *held = holder ? holder->getCard(step.cardId) : nullptr) {
                        const int curId =
                            step.counterType.isEmpty() ? step.counterId : held->counterIdForType(step.counterType);
                        if (curId >= 0) {
                            (void)mutators::setCardCounter(ges, p->getPlayerId(), holder, held, curId, step.counterType,
                                                           qMax(0, held->getCounter(curId) - step.delta));
                        }
                    }
                    break;
                }
                Server_CardZone *table = p ? p->getZones().value(ZoneNames::TABLE) : nullptr;
                // F2-7: a permanent that died in this resolve was put back above, under a new id.
                const int cardId = leftIds.value({step.playerId, step.cardId}, step.cardId);
                const Server_Card *c = table ? table->getCard(cardId) : nullptr;
                if (c) {
                    Command_SetCardCounter cmd;
                    cmd.set_zone(ZoneNames::TABLE);
                    cmd.set_card_id(cardId);
                    if (step.counterType.isEmpty()) {
                        cmd.set_counter_id(step.counterId);
                    } else {
                        cmd.set_counter_type(step.counterType.toStdString());
                    }
                    const int curId =
                        step.counterType.isEmpty() ? step.counterId : c->counterIdForType(step.counterType);
                    const int cur = curId >= 0 ? c->getCounter(curId) : 0;
                    cmd.set_counter_value(qMax(0, cur - step.delta));
                    ResponseContainer rc(0);
                    p->cmdSetCardCounter(cmd, rc, ges);
                }
                break;
            }
            case ResolveUndoStep::Draw: {
                Server_Player *p = findLivePlayer(game, step.playerId);
                Server_CardZone *hand = p->getZones().value(ZoneNames::HAND);
                Server_CardZone *deck = p->getZones().value(ZoneNames::DECK);
                // Put cards back on top of library in reverse draw order so the library's top
                // order matches what it was before the resolve.
                for (int k = step.drawnCardIds.size() - 1; k >= 0; --k) {
                    const int cardId = step.drawnCardIds.at(k);
                    CardToMove ret;
                    ret.set_card_id(cardId);
                    mutators::moveCard(p, ges, hand, {&ret}, deck, 0, 0, false, false);
                    p->forgetDrawnCard(cardId);
                }
                break;
            }
        }
    }

    QList<ResolveTableSlot> tableSlots = record.tableSlots;
    if (!leftIds.isEmpty()) {
        for (ResolveTableSlot &slot : tableSlots) {
            slot.cardId = leftIds.value({slot.playerId, slot.cardId}, slot.cardId);
        }
    }
    undoslots::restore(game, tableSlots, ges);

    // KW-SUSPEND: an offer whose source sat outside the battlefield and was moved by this resolve (the suspend cast
    // takes the card from exile) came back before its source did; point it at the card it is again.
    if (spellBack && spellBack->isOfferedTrigger() && !spellBack->getOfferedTriggerSource() &&
        !record.spellSnapshot.offeredTriggerSourceZone.isEmpty()) {
        const ResolveSnapshotCard &snap = record.spellSnapshot;
        if (Server_Player *holder = findLivePlayer(game, snap.offeredTriggerSourcePlayerId)) {
            if (Server_CardZone *sourceZone = holder->getZones().value(snap.offeredTriggerSourceZone)) {
                const int sourceId =
                    restoredIds.value(cardKey(snap.offeredTriggerSourcePlayerId, snap.offeredTriggerSourceZone,
                                              snap.offeredTriggerSourceId),
                                      snap.offeredTriggerSourceId);
                if (Server_Card *source = sourceZone->getCard(sourceId)) {
                    spellBack->setOfferedTrigger(snap.offeredTrigger, source);
                }
            }
        }
    }

    // The spell is back on the stack with the targets it had: draw its arrows again (this only restores them, so
    // nothing is noted as a new target).
    if (spellBack && spellBack->getZone() == casterStack) {
        spellBack->setVanishedTargets(record.spellVanishedTargets);
        for (const ResolveArrowSnapshot &arrowSnap : record.spellArrows) {
            Server_Player *targetPlayer = findLivePlayer(game, arrowSnap.targetPlayerId);
            if (!targetPlayer) {
                continue;
            }
            Server_ArrowTarget *targetItem = targetPlayer;
            int targetCardId = arrowSnap.targetCardId;
            if (!arrowSnap.targetZone.isEmpty()) {
                if (arrowSnap.targetZone == QLatin1String(ZoneNames::TABLE)) {
                    targetCardId = leftIds.value({arrowSnap.targetPlayerId, targetCardId}, targetCardId);
                }
                Server_CardZone *targetZone = targetPlayer->getZones().value(arrowSnap.targetZone);
                targetItem = targetZone ? targetZone->getCard(targetCardId) : nullptr;
            }
            if (!targetItem) {
                continue; // the target is gone
            }
            const QList<Server_Arrow *> drawn = arrowsFrom(caster, spellBack);
            if (std::any_of(drawn.cbegin(), drawn.cend(),
                            [targetItem](const Server_Arrow *arrow) { return arrow->getTargetItem() == targetItem; })) {
                continue; // F1-6: a spell that stayed on the stack still has this one
            }
            int arrowId = arrowSnap.id;
            if (arrowId < 0 || caster->getArrows().contains(arrowId)) {
                arrowId = game->generateArrowId();
            }
            auto *arrow = new Server_Arrow(arrowId, spellBack, targetItem, arrowSnap.arrowColor, arrowSnap.phaseCreated,
                                           arrowSnap.phaseDeleted);
            arrow->setDrawnLegality(static_cast<Server_Arrow::DrawnLegality>(arrowSnap.drawnLegality));
            caster->addArrow(arrow);
            Event_CreateArrow event;
            ServerInfo_Arrow *arrowInfo = event.mutable_arrow_info();
            arrow->getInfo(arrowInfo);
            ges.enqueueGameEvent(event, caster->getPlayerId());
        }
    }

    return {};
}

bool creaturedamage::toughnessOf(const rules::CardScriptLibrary &library, const Server_Card *card, int &toughness)
{
    return ::toughnessOf(library, card, toughness);
}

namespace
{
using DyingMap = QMap<std::pair<Server_Player *, Server_Player *>, QList<Server_Card *>>;

/// Dying creatures grouped by where they go: the graveyard, or (a graveyard redirect) another zone.
struct DyingGroups
{
    DyingMap graveyard;
    struct Redirected
    {
        const Server_Card *redirector = nullptr;
        DyingMap cards;
        /// S2a1: the follow-up links of the Moved replacement that sent these cards elsewhere (one per card).
        QList<std::shared_ptr<PlannedEffect>> followUps;
    };
    QMap<std::pair<QString, int>, Redirected> redirected;
};

/// Decides where a dying @p card (on @p controller's battlefield) goes. Returns the reason it can't be moved
/// automatically, or an empty string once it is in @p groups.
QString planDying(Server_Game *game,
                  const rules::CardScriptLibrary &library,
                  const QList<Server_Player *> &players,
                  Server_Card *card,
                  Server_Player *controller,
                  DyingGroups &groups)
{
    Server_Player *owner = nullptr;
    QString reason = findOwner(game, card, controller, owner);
    QList<std::shared_ptr<PlannedEffect>> followUp;
    const effectsupport::MoveFollowUpPlanner planFollowUp = [&](const effectsupport::MoveFollowUp &body) {
        return effecthandlers::planMoveBodyFollowUp(game, library, players, {}, body, controller, owner, followUp);
    };
    const effectsupport::MoveVerdict verdict =
        moveVerdict(library, players, card, controller, owner, QStringLiteral("Battlefield"),
                    QStringLiteral("Graveyard"), effectsupport::DiscardCause::Unknown, false, planFollowUp);
    if (verdict.blocker) {
        return QStringLiteral("%1 changes where cards go; move it by hand").arg(nameOf(verdict.blocker));
    }
    if (!reason.isEmpty()) {
        return reason;
    }
    if (verdict.redirector) {
        DyingGroups::Redirected &group = groups.redirected[{verdict.zone, verdict.libraryPosition}];
        group.redirector = verdict.redirector;
        group.cards[{controller, owner}].append(card);
        group.followUps.append(followUp);
    } else {
        groups.graveyard[{controller, owner}].append(card);
    }
    return {};
}

/// Moves the planned dying creatures (the graveyard group, then each redirected group) as one LeaveBattlefield undo
/// step appended to @p record, with one notice per redirected group. @p dealt is the damage this resolve marked
/// (undone with the move; null leaves the snapshot's damage alone). @p noticePlayerId is the event's player for those
/// notices.
void moveDying(GameEventStorage &ges,
               ResolveRecord &record,
               const DyingGroups &groups,
               const QMap<const Server_Card *, int> *dealt,
               int noticePlayerId)
{
    QList<std::tuple<QString, int, const DyingMap *, const Server_Card *>> batches;
    batches.append({QString::fromLatin1(ZoneNames::GRAVE), 0, &groups.graveyard, nullptr});
    for (auto it = groups.redirected.cbegin(); it != groups.redirected.cend(); ++it) {
        batches.append({it.key().first, it.key().second, &it.value().cards, it.value().redirector});
    }
    QSet<QPair<int, int>> leavingSet;
    for (const auto &batch : batches) {
        const DyingMap &map = *std::get<2>(batch);
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            for (const Server_Card *permanent : it.value()) {
                leavingSet.insert({it.key().first->getPlayerId(), permanent->getId()});
            }
        }
    }
    ResolveUndoStep undoStep;
    undoStep.kind = ResolveUndoStep::LeaveBattlefield;
    QList<Event_GameLogNotice> notices;
    for (const auto &batch : batches) {
        const QString zone = std::get<0>(batch);
        const int x = std::get<1>(batch);
        const DyingMap &map = *std::get<2>(batch);
        const int groupStart = undoStep.leftBattlefield.size();
        for (auto it = map.cbegin(); it != map.cend(); ++it) {
            Server_Player *battlefield = it.key().first;
            Server_Player *owner = it.key().second;
            const int batchStart = undoStep.leftBattlefield.size();
            for (Server_Card *permanent : it.value()) {
                undoStep.leftBattlefield.append(
                    snapshotCard(permanent, battlefield->getPlayerId(), owner->getPlayerId(), zone, x));
                // The damage dealt now is undone with the move; what was marked before comes back.
                if (dealt) {
                    undoStep.leftBattlefield.last().damage =
                        qMax(0, permanent->getDamage() - dealt->value(permanent, 0));
                }
                for (Server_Card *attached : permanent->getAttachedCards()) {
                    if (attached->getZone() && attached->getZone()->getPlayer()) {
                        const int attOwner = attached->getZone()->getPlayer()->getPlayerId();
                        if (!leavingSet.contains({attOwner, attached->getId()})) {
                            undoStep.detachedAttachments.append(
                                {attOwner, attached->getId(), battlefield->getPlayerId(), permanent->getId()});
                        }
                    }
                }
            }
            if (battlefield != owner) {
                moveCards(ges, battlefield, battlefield->getZones().value(ZoneNames::TABLE), it.value(),
                          owner->getZones().value(ZoneNames::TABLE), 0);
            }
            moveCards(ges, owner, owner->getZones().value(ZoneNames::TABLE), it.value(), owner->getZones().value(zone),
                      x);
            for (int k = 0; k < it.value().size(); ++k) {
                ResolveSnapshotCard &snap = undoStep.leftBattlefield[batchStart + k];
                if (!snap.wasToken && zone != QLatin1String(ZoneNames::DECK)) {
                    snap.movedCardId = it.value().at(k)->getId();
                }
            }
        }
        if (const Server_Card *redirector = std::get<3>(batch)) {
            notices.append(redirectNotice(redirector, zone, undoStep.leftBattlefield.mid(groupStart)));
        }
    }
    if (!undoStep.leftBattlefield.isEmpty()) {
        record.steps.append(undoStep);
    }
    // S2a1: the links after each redirect's move (their undo steps follow the move's, so undo takes them back first).
    for (auto it = groups.redirected.cbegin(); it != groups.redirected.cend(); ++it) {
        for (const auto &effect : it.value().followUps) {
            effect->execute(ges, record.steps);
            effect->finish();
        }
    }
    for (const Event_GameLogNotice &notice : notices) {
        ges.enqueueGameEvent(notice, noticePlayerId);
    }
}
} // namespace

QList<QPair<int, int>> creaturedamage::applyLethal(Server_Game *game,
                                                   const rules::CardScriptLibrary &library,
                                                   const QList<Damaged> &damaged,
                                                   ResolveRecord &record,
                                                   GameEventStorage &ges,
                                                   int noticePlayerId)
{
    // One entry per creature, in the order they were first damaged.
    QList<Damaged> merged;
    for (const Damaged &d : damaged) {
        if (!d.card || !d.controller) {
            continue;
        }
        bool found = false;
        for (Damaged &m : merged) {
            if (m.card == d.card) {
                m.dealt += d.dealt;
                m.deathtouch |= d.deathtouch && d.dealt > 0;
                found = true;
            }
        }
        if (!found) {
            merged.append(d);
            merged.last().deathtouch = d.deathtouch && d.dealt > 0;
        }
    }

    const QList<Server_Player *> players = livePlayers(game);
    struct Flag
    {
        Server_Card *card;
        QString reason;
    };
    QList<Flag> flags;
    DyingGroups dying;
    QSet<const Server_Card *> killed;
    QList<QPair<int, int>> died;
    QList<Damaged> regenerated; // saved by a regeneration shield
    for (const Damaged &m : merged) {
        int toughness = 0;
        const bool known = ::toughnessOf(library, m.card, toughness);
        const bool lethal = m.deathtouch || (known && m.card->getDamage() >= toughness);
        if (!lethal) {
            if (!known && m.dealt > 0) {
                flags.append({m.card, QStringLiteral("its toughness is not known")});
            }
            continue;
        }
        if (isIndestructible(library, m.card)) {
            flags.append({m.card, QStringLiteral("it is indestructible")});
            continue;
        }
        if (wouldRegenerate(game, library, m.controller, m.card)) {
            regenerated.append(m);
            continue;
        }
        if (hasRegenerate(library, m.card)) {
            flags.append({m.card, QStringLiteral("it can regenerate")});
            continue;
        }
        const QString reason = planDying(game, library, players, m.card, m.controller, dying);
        if (!reason.isEmpty()) {
            flags.append({m.card, reason});
            continue;
        }
        killed.insert(m.card);
        died.append({m.controller->getPlayerId(), m.card->getId()});
    }

    QMap<const Server_Card *, int> dealt;
    for (const Damaged &m : merged) {
        dealt[m.card] = m.dealt;
        if (m.dealt > 0 && !killed.contains(m.card)) {
            ResolveUndoStep undoStep;
            undoStep.kind = ResolveUndoStep::Damage;
            undoStep.playerId = m.controller->getPlayerId();
            undoStep.cardId = m.card->getId();
            undoStep.delta = m.dealt;
            record.steps.append(undoStep);
        }
    }

    // The creatures that died leave as one step (the same move as a resolve's lethal pass).
    moveDying(ges, record, dying, &dealt, noticePlayerId);
    for (const Damaged &m : regenerated) {
        regenerateCard(game, m.controller, m.card, record, ges, noticePlayerId);
    }

    for (const Flag &flag : flags) {
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::LETHAL_DAMAGE);
        notice.set_card_id(flag.card->getId());
        notice.set_card_name(nameOf(flag.card).toStdString());
        notice.set_value(flag.card->getDamage());
        notice.set_reason(flag.reason.toStdString());
        ges.enqueueGameEvent(notice, noticePlayerId);
    }
    return died;
}

QList<creaturedamage::ZeroToughnessMove>
creaturedamage::moveZeroToughness(Server_Game *game,
                                  const rules::CardScriptLibrary &library,
                                  const QList<QPair<Server_Player *, Server_Card *>> &creatures,
                                  ResolveRecord &record,
                                  GameEventStorage &ges,
                                  int noticePlayerId)
{
    const QList<Server_Player *> players = livePlayers(game);
    QList<ZeroToughnessMove> results;
    DyingGroups dying;
    for (const auto &entry : creatures) {
        Server_Player *controller = entry.first;
        Server_Card *card = entry.second;
        ZeroToughnessMove move;
        move.controllerId = controller->getPlayerId();
        move.cardId = card->getId();
        move.name = nameOf(card);
        const QString reason = planDying(game, library, players, card, controller, dying);
        if (reason.isEmpty()) {
            move.moved = true;
        } else {
            move.reason = reason;
        }
        results.append(move);
    }

    moveDying(ges, record, dying, nullptr, noticePlayerId);
    return results;
}

QString creaturedamage::checkLeaveStep(Server_Game *game, const ResolveUndoStep &step)
{
    // Snapshots put on the bottom of one library are listed last moved first: the k-th of them sits k cards above the
    // bottom once the earlier ones are taken out (the undo takes them out in this order).
    QMap<int, int> bottomSeen;
    for (const ResolveSnapshotCard &snap : step.leftBattlefield) {
        Server_Player *controller = findLivePlayer(game, snap.playerId);
        Server_Player *owner = findLivePlayer(game, snap.ownerId);
        if (!controller || !owner) {
            return QStringLiteral("an affected player is no longer in the game");
        }
        const QString destName =
            snap.destinationZone.isEmpty() ? QString::fromLatin1(ZoneNames::GRAVE) : snap.destinationZone;
        Server_CardZone *destZone = owner->getZones().value(destName);
        Server_CardZone *controllerTable = controller->getZones().value(ZoneNames::TABLE);
        if (!destZone || !controllerTable) {
            return QStringLiteral("%1's zones are unavailable").arg(owner->getPlayerName());
        }
        if (!snap.wasToken) {
            if (destName == QLatin1String(ZoneNames::DECK)) {
                const QList<Server_Card *> &deckCards = destZone->getCards();
                int idx = effectsupport::libraryIndexOf(snap.destinationX, int(deckCards.size()));
                if (snap.destinationX == -1) {
                    idx -= bottomSeen[snap.ownerId]++;
                }
                if (deckCards.isEmpty() || idx < 0 || deckCards.at(idx)->getName() != snap.name) {
                    return QStringLiteral("%1 is no longer at its expected position in %2's library")
                        .arg(snap.name, owner->getPlayerName());
                }
            } else if (!destZone->getCard(snap.movedCardId)) {
                return QStringLiteral("%1 is no longer in %2's %3").arg(snap.name, owner->getPlayerName(), destName);
            }
        }
    }
    return {};
}

namespace
{
/// Points (@p playerId, @p cardId) at the battlefield @p card is on; kOffBattlefield when it is on none.
void placeOf(const Server_Card *card, int &playerId, int &cardId)
{
    const Server_CardZone *zone = card ? card->getZone() : nullptr;
    const bool onTable = zone && zone->getName() == QLatin1String(ZoneNames::TABLE) && zone->getPlayer();
    if (onTable) {
        playerId = zone->getPlayer()->getPlayerId();
    }
    cardId = onTable ? card->getId() : EndOfTurnBuff::kOffBattlefield;
}

/// placeOf for an object recorded at @p zoneChanges as it left a battlefield, which is cleared once its move is over.
/// Between two zones (a destroyed token stays there until it is deleted) nothing changes.
void settle(QPointer<QObject> &object, int &zoneChanges, int &playerId, int &cardId)
{
    const auto *card = qobject_cast<const Server_Card *>(object.data());
    if (card && !card->getZone()) {
        return;
    }
    placeOf(card && card->getZoneChanges() == zoneChanges ? card : nullptr, playerId, cardId);
    object.clear();
    zoneChanges = -1;
}
} // namespace

void followBuffTargets(QList<EndOfTurnBuff> &buffs)
{
    for (int i = buffs.size() - 1; i >= 0; --i) {
        const EndOfTurnBuff &now = buffs.at(i);
        if (!now.duration.card && now.targetZoneChanges < 0 && now.mustBlockAttackerZoneChanges < 0) {
            continue;
        }
        EndOfTurnBuff buff = now;
        if (buff.duration.card) {
            placeOf(qobject_cast<const Server_Card *>(buff.duration.card.data()), buff.targetPlayerId,
                    buff.targetCardId);
        } else if (buff.targetZoneChanges >= 0) {
            settle(buff.targetCard, buff.targetZoneChanges, buff.targetPlayerId, buff.targetCardId);
            if (buff.targetZoneChanges < 0 && buff.targetCardId == EndOfTurnBuff::kOffBattlefield) {
                buffs.removeAt(i);
                continue;
            }
        }
        if (buff.mustBlockAttackerZoneChanges >= 0) {
            settle(buff.mustBlockAttackerCard, buff.mustBlockAttackerZoneChanges, buff.mustBlockAttackerPlayerId,
                   buff.mustBlockAttackerCardId);
        }
        // Written only when something moved: a caller may be reading the list.
        if (buff.targetPlayerId != now.targetPlayerId || buff.targetCardId != now.targetCardId ||
            buff.targetZoneChanges != now.targetZoneChanges ||
            buff.mustBlockAttackerZoneChanges != now.mustBlockAttackerZoneChanges) {
            buffs[i] = buff;
        }
    }
}

QMap<QPair<int, int>, int>
creaturedamage::undoLeaveStep(Server_Game *game, const ResolveUndoStep &step, GameEventStorage &ges)
{
    // Map original (controllerId, cardId) -> restored card id (tokens, library cards,
    // and stolen cards moving back to another player's table receive a fresh id).
    QMap<QPair<int, int>, int> restoredIds;
    for (const ResolveSnapshotCard &snap : step.leftBattlefield) {
        Server_Player *controller = findLivePlayer(game, snap.playerId);
        Server_Player *owner = findLivePlayer(game, snap.ownerId);
        const QString destName =
            snap.destinationZone.isEmpty() ? QString::fromLatin1(ZoneNames::GRAVE) : snap.destinationZone;
        Server_CardZone *destZone = owner->getZones().value(destName);
        Server_CardZone *controllerTable = controller->getZones().value(ZoneNames::TABLE);
        Server_Card *restored = nullptr;
        if (snap.wasToken) {
            restored = recreateToken(controller, ZoneNames::TABLE, snap, ges);
        } else {
            QSet<int> beforeIds;
            for (const Server_Card *c : controllerTable->getCards()) {
                beforeIds.insert(c->getId());
            }
            CardToMove ret;
            if (destName == QLatin1String(ZoneNames::DECK)) {
                const int idx = effectsupport::libraryIndexOf(snap.destinationX, int(destZone->getCards().size()));
                ret.set_card_id(idx);
            } else {
                ret.set_card_id(snap.movedCardId);
            }
            ret.set_face_down(snap.faceDown);
            ret.set_tapped(snap.tapped);
            if (!snap.pt.isEmpty()) {
                ret.set_pt((snap.basePT.isEmpty() ? snap.pt : snap.basePT).toStdString());
            }
            {
                // Back on the slot it had, not the first free slot of its column.
                Server_CardZone::ExactPlacementScope exact(controllerTable);
                mutators::moveCard(owner, ges, destZone, {&ret}, controllerTable, snap.x, snap.y, false);
            }
            for (Server_Card *c : controllerTable->getCards()) {
                if (!beforeIds.contains(c->getId())) {
                    restored = c;
                    break;
                }
            }
            if (!restored) {
                restored = controllerTable->getCard(snap.movedCardId);
            }
        }
        if (restored) {
            restoreCardState(controller, ZoneNames::TABLE, restored, snap, ges);
            // The control the card had before it left is not a battlefield state the snapshot keeps: a permanent
            // dragged under another player's control would fall back to its owner on the next Layer 2 pass. Record
            // the same manual override a drag between battlefields does, so an undo restores who controlled it.
            const int restoreControl = step.data.value(QStringLiteral("restoreControl"), -1).toInt();
            if (restoreControl >= 0) {
                game->noteManualControlOverride(restored, restoreControl);
            }
            restoredIds.insert({snap.playerId, snap.cardId}, restored->getId());
        }
    }

    // Re-attach cards that were attached to permanents that left the battlefield
    // (both affected auras and surviving equipment/auras).
    ResponseContainer rc(0);
    for (const ResolveSnapshotCard &snap : step.leftBattlefield) {
        if (snap.attachPlayerId < 0 || snap.attachCardId < 0 || snap.attachZone != ZoneNames::TABLE) {
            continue;
        }
        const int newChildId = restoredIds.value({snap.playerId, snap.cardId}, -1);
        const int newParentId = restoredIds.value({snap.attachPlayerId, snap.attachCardId}, snap.attachCardId);
        Server_Player *childOwner = findLivePlayer(game, snap.playerId);
        Server_Player *parentOwner = findLivePlayer(game, snap.attachPlayerId);
        if (!childOwner || !parentOwner || newChildId < 0) {
            continue;
        }
        Server_CardZone *childTable = childOwner->getZones().value(ZoneNames::TABLE);
        Server_CardZone *parentTable = parentOwner->getZones().value(ZoneNames::TABLE);
        Server_Card *child = childTable ? childTable->getCard(newChildId) : nullptr;
        if (child && parentTable && parentTable->getCard(newParentId)) {
            const quint64 savedTimestamp = child->getTimestamp();
            Command_AttachCard cmd;
            cmd.set_start_zone(ZoneNames::TABLE);
            cmd.set_card_id(newChildId);
            cmd.set_target_player_id(snap.attachPlayerId);
            cmd.set_target_zone(ZoneNames::TABLE);
            cmd.set_target_card_id(newParentId);
            childOwner->cmdAttachCard(cmd, rc, ges);
            child->setTimestamp(savedTimestamp);
        }
    }
    for (const ResolveDetachedAttachment &att : step.detachedAttachments) {
        Server_Player *attOwner = findLivePlayer(game, att.attachedPlayerId);
        Server_Player *parentOwner = findLivePlayer(game, att.parentPlayerId);
        const int newParentId = restoredIds.value({att.parentPlayerId, att.parentCardId}, -1);
        if (!attOwner || !parentOwner || newParentId < 0) {
            continue;
        }
        Server_CardZone *attTable = attOwner->getZones().value(ZoneNames::TABLE);
        Server_CardZone *parentTable = parentOwner->getZones().value(ZoneNames::TABLE);
        Server_Card *attCard = attTable ? attTable->getCard(att.attachedCardId) : nullptr;
        if (attCard && parentTable && parentTable->getCard(newParentId)) {
            const quint64 savedTimestamp = attCard->getTimestamp();
            Command_AttachCard cmd;
            cmd.set_start_zone(ZoneNames::TABLE);
            cmd.set_card_id(att.attachedCardId);
            cmd.set_target_player_id(att.parentPlayerId);
            cmd.set_target_zone(ZoneNames::TABLE);
            cmd.set_target_card_id(newParentId);
            attOwner->cmdAttachCard(cmd, rc, ges);
            attCard->setTimestamp(savedTimestamp);
        }
    }
    return restoredIds;
}

void creaturedamage::undoDamageStep(Server_Game *game, const ResolveUndoStep &step, GameEventStorage &ges)
{
    Server_Player *p = findLivePlayer(game, step.playerId);
    Server_CardZone *table = p ? p->getZones().value(ZoneNames::TABLE) : nullptr;
    const Server_Card *c = table ? table->getCard(step.cardId) : nullptr;
    if (c && c->getDamage() > 0) {
        mutators::setCardDamage(p, ges, step.cardId, qMax(0, c->getDamage() - step.delta));
    }
}

void runEndStepDuties(Server_Game *game, GameEventStorage &ges, DutyMoment moment)
{
    // TOKEN-ATEOT: what is due at this moment. A permanent that is no longer the object the duty names (it left the
    // battlefield and came back, or the move was undone) is skipped; the duty is spent either way. It is looked for on
    // every battlefield: a change of controller does not end the duty (CR 603.7c), and the card goes to its owner.
    const rules::CardScriptLibrary *library =
        game->getRoom() ? game->getRoom()->getServer()->getCardScriptLibrary() : nullptr;
    // One undoable record for the whole moment (like state-based actions): undo puts each permanent back, state and
    // duty included.
    ResolveRecord record;
    record.noSpell = true;
    record.spellName = moment == DutyMoment::EndOfCombat ? QStringLiteral("End of combat")
                       : moment == DutyMoment::Upkeep    ? QStringLiteral("Upkeep")
                       : moment == DutyMoment::TurnEnded ? QStringLiteral("End of turn")
                                                         : QStringLiteral("End step");
    ResolveUndoStep undoStep;
    undoStep.kind = ResolveUndoStep::LeaveBattlefield;
    QVariantList dutyData;
    const auto skipped = [&](const EndStepDuty &duty, const Server_Card *permanent, const QString &why) {
        gaplog::recordGap(game, QStringLiteral("partial:step-skipped"), duty.source, {}, QStringLiteral("AtEOT"), why,
                          QStringLiteral("duty"));
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::CARD_PARTIALLY_RESOLVED);
        notice.set_card_name(permanent->getName().toStdString());
        notice.set_value(0);
        notice.set_reason(
            QStringLiteral("%1 was not dealt with: %2; do it by hand").arg(permanent->getName(), why).toStdString());
        ges.enqueueGameEvent(notice, -1);
    };
    for (const EndStepDuty &duty : game->takeDueEndStepDuties(moment)) {
        Server_Player *controller = nullptr;
        Server_Card *token = game->endStepDutyCard(duty, &controller);
        if (!token || !controller || !library) {
            continue;
        }
        Server_CardZone *table = controller->getZones().value(ZoneNames::TABLE);
        const EndStepDuty::What what = duty.what();
        if (what == EndStepDuty::What::Sacrifice && duty.creatorId != controller->getPlayerId()) {
            // CR 701.21a: a player can only sacrifice what they control.
            skipped(duty, token, QStringLiteral("its maker no longer controls it"));
            continue;
        }
        if (what == EndStepDuty::What::Destroy) {
            // Rule 702.12: an indestructible permanent is not destroyed.
            const rules::CardFacts facts = serverrules::factsOf(*library, token, true, false);
            if (facts.keywordsKnown && facts.keywords.contains(QStringLiteral("Indestructible"))) {
                continue;
            }
        }
        Server_Player *owner = nullptr;
        if (const QString reason = findOwner(game, token, controller, owner); !reason.isEmpty()) {
            skipped(duty, token, reason);
            continue;
        }
        if (token->isCommander() && what != EndStepDuty::What::Exile) {
            skipped(duty, token, QStringLiteral("it is a commander and may go to the command zone"));
            continue;
        }
        const QString forgeDestination =
            what == EndStepDuty::What::Exile ? QStringLiteral("Exile") : QStringLiteral("Graveyard");
        const effectsupport::MoveVerdict verdict =
            effectsupport::moveVerdict(*library, serverrules::livePlayers(game), token, controller, owner,
                                       QStringLiteral("Battlefield"), forgeDestination);
        if (verdict.blocker) {
            skipped(duty, token, QStringLiteral("%1 changes where cards go").arg(verdict.blocker->getName()));
            continue;
        }
        QString destination = what == EndStepDuty::What::Exile ? QString(ZoneNames::EXILE) : QString(ZoneNames::GRAVE);
        int destinationX = 0;
        if (verdict.redirector) {
            destination = verdict.zone;
            destinationX = verdict.libraryPosition;
        }
        if (what == EndStepDuty::What::Sacrifice) {
            game->noteSacrificed(token, controller->getPlayerId());
            game->noteSacrificed(controller->getPlayerId(), controller->getPlayerId(),
                                 serverrules::factsOf(*library, token, true, false));
        }
        const int controllerId = controller->getPlayerId();
        const int oldId = token->getId();
        undoStep.leftBattlefield.append(
            snapshotCard(token, controllerId, owner->getPlayerId(), destination, destinationX));
        if (controller != owner) {
            moveCards(ges, controller, table, {token}, owner->getZones().value(ZoneNames::TABLE), 0);
        }
        moveCards(ges, owner, owner->getZones().value(ZoneNames::TABLE), {token}, owner->getZones().value(destination),
                  destinationX);
        if (!undoStep.leftBattlefield.last().wasToken && destination != QLatin1String(ZoneNames::DECK)) {
            undoStep.leftBattlefield.last().movedCardId = token->getId();
        }
        dutyData.append(QVariantMap{{QStringLiteral("player"), controllerId},
                                    {QStringLiteral("card"), oldId},
                                    {QStringLiteral("action"), duty.action},
                                    {QStringLiteral("source"), duty.source},
                                    {QStringLiteral("creator"), duty.creatorId},
                                    {QStringLiteral("made"), duty.madeInEndStep}});
        record.casterPlayerId = controllerId;
    }
    if (!undoStep.leftBattlefield.isEmpty()) {
        undoStep.data.insert(QStringLiteral("duties"), dutyData);
        record.steps.append(undoStep);
        game->pushResolveRecord(record);
        if (CombatAdvance *advance = game->activeCombatAdvance(); advance && advance->blockedBy.isEmpty()) {
            advance->blockedBy =
                QStringLiteral("a delayed trigger of the step change moved a permanent"); // COMBAT-UNDO
        }
        game->offerTriggers(ges); // dies / leaves triggers of what just left
    }
}
