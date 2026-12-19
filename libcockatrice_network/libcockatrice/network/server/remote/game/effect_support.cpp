#include "effect_support.h"

#include "effects/link_condition_gate.h"
#include "effects/replacement_order.h"
#include "server_cant_actions.h"
#include "server_cant_target.h"
#include "server_card.h"
#include "server_cardzone.h"
#include "server_counter.h"
#include "server_effect_statics.h"
#include "server_eval_cache.h"
#include "server_game.h"
#include "server_gap_recorder.h"
#include "server_granted_abilities.h"
#include "server_keyword_statics.h"
#include "server_mutators.h"
#include "server_player.h"
#include "server_response_containers.h"
#include "server_rules_support.h"

#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <array>
#include <libcockatrice/protocol/pb/card_attributes.pb.h>
#include <libcockatrice/protocol/pb/command_create_token.pb.h>
#include <libcockatrice/protocol/pb/command_move_card.pb.h>
#include <libcockatrice/protocol/pb/command_set_card_counter.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/protocol/pb/event_set_card_counter.pb.h>
#include <libcockatrice/rules/ability_grant.h>
#include <libcockatrice/rules/alt_cast_spec.h>
#include <libcockatrice/rules/cant_prevent_static.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/cost_payment.h>
#include <libcockatrice/rules/count_expr.h>
#include <libcockatrice/rules/defined_spec.h>
#include <libcockatrice/rules/effects/effect_static.h>
#include <libcockatrice/rules/flow_spec.h>
#include <libcockatrice/rules/gap_report.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/optional_attack_cost.h>
#include <libcockatrice/rules/parsed_specs.h>
#include <libcockatrice/rules/replacement_spec.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/token_effect.h>
#include <libcockatrice/rules/triggers/chapter.h>
#include <libcockatrice/utility/string_limits.h>
#include <libcockatrice/utility/zone_names.h>
#include <optional>
#include <set>

using effecthandlers::findLivePlayer;
using effecthandlers::nameOf;
using serverrules::faceOf;

namespace effectsupport
{

void showHand(Server_AbstractPlayer *owner,
              Server_CardZone *hand,
              const QList<int> &cardIds,
              bool toAll,
              int lookerId,
              GameEventStorage &ges)
{
    QList<Server_Card *> cards;
    QList<int> shown;
    for (Server_Card *c : hand->getCards()) {
        if (cardIds.isEmpty() || cardIds.contains(c->getId())) {
            cards.append(c);
            if (!cardIds.isEmpty()) {
                shown.append(c->getId());
            }
        }
    }
    if (!cards.isEmpty()) {
        owner->revealCards(hand, cards, shown, !toAll, lookerId, false, ges);
    }
}

static const QMap<QString, QString> *svarsOf(const EffectPlanContext &ctx);

rules::CardFacts plannedTokenFacts(const rules::CardScriptLibrary &library,
                                   const QString &script,
                                   bool youControl,
                                   bool tapped,
                                   const QString &pt)
{
    rules::CardFacts facts;
    facts.tapped = tapped;
    facts.youControl = youControl;
    facts.commanderKnown = true;
    facts.countersKnown = true;
    facts.tokenKnown = true;
    facts.isToken = true;
    facts.cmcKnown = true; // a token has no mana cost
    const std::shared_ptr<const rules::CardScript> token = library.findToken(script);
    if (!token || token->faces.isEmpty()) {
        return facts;
    }
    const rules::CardFace &face = token->faces.first();
    facts.typesKnown = true;
    facts.types = face.types.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    facts.keywordsKnown = true;
    facts.keywords = face.keywords;
    if (int p = 0, t = 0; face.basePowerToughness(p, t)) {
        facts.powerKnown = true;
        facts.power = p;
        facts.toughness = t;
    }
    if (bool okP = false, okT = false; !pt.isEmpty()) {
        const int p = pt.section(QLatin1Char('/'), 0, 0).toInt(&okP);
        const int t = pt.section(QLatin1Char('/'), 1, 1).toInt(&okT);
        if (okP && okT) {
            facts.powerKnown = true;
            facts.power = p;
            facts.toughness = t;
        }
    }
    for (const QString &keyword : face.keywords) {
        facts.changeling = facts.changeling || (keyword.trimmed() == QLatin1String("Changeling") &&
                                                facts.types.contains(QStringLiteral("Creature")));
    }
    return facts;
}

QString planTokens(const rules::CardScriptLibrary &library,
                   const rules::ScriptAbility &link,
                   TokenPlan &plan,
                   const EffectPlanContext *ctx)
{
    rules::TokenEffect effect = rules::TokenEffect::parse(link, ctx ? svarsOf(*ctx) : nullptr);
    if (!effect.unsupported.isEmpty()) {
        return QStringLiteral("Token is not resolved by the server yet (%1)")
            .arg(effect.unsupported.join(QStringLiteral(", ")));
    }
    plan.tapped = effect.tapped;
    plan.attacking = effect.attacking;
    plan.attackPlayerId = effect.attackPlayerId;
    plan.attackPlaneswalkers = effect.attackPlaneswalkers;
    plan.owner = effect.owner;
    plan.atEot = effect.atEot;
    plan.rememberTokens = effect.rememberTokens;
    plan.pumpKeywords = effect.pumpKeywords;
    plan.pumpUntilEndOfTurn = effect.pumpUntilEndOfTurn;
    if (!effect.amountExpr.isEmpty()) {
        int computed = 0;
        if (!ctx || !amountOf(link, QStringLiteral("TokenAmount"), *ctx, &computed)) {
            const bool missingXPaid = ctx && ctx->svars &&
                                      ctx->svars->value(effect.amountExpr).contains(QLatin1String("Count$xPaid")) &&
                                      (!ctx->spell || ctx->spell->getXPaid() < 0);
            if (missingXPaid) {
                return QStringLiteral(
                    "X was not paid through Pay Cost; use Pay Cost on the stack to set X or resolve this manually");
            }
            return QStringLiteral("Token with a computed amount is not resolved by the server yet");
        }
        effect.amount = qMax(0, computed); // a count below one makes no tokens
    }
    if (!effect.powerExpr.isEmpty()) {
        // EXPR-COUNT-2: an X/X token. Worked out once, now, for every token this link makes (undo removes them).
        auto amount = [&](const QString &key, const QString &text, int *out) {
            bool ok = false;
            *out = text.trimmed().toInt(&ok);
            return ok || (ctx && amountOf(link, key, *ctx, out));
        };
        int power = 0;
        int toughness = 0;
        if (!amount(QStringLiteral("TokenPower"), effect.powerExpr, &power) ||
            !amount(QStringLiteral("TokenToughness"), effect.toughnessExpr, &toughness)) {
            return QStringLiteral("the token's power or toughness can't be worked out; create the tokens by hand");
        }
        plan.pt = QStringLiteral("%1/%2").arg(qMax(0, power)).arg(qMax(0, toughness));
    }
    for (const QString &name : effect.scripts) {
        if (effect.amount == 0) {
            break;
        }
        if (!library.findToken(name)) {
            return QStringLiteral("no token script '%1' on this server; create the tokens by hand").arg(name);
        }
        plan.tokens.append({name, effect.amount});
        plan.total += effect.amount;
        if (plan.total > MAX_TOKENS_PER_RESOLVE) {
            return QStringLiteral(
                       "this action would create %1 tokens, which exceeds the %2-token cap and must be resolved "
                       "manually")
                .arg(plan.total)
                .arg(MAX_TOKENS_PER_RESOLVE);
        }
    }
    return {};
}

/// True when @p trigger is an index into the permanent's own `T:` lines (the only trigger offers counted for
/// `Count$ResolvedThisTurn`), rather than a Saga/TypeCycling/Ward/immediate/granted/attack-cost/effect sentinel.
static bool isPrintedTriggerOffer(int trigger)
{
    return trigger >= 0 && !rules::isSagaOffer(trigger) && !rules::isTypeCyclingOffer(trigger) &&
           !rules::isWardOffer(trigger) && trigger != rules::kImmediateTriggerOffer &&
           trigger != rules::kGrantedTriggerOffer && trigger != rules::kAttackCostOffer &&
           !rules::isEffectTriggerOffer(trigger);
}

/// What a count can see from the caster's side, when the effect resolves. Face-down permanents carry no types.
static rules::BoardView boardFor(const EffectPlanContext &ctx, bool listLibrary)
{
    const rules::CardScriptLibrary &library = *ctx.library;
    const bool typesMutable = serverrules::anyTypeChangingStatic(ctx.players, library);
    const Server_Card *source = ctx.sourcePermanent ? ctx.sourcePermanent : ctx.spell;
    rules::BoardView board;
    if (ctx.game && ctx.caster) {
        board.yourTurn = ctx.game->getActivePlayer() == ctx.caster->getPlayerId();
        board.commanderCasts = serverrules::commanderCastCount(ctx.caster);
        if (ctx.game->getAutomateCardEffects()) {
            board.turnHistory = serverrules::turnHistoryFor(ctx.game);
            board.viewerId = ctx.caster->getPlayerId();
            for (const Server_Player *player : ctx.players) {
                if (player != ctx.caster) {
                    board.opponentIds.append(player->getPlayerId());
                }
            }
        }
    }
    // C1-5: the highest life total among players still in the game, and how many share it.
    {
        int highest = 0;
        int tied = 0;
        for (const Server_Player *player : ctx.players) {
            if (!player || player->getConceded()) {
                continue;
            }
            if (tied == 0 || player->getLifeTotal() > highest) {
                highest = player->getLifeTotal();
                tied = 1;
            } else if (player->getLifeTotal() == highest) {
                ++tied;
            }
        }
        if (tied > 0) {
            board.highestLife = highest;
            board.tiedForHighestLife = tied;
        }
    }
    // Tokens earlier links of this resolve will make count as permanents for a later amount (Token, then a pump
    // counted from the board).
    if (ctx.plannedTokenFacts) {
        for (rules::CardFacts facts : *ctx.plannedTokenFacts) {
            facts.typesMutable = typesMutable;
            board.battlefield.append(facts);
        }
    }
    for (const Server_Player *player : ctx.players) {
        const bool mine = player == ctx.caster;
        if (const Server_CardZone *table = player->getZones().value(ZoneNames::TABLE)) {
            for (const Server_Card *card : table->getCards()) {
                if (ctx.excludeFromBoard.contains(card)) {
                    continue;
                }
                rules::CardFacts facts = serverrules::factsOf(library, card, mine, card == source,
                                                              source && source->getParentCard() == card);
                if (card->getFaceDown()) {
                    facts.typesKnown = false;
                    facts.types.clear();
                }
                facts.typesMutable = typesMutable;
                applySpellChosenType(facts, ctx.remembered);
                facts.targetPlayerKnown = ctx.targetPlayer != nullptr;
                facts.controlledByTarget = ctx.targetPlayer == player;
                facts.targetedControllerKnown = ctx.targetedController != nullptr;
                facts.controlledByTargetedController = ctx.targetedController == player;
                facts.chosenPlayerKnown = ctx.chosenPlayer != nullptr;
                facts.controlledByChosenPlayer = ctx.chosenPlayer == player;
                facts.parentTargetKnown = ctx.parentTargetController != nullptr;
                facts.controlledByParentTarget = ctx.parentTargetController == player;
                // J5a: selectors relative to the effect's target. A target player wins for `TargetedOrController`;
                // otherwise the targeted card's controller. Card ownership is not tracked on the battlefield, so
                // `TargetedPlayerOwn` stays unknown there.
                facts.targetedCardKnown = ctx.targetCard != nullptr;
                facts.isTargetedCard = ctx.targetCard != nullptr && ctx.targetCard == card;
                facts.targetedOrControllerKnown = ctx.targetPlayer != nullptr || ctx.targetController != nullptr;
                facts.controlledByTargetedOrController =
                    (ctx.targetPlayer ? ctx.targetPlayer : ctx.targetController) == player;
                applyTriggeredTargetFacts(facts, ctx.spell, player->getPlayerId());
                if (ctx.game) {
                    serverrules::fillCombatRelations(facts, card, source,
                                                     ctx.spell && ctx.spell->isOfferedTrigger()
                                                         ? ctx.spell->getOfferedEvent().attackerPtr()
                                                         : nullptr,
                                                     ctx.game->getCombat());
                }
                board.battlefield.append(facts);
                board.battlefieldControllers.append(player->getPlayerId());
            }
        }
        if (const Server_CardZone *grave = player->getZones().value(ZoneNames::GRAVE)) {
            for (const Server_Card *card : grave->getCards()) {
                rules::CardFacts facts = serverrules::factsOf(library, card, mine);
                facts.ownerKnown = true; // a graveyard belongs to its owner
                facts.youOwn = mine;
                (mine ? board.yourGraveyard : board.oppGraveyards).append(facts);
            }
            board.highestGraveyard =
                std::max(board.highestGraveyard.value_or(0), static_cast<int>(grave->getCards().size()));
        }
        if (const Server_CardZone *exile = player->getZones().value(ZoneNames::EXILE)) {
            for (const Server_Card *card : exile->getCards()) {
                rules::CardFacts facts = serverrules::factsOf(library, card, mine);
                facts.ownerKnown = true; // an exiled card is listed under its owner
                facts.youOwn = mine;
                if (card->getFaceDown()) {
                    facts.typesKnown = false;
                    facts.types.clear();
                    facts.cmcKnown = false;
                    facts.manaCostKnown = false;
                    facts.colorsKnown = false;
                }
                (mine ? board.yourExile : board.oppExiles).append(facts);
            }
            board.exileKnown = true;
        }
        // Only the size of a hand is public, never its cards.
        const Server_CardZone *hand = player->getZones().value(ZoneNames::HAND);
        const int handSize = hand ? hand->getCards().size() : 0;
        if (mine) {
            board.yourHandSize = handSize;
            QList<rules::CardFacts>
                handFacts; // CHANGEZONE-NUM: the caster sees their own hand, so amounts may look inside it
            for (const Server_Card *card : hand ? hand->getCards() : QList<Server_Card *>()) {
                rules::CardFacts facts = serverrules::factsOf(library, card, true);
                facts.ownerKnown = true;
                facts.youOwn = true;
                handFacts.append(facts);
            }
            board.yourHand = handFacts;
            if (listLibrary) {
                // CHANGEZONE-NUM: only the caster's own library, and only for an amount that looks inside it.
                const Server_CardZone *deck = player->getZones().value(ZoneNames::DECK);
                QList<rules::CardFacts> libraryFacts;
                for (const Server_Card *card : deck ? deck->getCards() : QList<Server_Card *>()) {
                    rules::CardFacts facts = serverrules::factsOf(library, card, true);
                    facts.ownerKnown = true;
                    facts.youOwn = true;
                    libraryFacts.append(facts);
                }
                board.yourLibrary = libraryFacts;
            }
        } else {
            board.oppHandSizes.append(handSize);
        }
    }
    serverrules::fillPlayerNumbers(board, ctx.players, ctx.caster);
    if (ctx.plannedAscend) {
        board.youHaveCitysBlessing = true;
    }
    if (source && source->getZone() && source->getZone()->getName() == QLatin1String(ZoneNames::TABLE)) {
        board.sourceKey = qMakePair(quintptr(source), source->getZoneChanges());
    }
    if (source) {
        board.sourceIdentity = reinterpret_cast<quintptr>(source); // Q1b: `CastSaSource` in cast-history counts
    }
    if (source && !source->getFaceDown()) {
        const rules::CardFacts own = serverrules::factsOf(library, source, true, true);
        if (own.powerKnown) {
            board.sourcePower = own.power;
            board.sourceToughness = own.toughness;
        }
        if (own.countersKnown) {
            board.sourceCounters = own.counters;
            if (ctx.plannedSourceCounters && ctx.sourcePermanent == source) {
                const QMap<QString, int> planned = ctx.plannedSourceCounters();
                for (auto it = planned.cbegin(); it != planned.cend(); ++it) {
                    (*board.sourceCounters)[it.key().toUpper()] += it.value();
                }
            }
        }
    }
    if (ctx.spell && ctx.spell->getXPaid() >= 0) {
        board.xPaid = ctx.spell->getXPaid(); // the server charged it; a manual cast leaves X unknown
    } else if (ctx.spell && ctx.spell->isOfferedTrigger() && !ctx.spell->isOfferedAbility() && ctx.sourcePermanent &&
               ctx.sourcePermanent->getXPaid() >= 0) {
        board.xPaid = ctx.sourcePermanent->getXPaid();
    }
    if (ctx.spell && !ctx.spell->getManaSpent().isEmpty()) {
        board.manaSpent = ctx.spell->getManaSpent(); // recorded by CostPayer; a manual cast leaves it unknown
    } else if (ctx.spell && ctx.spell->getZone() &&
               ctx.spell->getZone()->getName() == QLatin1String(ZoneNames::TABLE) &&
               ctx.spell->getEnteredCastFrom().isEmpty()) {
        board.manaSpent = QList<int>(rules::ManaPool::TypeCount, 0); // a permanent that was not cast: no mana was spent
    }
    if (ctx.spell && ctx.spell->getSpentFrom().known) {
        board.spentFrom = ctx.spell->getSpentFrom(); // CS8 ledger: read at resolve and on enter
    } else if (board.manaSpent && ctx.spell && ctx.spell->getManaSpent().isEmpty()) {
        rules::SpentProvenance none; // a permanent that was not cast: nothing was spent from any source
        none.known = true;
        board.spentFrom = none;
    }
    if (ctx.spell && ctx.spell->getTimesKicked() >= 0) {
        board.timesKicked = ctx.spell->getTimesKicked(); // recorded by CostPayer; a manual cast leaves it unknown
    }
    if (ctx.spell && ctx.spell->getOptionalCostPaid() >= 0) {
        board.optionalCostPaid = ctx.spell->getOptionalCostPaid() > 0; // the caster's answer as it resolves
    }
    if (ctx.spell && ctx.spell->getZone()) {
        // KW-ETBCOUNTER: where the spell was cast from (on the stack) or the permanent it became was (on the
        // battlefield).
        const QString &zoneName = ctx.spell->getZone()->getName();
        if (zoneName == QLatin1String(ZoneNames::STACK) && !ctx.spell->getCastFromZone().isEmpty()) {
            board.castFromHand = ctx.spell->getCastFromZone() == QLatin1String(ZoneNames::HAND);
            board.castFromGraveyard = ctx.spell->getCastFromZone() == QLatin1String(ZoneNames::GRAVE);
            board.castFromExile = ctx.spell->getCastFromZone() == QLatin1String(ZoneNames::EXILE);
            board.castFromLibrary = ctx.spell->getCastFromZone() == QLatin1String(ZoneNames::DECK);
            if (ctx.spell->getCastInOwnMainPhase() >= 0) {
                board.castInOwnMainPhase = ctx.spell->getCastInOwnMainPhase() > 0;
            }
        } else if (zoneName == QLatin1String(ZoneNames::TABLE)) {
            board.castFromHand = ctx.spell->getEnteredCastFrom() == QLatin1String(ZoneNames::HAND);
            board.castFromGraveyard = ctx.spell->getEnteredCastFrom() == QLatin1String(ZoneNames::GRAVE);
            board.castFromExile = ctx.spell->getEnteredCastFrom() == QLatin1String(ZoneNames::EXILE);
            board.castFromLibrary = ctx.spell->getEnteredCastFrom() == QLatin1String(ZoneNames::DECK);
        }
    }
    if (ctx.spell && ctx.spell->getGiftPromisedTo() != -2) {
        board.giftPromised =
            ctx.spell->getGiftPromisedTo() >= 0; // recorded by CostPayer; a manual cast leaves it unknown
    }
    if (ctx.spell) {
        // COST-PAID-LKI: what the ability's cost sacrificed, discarded or exiled from a graveyard, recorded by
        // CostPayer; unset for a manual payment.
        board.paidSacrificed = ctx.spell->getPaidSacrificed();
        board.paidDiscarded = ctx.spell->getPaidDiscarded();
        board.paidExiled = ctx.spell->getPaidExiled();
    }
    if (source) {
        // The cards imprinted on the source (`Count$ImprintedSize`, `Imprinted$CardManaCost`), read as facts. An
        // ability token carries no imprint of its own: read its source permanent, and stay manual when that is gone.
        const Server_Card *imprintSource = ctx.sourcePermanent                             ? ctx.sourcePermanent
                                           : (ctx.spell && !ctx.spell->isOfferedTrigger()) ? ctx.spell
                                                                                           : nullptr;
        if (imprintSource) {
            board.imprinted = serverrules::imprintedFacts(library, imprintSource, ctx.caster);
        }
    }
    if (ctx.spell && ctx.spell->getOfferedEventCmc() >= 0) {
        board.triggerRememberedCmc = ctx.spell->getOfferedEventCmc();
    }
    if (ctx.spell && ctx.spell->isOfferedTrigger() && ctx.spell->getOfferedTrigger() == rules::kImmediateTriggerOffer &&
        ctx.spell->isRememberedKnown()) {
        // TriggerRemembered$CardPower / CardToughness / Amount: the cards the reflexive trigger carried (fixed when it
        // was put on the stack), apart from whatever its own chain remembers later.
        QList<rules::CardFacts> carried;
        for (const Server_Card *card : ctx.spell->getRememberedCards()) {
            if (!card) {
                continue;
            }
            const bool mine = card->getZone() && card->getZone()->getPlayer() == ctx.caster;
            rules::CardFacts facts = serverrules::factsOf(library, card, mine);
            if (card->getFaceDown()) {
                facts.typesKnown = false;
                facts.powerKnown = false;
                facts.cmcKnown = false;
            }
            carried.append(facts);
        }
        board.triggerRememberedCards = carried;
    }
    if (ctx.spell && ctx.spell->getOfferedEventAmount() >= 0) {
        board.triggerLifeAmount = ctx.spell->getOfferedEventAmount();
        board.triggerDamageAmount = ctx.spell->getOfferedEventAmount(); // gated by the trigger's TriggerScope
        board.triggerAmount = ctx.spell->getOfferedEventAmount();
        board.triggerStormCount = ctx.spell->getOfferedEventAmount();    // SpellCast: spells cast before it (KW-STORM)
        board.triggerAttackerCount = ctx.spell->getOfferedEventAmount(); // AttackersDeclared: matched attackers
    }
    if (ctx.spell && ctx.spell->isOfferedTrigger()) {
        // TriggerObjectsAttackers$Valid: the declaration's attackers, as the watcher's counts see them.
        board.triggeredAttackers = ctx.spell->getOfferedEvent().attackers;
    }
    if (ctx.spell && ctx.spell->getOfferedEventOpponentsAttacked() >= 0) {
        board.triggerOpponentsAttackedCount = ctx.spell->getOfferedEventOpponentsAttacked();
    }
    // Count$ResolvedThisTurn: the resolutions already counted on the source (resolveSpell), plus this one. Only the
    // permanent's own activated abilities and `T:` triggers are counted; granted/effect/Saga/Ward/etc. offers stay
    // unset so `Count$ResolvedThisTurn` stays manual instead of reading a wrong or colliding count.
    if (ctx.spell && ctx.game && ctx.spell->getOfferedTriggerSource()) {
        const int ability = ctx.spell->getOfferedAbility();
        const int trigger = ctx.spell->getOfferedTrigger();
        int key = -1;
        if (ability >= 0) {
            if (ability != rules::kGrantedAbilityOffer) {
                key = rules::TriggerSpec::resolvedAbilityKey(ability);
            }
        } else if (isPrintedTriggerOffer(trigger)) {
            key = rules::TriggerSpec::resolvedKey(trigger);
        }
        if (key >= 0) {
            board.resolvedThisTurn =
                ctx.spell->getOfferedTriggerSource()->getActivationCount(key, ctx.game->getTurnEpoch()) + 1;
        }
    }
    // TRIG-CTX-b: the permanent that set an Entered trigger off, read live while it is still face-up on a battlefield.
    if (ctx.spell) {
        const Server_Card *entered = ctx.spell->getOfferedEvent().cardPtr();
        if (entered && !entered->getFaceDown() && entered->getZone() &&
            entered->getZone()->getName() == ZoneNames::TABLE) {
            const bool mine = entered->getZone()->getPlayer() == ctx.caster;
            board.triggeredCard = serverrules::factsOf(library, entered, mine);
        } else if (const auto &lki = ctx.spell->getOfferedEvent().cardLki) {
            // EVENT-CARD-AMOUNTS: the card is gone or hidden, or the event never had a live card to read; use what it
            // was when the event happened.
            rules::CardFacts facts = *lki;
            facts.youControl =
                ctx.caster && ctx.spell->getOfferedEvent().cardLkiController == ctx.caster->getPlayerId();
            facts.isSource = false;
            board.triggeredCard = facts;
        }
    }
    // TriggeredCard$CastTotalManaSpent: read live from the spell that set a SpellCast trigger off. CostPayer recorded
    // the mana on it, and Server_Card drops it once the spell leaves the stack for anywhere but a battlefield, so a
    // manual cast or a spell that is already gone leaves it unknown and the effect stays manual.
    if (ctx.spell && ctx.spell->isOfferedTrigger()) {
        const Server_Card *cast = ctx.spell->getOfferedEventSpell();
        if (cast && !cast->getManaSpent().isEmpty()) {
            int total = 0;
            for (const int spent : cast->getManaSpent()) {
                total += spent;
            }
            board.triggeredSpellManaSpent = total;
        }
    }
    // TRIG-CTX-c: the attacking creature, and the permanent an Aura or Equipment source is attached to, read live.
    const auto liveFacts = [&](const Server_Card *card) -> std::optional<rules::CardFacts> {
        if (!card || card->getFaceDown() || !card->getZone() || card->getZone()->getName() != ZoneNames::TABLE) {
            return std::nullopt;
        }
        return serverrules::factsOf(library, card, card->getZone()->getPlayer() == ctx.caster);
    };
    if (ctx.spell) {
        board.triggeredAttacker = liveFacts(ctx.spell->getOfferedEvent().attackerPtr());
    }
    if (source) {
        board.attachedHostCard = liveFacts(source->getParentCard());
    }
    // TriggeredPlayer$: the player the trigger's event is about; script support gates the modes that name one.
    if (ctx.spell && ctx.spell->isOfferedTrigger()) {
        const int triggered = ctx.spell->getOfferedEvent().player;
        for (const Server_Player *p : ctx.players) {
            if (p->getPlayerId() != triggered) {
                continue;
            }
            board.triggeredPlayerId = triggered;
            if (const Server_CardZone *hand = p->getZones().value(ZoneNames::HAND)) {
                board.triggeredPlayerHand = static_cast<int>(hand->getCards().size());
            }
            if (const Server_Counter *life = p->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
                board.triggeredPlayerLife = life->getCount();
            }
        }
    }
    // TriggeredTarget$LifeTotal / $CardsInHand: the player a DamageDone trigger's damage went to.
    if (ctx.spell && ctx.spell->isOfferedTrigger() && ctx.spell->getOfferedEvent().damagedPlayer >= 0) {
        for (const Server_Player *p : ctx.players) {
            if (p->getPlayerId() != ctx.spell->getOfferedEvent().damagedPlayer) {
                continue;
            }
            if (const Server_CardZone *hand = p->getZones().value(ZoneNames::HAND)) {
                board.triggeredTargetHand = static_cast<int>(hand->getCards().size());
            }
            if (const Server_Counter *life = p->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
                board.triggeredTargetLife = life->getCount();
            }
        }
    }
    if (ctx.caster) {
        if (const Server_Counter *life = ctx.caster->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
            board.yourLife = life->getCount();
        }
    }
    board.playerCount = static_cast<int>(ctx.players.size());
    board.opponentCount = static_cast<int>(ctx.players.size()) - (ctx.players.contains(ctx.caster) ? 1 : 0);
    if (ctx.targetPlayer) {
        board.targetPlayerId = ctx.targetPlayer->getPlayerId();
        if (const Server_Counter *life =
                ctx.targetPlayer->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
            board.targetPlayerLife = life->getCount();
        }
        const Server_CardZone *hand = ctx.targetPlayer->getZones().value(ZoneNames::HAND);
        if (hand) {
            board.targetPlayerHand = static_cast<int>(hand->getCards().size());
        }
        if (const Server_CardZone *library = ctx.targetPlayer->getZones().value(ZoneNames::DECK)) {
            board.targetPlayerLibrary = static_cast<int>(library->getCards().size());
        }
        if (const Server_CardZone *grave = ctx.targetPlayer->getZones().value(ZoneNames::GRAVE)) {
            board.targetPlayerGraveyard = static_cast<int>(grave->getCards().size());
            QList<rules::CardFacts> cards;
            for (const Server_Card *card : grave->getCards()) {
                rules::CardFacts facts = serverrules::factsOf(library, card, ctx.targetPlayer == ctx.caster);
                facts.ownerKnown = true; // a graveyard belongs to its owner
                facts.youOwn = true;     // read with the targeted player as "you"
                facts.youControl = true;
                cards.append(facts);
            }
            board.targetPlayerGraveyardCards = cards;
        }
    }
    if (ctx.targetedController) {
        const auto sizeOf = [&](const QString &zone) -> std::optional<int> {
            const Server_CardZone *z = ctx.targetedController->getZones().value(zone);
            return z ? std::optional<int>(static_cast<int>(z->getCards().size())) : std::nullopt;
        };
        board.targetedControllerHand = sizeOf(ZoneNames::HAND);
        board.targetedControllerLibrary = sizeOf(ZoneNames::DECK);
        board.targetedControllerGraveyard = sizeOf(ZoneNames::GRAVE);
    }
    if (ctx.spell && ctx.spell->isOfferedTrigger()) {
        const int defender = ctx.spell->getOfferedEvent().defendingPlayer;
        for (const Server_Player *p : ctx.players) {
            const Server_CardZone *hand = p->getPlayerId() == defender ? p->getZones().value(ZoneNames::HAND) : nullptr;
            if (hand) {
                board.defendingPlayerHand = static_cast<int>(hand->getCards().size());
            }
        }
    }
    if (ctx.remembered && ctx.remembered->chosenNumber) {
        board.chosenNumber = ctx.remembered->chosenNumber;
    }
    if (ctx.remembered && ctx.remembered->highestDiscarded >= 0) {
        board.highestDiscarded = ctx.remembered->highestDiscarded;
    }
    if (ctx.remembered && ctx.remembered->produced) {
        QList<rules::CardFacts> list;
        for (const Server_Card *card : ctx.remembered->cards) {
            const bool mine = card->getZone() && card->getZone()->getPlayer() == ctx.caster;
            rules::CardFacts facts = serverrules::factsOf(library, card, mine);
            if (card->getFaceDown()) {
                facts.typesKnown = false;
                facts.powerKnown = false;
                facts.cmcKnown = false;
            }
            list.append(facts);
        }
        board.remembered = list;
        board.rememberedAmount = ctx.remembered->amount;
    }
    if (ctx.targetCard) {
        rules::CardFacts target = serverrules::factsOf(library, ctx.targetCard, ctx.targetController == ctx.caster);
        // A guarded step that runs after an earlier link moved the target reads what it last was on the battlefield.
        if (ctx.targetLastKnown &&
            (!ctx.targetCard->getZone() || ctx.targetCard->getZone()->getName() != QLatin1String(ZoneNames::TABLE))) {
            target = *ctx.targetLastKnown;
        }
        if (ctx.targetCard->getFaceDown()) {
            target.typesKnown = false;
            target.powerKnown = false;
            target.cmcKnown = false;
        }
        board.targetedCard = target;
        if (target.powerKnown) {
            board.targetPower = target.power + (ctx.plannedPowerDelta ? ctx.plannedPowerDelta(ctx.targetCard) : 0);
        }
    }
    if (ctx.parentTargetCard) {
        rules::CardFacts parent =
            serverrules::factsOf(library, ctx.parentTargetCard, ctx.parentTargetController == ctx.caster);
        if (ctx.parentTargetCard->getFaceDown()) {
            parent.typesKnown = false;
            parent.powerKnown = false;
            parent.cmcKnown = false;
        }
        board.parentTargetedCard = parent;
        if (parent.powerKnown) {
            board.parentTargetPower =
                parent.power + (ctx.plannedPowerDelta ? ctx.plannedPowerDelta(ctx.parentTargetCard) : 0);
        }
    }
    return board;
}

static const QMap<QString, QString> *svarsOf(const EffectPlanContext &ctx)
{
    const QMap<QString, QString> *svars = ctx.svars;
    if (!svars && ctx.library && ctx.spell) {
        if (const rules::CardFace *face = serverrules::printedFaceOf(*ctx.library, ctx.spell)) {
            svars = &face->svars;
        }
    }
    return svars;
}

bool evalAmount(const QString &rawText, const EffectPlanContext &ctx, int *out)
{
    if (out) {
        *out = 0;
    }
    const QString text = rawText.trimmed();
    bool ok = false;
    const int value = text.toInt(&ok);
    if (ok) {
        if (out) {
            *out = value;
        }
        return true;
    }
    // X and SVar amounts, `Count$...` and `Targeted$CardPower`: worked out from the board as it is now, and
    // never again (undo restores the number the step stored). Anything unknown stays manual.
    const QMap<QString, QString> *svars = svarsOf(ctx);
    if (!svars || !ctx.library) {
        if (!gaplog::QuietProbe::active()) {
            rules::reportGap(QStringLiteral("amount:no-script"), text); // GAP-LOG-2
        }
        return false;
    }
    const rules::CountExpr expr = rules::CountExpr::parseAmount(text, *svars);
    if (!expr.isSupported()) {
        if (!gaplog::QuietProbe::active()) {
            rules::reportGap(QStringLiteral("amount:unsupported"),
                             text); // GAP-LOG-2: the amount is left to the players
        }
        return false;
    }
    const bool listLibrary = expr.usesLibraryCards();
    if (listLibrary && ctx.readLibraryCards) {
        *ctx.readLibraryCards = true;
    }
    const std::optional<int> computed = expr.evaluate(boardFor(ctx, listLibrary));
    if (!computed) {
        if (!gaplog::QuietProbe::active()) {
            rules::reportGap(QStringLiteral("amount:uncomputable"), text); // GAP-LOG-2
        }
        return false;
    }
    if (out) {
        *out = *computed;
    }
    return true;
}

QString bindSelectorX(rules::ValidSelector &selector, const QString &valid, const EffectPlanContext &ctx)
{
    if (!selector.usesX()) {
        return {};
    }
    int value = 0;
    // D4: the SVar the selector names (`cmcLEFoo` reads Foo); a selector parsed without allowNamedVar only names X.
    const QString var = selector.xVar.isEmpty() ? QStringLiteral("X") : selector.xVar;
    if (!evalAmount(var, ctx, &value)) {
        return QStringLiteral("can't work out %1 for %2; resolve it by hand").arg(var, valid);
    }
    selector.bindX(value);
    return {};
}

std::function<std::optional<int>(const QString &)> chosenColorAmount(const QString &text, const EffectPlanContext &ctx)
{
    const QMap<QString, QString> *svars = svarsOf(ctx);
    if (!svars || !ctx.library) {
        return {};
    }
    const rules::CountExpr expr = rules::CountExpr::parseAmount(text.trimmed(), *svars);
    if (!expr.isSupported() || !expr.usesChosenColor() || expr.usesLibraryCards()) {
        return {};
    }
    return [expr, board = boardFor(ctx, false)](const QString &letter) mutable {
        board.chosenColor = letter;
        return expr.evaluate(board);
    };
}

bool amountOf(const rules::ScriptAbility &link,
              const QString &key,
              const EffectPlanContext &ctx,
              int *out,
              const QString &fallback)
{
    return evalAmount(link.param(key, fallback), ctx, out);
}

/// The card's owner. A card that moved to another player's zone carries an "Owner: name" line in its
/// annotation (see Server_AbstractPlayer::onCardBeingMoved); otherwise the battlefield's player owns it.
/// Returns nullptr when the annotation names nobody in the game.
static Server_Player *ownerOf(Server_Game *game, const Server_Card *card, Server_Player *battlefield)
{
    static const QRegularExpression ownerRegex{QStringLiteral("Owner: ?([^\n]+)")};
    const QRegularExpressionMatch match = ownerRegex.match(card->getAnnotation());
    if (!match.hasMatch()) {
        return battlefield;
    }
    const QString name = match.captured(1).trimmed();
    for (Server_AbstractPlayer *p : game->getPlayers()) {
        auto *player = qobject_cast<Server_Player *>(p);
        if (player && player->getUserInfo() &&
            QString::compare(QString::fromStdString(player->getUserInfo()->name()), name, Qt::CaseInsensitive) == 0) {
            return player;
        }
    }
    return nullptr;
}

Server_Player *cardOwner(Server_Game *game, const Server_Card *card, Server_Player *battlefield)
{
    return card && game ? ownerOf(game, card, battlefield) : battlefield;
}

/// Finds the owner of @p permanent on @p battlefield and checks that it can go to one of the owner's
/// zones. Returns the reason it can't, or an empty string.
QString findOwner(Server_Game *game, const Server_Card *permanent, Server_Player *battlefield, Server_Player *&owner)
{
    owner = ownerOf(game, permanent, battlefield);
    if (!owner) {
        return QStringLiteral("can't find the owner of %1 named in its annotation").arg(nameOf(permanent));
    }
    if (owner->getConceded()) {
        return QStringLiteral("the owner of %1 has left the game; remove it by hand").arg(nameOf(permanent));
    }
    // The way back to the owner's battlefield refuses cards that are attached or have attachments, which
    // would leave the card behind and stop the rest of the move.
    if (owner != battlefield && (permanent->getParentCard() || !permanent->getAttachedCards().isEmpty())) {
        return QStringLiteral("%1 is attached or has attachments; resolve it by hand").arg(nameOf(permanent));
    }
    return {};
}

void moveCards(GameEventStorage &ges,
               Server_Player *mover,
               Server_CardZone *from,
               const QList<Server_Card *> &cards,
               Server_CardZone *to,
               int x,
               const QString &activeFace)
{
    QList<CardToMove *> moves;
    for (const Server_Card *card : cards) {
        auto *move = new CardToMove;
        move->set_card_id(card->getId());
        if (!activeFace.isEmpty()) {
            move->set_active_face(activeFace.toStdString());
        }
        moves.append(move);
    }
    // onto the battlefield the server picks each card's row from its types
    const bool toTable = to->getName() == QLatin1String(ZoneNames::TABLE);
    mutators::moveCard(mover, ges, from, QList<const CardToMove *>(moves.cbegin(), moves.cend()), to, x,
                       toTable ? kAutoTableRow : 0);
    qDeleteAll(moves);
}

ResolveSnapshotCard
snapshotCard(const Server_Card *card, int controllerId, int ownerId, const QString &destinationZone, int destinationX)
{
    ResolveSnapshotCard snap;
    snap.playerId = controllerId;
    snap.ownerId = ownerId;
    snap.cardId = card->getId();
    snap.movedCardId = card->getId();
    snap.destinationZone = destinationZone;
    snap.destinationX = destinationX;
    snap.wasToken = card->getDestroyOnZoneChange();
    if (card->isOfferedTrigger()) {
        snap.offeredTrigger = card->getOfferedTrigger();
        snap.offeredTriggerSvar = card->getOfferedTriggerSvar();
        snap.offeredEvent = card->getOfferedEvent();
        snap.offeredAbility = card->getOfferedAbility();
        if (const Server_Card *source = card->getOfferedTriggerSource()) {
            snap.offeredTriggerSourceId = source->getId();
            if (source->getZone() && source->getZone()->getPlayer()) {
                snap.offeredTriggerSourcePlayerId = source->getZone()->getPlayer()->getPlayerId();
                if (source->getZone()->getName() != QLatin1String(ZoneNames::TABLE)) {
                    snap.offeredTriggerSourceZone = source->getZone()->getName();
                }
            }
        }
    }
    snap.rules = card->snapshotRules();
    snap.name = card->getName();
    snap.activeFace = card->getActiveFace();
    snap.providerId = card->getProviderId();
    snap.x = card->getX();
    snap.y = card->getY();
    snap.faceDown = card->getFaceDown();
    snap.tapped = card->getTapped();
    snap.attacking = card->getAttacking();
    snap.doesntUntap = card->getDoesntUntap();
    snap.damage = card->getDamage();
    snap.summoningSick = card->getSummoningSick();
    snap.color = card->getColor();
    snap.pt = card->getPT();
    snap.basePT = card->getBasePT();
    snap.ptOverride = card->getPtOverride();
    snap.manualPowerDelta = card->getManualPowerDelta();
    snap.manualToughnessDelta = card->getManualToughnessDelta();
    snap.annotation = card->getAnnotation();
    snap.counters = card->getCounters();
    snap.counterTypes = card->getCounterTypes();
    snap.tokenScript = card->getTokenScript();
    snap.tokenTypes = card->getTokenTypes();
    if (Server_Card *parent = card->getParentCard()) {
        if (parent->getZone() && parent->getZone()->getPlayer()) {
            snap.attachPlayerId = parent->getZone()->getPlayer()->getPlayerId();
            snap.attachZone = parent->getZone()->getName();
            snap.attachCardId = parent->getId();
        }
    }
    return snap;
}

void restoreCardState(Server_Player *owner,
                      const QString &zoneName,
                      Server_Card *card,
                      const ResolveSnapshotCard &snap,
                      GameEventStorage &ges)
{
    if (!card) {
        return;
    }
    const int ownerId = owner->getPlayerId();
    const int cardId = card->getId();
    // The whole rules state (monstrous, chosen type/colour/cards, imprinted cards, ETB flags...) except the fields
    // re-sent below as attribute events. Clients see the chosen/copy summary through the annotation re-sent below.
    card->restoreRules(snap.rules);
    if (zoneName == ZoneNames::TABLE) {
        // Entering the battlefield made the P/T the card was sent with its base; put the real base back.
        card->setBasePT(snap.basePT);
        card->setPtOverride(snap.ptOverride);
        card->setManualPtDelta(snap.manualPowerDelta, snap.manualToughnessDelta);
    }
    if (!snap.activeFace.isEmpty() && card->getActiveFace() != snap.activeFace) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrActiveFace, snap.activeFace);
        // setActiveFace restamps when the face changes on TABLE; restore the pre-leave timestamp.
        card->setTimestamp(snap.rules.timestamp);
    }
    if (snap.tapped && !card->getTapped()) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrTapped, QStringLiteral("1"));
    }
    if (snap.attacking && !card->getAttacking()) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrAttacking, QStringLiteral("1"));
    }
    if (snap.doesntUntap && !card->getDoesntUntap()) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrDoesntUntap, QStringLiteral("1"));
    }
    if (zoneName == ZoneNames::TABLE && card->getSummoningSick() != snap.summoningSick) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrSummoningSick,
                                 snap.summoningSick ? QStringLiteral("1") : QStringLiteral("0"));
    }
    if (snap.damage > 0 && card->getDamage() != snap.damage) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrDamage, QString::number(snap.damage));
    }
    if (!snap.annotation.isEmpty() && card->getAnnotation() != snap.annotation) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrAnnotation, snap.annotation);
    }
    if (!snap.pt.isEmpty() && card->getPT() != snap.pt) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrPT, snap.pt);
    }
    if (!snap.color.isEmpty() && card->getColor() != snap.color) {
        owner->setCardAttrHelper(ges, ownerId, zoneName, cardId, AttrColor, snap.color);
    }
    ResponseContainer rc(0);
    for (auto it = snap.counters.cbegin(); it != snap.counters.cend(); ++it) {
        if (it.value() == 0) {
            continue;
        }
        if (const QString type = snap.counterTypes.value(it.key()); !type.isEmpty()) {
            // Restore under the original id as well as the type, so ids stay stable across undo.
            Event_SetCardCounter event;
            event.set_zone_name(zoneName.toStdString());
            event.set_card_id(cardId);
            if (card->setCounterWithType(it.key(), type, it.value(), &event)) {
                ges.enqueueGameEvent(event, ownerId);
            }
            continue;
        }
        Command_SetCardCounter cmd;
        cmd.set_zone(zoneName.toStdString());
        cmd.set_card_id(cardId);
        cmd.set_counter_id(it.key());
        cmd.set_counter_value(it.value());
        owner->cmdSetCardCounter(cmd, rc, ges);
    }
}

Server_Card *
recreateToken(Server_Player *owner, const QString &zoneName, const ResolveSnapshotCard &snap, GameEventStorage &ges)
{
    Server_CardZone *zone = owner->getZones().value(zoneName);
    if (!zone) {
        return nullptr;
    }
    QSet<int> beforeIds;
    for (const Server_Card *c : zone->getCards()) {
        beforeIds.insert(c->getId());
    }
    Command_CreateToken cmd;
    cmd.set_zone(zoneName.toStdString());
    cmd.set_card_name(snap.name.toStdString());
    cmd.set_card_provider_id(snap.providerId.toStdString());
    cmd.set_color(snap.color.toStdString());
    cmd.set_pt((snap.basePT.isEmpty() ? snap.pt : snap.basePT).toStdString());
    cmd.set_annotation(snap.annotation.toStdString());
    cmd.set_destroy_on_zone_change(true);
    cmd.set_face_down(snap.faceDown);
    cmd.set_x(snap.x);
    cmd.set_y(snap.y);
    // An ability token on the stack comes back marked before its create event goes out.
    Server_Card *markSource = nullptr;
    if (snap.offeredTrigger >= 0 || snap.offeredAbility >= 0) {
        if (Server_Player *sourceController = findLivePlayer(owner->getGame(), snap.offeredTriggerSourcePlayerId)) {
            const QString sourceZone = snap.offeredTriggerSourceZone.isEmpty() ? QString::fromLatin1(ZoneNames::TABLE)
                                                                               : snap.offeredTriggerSourceZone;
            if (Server_CardZone *table = sourceController->getZones().value(sourceZone)) {
                markSource = table->getCard(snap.offeredTriggerSourceId);
            }
        }
        owner->setNextTokenMark(AbilityTokenMark{markSource, snap.offeredAbility >= 0 ? snap.offeredAbility : -1,
                                                 snap.offeredAbility >= 0 ? -1 : snap.offeredTrigger});
    }
    ResponseContainer rc(0);
    // Back under the id and on the slot it had.
    owner->setNextTokenId(snap.cardId);
    Server_CardZone::ExactPlacementScope exact(zone);
    const Response::ResponseCode created = owner->cmdCreateToken(cmd, rc, ges);
    owner->setNextTokenId(-1);
    owner->setNextTokenMark(AbilityTokenMark());
    if (created != Response::RespOk) {
        return nullptr;
    }
    for (Server_Card *c : zone->getCards()) {
        if (!beforeIds.contains(c->getId())) {
            c->setTokenScript(snap.tokenScript);
            c->setTokenTypes(snap.tokenTypes);
            c->restoreRules(snap.rules);
            if (snap.offeredTrigger >= 0 || snap.offeredAbility >= 0) {
                Server_Card *source = markSource;
                if (snap.offeredAbility >= 0) {
                    c->setOfferedAbility(snap.offeredAbility, source);
                } else {
                    c->setOfferedTrigger(snap.offeredTrigger, source);
                    c->setOfferedTriggerSvar(snap.offeredTriggerSvar);
                    c->setOfferedEvent(snap.offeredEvent);
                }
            }
            return c;
        }
    }
    return nullptr;
}

/// Forge's name for one of our zones, for matching `Origin$` / `Destination$`.
QString forgeZone(const QString &zone)
{
    if (zone == QLatin1String(ZoneNames::GRAVE)) {
        return QStringLiteral("Graveyard");
    }
    if (zone == QLatin1String(ZoneNames::EXILE)) {
        return QStringLiteral("Exile");
    }
    if (zone == QLatin1String(ZoneNames::HAND)) {
        return QStringLiteral("Hand");
    }
    if (zone == QLatin1String(ZoneNames::DECK)) {
        return QStringLiteral("Library");
    }
    if (zone == QLatin1String(ZoneNames::STACK)) {
        return QStringLiteral("Stack");
    }
    if (zone == QLatin1String(ZoneNames::TABLE)) {
        return QStringLiteral("Battlefield");
    }
    return {};
}

namespace
{
/// CANT-PREVENT: whether a CantPreventDamage static on the battlefield or in a resolved Effect passes @p covers, which
/// gets the static, the permanent carrying it (null for an Effect's) and its controller.
template <typename Covers>
bool anyCantPrevent(Server_Game *game, const rules::CardScriptLibrary &library, const Covers &covers)
{
    for (Server_AbstractPlayer *each : game->getPlayers()) {
        auto *player = qobject_cast<Server_Player *>(each);
        const Server_CardZone *table =
            (player && !player->getConceded()) ? player->getZones().value(ZoneNames::TABLE) : nullptr;
        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *face =
                (holder->getFaceDown() || !serverrules::exists(holder)) ? nullptr : faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->statics : QList<rules::ScriptAbility>()) {
                const rules::CantPreventStatic spec = rules::CantPreventStatic::parse(line);
                if (spec.supported() && covers(spec, holder, player)) {
                    return true;
                }
            }
        }
    }
    for (const serverrules::EffectStaticSource &effect : serverrules::effectStaticSources(game, library)) {
        const rules::CantPreventStatic spec = rules::CantPreventStatic::parse(effect.ability);
        if (spec.supported() && covers(spec, nullptr, effect.controller)) {
            return true;
        }
    }
    return false;
}

/// CANT-PREVENT: the Effect of the spell @p card on the stack that stops prevention before the spell deals its own
/// damage, whatever its condition; null when there is none.
const rules::ScriptAbility *ownPreventionStopper(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    const Server_CardZone *zone = card ? card->getZone() : nullptr;
    if (!zone || zone->getName() != QLatin1String(ZoneNames::STACK) || card->isOfferedTrigger()) {
        return nullptr;
    }
    const rules::CardFace *face = serverrules::printedFaceOf(library, card);
    return face ? rules::preventionStopper(*face) : nullptr;
}

/// Whether ownPreventionStopper() applies as the spell resolves now: its condition is measured as the resolver does.
bool stopsPreventionItself(Server_Game *game, const rules::CardScriptLibrary &library, const Server_Card *card)
{
    const rules::ScriptAbility *link = ownPreventionStopper(library, card);
    if (!link) {
        return false;
    }
    EffectPlanContext ctx;
    ctx.game = game;
    ctx.library = &library;
    ctx.spell = const_cast<Server_Card *>(card);
    ctx.caster = qobject_cast<Server_Player *>(card->getZone()->getPlayer());
    for (auto *participant : game->getPlayers()) {
        auto *player = qobject_cast<Server_Player *>(participant);
        if (player && !player->getConceded()) {
            ctx.players.append(player);
        }
    }
    return linkgate::check({*link}, 0, ctx).isEmpty();
}

/// A "prevent that damage and put that many counters on it" line, as opposed to "put that many counters instead".
bool preventsIntoCounters(const rules::ReplacementSpec &spec, const rules::ScriptAbility &line)
{
    return spec.kind == rules::ReplacementSpec::DamageAmountLine &&
           spec.damageAmount.mode == rules::ReplacementSpec::DamageAmount::ToCounters &&
           line.param(QStringLiteral("PreventionEffect")).trimmed() == QLatin1String("True");
}

/// UNPREVENTABLE-EFFECTS: a "prevent that damage and put that many counters" line (`AlwaysReplace$ True`) puts them
/// even when the damage can't be prevented (CR 615.12: the additional effects still happen); the "for each 1 damage
/// prevented this way" form lacks it, and 0 damage was prevented then.
bool countersEvenIfUnpreventable(const rules::ScriptAbility &line)
{
    return line.param(QStringLiteral("AlwaysReplace")).trimmed() == QLatin1String("True");
}

/// A `GrantedCantBeCountered` line on @p permanent covers the spell @p spell (on a stack): the selectors judge it from
/// the permanent's controller. A selector the server can't answer counts as covering, so the Counter refuses.
bool grantShields(const rules::CardScriptLibrary &library,
                  const rules::ReplacementSpec &grant,
                  const Server_Card *permanent,
                  const Server_Card *spell)
{
    if (!spell || spell->isOfferedTrigger() || spell->getFaceDown()) {
        return false;
    }
    const Server_CardZone *stack = spell->getZone();
    if (!stack || stack->getName() != QLatin1String(ZoneNames::STACK)) {
        return false;
    }
    const bool mine = stack->getPlayer() == permanent->getZone()->getPlayer();
    const rules::CardFacts facts = serverrules::factsOf(library, spell, mine);
    if (grant.counterGrant.hasValidCard && grant.counterGrant.validCard.matches(facts) == rules::Match::No) {
        return false;
    }
    for (const rules::ValidSelector &selector : grant.counterGrant.spells) {
        if (selector.matches(facts) != rules::Match::No) {
            return true;
        }
    }
    return false;
}

/// The first face-up permanent whose replacement line blocks an automated move: one the server can't apply
/// and, when @p redirectsBlock, also a supported graveyard redirect (callers that can't apply a redirect refuse).
const Server_Card *firstBlocker(const rules::CardScriptLibrary &library,
                                const QList<Server_Player *> &players,
                                int events,
                                const Server_Card *affected,
                                const QString &origin,
                                const QString &destination,
                                bool redirectsBlock,
                                bool appliesPrevention = false,
                                bool appliesDamageAmount = false)
{
    std::optional<serverrules::BoardEvalScope> evalScope;
    if (!players.isEmpty() && players.first()->getGame()) {
        evalScope.emplace(players.first()->getGame(), library);
    }
    // UNPREVENTABLE-EFFECTS: a "prevent that damage and put that many counters" line puts them on damage that can't be
    // prevented, but the spell path's lethal-damage pass reads the displayed toughness without those counters, so a
    // creature that should live would die: that form stays manual here while some noncombat damage can't be
    // prevented. Which damage is meant isn't known here, so any such static counts. (The "for each 1 damage prevented"
    // form deals the damage and puts none, so it is applied.)
    std::optional<bool> preventionOff;
    const auto someDamageUnpreventable = [&]() {
        if (!preventionOff) {
            Server_Game *game = players.isEmpty() ? nullptr : players.first()->getGame();
            preventionOff = game && anyCantPrevent(game, library,
                                                   [](const rules::CantPreventStatic &spec, const Server_Card *,
                                                      const Server_Player *) { return !spec.combatOnly; });
            for (Server_Player *p : players) {
                const Server_CardZone *stack = p->getZones().value(ZoneNames::STACK);
                for (const Server_Card *spell : stack ? stack->getCards() : QList<Server_Card *>()) {
                    preventionOff = *preventionOff || ownPreventionStopper(library, spell);
                }
            }
        }
        return *preventionOff;
    };
    // "This spell can't be countered": an automated Counter aimed at the spell itself refuses.
    if ((events & rules::ReplacementSpec::CounterEvent) && affected && !affected->getFaceDown()) {
        if (const rules::CardFace *own = faceOf(library, affected)) {
            for (const rules::ScriptAbility &r : own->replacements) {
                if (rules::cachedReplacementSpec(*own, r).kind == rules::ReplacementSpec::SelfCantBeCountered) {
                    return affected;
                }
            }
        }
    }
    // C1-1: with a scope active, no replacement line anywhere in these events means neither scan below can block.
    // The check on `affected` above reads a card that may be off the battlefield, so it stays in front; the finality
    // check at the end stays behind.
    bool noReplacementForEvents = false;
    if (!players.isEmpty() && players.first()->getGame()) {
        if (serverrules::BoardEvalCache *cache = serverrules::activeEvalCache(players.first()->getGame(), library)) {
            serverrules::ensureReplacementIndex(*cache);
            noReplacementForEvents = (events & cache->replacementEventsMask) == 0;
        }
    }
    for (Server_Player *p : noReplacementForEvents ? QList<Server_Player *>() : players) {
        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
        for (const Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
            if (permanent->getFaceDown()) {
                continue;
            }
            const rules::CardFace *printed = serverrules::printedFaceOf(library, permanent);
            if (!printed || printed->replacements.isEmpty()) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, permanent);
            for (const rules::ScriptAbility &r : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, r);
                if (appliesDamageAmount && (spec.events & events) && preventsIntoCounters(spec, r) &&
                    countersEvenIfUnpreventable(r) && someDamageUnpreventable()) {
                    return permanent;
                }
                if ((events & rules::ReplacementSpec::CounterEvent) &&
                    spec.kind == rules::ReplacementSpec::GrantedCantBeCountered &&
                    grantShields(library, spec, permanent, affected)) {
                    return permanent;
                }
                const bool blocks =
                    spec.kind == rules::ReplacementSpec::Unsupported ||
                    (!appliesPrevention && spec.kind == rules::ReplacementSpec::DamagePrevention) ||
                    (!appliesDamageAmount && (spec.kind == rules::ReplacementSpec::DamageAmountLine ||
                                              spec.kind == rules::ReplacementSpec::DamageRedirectLine ||
                                              spec.kind == rules::ReplacementSpec::DamageCounterRemovalLine)) ||
                    // C3b: only combat damage runs the body (damageBody); every other damage path refuses.
                    spec.kind == rules::ReplacementSpec::DamageBodyLine ||
                    (redirectsBlock && (spec.kind == rules::ReplacementSpec::GraveyardRedirect ||
                                        spec.kind == rules::ReplacementSpec::MoveBodyLine));
                if (blocks && (spec.events & events) && (!spec.selfOnly || permanent == affected) &&
                    spec.matchesMove(origin, destination)) {
                    // C2a: an enters-the-battlefield exile/shuffle line whose selector certainly rejects this card
                    // (judged as either side's controller) does not touch the move; anything else still refuses.
                    if (spec.kind == rules::ReplacementSpec::Unsupported && spec.enterRedirect.present && affected &&
                        !affected->getFaceDown() &&
                        spec.enterRedirect.validCard.matches(serverrules::factsOf(library, affected, true, false)) ==
                            rules::Match::No &&
                        spec.enterRedirect.validCard.matches(serverrules::factsOf(library, affected, false, false)) ==
                            rules::Match::No) {
                        continue;
                    }
                    return permanent;
                }
            }
        }
    }
    if (!noReplacementForEvents && !players.isEmpty() && players.first()->getGame()) {
        for (const serverrules::EffectReplacementSource &source :
             serverrules::effectReplacementSources(players.first()->getGame(), library)) {
            for (const rules::ScriptAbility &r : source.lines) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*source.face, r);
                // FX-PREVENT: only DamagePrevention (when supported and appliesPrevention), GraveyardRedirect (for
                // moveVerdict), RememberedEntersWithCounters, and Inert lines can avoid blocking from an Effect; every
                // other kind (amounts, tokens, draws, counters, ETB tap/untap, unsupported) is never applied from an
                // Effect and must refuse rather than being silently ignored.
                // RX3: a once-only line that sends the damage to a player is applied by damageRedirect, which the
                // callers that apply amount lines also run.
                const bool effectApplied =
                    ((spec.prevention.redirectTo.isEmpty() ? appliesPrevention : appliesDamageAmount) &&
                     (spec.kind == rules::ReplacementSpec::Unsupported ||
                      spec.kind == rules::ReplacementSpec::DamagePrevention) &&
                     spec.prevention.supported()) ||
                    (!redirectsBlock && (spec.kind == rules::ReplacementSpec::GraveyardRedirect ||
                                         spec.kind == rules::ReplacementSpec::MoveBodyLine)) ||
                    spec.kind == rules::ReplacementSpec::RememberedEntersWithCounters || spec.isInert();
                const bool blocks = !effectApplied;
                if (blocks && (spec.events & events) && !spec.selfOnly && spec.matchesMove(origin, destination)) {
                    return source.card;
                }
            }
        }
    }
    if (redirectsBlock && affected && origin == QLatin1String("Battlefield") &&
        destination == QLatin1String("Graveyard")) {
        const int finalityId = affected->counterIdForType(QStringLiteral("finality"));
        if (finalityId >= 0 && affected->getCounter(finalityId) > 0) {
            return affected;
        }
    }
    return nullptr;
}
} // namespace

const Server_Card *grantedUncounterableBy(const rules::CardScriptLibrary &library,
                                          const QList<Server_Player *> &players,
                                          const Server_Card *spell)
{
    for (Server_Player *p : players) {
        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
        for (const Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *face = permanent->getFaceDown() ? nullptr : faceOf(library, permanent);
            for (const rules::ScriptAbility &r : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, r);
                if (spec.kind == rules::ReplacementSpec::GrantedCantBeCountered &&
                    grantShields(library, spec, permanent, spell)) {
                    return permanent;
                }
            }
        }
    }
    return nullptr;
}

/// A face-up permanent with a replacement effect the server can't apply, for any of the event kinds
/// in @p events (rules::ReplacementSpec::EventKind bits). Lines that only concern their own card
/// (`Card.Self`) count only when that card is @p affected. Moved lines count only when @p origin and
/// @p destination (Forge zone names, empty = any) match their Origin$ / Destination$. Inert lines never block.
/// A supported graveyard redirect blocks here too: callers that can apply one use moveVerdict() instead.
const Server_Card *blockingReplacer(const rules::CardScriptLibrary &library,
                                    const QList<Server_Player *> &players,
                                    int events,
                                    const Server_Card *affected,
                                    const QString &origin,
                                    const QString &destination,
                                    bool appliesPrevention,
                                    bool appliesDamageAmount)
{
    return firstBlocker(library, players, events, affected, origin, destination, true, appliesPrevention,
                        appliesDamageAmount);
}

EventGateResult eventGate(Server_Game *game,
                          const rules::CardScriptLibrary &library,
                          const QList<Server_Player *> &players,
                          int events,
                          const Server_Card *affected,
                          const QString &origin,
                          const QString &destination,
                          bool appliesPrevention,
                          bool appliesDamageAmount,
                          const QString &gapSource,
                          const QString &gapApi,
                          const QString &gapSite)
{
    EventGateResult out;
    const Server_Card *replacer = blockingReplacer(library, players, events, affected, origin, destination,
                                                   appliesPrevention, appliesDamageAmount);
    if (!replacer) {
        return out;
    }
    out.blockedBy = replacer;
    out.reason = QStringLiteral("%1 changes how this happens; resolve it by hand").arg(nameOf(replacer));
    if (game && !gaplog::QuietProbe::active()) {
        const QString cardName = gapSource.isEmpty() ? nameOf(replacer) : gapSource;
        gaplog::recordGap(game, QStringLiteral("refused:replacement"), cardName, {}, gapApi, out.reason, gapSite);
    }
    return out;
}

namespace
{
/// Which result the player who owns the counters wants (CR 616.1: the affected player orders the lines).
enum class CounterWish
{
    Most,   ///< a counter that helps (+1/+1, loyalty, energy, experience)
    Fewest, ///< a counter that hurts (-1/-1, stun, poison)
    Unknown ///< no clear wish: the fixed order (plus one, doubling, minus one) stays
};

CounterWish counterWish(const QString &normalizedType)
{
    static const QSet<QString> helps = {QStringLiteral("+1/+1"), QStringLiteral("loyalty"), QStringLiteral("energy"),
                                        QStringLiteral("experience")};
    static const QSet<QString> hurts = {QStringLiteral("-1/-1"), QStringLiteral("stun"), QStringLiteral("poison")};
    if (helps.contains(normalizedType)) {
        return CounterWish::Most;
    }
    return hurts.contains(normalizedType) ? CounterWish::Fewest : CounterWish::Unknown;
}

/// Tries every order of @p lines (lines of one mode are interchangeable, so the search is over how many of each
/// are left) and returns the count the owner of the counters likes best. With no clear wish, or more lines than the
/// search covers, the fixed order is used: plus one, then doubling, then minus one.
int applyCounterLines(const QList<rules::ReplacementSpec::CounterAmount> &lines, int count, const QString &type)
{
    using Mode = rules::ReplacementSpec::CounterAmount::Mode;
    constexpr int kModes = 3;
    constexpr int kMostLines = 12;
    QList<rules::ReplacementSpec::CounterAmount> byMode[kModes];
    for (const auto &line : lines) {
        byMode[line.mode].append(line);
    }
    const CounterWish wish = counterWish(Server_Card::normalizeCounterType(type));
    if (wish != CounterWish::Unknown && lines.size() <= kMostLines) {
        std::set<std::array<int, kModes + 1>> seen; // lines left of each mode, and the count so far
        int best = -1;
        QList<std::array<int, kModes + 1>> todo;
        todo.append(
            std::array<int, kModes + 1>{int(byMode[0].size()), int(byMode[1].size()), int(byMode[2].size()), count});
        while (!todo.isEmpty()) {
            const std::array<int, kModes + 1> state = todo.takeLast();
            if (!seen.insert(state).second) {
                continue;
            }
            // Nothing is put on once the count is 0: the lines left no longer apply.
            bool last = true;
            for (int m = 0; m < kModes; ++m) {
                if (state[m] > 0 && state[kModes] > 0) {
                    last = false;
                    std::array<int, kModes + 1> next = state;
                    --next[m];
                    next[kModes] = byMode[m].first().apply(state[kModes]);
                    todo.append(next);
                }
            }
            if (last && (best < 0 || (wish == CounterWish::Most ? state[kModes] > best : state[kModes] < best))) {
                best = state[kModes];
            }
        }
        return best;
    }
    for (const Mode mode :
         {rules::ReplacementSpec::CounterAmount::PlusOne, rules::ReplacementSpec::CounterAmount::Twice,
          rules::ReplacementSpec::CounterAmount::MinusOne}) {
        for (const auto &line : byMode[mode]) {
            if (count <= 0) {
                return 0;
            }
            count = line.apply(count);
        }
    }
    return count;
}

/// Every face-up battlefield CounterAmount line, with the player who controls it.
template <typename Fn>
void forEachCounterLine(const rules::CardScriptLibrary &library, const QList<Server_Player *> &players, Fn &&fn)
{
    for (Server_Player *p : players) {
        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            if (holder->getFaceDown()) {
                continue;
            }
            const rules::CardFace *printed = serverrules::printedFaceOf(library, holder);
            if (!printed || printed->replacements.isEmpty()) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, holder);
            for (const rules::ScriptAbility &r : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, r);
                if (spec.kind == rules::ReplacementSpec::CounterAmountLine) {
                    fn(p, holder, spec.counterAmount);
                }
            }
        }
    }
}
} // namespace

int replacedCounterCount(const rules::CardScriptLibrary &library,
                         const QList<Server_Player *> &players,
                         const Server_Card *target,
                         const Server_Player *targetController,
                         const QString &counterType,
                         int count,
                         const Server_Player *sourceController,
                         const QSet<const Server_Card *> &entering)
{
    if (count <= 0 || !target) {
        return count;
    }
    if (!serverrules::canPutCounter(target, counterType)) {
        return 0; // CANT-ACTION: a CantPutCounter static stops these counters entirely
    }
    std::optional<serverrules::BoardEvalScope> evalScope;
    if (!players.isEmpty() && players.first()->getGame()) {
        evalScope.emplace(players.first()->getGame(), library);
    }
    const QString wanted = Server_Card::normalizeCounterType(counterType);
    QList<rules::ReplacementSpec::CounterAmount> lines;
    forEachCounterLine(
        library, players,
        [&](const Server_Player *p, const Server_Card *holder, const rules::ReplacementSpec::CounterAmount &line) {
            if (!line.cards || (line.sourceYou && sourceController != p)) {
                return;
            }
            if (holder != target && entering.contains(holder)) {
                return; // CR 614.12: it is not on the battlefield yet
            }
            if (!line.counterType.isEmpty() && Server_Card::normalizeCounterType(line.counterType) != wanted) {
                return;
            }
            const rules::CardFacts facts =
                serverrules::factsOf(library, target, targetController == p, target == holder);
            if (line.validCard.matches(facts) == rules::Match::Yes) {
                lines.append(line);
            }
        });
    return applyCounterLines(lines, count, wanted);
}

int replacedPlayerCounterCount(const rules::CardScriptLibrary &library,
                               const QList<Server_Player *> &players,
                               const Server_Player *target,
                               const QString &counterName,
                               int count,
                               const Server_Player *sourceController)
{
    if (count <= 0 || !target) {
        return count;
    }
    if (!serverrules::canPutPlayerCounter(target, counterName)) {
        return 0; // CANT-ACTION: a CantPutCounter static (ValidPlayer$) stops these counters entirely
    }
    std::optional<serverrules::BoardEvalScope> evalScope;
    if (!players.isEmpty() && players.first()->getGame()) {
        evalScope.emplace(players.first()->getGame(), library);
    }
    QList<rules::ReplacementSpec::CounterAmount> lines;
    forEachCounterLine(
        library, players,
        [&](const Server_Player *p, const Server_Card *, const rules::ReplacementSpec::CounterAmount &line) {
            if (!line.playerYou || p != target || (line.sourceYou && sourceController != p)) {
                return;
            }
            if (!line.counterType.isEmpty() && rules::playerCounterName(line.counterType) != counterName) {
                return;
            }
            lines.append(line);
        });
    return applyCounterLines(lines, count, counterName);
}

bool exiledIfLeaves(const Server_Card *card, const Server_Player *controller)
{
    if (!card || !controller || !controller->getGame()) {
        return false;
    }
    for (const EndOfTurnBuff &buff : controller->getGame()->getEotBuffs()) {
        if (buff.exileIfLeaves && buff.targetPlayerId == controller->getPlayerId() &&
            buff.targetCardId == card->getId()) {
            return true;
        }
    }
    return false;
}

QString planMoveFollowUp(MoveVerdict &verdict, const MoveFollowUpPlanner &planFollowUp)
{
    if (verdict.followUp.svar.isEmpty()) {
        return {};
    }
    if (!planFollowUp) {
        verdict.blocker = verdict.redirector; // the caller has no way to run the second link
        return QStringLiteral("this replacement has a follow-up the caller cannot run");
    }
    const QString reason = planFollowUp(verdict.followUp);
    if (!reason.isEmpty()) {
        verdict.blocker = verdict.redirector;
    }
    return reason;
}

MoveVerdict moveVerdict(const rules::CardScriptLibrary &library,
                        const QList<Server_Player *> &players,
                        const Server_Card *affected,
                        const Server_Player *affectedController,
                        const Server_Player *affectedOwner,
                        const QString &origin,
                        const QString &destination,
                        DiscardCause cause,
                        bool cycled,
                        const MoveFollowUpPlanner &planFollowUp)
{
    std::optional<serverrules::BoardEvalScope> evalScope;
    if (!players.isEmpty() && players.first()->getGame()) {
        evalScope.emplace(players.first()->getGame(), library);
    }
    MoveVerdict verdict;
    verdict.blocker =
        firstBlocker(library, players, rules::ReplacementSpec::MoveEvent, affected, origin, destination, false);
    const bool leaving = origin == QLatin1String("Battlefield") && destination != QLatin1String("Exile") && affected &&
                         (affected->isUnearthed() || exiledIfLeaves(affected, affectedController));
    if (!verdict.blocker && leaving && destination != QLatin1String("Graveyard")) {
        verdict.redirector = affected;
        verdict.zone = QString::fromLatin1(ZoneNames::EXILE);
        return verdict;
    }
    if (verdict.blocker) {
        return verdict;
    }
    const bool toGraveyard = destination == QLatin1String("Graveyard");
    // C1-1: with a scope active, no replacement line anywhere in these events means neither scan below can find one.
    bool noReplacementForEvents = false;
    if (!players.isEmpty() && players.first()->getGame()) {
        if (serverrules::BoardEvalCache *cache = serverrules::activeEvalCache(players.first()->getGame(), library)) {
            serverrules::ensureReplacementIndex(*cache);
            noReplacementForEvents = (rules::ReplacementSpec::MoveEvent & cache->replacementEventsMask) == 0;
        }
    }
    // F2-5: every line that would send the card somewhere (CR 616.1: all in class 5, each applies to the move and
    // replaces it, so each gives one result); equal results count once. A Moved body (S2a1) applies to any move its
    // line matches, a graveyard redirect only to a move to a graveyard.
    QList<MoveChoice> results;
    auto addResult = [&results, &verdict](const Server_Card *redirector, const QString &zone, int position,
                                          bool madness, bool replaceSame, bool shuffle = false,
                                          const MoveFollowUp &followUp = {}) {
        for (MoveChoice &have : results) {
            if (have.zone == zone && have.libraryPosition == position && have.madness == madness &&
                have.shuffle == shuffle) {
                if (have.followUp.svar != followUp.svar) {
                    verdict.blocker = redirector; // two lines with different follow-ups: not decided here
                }
                if (replaceSame) {
                    have.redirector = redirector;
                }
                return;
            }
        }
        MoveChoice result;
        result.redirector = redirector;
        result.zone = zone;
        result.libraryPosition = position;
        result.shuffle = shuffle;
        result.madness = madness;
        result.followUp = followUp;
        results.append(result);
    };
    // DISCARD-LIBRARY: the holder of an optional line that applies; the owner may decline it (the card then goes to the
    // graveyard).
    const Server_Card *optionalHolder = nullptr;
    // One replacement line held by @p holder (a permanent, or for an effect the card whose script made it) that
    // @p p controls. Returns true when the verdict is settled (a blocker was set).
    auto consider = [&](Server_Player *p, const Server_Card *holder, const rules::CardFace &face,
                        const rules::ScriptAbility &r, bool fromEffect,
                        const QList<const Server_Card *> *remembered = nullptr) {
        const rules::ReplacementSpec spec = rules::cachedReplacementSpec(face, r);
        const bool graveyard = spec.kind == rules::ReplacementSpec::GraveyardRedirect;
        const bool body = spec.kind == rules::ReplacementSpec::MoveBodyLine;
        if ((!graveyard && !body) || !spec.matchesMove(origin, destination)) {
            return false;
        }
        // The two redirect shapes read the same fields; a Moved body also says where it sends the card and how.
        const bool selfOnly = graveyard ? spec.redirect.selfOnly : spec.moveBody.selfOnly;
        const bool excludeHolder = graveyard ? spec.redirect.excludeHolder : spec.moveBody.excludeHolder;
        const rules::ValidSelector &validCard = graveyard ? spec.redirect.validCard : spec.moveBody.validCard;
        const QString &dest = graveyard ? spec.redirect.newDestination : spec.moveBody.newDestination;
        const int position = graveyard ? spec.redirect.libraryPosition : spec.moveBody.libraryPosition;
        const bool shuffle = body && spec.moveBody.shuffle;
        if (body && spec.moveBody.notCycled && cycled) {
            return false;
        }
        if (graveyard && spec.redirect.effectDiscardOnly) {
            // Only a card leaving a hand can be discarded; whether an effect makes it is the caller's to say.
            if (origin != QLatin1String("Hand")) {
                return false;
            }
            if (cause != DiscardCause::Effect) {
                verdict.blocker = holder; // a cost, or a caller that can't tell: by hand
                return true;
            }
        }
        if (selfOnly) {
            if (fromEffect || holder != affected) {
                return false;
            }
        } else {
            if (excludeHolder) {
                if (fromEffect) {
                    verdict.blocker = holder; // "another" has no holder to be other than: by hand
                    return true;
                }
                if (holder == affected) {
                    return false; // "another creature": never the line's own permanent
                }
            }
            // A global line: the card is judged as the line's controller sees it.
            rules::CardFacts facts = serverrules::factsOf(library, affected, affectedController == p, false);
            facts.ownerKnown = affectedOwner != nullptr;
            facts.youOwn = affectedOwner == p;
            if (fromEffect) {
                // EFFECT-REMEMBERED: `ValidCard$ <Type>.IsRemembered` is judged against the effect's own set.
                facts.rememberedKnown = true;
                facts.isRemembered = remembered && remembered->contains(affected);
            }
            const rules::Match match = validCard.matches(facts);
            if (match == rules::Match::Unknown) {
                verdict.blocker = holder; // can't tell whether it applies
                return true;
            }
            if (match == rules::Match::No) {
                return false;
            }
        }
        const QString zone = dest == QLatin1String("Exile")     ? QString::fromLatin1(ZoneNames::EXILE)
                             : dest == QLatin1String("Hand")    ? QString::fromLatin1(ZoneNames::HAND)
                             : dest == QLatin1String("Library") ? QString::fromLatin1(ZoneNames::DECK)
                                                                : QString();
        if (zone.isEmpty()) {
            verdict.blocker = holder; // a destination the server can't send the card to
            return true;
        }
        // A redirect to the zone the card is already going to changes nothing (the position is only known for a
        // library move, where it can still matter, so a library redirect is kept).
        if (dest == destination && dest != QLatin1String("Library")) {
            return false;
        }
        MoveFollowUp followUp;
        if (body && spec.moveBody.hasFollowUp()) {
            followUp.face = &face;
            followUp.svar = spec.moveBody.followUpSvar;
            followUp.source = holder;
            followUp.moved = affected;
        }
        addResult(holder, zone, dest == QLatin1String("Library") ? position : 0, false, false, shuffle, followUp);
        if (verdict.blocker) {
            return true;
        }
        if (graveyard && spec.redirect.optional) {
            if (optionalHolder) {
                verdict.blocker = holder; // two optional lines: not decided here
                return true;
            }
            optionalHolder = holder;
        }
        return false;
    };
    for (Server_Player *p : noReplacementForEvents ? QList<Server_Player *>() : players) {
        Server_CardZone *table = p->getZones().value(ZoneNames::TABLE);
        for (const Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
            if (permanent->getFaceDown()) {
                continue;
            }
            const rules::CardFace *printed = serverrules::printedFaceOf(library, permanent);
            if (!printed || printed->replacements.isEmpty()) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, permanent);
            for (const rules::ScriptAbility &r : face ? face->replacements : QList<rules::ScriptAbility>()) {
                if (consider(p, permanent, *face, r, false)) {
                    return verdict;
                }
            }
        }
    }
    // FX-REPL: the replacement lines of resolved Effects count beside the permanents' own.
    if (!noReplacementForEvents && !players.isEmpty() && players.first()->getGame()) {
        for (const serverrules::EffectReplacementSource &source :
             serverrules::effectReplacementSources(players.first()->getGame(), library)) {
            for (const rules::ScriptAbility &r : source.lines) {
                if (consider(source.controller, source.card, *source.face, r, true, &source.remembered)) {
                    return verdict;
                }
            }
        }
    }
    if (toGraveyard) {
        // KW-MADNESS (CR 702.35a): a card with madness that would be discarded is exiled instead, the card's own
        // replacement from the hand. It differs from another exile in what its owner may do next (cast it).
        if (affected && origin == QLatin1String("Hand") && !affected->getFaceDown()) {
            const rules::CardFace *madnessFace = faceOf(library, affected);
            if (madnessFace && rules::AltCastSpec::firstSupported(*madnessFace, rules::AltCastSpec::Madness).kind !=
                                   rules::AltCastSpec::None) {
                addResult(affected, QString::fromLatin1(ZoneNames::EXILE), 0, true, false);
            }
        }
        // ALT-S2: an unearthed permanent that would go to the graveyard is exiled instead (the card's own replacement).
        if (affected && affected->isUnearthed() && origin == QLatin1String("Battlefield")) {
            addResult(affected, QString::fromLatin1(ZoneNames::EXILE), 0, false, true);
        }
        // DAMAGE-PARAMS: a permanent marked by `ReplaceDyingDefined$` (EndOfTurnBuff::exileIfDies, until end of turn),
        // one with a finality counter, or one granted "exile it instead" that would die is exiled instead. These are
        // not self-replacement effects (CR 616.1a): they rank with every other line.
        if (affected && affectedController && affectedController->getGame() && origin == QLatin1String("Battlefield")) {
            bool dying = false;
            for (const EndOfTurnBuff &buff : affectedController->getGame()->getEotBuffs()) {
                dying = dying || (buff.exileIfDies && buff.targetPlayerId == affectedController->getPlayerId() &&
                                  buff.targetCardId == affected->getId());
            }
            const int finalityId = affected->counterIdForType(QStringLiteral("finality"));
            const bool finality = finalityId >= 0 && affected->getCounter(finalityId) > 0;
            dying = dying || leaving || finality;
            if (dying) {
                addResult(affected, QString::fromLatin1(ZoneNames::EXILE), 0, false, false);
            }
        }
    }
    if (optionalHolder) {
        // The owner may decline: then the card goes to the graveyard. Beside any other result the order of the
        // replacements would matter, so that stays manual.
        if (results.size() != 1) {
            verdict.blocker = optionalHolder;
            return verdict;
        }
        addResult(optionalHolder, QString::fromLatin1(ZoneNames::GRAVE), 0, false, false);
    }
    if (results.size() == 1) {
        verdict.redirector = results.first().redirector;
        verdict.zone = results.first().zone;
        verdict.libraryPosition = results.first().libraryPosition;
        verdict.shuffle = results.first().shuffle;
        verdict.madness = results.first().madness;
        verdict.followUp = results.first().followUp;
        planMoveFollowUp(verdict, planFollowUp);
    } else if (results.size() > 1) {
        // CR 616.1: no line comes first by rule (all rank equally) and the results differ: the affected player picks.
        for (MoveChoice &each : results) {
            each.label = each.madness ? QStringLiteral("Exile it, and its owner may cast it for its madness cost")
                         : each.zone == QLatin1String(ZoneNames::EXILE) ? QStringLiteral("Exile it")
                         : each.zone == QLatin1String(ZoneNames::GRAVE)
                             ? QStringLiteral("Put it into its owner's graveyard")
                         : each.zone == QLatin1String(ZoneNames::HAND) ? QStringLiteral("Return it to its owner's hand")
                         : each.shuffle             ? QStringLiteral("Shuffle it into its owner's library")
                         : each.libraryPosition < 0 ? QStringLiteral("Put it on the bottom of its owner's library")
                                                    : QStringLiteral("Put it on top of its owner's library");
            if (!each.followUp.svar.isEmpty()) {
                each.label += QStringLiteral(" and run its extra effect");
            }
        }
        verdict.choices = results;
        verdict.blocker = results.first().redirector; // a caller that can't ask refuses
    }
    return verdict;
}

bool askMoveChoice(MoveVerdict &verdict,
                   const Server_Card *card,
                   int chooserId,
                   bool hidden,
                   const std::function<bool(const PromptSpec &, QStringList &)> &ask)
{
    if (verdict.choices.size() < 2) {
        return true;
    }
    PromptSpec spec;
    spec.kind = PromptSpec::PickMode;
    spec.responderId = chooserId;
    spec.min = 1;
    spec.max = 1;
    spec.hidesAmounts = hidden; // everyone but the chooser sees only a generic line, never the card's name
    spec.text = hidden || !card ? QStringLiteral("Choose which replacement effect applies")
                                : QStringLiteral("Choose which replacement effect applies to %1").arg(card->getName());
    for (int i = 0; i < verdict.choices.size(); ++i) {
        PromptOption option;
        option.key = QStringLiteral("m%1").arg(i);
        option.label = verdict.choices.at(i).label;
        option.playerId = chooserId;
        spec.options.append(option);
    }
    QStringList keys;
    if (!ask(spec, keys)) {
        return false;
    }
    const int index = keys.size() == 1 ? keys.first().mid(1).toInt() : -1;
    if (index < 0 || index >= verdict.choices.size()) {
        return false;
    }
    const MoveChoice picked = verdict.choices.at(index);
    verdict.redirector = picked.redirector;
    verdict.zone = picked.zone;
    verdict.libraryPosition = picked.libraryPosition;
    verdict.shuffle = picked.shuffle;
    verdict.madness = picked.madness;
    verdict.followUp = picked.followUp;
    verdict.blocker = nullptr;
    verdict.choices.clear();
    return true;
}

int usePreventShields(Server_Game *game,
                      Server_Player *controller,
                      const Server_Card *card,
                      int amount,
                      ResolveRecord &record,
                      GameEventStorage &ges,
                      int noticePlayerId,
                      const Server_Card *damageSource)
{
    const int playerId = controller->getPlayerId();
    const int cardId = card ? card->getId() : -1; // no card: a shield on the player
    int remaining = amount;
    QStringList sources;
    const QList<EndOfTurnBuff> buffs = game->getEotBuffs();
    for (const EndOfTurnBuff &buff : buffs) {
        if (remaining <= 0) {
            break;
        }
        if (buff.preventAmount <= 0 || buff.targetPlayerId != playerId || buff.targetCardId != cardId) {
            continue;
        }
        // CHOOSESOURCE-PREVENT: a shield tied to a chosen source stops only that source's damage.
        if (buff.preventsOnlyFromSource() && (!damageSource || !Server_Game::preventShieldFrom(buff, damageSource))) {
            continue;
        }
        const int taken = qMin(remaining, buff.preventAmount);
        remaining -= taken;
        // A once-only shield is gone after one damage event, whatever it had left.
        const int left = buff.preventOnce ? 0 : buff.preventAmount - taken;
        game->removeEotBuffs({buff});
        if (left > 0) {
            EndOfTurnBuff rest = buff;
            rest.preventAmount = left >= EndOfTurnBuff::kPreventAll ? EndOfTurnBuff::kPreventAll : left;
            game->addEotBuffs({rest});
        }
        ResolveUndoStep undoStep;
        undoStep.kind = ResolveUndoStep::Handler;
        undoStep.handler = QStringLiteral("PreventDamage");
        undoStep.playerId = playerId;
        undoStep.cardId = cardId;
        undoStep.delta = left; // what the shield had left; the step's buff is the shield as it was
        undoStep.addedBuffs = {buff};
        record.steps.append(undoStep);
        // RX2: "you gain life equal to the damage prevented this way".
        if (buff.preventGainLifePlayerId >= 0 && taken > 0) {
            if (auto *gainer = qobject_cast<Server_Player *>(game->getPlayers().value(buff.preventGainLifePlayerId))) {
                ResolveUndoStep lifeStep;
                mutators::changeLife(gainer, ges, taken, &lifeStep);
                record.steps.append(lifeStep);
            }
        }
        if (!buff.sourceName.isEmpty() && !sources.contains(buff.sourceName)) {
            sources.append(buff.sourceName);
        }
    }
    const int prevented = amount - remaining;
    if (prevented > 0) {
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::DAMAGE_PREVENTED);
        notice.set_card_id(cardId);
        notice.set_card_name(card ? card->getName().toStdString() : controller->getPlayerName().toStdString());
        notice.set_value(prevented);
        notice.set_reason(sources.join(QStringLiteral(", ")).toStdString());
        ges.enqueueGameEvent(notice, noticePlayerId);
    }
    return prevented;
}

void addRevealedCards(Event_GameLogNotice &notice, Server_CardZone *library, const QList<int> &ids)
{
    for (int id : ids) {
        // The library is a hidden zone, where getCard() takes a position, not an id.
        const Server_Card *card = nullptr;
        if (library) {
            for (const Server_Card *candidate : library->getCards()) {
                if (candidate->getId() == id) {
                    card = candidate;
                    break;
                }
            }
        }
        if (!card) {
            continue;
        }
        ServerInfo_Card *info = notice.add_revealed_cards();
        info->set_id(id);
        info->set_name(card->getName().toStdString());
        const QString providerId = card->getProviderId();
        if (!providerId.isEmpty()) {
            info->set_provider_id(providerId.toStdString());
        }
    }
}

void noticeEffectPrevented(GameEventStorage &ges,
                           int noticePlayerId,
                           const Server_Card *victimCard,
                           int amount,
                           const QString &effectName)
{
    Event_GameLogNotice notice;
    notice.set_notice_type(Event_GameLogNotice::DAMAGE_PREVENTED);
    notice.set_card_id(victimCard ? victimCard->getId() : -1);
    notice.set_card_name(victimCard ? victimCard->getName().toStdString() : std::string());
    notice.set_value(amount);
    notice.set_reason(effectName.toStdString());
    ges.enqueueGameEvent(notice, noticePlayerId);
}

namespace
{
/// `Op n` of a `DamageAmount$` / `PresentCompare$` bound.
bool inBound(const QString &op, int value, int n)
{
    return op == QLatin1String("LE")   ? value <= n
           : op == QLatin1String("LT") ? value < n
           : op == QLatin1String("GE") ? value >= n
           : op == QLatin1String("GT") ? value > n
                                       : value == n;
}

/// One damage line (a Prevention's filters) against this damage. @p holder is the permanent carrying the line (null for
/// an Effect's line, which is not on the battlefield and so is nobody's `Self`); @p holderId its controller.
bool damageLineHits(const rules::CardScriptLibrary &library,
                    const rules::ReplacementSpec::Prevention &p,
                    const Server_Card *holder,
                    int holderId,
                    const Server_Card *source,
                    int sourceControllerId,
                    const Server_Player *victim,
                    const Server_Card *victimCard,
                    bool combat,
                    int amount,
                    int activePlayerId,
                    const CombatState &combatState)
{
    if (combat ? p.nonCombatOnly : p.combatOnly) {
        return false;
    }
    // DAMAGE-PARAMS-2: `PlayerTurn$ True` is the holder's controller's turn; `DamageAmount$ <op><n>` bounds the damage.
    if (p.playerTurn && (!holder || activePlayerId != holderId)) {
        return false;
    }
    if (p.hellbent) {
        const auto *owner = holder && holder->getZone() ? holder->getZone()->getPlayer() : nullptr;
        const Server_CardZone *hand = owner ? owner->getZones().value(ZoneNames::HAND) : nullptr;
        if (!hand || !hand->getCards().isEmpty()) {
            return false;
        }
    }
    if (!p.amountOp.isEmpty() && !inBound(p.amountOp, amount, p.amountN)) {
        return false;
    }
    if (p.blockedByHolder || p.blockingHolder) {
        if (!source || !holder) {
            return false;
        }
        // The attacker's entry lists its blockers: the source for `blockedBySource`, the holder for `blockingSource`.
        const auto sourceKey = qMakePair(sourceControllerId, source->getId());
        const auto holderKey = qMakePair(holderId, holder->getId());
        const auto &attacker = p.blockedByHolder ? sourceKey : holderKey;
        const CombatAttack *attack = combatState.findAttack(attacker.first, attacker.second);
        if (!attack || !attack->blockers.contains(p.blockedByHolder ? holderKey : sourceKey)) {
            return false;
        }
    }
    if (!p.anySource) {
        if (!source) {
            return false;
        }
        rules::CardFacts facts =
            serverrules::factsOf(library, source, sourceControllerId == holderId, holder && source == holder,
                                 holder && holder->getParentCard() == source, holder);
        if (combat) {
            facts.attacking = source->getAttacking();
        }
        if (p.source.matches(facts) != rules::Match::Yes) {
            return false;
        }
    }
    if (!p.anyTarget) {
        bool hit = false;
        const bool mine = victim->getPlayerId() == holderId;
        if (victimCard) {
            if (p.hasTargetCard) {
                hit = p.targetCard.matches(serverrules::factsOf(
                          library, victimCard, mine, holder && victimCard == holder,
                          holder && holder->getParentCard() == victimCard, holder)) == rules::Match::Yes;
            }
        } else {
            hit = p.targetPlayer || (p.targetYou && mine) || (p.targetOpponent && !mine);
        }
        if (!hit) {
            return false;
        }
    }
    return true;
}
} // namespace

bool damageCantBePrevented(Server_Game *game,
                           const rules::CardScriptLibrary &library,
                           const Server_Card *source,
                           int sourceControllerId,
                           bool combat)
{
    if (!game->getAutomateCardEffects()) {
        return false;
    }
    if (!combat && stopsPreventionItself(game, library, source)) {
        return true;
    }
    return anyCantPrevent(
        game, library,
        [&](const rules::CantPreventStatic &spec, const Server_Card *holder, const Server_Player *controller) {
            if (spec.combatOnly && !combat) {
                return false;
            }
            switch (spec.source) {
                case rules::CantPreventStatic::Any:
                    return true;
                case rules::CantPreventStatic::Self:
                    return holder && holder == source;
                case rules::CantPreventStatic::YourCreatures: // combat damage only, so the source is a creature
                    return source && controller->getPlayerId() == sourceControllerId;
            }
            return false;
        });
}

bool effectPreventsDamage(Server_Game *game,
                          const rules::CardScriptLibrary &library,
                          const Server_Card *source,
                          int sourceControllerId,
                          const Server_Player *victim,
                          const Server_Card *victimCard,
                          int amount,
                          bool combat,
                          QString *effectName,
                          PreventingEffect *by)
{
    if (amount <= 0 || !victim || !game->getAutomateCardEffects()) {
        return false;
    }
    if (damageCantBePrevented(game, library, source, sourceControllerId, combat)) {
        return false;
    }
    // KW-PROTECTION: damage from a source the victim permanent has protection from is prevented.
    if (victimCard && source && protectedFrom(library, victimCard, source) == rules::Match::Yes) {
        if (effectName) {
            *effectName = QStringLiteral("protection");
        }
        return true;
    }
    // PUMP-PREVENT: a Pump's `KW$ Prevent all [combat] damage that would be dealt to / by CARDNAME.` is an
    // until-end-of-turn grant on the permanent: damage to it, or from it, is prevented while the buff holds.
    if (victimCard || source) {
        const auto holds = [&](const Server_Card *card, const char *suffix) {
            const Server_CardZone *zone = card ? card->getZone() : nullptr;
            const Server_AbstractPlayer *owner = zone ? zone->getPlayer() : nullptr;
            if (!owner) {
                return false;
            }
            const QString any = QStringLiteral("Prevent all damage that would be dealt ") + QLatin1String(suffix);
            const QString combatOnly =
                QStringLiteral("Prevent all combat damage that would be dealt ") + QLatin1String(suffix);
            for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
                if (buff.targetPlayerId == owner->getPlayerId() && buff.targetCardId == card->getId() &&
                    (!buff.duration.tiedToSource() || game->buffSourceHolds(buff)) &&
                    (buff.addKeywords.contains(any) || (combat && buff.addKeywords.contains(combatOnly)))) {
                    return true;
                }
            }
            return false;
        };
        if (holds(victimCard, "to CARDNAME.") || holds(victimCard, "to and dealt by CARDNAME.") ||
            holds(source, "by CARDNAME.") || holds(source, "to and dealt by CARDNAME.")) {
            if (effectName) {
                *effectName = QStringLiteral("damage prevention");
            }
            return true;
        }
    }
    // PLAYER-PROTECTION: a player who gained protection from everything (Pump `Defined$ You`) takes no damage, and one
    // who gained protection from a colour (ProtectionAll `ValidPlayers$ You`) takes none from a source of that colour.
    if (!victimCard) {
        for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
            if (buff.targetPlayerId == victim->getPlayerId() && buff.targetCardId == -1 &&
                buff.addKeywords.contains(QString::fromLatin1(rules::kPlayerProtectionKeyword))) {
                if (effectName) {
                    *effectName = QStringLiteral("protection");
                }
                return true;
            }
        }
        const rules::Match colored = serverrules::playerProtectedFrom(game, library, victim, source);
        if (colored == rules::Match::Yes) {
            if (effectName) {
                *effectName = QStringLiteral("protection");
            }
            return true;
        }
        if (colored == rules::Match::Unknown) {
            gaplog::recordGap(game, QStringLiteral("keyword:Protection.unknown-source"),
                              source ? source->getName() : QString());
        }
    }
    const auto lineHits = [&](const rules::ReplacementSpec::Prevention &p, const Server_Card *holder, int holderId) {
        return damageLineHits(library, p, holder, holderId, source, sourceControllerId, victim, victimCard, combat,
                              amount, game->getActivePlayer(), game->getCombat());
    };
    // RX1: a once-only line is only the answer when nothing else prevents the damage; it is used up by the caller.
    int retiringId = -1;
    int retiringHits = 0;
    QString retiringName;
    int retiringGainer = -1;
    for (const serverrules::EffectReplacementSource &entry : serverrules::effectReplacementSources(game, library)) {
        for (int i = 0; i < entry.lines.size(); ++i) {
            const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*entry.face, entry.lines[i]);
            const auto &[bySource, byTarget] = entry.needsRemembered[i];
            const auto &[impSource, impTarget] = entry.needsImprinted[i];
            if ((bySource && !entry.remembered.contains(source)) ||
                (byTarget && !entry.remembered.contains(victimCard)) ||
                (impSource && !entry.imprinted.contains(source)) ||
                (impTarget && !entry.imprinted.contains(victimCard)) || !spec.prevention.supported() ||
                !spec.prevention.redirectTo.isEmpty() || // RX3: sends the damage on (damageRedirect), prevents none
                !lineHits(spec.prevention, nullptr, entry.controller->getPlayerId())) {
                continue;
            }
            const bool retires = i < entry.retiresEffect.size() && entry.retiresEffect[i];
            if (!retires || !by) {
                if (effectName) {
                    *effectName = entry.card->getName();
                }
                return true;
            }
            if (by->spent.contains(entry.effectId)) {
                continue; // used up earlier in this resolve
            }
            if (++retiringHits == 1) {
                retiringId = entry.effectId;
                retiringName = entry.card->getName();
                retiringGainer =
                    i < entry.gainsLife.size() && entry.gainsLife[i] ? entry.controller->getPlayerId() : -1;
            }
        }
    }
    // A face-up permanent's own supported `Prevent$ True` line.
    for (Server_AbstractPlayer *each : game->getPlayers()) {
        auto *holderPlayer = qobject_cast<Server_Player *>(each);
        Server_CardZone *table =
            (holderPlayer && !holderPlayer->getConceded()) ? holderPlayer->getZones().value(ZoneNames::TABLE) : nullptr;
        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *face =
                (holder->getFaceDown() || holder->isOfferedTrigger()) ? nullptr : faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
                if (spec.kind != rules::ReplacementSpec::DamagePrevention ||
                    !lineHits(spec.prevention, holder, holderPlayer->getPlayerId())) {
                    continue;
                }
                // IsPresent$ / CheckSVar$ gate ("as long as you control another creature"): read from the holder's
                // side, after the cheap filters. An undecidable gate does not prevent (the damage is dealt).
                if (spec.prevention.condition.conditional) {
                    const QList<Server_Player *> live = serverrules::livePlayers(game);
                    rules::BoardView board = serverrules::buildBoard(live, library, holderPlayer, holder,
                                                                     serverrules::anyTypeChangingStatic(live, library));
                    board.yourTurn = game->getActivePlayer() == holderPlayer->getPlayerId();
                    if (spec.prevention.condition.evaluate(spec.prevention.condition.measure(board, face->svars)) !=
                        rules::Match::Yes) {
                        continue;
                    }
                }
                if (effectName) {
                    *effectName = holder->getName();
                }
                return true;
            }
        }
    }
    if (retiringHits > 0) {
        by->effectId = retiringId;
        by->gainLifePlayerId = retiringGainer;
        by->contested = retiringHits > 1 ||
                        game->preventShieldOf(victim->getPlayerId(), victimCard ? victimCard->getId() : -1, source) > 0;
        if (effectName) {
            *effectName = retiringName;
        }
        return true;
    }
    return false;
}

bool retireEffectStatic(Server_Game *game, int effectId, ResolveUndoStep &step)
{
    const QList<EffectStatic> &entries = game->getEffectStatics();
    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].id != effectId) {
            continue;
        }
        const EffectStatic entry = entries[i];
        game->removeEffectStaticById(effectId);
        serverrules::invalidateActiveEvalCache(game);
        step = ResolveUndoStep();
        step.kind = ResolveUndoStep::Handler;
        step.handler = QStringLiteral("EffectStatic");
        step.playerId = entry.controllerId;
        step.cardId = entry.sourceCardId;
        step.data.insert(QStringLiteral("ended"), true);
        step.data.insert(QStringLiteral("endedIndex"), i);
        step.data.insert(QStringLiteral("endedEntry"), QVariant::fromValue(entry));
        return true;
    }
    return false;
}

namespace
{
/// The "prevent that damage and create tokens" line for this combat damage, whether or not it can be prevented. @p line
/// gets the card it comes from.
DamageTokenPrevention tokenPreventionLine(Server_Game *game,
                                          const rules::CardScriptLibrary &library,
                                          const Server_Card *source,
                                          int sourceControllerId,
                                          const Server_Player *victim,
                                          const Server_Card *victimCard,
                                          int amount,
                                          const Server_Card **line = nullptr)
{
    if (amount <= 0 || !victim || !game->getAutomateCardEffects()) {
        return {};
    }
    for (const serverrules::EffectReplacementSource &entry : serverrules::effectReplacementSources(game, library)) {
        for (int i = 0; i < entry.lines.size(); ++i) {
            const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*entry.face, entry.lines[i]);
            const auto &[bySource, byTarget] = entry.needsRemembered[i];
            const auto &[impSource, impTarget] = entry.needsImprinted[i];
            if (spec.prevention.tokenScript.isEmpty() || !spec.prevention.supported() ||
                (bySource && !entry.remembered.contains(source)) ||
                (byTarget && !entry.remembered.contains(victimCard)) ||
                (impSource && !entry.imprinted.contains(source)) ||
                (impTarget && !entry.imprinted.contains(victimCard)) ||
                !damageLineHits(library, spec.prevention, nullptr, entry.controller->getPlayerId(), source,
                                sourceControllerId, victim, victimCard, true, amount, game->getActivePlayer(),
                                game->getCombat())) {
                continue;
            }
            if (line) {
                *line = entry.card;
            }
            return {entry.controller, spec.prevention.tokenScript, entry.card->getName()};
        }
    }
    return {};
}
} // namespace

DamageTokenPrevention effectTokenPrevention(Server_Game *game,
                                            const rules::CardScriptLibrary &library,
                                            const Server_Card *source,
                                            int sourceControllerId,
                                            const Server_Player *victim,
                                            const Server_Card *victimCard,
                                            int amount)
{
    const DamageTokenPrevention tokens =
        tokenPreventionLine(game, library, source, sourceControllerId, victim, victimCard, amount);
    return tokens.controller && damageCantBePrevented(game, library, source, sourceControllerId, true)
               ? DamageTokenPrevention()
               : tokens;
}

const Server_Card *unreadPreventionExtra(Server_Game *game,
                                         const rules::CardScriptLibrary &library,
                                         const Server_Card *source,
                                         int sourceControllerId,
                                         const Server_Player *victim,
                                         const Server_Card *victimCard,
                                         int amount)
{
    if (amount <= 0 || !victim || !damageCantBePrevented(game, library, source, sourceControllerId, true)) {
        return nullptr;
    }
    const Server_Card *tokenLine = nullptr;
    tokenPreventionLine(game, library, source, sourceControllerId, victim, victimCard, amount, &tokenLine);
    if (tokenLine) {
        return tokenLine;
    }
    // UNPREVENTABLE-EFFECTS: "that many +1/+1 counters" come on top of the damage, but the lethal-damage check reads
    // the displayed toughness without them, so a creature the counters would save is left to the players. Damage
    // that stays short of the toughness is dealt and the counters put as usual.
    const rules::CardFace *face = (victimCard && !victimCard->getFaceDown()) ? faceOf(library, victimCard) : nullptr;
    for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
        const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
        if (!preventsIntoCounters(spec, line) || !countersEvenIfUnpreventable(line) ||
            spec.damageAmount.counterType != QLatin1String("+1/+1") ||
            !damageLineHits(library, spec.damageAmount.filter, victimCard, victim->getPlayerId(), source,
                            sourceControllerId, victim, victimCard, true, amount, game->getActivePlayer(),
                            game->getCombat())) {
            continue;
        }
        const QString pt = victimCard->getPT();
        bool known = false;
        const int toughness =
            pt.contains(QLatin1Char('/')) ? pt.section(QLatin1Char('/'), 1).trimmed().toInt(&known) : 0;
        if (!known || victimCard->getDamage() + amount >= toughness) {
            return victimCard;
        }
    }
    return nullptr;
}

int replacedDamageAmount(Server_Game *game,
                         const rules::CardScriptLibrary &library,
                         const Server_Card *source,
                         int sourceControllerId,
                         const Server_Player *victim,
                         const Server_Card *victimCard,
                         int amount,
                         bool combat,
                         int *prevented,
                         QString *preventedBy,
                         int *counters,
                         QString *counterType,
                         int shield,
                         int *shieldUsed)
{
    if (prevented) {
        *prevented = 0;
    }
    if (counters) {
        *counters = 0;
    }
    serverrules::BoardEvalScope evalScope(game, library);
    if (shieldUsed) {
        *shieldUsed = 0;
    }
    if (amount <= 0 || !victim) {
        return amount;
    }
    if (!game->getAutomateCardEffects()) {
        const int used = qMax(0, qMin(amount, shield));
        if (shieldUsed) {
            *shieldUsed = used;
        }
        return amount - used;
    }
    // CANT-PREVENT (CR 615.12): the "prevent N" / "prevent half" / "prevent all but N" lines and the shield do nothing
    // to this damage, and the shield keeps all it has. Doubling, tripling, additions, "minus N" and "put that many
    // counters on it instead" are not prevention and still apply.
    const bool unpreventable = damageCantBePrevented(game, library, source, sourceControllerId, combat);
    if (unpreventable) {
        shield = 0;
    }
    // DAMAGE-AMOUNTS: every line is one step of a chain; the order is chosen below.
    enum StepKind
    {
        PreventStep,
        ShieldStep,
        HalfStep,
        AllButStep,
        MinusStep,
        DoubleStep,
        TripleStep,
        PlusStep,
        RaiseStep, // the powers of the "less than its power becomes its power" lines
    };
    QList<std::pair<int, int>> chain; // (StepKind, number)
    int preventN = 0;
    QString by;
    QString toCounters;
    QString countersBy;
    bool countersKeepDamage = false; // the line prevents nothing here, but its counters still come (CR 615.12)
    for (Server_AbstractPlayer *each : game->getPlayers()) {
        auto *holderPlayer = qobject_cast<Server_Player *>(each);
        Server_CardZone *table =
            (holderPlayer && !holderPlayer->getConceded()) ? holderPlayer->getZones().value(ZoneNames::TABLE) : nullptr;
        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *face =
                (holder->getFaceDown() || holder->isOfferedTrigger()) ? nullptr : faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
                if (spec.kind == rules::ReplacementSpec::DamageAmountLine &&
                    spec.damageAmount.mode == rules::ReplacementSpec::DamageAmount::ToCounters &&
                    (!counters || holder != victimCard)) {
                    continue; // only the victim's own line, and only for a caller that puts the counters
                }
                if (unpreventable &&
                    ((preventsIntoCounters(spec, line) && !countersEvenIfUnpreventable(line)) ||
                     (spec.kind == rules::ReplacementSpec::DamageAmountLine &&
                      (spec.damageAmount.mode == rules::ReplacementSpec::DamageAmount::PreventN ||
                       spec.damageAmount.mode == rules::ReplacementSpec::DamageAmount::HalfUp ||
                       spec.damageAmount.mode == rules::ReplacementSpec::DamageAmount::PreventAllButN)))) {
                    continue;
                }
                if (spec.kind != rules::ReplacementSpec::DamageAmountLine ||
                    !damageLineHits(library, spec.damageAmount.filter, holder, holderPlayer->getPlayerId(), source,
                                    sourceControllerId, victim, victimCard, combat, amount, game->getActivePlayer(),
                                    game->getCombat())) {
                    continue;
                }
                // IsPresent$ / CheckSVar$ gate and `Amount$ X` counts read the holder's side of the table. An
                // undecidable gate or count leaves the line out (the damage is dealt).
                int lineAmount = spec.damageAmount.amount;
                if (spec.damageAmount.filter.condition.conditional || !spec.damageAmount.amountVar.isEmpty()) {
                    const QList<Server_Player *> live = serverrules::livePlayers(game);
                    rules::BoardView board = serverrules::buildBoard(live, library, holderPlayer, holder,
                                                                     serverrules::anyTypeChangingStatic(live, library));
                    board.yourTurn = game->getActivePlayer() == holderPlayer->getPlayerId();
                    const rules::StaticCondition &gate = spec.damageAmount.filter.condition;
                    if (gate.conditional && gate.evaluate(gate.measure(board, face->svars)) != rules::Match::Yes) {
                        continue;
                    }
                    if (!spec.damageAmount.amountVar.isEmpty()) {
                        const std::optional<int> counted =
                            rules::CountExpr::parseAmount(spec.damageAmount.amountVar, face->svars).evaluate(board);
                        if (!counted) {
                            continue;
                        }
                        lineAmount = qMax(0, *counted);
                    }
                }
                switch (spec.damageAmount.mode) {
                    case rules::ReplacementSpec::DamageAmount::PreventN:
                        preventN += lineAmount;
                        by = holder->getName();
                        break;
                    case rules::ReplacementSpec::DamageAmount::Double:
                        chain.append({DoubleStep, 0});
                        break;
                    case rules::ReplacementSpec::DamageAmount::Triple:
                        chain.append({TripleStep, 0});
                        break;
                    case rules::ReplacementSpec::DamageAmount::Plus:
                        chain.append({PlusStep, spec.damageAmount.amount});
                        break;
                    case rules::ReplacementSpec::DamageAmount::Minus:
                        chain.append({MinusStep, spec.damageAmount.amount});
                        break;
                    case rules::ReplacementSpec::DamageAmount::HalfUp:
                        chain.append({HalfStep, 0});
                        by = holder->getName();
                        break;
                    case rules::ReplacementSpec::DamageAmount::PreventAllButN:
                        chain.append({AllButStep, spec.damageAmount.amount});
                        by = holder->getName();
                        break;
                    case rules::ReplacementSpec::DamageAmount::ToCounters:
                        if (toCounters.isEmpty()) {
                            toCounters = spec.damageAmount.counterType;
                            countersBy = holder->getName();
                            countersKeepDamage = unpreventable && preventsIntoCounters(spec, line);
                        }
                        break;
                    case rules::ReplacementSpec::DamageAmount::RaiseToPower: {
                        const rules::CardFacts facts = serverrules::factsOf(library, holder, true, true, false, holder);
                        if (facts.powerKnown) {
                            chain.append({RaiseStep, facts.power});
                        }
                        break;
                    }
                }
            }
        }
    }
    // The affected player orders the replacements (CR 616.1), so the server takes the order that deals the least
    // (then the one that uses the least shield). Minus, halving, multiplying and raising do not commute, so every
    // order of the lines is tried; equal lines are tried once. Damage already stopped in full is never raised, added
    // to or multiplied. Past eight lines the fixed order (prevention, shield, halving, minus, multiply, add, raise) is
    // used instead of trying them all.
    if (preventN > 0) {
        chain.append({PreventStep, preventN});
    }
    if (shield > 0 && toCounters.isEmpty()) {
        // Damage that turns into counters keeps today's behaviour: the shield is not used (turning the counters into
        // fewer or none is a choice for the player, F2-5).
        chain.append({ShieldStep, shield});
    }
    std::sort(chain.begin(), chain.end());
    const auto apply = [&](const QList<std::pair<int, int>> &order, int *stoppedOut, int *shieldOut) {
        int dealt = amount;
        *stoppedOut = 0;
        *shieldOut = 0;
        for (const auto &[kind, n] : order) {
            const int before = dealt;
            switch (kind) {
                case PreventStep:
                    dealt -= qMin(dealt, n);
                    *stoppedOut += before - dealt;
                    break;
                case ShieldStep:
                    dealt -= qMin(dealt, n);
                    *shieldOut += before - dealt;
                    break;
                case HalfStep:
                    dealt /= 2;
                    *stoppedOut += before - dealt;
                    break;
                case AllButStep:
                    dealt = qMin(dealt, n);
                    *stoppedOut += before - dealt;
                    break;
                case MinusStep:
                    dealt = qMax(0, dealt - n);
                    break;
                case DoubleStep:
                    dealt *= 2;
                    break;
                case TripleStep:
                    dealt *= 3;
                    break;
                case PlusStep:
                    dealt += dealt > 0 ? n : 0;
                    break;
                case RaiseStep:
                    dealt = (dealt > 0 && dealt < n) ? n : dealt;
                    break;
            }
        }
        return dealt;
    };
    int stopped = 0;
    int shielded = 0;
    int result = apply(chain, &stopped, &shielded);
    if (chain.size() > 1 && chain.size() <= 8) {
        QList<std::pair<int, int>> order = chain;
        while (std::next_permutation(order.begin(), order.end())) {
            int stoppedTry = 0;
            int shieldedTry = 0;
            const int tried = apply(order, &stoppedTry, &shieldedTry);
            if (tried < result || (tried == result && shieldedTry < shielded)) {
                result = tried;
                stopped = stoppedTry;
                shielded = shieldedTry;
            }
        }
    }
    if (shieldUsed) {
        *shieldUsed = shielded;
    }
    if (!toCounters.isEmpty() && result > 0 && countersKeepDamage) {
        // UNPREVENTABLE-EFFECTS: nothing is prevented, the damage is dealt in full and the same number of counters
        // are put on as well; one event, so once however many lines apply.
        *counters = result;
        if (counterType) {
            *counterType = toCounters;
        }
    } else if (!toCounters.isEmpty() && result > 0) {
        // The victim takes none of it: what would have been dealt (after the other lines) becomes counters.
        *counters = result;
        if (counterType) {
            *counterType = toCounters;
        }
        stopped += result;
        result = 0;
        if (by.isEmpty()) {
            by = countersBy;
        }
    }
    if (prevented) {
        *prevented = stopped;
    }
    if (preventedBy && stopped > 0) {
        *preventedBy = by;
    }
    return result;
}

DamageRedirect damageRedirect(Server_Game *game,
                              const rules::CardScriptLibrary &library,
                              const Server_Card *source,
                              int sourceControllerId,
                              const Server_Player *victim,
                              const Server_Card *victimCard,
                              int amount,
                              bool combat,
                              const QList<int> &spent)
{
    DamageRedirect out;
    if (amount <= 0 || !victim || !game->getAutomateCardEffects()) {
        return out;
    }
    serverrules::BoardEvalScope evalScope(game, library);
    bool scanPermanents = true;
    if (serverrules::BoardEvalCache *cache = serverrules::activeEvalCache(game, library)) {
        serverrules::ensureReplacementIndex(*cache);
        scanPermanents = (cache->replacementEventsMask & rules::ReplacementSpec::DamageEvent) != 0;
    }
    const auto refuse = [&](const Server_Card *holder, const QString &reason) {
        gaplog::recordGap(game, QStringLiteral("refused:damage-redirect"), holder ? holder->getName() : QString(), {},
                          QStringLiteral("DamageDone"), reason, QStringLiteral("resolve"));
        out.refusal = reason;
    };
    int hits = 0;
    // RX3: a resolved Effect's once-only line that sends the damage to a player ("the next time ... that damage is
    // dealt to you / to that source's controller instead"). Used up by the caller, once it deals the damage there.
    QString effectName;
    for (const serverrules::EffectReplacementSource &entry : serverrules::effectReplacementSources(game, library)) {
        for (int i = 0; i < entry.lines.size(); ++i) {
            const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*entry.face, entry.lines[i]);
            if (spec.prevention.redirectTo.isEmpty() || !spec.prevention.supported() ||
                spent.contains(entry.effectId)) {
                continue;
            }
            const auto &[bySource, byTarget] = entry.needsRemembered[i];
            const auto &[impSource, impTarget] = entry.needsImprinted[i];
            if ((bySource && !entry.remembered.contains(source)) ||
                (byTarget && !entry.remembered.contains(victimCard)) ||
                (impSource && !entry.imprinted.contains(source)) ||
                (impTarget && !entry.imprinted.contains(victimCard)) ||
                !damageLineHits(library, spec.prevention, nullptr, entry.controller->getPlayerId(), source,
                                sourceControllerId, victim, victimCard, combat, amount, game->getActivePlayer(),
                                game->getCombat())) {
                continue;
            }
            ++hits;
            effectName = entry.card->getName();
            out.effectId = entry.effectId;
            out.name = effectName;
            out.holder = nullptr;
            out.holderController = nullptr;
            out.player = spec.prevention.redirectTo == QLatin1String("You") ? entry.controller
                                                                            : findLivePlayer(game, sourceControllerId);
            if (!out.player) {
                out = {};
                refuse(nullptr, QStringLiteral("%1 redirects this damage and the server can't tell to whom; "
                                               "deal it by hand")
                                    .arg(effectName));
                return out;
            }
        }
    }
    const QMap<int, Server_AbstractPlayer *> noPlayers;
    for (Server_AbstractPlayer *each : scanPermanents ? game->getPlayers() : noPlayers) {
        auto *holderPlayer = qobject_cast<Server_Player *>(each);
        Server_CardZone *table =
            (holderPlayer && !holderPlayer->getConceded()) ? holderPlayer->getZones().value(ZoneNames::TABLE) : nullptr;
        for (Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *printed = serverrules::printedFaceOf(library, holder);
            if (!printed || printed->replacements.isEmpty() || holder->getFaceDown() || holder->isOfferedTrigger() ||
                !serverrules::exists(holder)) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
                if (spec.kind != rules::ReplacementSpec::DamageRedirectLine ||
                    !damageLineHits(library, spec.damageRedirect.filter, holder, holderPlayer->getPlayerId(), source,
                                    sourceControllerId, victim, victimCard, combat, amount, game->getActivePlayer(),
                                    game->getCombat())) {
                    continue;
                }
                ++hits;
                if (hits == 1 || !out.holder) {
                    out.effectId = -1;
                    out.player = nullptr;
                }
                out.holder = holder;
                out.holderController = holderPlayer;
                effectName = holder->getName();
            }
        }
    }
    if (hits == 0) {
        return out;
    }
    if (hits > 1) {
        const QString holderName = effectName;
        out = {};
        refuse(nullptr, QStringLiteral("several effects would redirect this damage (%1 and another); "
                                       "the damaged player picks the order, so deal it by hand")
                            .arg(holderName));
        return out;
    }
    const rules::CardFacts facts =
        out.holder ? serverrules::factsOf(library, out.holder, true, true) : rules::CardFacts();
    if (out.holder && (!facts.typesKnown || !facts.types.contains(QStringLiteral("Creature")))) {
        const Server_Card *holder = out.holder;
        out = {};
        refuse(
            holder,
            QStringLiteral("%1 is not a creature, so the redirected damage is dealt by hand").arg(holder->getName()));
        return out;
    }
    // Prevention, protection, shields and amount lines on the original victim are ordered with the redirect by the
    // damaged player (CR 616.1), so the server only redirects damage nothing else would change.
    int stopped = 0;
    int shieldUsed = 0;
    const int shield = game->preventShieldOf(victim->getPlayerId(), victimCard ? victimCard->getId() : -1, source);
    if (effectPreventsDamage(game, library, source, sourceControllerId, victim, victimCard, amount, combat, nullptr) ||
        replacedDamageAmount(game, library, source, sourceControllerId, victim, victimCard, amount, combat, &stopped,
                             nullptr, nullptr, nullptr, shield, &shieldUsed) != amount ||
        stopped > 0 || shieldUsed > 0) {
        const QString name = effectName;
        const Server_Card *holder = out.holder;
        out = {};
        refuse(holder, QStringLiteral("%1 redirects this damage and another effect also changes it; "
                                      "the damaged player picks the order, so deal it by hand")
                           .arg(name));
        return out;
    }
    // RX3: the damage is dealt to the other player as a fresh event: what would change it there is the player's to
    // order, so anything on that player stops the redirect.
    if (out.player) {
        int destStopped = 0;
        int destShieldUsed = 0;
        const int destShield = game->preventShieldOf(out.player->getPlayerId(), -1, source);
        if (effectPreventsDamage(game, library, source, sourceControllerId, out.player, nullptr, amount, combat,
                                 nullptr) ||
            replacedDamageAmount(game, library, source, sourceControllerId, out.player, nullptr, amount, combat,
                                 &destStopped, nullptr, nullptr, nullptr, destShield, &destShieldUsed) != amount ||
            destStopped > 0 || destShieldUsed > 0) {
            const QString name = effectName;
            out = {};
            refuse(nullptr, QStringLiteral("%1 redirects this damage and another effect also changes it where it is "
                                           "sent; the damaged player picks the order, so deal it by hand")
                                .arg(name));
        }
    }
    return out;
}

DamageBodyHit damageBody(Server_Game *game,
                         const rules::CardScriptLibrary &library,
                         const Server_Card *source,
                         int sourceControllerId,
                         const Server_Player *victim,
                         const Server_Card *victimCard,
                         int amount,
                         bool combat)
{
    DamageBodyHit out;
    if (amount <= 0 || !victim || !game->getAutomateCardEffects()) {
        return out;
    }
    serverrules::BoardEvalScope evalScope(game, library);
    if (serverrules::BoardEvalCache *cache = serverrules::activeEvalCache(game, library)) {
        serverrules::ensureReplacementIndex(*cache);
        if ((cache->replacementEventsMask & rules::ReplacementSpec::DamageEvent) == 0) {
            return out;
        }
    }
    const auto refuse = [&](const Server_Card *holder, const QString &reason) {
        gaplog::recordGap(game, QStringLiteral("refused:damage-body"), holder ? holder->getName() : QString(), {},
                          QStringLiteral("DamageDone"), reason, QStringLiteral("resolve"));
        out = {};
        out.refusal = reason;
    };
    int hits = 0;
    for (Server_AbstractPlayer *each : game->getPlayers()) {
        auto *holderPlayer = qobject_cast<Server_Player *>(each);
        Server_CardZone *table =
            (holderPlayer && !holderPlayer->getConceded()) ? holderPlayer->getZones().value(ZoneNames::TABLE) : nullptr;
        for (Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            const rules::CardFace *printed = serverrules::printedFaceOf(library, holder);
            if (!printed || printed->replacements.isEmpty() || holder->getFaceDown() || holder->isOfferedTrigger() ||
                !serverrules::exists(holder)) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
                if (spec.kind != rules::ReplacementSpec::DamageBodyLine ||
                    !damageLineHits(library, spec.damageBody.filter, holder, holderPlayer->getPlayerId(), source,
                                    sourceControllerId, victim, victimCard, combat, amount, game->getActivePlayer(),
                                    game->getCombat())) {
                    continue;
                }
                ++hits;
                out.holder = holder;
                out.holderController = holderPlayer;
                out.body = spec.damageBody;
            }
        }
    }
    if (hits == 0) {
        return out;
    }
    const Server_Card *holder = out.holder;
    if (hits > 1) {
        refuse(nullptr, QStringLiteral("several permanents would replace this damage (%1 and another); "
                                       "the damaged player picks the order, so deal it by hand")
                            .arg(holder->getName()));
        return out;
    }
    if (victimCard) {
        refuse(holder, QStringLiteral("%1 replaces damage to a permanent; deal it by hand").arg(holder->getName()));
        return out;
    }
    if (out.body.prevention && damageCantBePrevented(game, library, source, sourceControllerId, combat)) {
        refuse(holder, QStringLiteral("%1 replaces this damage but it can't be prevented; deal it by hand")
                           .arg(holder->getName()));
        return out;
    }
    // Other effects on the same damage are ordered by the damaged player (CR 616.1): only damage nothing else
    // would change gets the body, and then the body takes all of it.
    int stopped = 0;
    int shieldUsed = 0;
    const int shield = game->preventShieldOf(victim->getPlayerId(), -1, source);
    if (effectPreventsDamage(game, library, source, sourceControllerId, victim, nullptr, amount, combat, nullptr) ||
        replacedDamageAmount(game, library, source, sourceControllerId, victim, nullptr, amount, combat, &stopped,
                             nullptr, nullptr, nullptr, shield, &shieldUsed) != amount ||
        stopped > 0 || shieldUsed > 0) {
        refuse(holder, QStringLiteral("%1 replaces this damage and another effect also changes it; "
                                      "the damaged player picks the order, so deal it by hand")
                           .arg(holder->getName()));
    }
    return out;
}

QList<std::pair<int, int>>
untapRestrictedCards(Server_Game *game, const rules::CardScriptLibrary &library, int activePlayerId)
{
    QList<std::pair<int, int>> out;
    if (!game->getAutomateCardEffects()) {
        return out;
    }
    auto *active = qobject_cast<Server_Player *>(game->getPlayers().value(activePlayerId, nullptr));
    Server_CardZone *activeTable =
        (active && !active->getConceded()) ? active->getZones().value(ZoneNames::TABLE) : nullptr;
    if (!activeTable) {
        return out;
    }
    serverrules::BoardEvalScope evalScope(game, library);
    for (Server_AbstractPlayer *each : game->getPlayers()) {
        auto *holderPlayer = qobject_cast<Server_Player *>(each);
        Server_CardZone *table =
            (holderPlayer && !holderPlayer->getConceded()) ? holderPlayer->getZones().value(ZoneNames::TABLE) : nullptr;
        for (const Server_Card *holder : table ? table->getCards() : QList<Server_Card *>()) {
            if (holder->getFaceDown() || holder->isOfferedTrigger()) {
                continue;
            }
            const rules::CardFace *printed = serverrules::printedFaceOf(library, holder);
            if (!printed || printed->replacements.isEmpty()) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, holder);
            for (const rules::ScriptAbility &line : face ? face->replacements : QList<rules::ScriptAbility>()) {
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, line);
                if (spec.kind != rules::ReplacementSpec::UntapPrevention) {
                    continue;
                }
                if (spec.untapBlock.hasPresent) {
                    int present = 0;
                    for (Server_AbstractPlayer *other : game->getPlayers()) {
                        auto *player = qobject_cast<Server_Player *>(other);
                        Server_CardZone *zone =
                            (player && !player->getConceded()) ? player->getZones().value(ZoneNames::TABLE) : nullptr;
                        for (const Server_Card *card : zone ? zone->getCards() : QList<Server_Card *>()) {
                            if (card->getFaceDown() || card->isOfferedTrigger()) {
                                continue;
                            }
                            const rules::CardFacts facts =
                                serverrules::factsOf(library, card, player == holderPlayer, card == holder,
                                                     holder->getParentCard() == card, holder);
                            present += spec.untapBlock.present.matches(facts) == rules::Match::Yes ? 1 : 0;
                        }
                    }
                    if (!inBound(spec.untapBlock.presentOp, present, spec.untapBlock.presentN)) {
                        continue;
                    }
                }
                for (const Server_Card *card : activeTable->getCards()) {
                    if (!card->getTapped() || card->getFaceDown() || card->isOfferedTrigger()) {
                        continue;
                    }
                    const rules::CardFacts facts = serverrules::factsOf(
                        library, card, holderPlayer == active, card == holder, holder->getParentCard() == card, holder);
                    const std::pair<int, int> entry{activePlayerId, card->getId()};
                    if (spec.untapBlock.validCard.matches(facts) == rules::Match::Yes && !out.contains(entry)) {
                        out.append(entry);
                    }
                }
            }
        }
    }
    // C4: an Effect's `Event$ Untap | ValidCard$ <selector>.IsRemembered` line holds the cards it remembers.
    for (const serverrules::EffectReplacementSource &effect : serverrules::effectReplacementSources(game, library)) {
        for (int i = 0; i < effect.lines.size(); ++i) {
            rules::ReplacementSpec::UntapBlock block;
            if (effect.lines[i].api != QLatin1String("Untap") ||
                !rules::ReplacementSpec::parseEffectUntapBlock(effect.lines[i], block)) {
                continue;
            }
            // `Player.Activator`: the step of the effect's controller; `You`: the one of the card's controller, which
            // is whoever's table is scanned.
            if (block.activator && (!effect.controller || effect.controller->getPlayerId() != activePlayerId)) {
                continue;
            }
            for (const Server_Card *card : activeTable->getCards()) {
                if (!card->getTapped() || card->getFaceDown() || card->isOfferedTrigger() ||
                    (block.rememberedCards && !effect.remembered.contains(card))) {
                    continue;
                }
                rules::CardFacts facts = serverrules::factsOf(library, card, effect.controller == active, false, false);
                if (block.rememberedCards) {
                    facts.rememberedKnown = true;
                    facts.isRemembered = true;
                }
                const std::pair<int, int> entry{activePlayerId, card->getId()};
                if (block.validCard.matches(facts) == rules::Match::Yes && !out.contains(entry)) {
                    out.append(entry);
                }
            }
        }
    }
    return out;
}

TriggerEvent damageEvent(const rules::CardScriptLibrary &library,
                         Server_Card *source,
                         int sourceController,
                         Server_Player *victim,
                         Server_Card *victimCard,
                         bool combat,
                         bool sourceAttacking,
                         int amount)
{
    Server_Game *game = victim ? victim->getGame() : nullptr;
    if (!game && source && source->getZone() && source->getZone()->getPlayer()) {
        game = source->getZone()->getPlayer()->getGame();
    }
    std::optional<serverrules::BoardEvalScope> evalScope;
    if (game) {
        evalScope.emplace(game, library);
    }
    TriggerEvent event;
    event.kind = rules::TriggerSpec::Event::DamageDone;
    event.eventAmount = amount;
    event.subject = source;
    event.damageSourceZoneChanges = source->getZoneChanges();
    event.name = source->getName();
    event.activeFace = source->getActiveFace();
    event.providerId = source->getProviderId();
    event.faceDown = source->getFaceDown();
    event.controllerId = sourceController;
    event.facts = serverrules::factsOf(library, source, true, true);
    event.facts.attacking = sourceAttacking;
    event.damagedPlayerId = victim->getPlayerId();
    event.combatDamage = combat;
    if (victimCard) {
        event.damagedCard = victimCard;
        event.damagedZoneChanges = victimCard->getZoneChanges();
        event.damagedFacts = serverrules::factsOf(library, victimCard, false);
    } else {
        event.damageToPlayer = true;
    }
    return event;
}

void applyTriggeredTargetFacts(rules::CardFacts &facts, const Server_Card *offer, int controllerId)
{
    if (offer && offer->isOfferedTrigger() && offer->getOfferedEvent().damagedPlayer >= 0) {
        facts.triggeredTargetKnown = true;
        facts.controlledByTriggeredTarget = offer->getOfferedEvent().damagedPlayer == controllerId;
    }
    if (offer && offer->isOfferedTrigger() && offer->getOfferedEvent().defendingPlayer >= 0) {
        facts.triggeredDefenderKnown = true;
        facts.controlledByTriggeredDefender = offer->getOfferedEvent().defendingPlayer == controllerId;
    }
    if (offer && offer->isOfferedTrigger() && offer->getOfferedEvent().player >= 0) {
        facts.triggeredPlayerKnown = true;
        facts.controlledByTriggeredPlayer = offer->getOfferedEvent().player == controllerId;
    }
    // A reflexive trigger (`ImmediateTrigger`) carries the players of the trigger that spawned it: `Spawner>...`.
    if (offer && offer->isOfferedTrigger() && offer->getOfferedTrigger() == rules::kImmediateTriggerOffer) {
        const TriggerEventRecord &event = offer->getOfferedEvent();
        if (event.damagedPlayer >= 0) {
            facts.spawnerTargetKnown = true;
            facts.controlledBySpawnerTarget = event.damagedPlayer == controllerId;
        }
        if (event.defendingPlayer >= 0) {
            facts.spawnerDefenderKnown = true;
            facts.controlledBySpawnerDefender = event.defendingPlayer == controllerId;
        }
        if (event.player >= 0) {
            facts.spawnerPlayerKnown = true;
            facts.controlledBySpawnerPlayer = event.player == controllerId;
        }
    }
}

QList<QPair<int, int>> offerDamage(Server_Game *game, QList<TriggerEvent> events, GameEventStorage &ges)
{
    QList<QPair<int, int>> created;
    if (events.isEmpty() || !game->getAutomateCardEffects()) {
        return created;
    }
    // A face-down source is not a card the watchers can name. One that was granted triggers still has its own.
    const auto unnamed = [game](const TriggerEvent &e) {
        const auto *source = qobject_cast<const Server_Card *>(e.subject.data());
        return e.faceDown && !(source && std::any_of(game->getEotBuffs().cbegin(), game->getEotBuffs().cend(),
                                                     [&e, source](const EndOfTurnBuff &buff) {
                                                         return !buff.addTriggers.isEmpty() &&
                                                                buff.targetPlayerId == e.controllerId &&
                                                                buff.targetCardId == source->getId();
                                                     }));
    };
    events.erase(std::remove_if(events.begin(), events.end(), unnamed), events.end());
    for (TriggerEvent &event : events) {
        event.damageBatch = 1; // one simultaneous deal
    }
    ::offerTriggers(game, events, ges, &created);
    return created;
}

void refreshOfferGroupText(Server_AbstractPlayer *owner, Server_Card *offer, GameEventStorage &ges)
{
    static const QRegularExpression countSuffix(QStringLiteral(" x\\d+$"));
    QString text = offer->getAnnotation();
    text.remove(countSuffix);
    if (offer->getOfferCount() > 1) {
        const QString suffix = QStringLiteral(" x%1").arg(offer->getOfferCount());
        text = text.left(MAX_TEXT_LENGTH - suffix.size()) + suffix;
    }
    if (text != offer->getAnnotation()) {
        owner->setCardAttrHelper(ges, owner->getPlayerId(), ZoneNames::STACK, offer->getId(), AttrAnnotation, text);
    }
}

void withdrawOffers(Server_Game *game, const QList<QPair<int, int>> &offers, GameEventStorage &ges, bool keepUse)
{
    for (const auto &offer : offers) {
        auto *owner = qobject_cast<Server_Player *>(game->getPlayers().value(offer.first));
        Server_CardZone *stack = owner ? owner->getZones().value(ZoneNames::STACK) : nullptr;
        Server_Card *card = stack ? stack->getCard(offer.second) : nullptr;
        if (!card || !card->isOfferedTrigger()) {
            continue; // resolved or declined already
        }
        if (!keepUse && card->isActivationCounted()) {
            // ACTIVATION-LIMIT: an offer that never resolved or was undone did not happen, so its use goes back.
            Server_Card *source = card->getOfferedTriggerSource();
            const int key = card->getOfferedTrigger() == rules::kGrantedTriggerOffer
                                ? grantedActivationKey(card->getName(), card->getOfferedTriggerSvar())
                                : rules::TriggerSpec::activationKey(card->getOfferedTrigger());
            if (source && source->getActivationCount(key, card->getActivationCountedEpoch()) > 0) {
                source->addActivation(key, card->getActivationCountedEpoch(), -1);
            }
            // G1a: every other member of a grouped offer counted a use on its own watcher too.
            for (const OfferedMember &member : card->getOfferedQueue()) {
                auto *other = qobject_cast<Server_Card *>(member.source.data());
                if (other && other->getActivationCount(key, card->getActivationCountedEpoch()) > 0) {
                    other->addActivation(key, card->getActivationCountedEpoch(), -1);
                }
            }
            if (!source && !card->getActivationCountedEffectKey().isEmpty()) {
                game->removeEffectOffer(card->getActivationCountedEffectKey(), card->getActivationCountedEpoch());
            }
        }
        const int offerId = card->getId();
        CardToMove move;
        move.set_card_id(offerId);
        mutators::moveCard(owner, ges, stack, {&move}, owner->getZones().value(ZoneNames::GRAVE), 0, 0);
        owner->releaseOfferId(offerId);
    }
}

bool tooManyUnchecked(int unchecked, int considered)
{
    return unchecked > 0 && unchecked * 4 > considered;
}

QString uncheckedLabel(const QString &name)
{
    return QStringLiteral("%1 (not checked)").arg(name);
}

QString uncheckedNote(int unchecked)
{
    if (unchecked <= 0) {
        return {};
    }
    return unchecked == 1
               ? QStringLiteral(
                     " (1 card the server can't check is listed as \"not checked\"; choose it only if it fits)")
               : QStringLiteral(
                     " (%1 cards the server can't check are listed as \"not checked\"; choose them only if they fit)")
                     .arg(unchecked);
}

namespace
{

struct DrawLine
{
    int index = 0;
    int numCards = 2;
    int loseLife = 0;
    bool notFirstInDrawStep = false;
    bool hellbent = false;
    int rankClass = 0;
    QString kind;
    const Server_Card *holder = nullptr;
};

enum class DrawOrderFailure
{
    None,
    Choice,
    Unknown,
    TooMany
};

struct SingleStepState
{
    bool settled = false;
    int draws = 0;
    int loseLife = 0;
    int handSize = 0;
    int librarySize = 0;
    int drawnInDrawStep = 0;
    DrawOrderFailure failure = DrawOrderFailure::None;
    const Server_Card *failedCard = nullptr;
};

bool drawPhaseMatches(const QString &activePhases, int activePhase)
{
    static const QHash<QString, int> phaseIds = {
        {QStringLiteral("untap"), 0},
        {QStringLiteral("upkeep"), 1},
        {QStringLiteral("draw"), 2},
        {QStringLiteral("main1"), 3},
        {QStringLiteral("begincombat"), 4},
        {QStringLiteral("declareattackers"), 5},
        {QStringLiteral("declareblockers"), 6},
        {QStringLiteral("combatdamage"), 7},
        {QStringLiteral("endcombat"), 8},
        {QStringLiteral("main2"), 9},
        {QStringLiteral("end"), 10},
    };
    for (const QString &raw : activePhases.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
        const QString token = raw.trimmed().toLower();
        if (!phaseIds.contains(token) || phaseIds.value(token) == activePhase) {
            return true;
        }
    }
    return false;
}

bool drawLineIsLibraryEmptyCheck(const rules::ScriptAbility &line)
{
    return line.param(QStringLiteral("PresentZone")).trimmed() == QLatin1String("Library") &&
           line.param(QStringLiteral("PresentCompare")).trimmed() == QLatin1String("EQ0") &&
           line.param(QStringLiteral("IsPresent")).trimmed() == QLatin1String("Card.YouOwn");
}

bool drawLineMayApply(const Server_Game *game,
                      const rules::ScriptAbility &line,
                      const Server_Player *holder,
                      const Server_Player *drawer,
                      int count,
                      bool hasDrawReplacers,
                      const DrawCheckContext &ctx,
                      int drawerHandSize,
                      int drawerLibrarySize,
                      bool &deferredDrawerEmptyLib)
{
    deferredDrawerEmptyLib = false;
    if (line.api != QLatin1String("Draw") && line.api != QLatin1String("DrawCards")) {
        return false;
    }
    if (line.has(QStringLiteral("ActiveZones"))) {
        const QString zones = line.param(QStringLiteral("ActiveZones")).trimmed();
        if (!zones.contains(QLatin1String("Battlefield")) && !zones.contains(QLatin1String("Command"))) {
            return false;
        }
    }
    if (line.param(QStringLiteral("Number")).trimmed() == QLatin1String("GE2") && count < 2 && !hasDrawReplacers) {
        return false;
    }
    if (line.has(QStringLiteral("ValidCause"))) {
        const QString cause = line.param(QStringLiteral("ValidCause")).trimmed();
        if (cause.contains(QLatin1String("Cycling"), Qt::CaseInsensitive) && !ctx.isCycling) {
            return false;
        }
    }
    if (line.has(QStringLiteral("ActivePhases")) &&
        !drawPhaseMatches(line.param(QStringLiteral("ActivePhases")), game->getActivePhase())) {
        return false;
    }
    if (line.param(QStringLiteral("PlayerTurn")).trimmed() == QLatin1String("True") && holder &&
        game->getActivePlayer() != holder->getPlayerId()) {
        return false;
    }
    const QString validPlayer = line.param(QStringLiteral("ValidPlayer")).trimmed();
    const bool holderIsDrawer = holder == drawer;
    if (validPlayer == QLatin1String("You") && !holderIsDrawer) {
        return false;
    }
    if ((validPlayer == QLatin1String("Opponent") || validPlayer == QLatin1String("Player.Opponent")) &&
        holderIsDrawer) {
        return false;
    }
    if (line.param(QStringLiteral("Hellbent")).trimmed() == QLatin1String("True") && holder) {
        const Server_CardZone *hand = holder->getZones().value(ZoneNames::HAND);
        const int handSize = holderIsDrawer ? drawerHandSize : (hand ? int(hand->getCards().size()) : 0);
        if (handSize > 0) {
            return false;
        }
    }
    if (drawLineIsLibraryEmptyCheck(line) && holder) {
        if (holderIsDrawer) {
            if (drawerLibrarySize > 0) {
                deferredDrawerEmptyLib = true;
                return false;
            }
        } else {
            const Server_CardZone *library = holder->getZones().value(ZoneNames::DECK);
            if (library && !library->getCards().isEmpty()) {
                return false;
            }
        }
    }
    return true;
}

SingleStepState solveSingleDraw(const QList<DrawLine> &lines,
                                quint64 allowedMask,
                                int handSize,
                                int librarySize,
                                int drawnInDrawStep,
                                bool inDrawStep,
                                bool drawStepHistoryUncertain,
                                int &budget)
{
    SingleStepState out;
    out.handSize = handSize;
    out.librarySize = librarySize;
    out.drawnInDrawStep = drawnInDrawStep;
    if (budget <= 0) {
        out.failure = DrawOrderFailure::TooMany;
        return out;
    }
    --budget;

    SingleStepState start;
    start.handSize = handSize;
    start.librarySize = librarySize;
    start.drawnInDrawStep = drawnInDrawStep;

    DrawOrderFailure subFailure = DrawOrderFailure::None;
    const Server_Card *subFailedCard = nullptr;

    const auto applies = [&](const SingleStepState &state, const DrawLine &line) {
        if (state.settled || !(allowedMask & (quint64(1) << line.index))) {
            return Applicability::No;
        }
        if (line.notFirstInDrawStep) {
            if (drawStepHistoryUncertain) {
                return Applicability::Unknown;
            }
            if (inDrawStep && state.drawnInDrawStep == 0) {
                return Applicability::No;
            }
        }
        if (line.hellbent && state.handSize > 0) {
            return Applicability::No;
        }
        return Applicability::Yes;
    };

    const auto apply = [&](const SingleStepState &state, const DrawLine &line) {
        SingleStepState next = state;
        next.loseLife = int(std::min<qint64>(100000, qint64(next.loseLife) + line.loseLife));
        const quint64 subMask = allowedMask & ~(quint64(1) << line.index);
        for (int j = 0; j < line.numCards; ++j) {
            const SingleStepState sub =
                solveSingleDraw(lines, subMask, next.handSize, next.librarySize, next.drawnInDrawStep, inDrawStep,
                                drawStepHistoryUncertain, budget);
            if (sub.failure != DrawOrderFailure::None) {
                subFailure = sub.failure;
                subFailedCard = sub.failedCard ? sub.failedCard : line.holder;
                next.failure = sub.failure;
                next.failedCard = subFailedCard;
                break;
            }
            next.draws = int(std::min<qint64>(100000, qint64(next.draws) + sub.draws));
            next.loseLife = int(std::min<qint64>(100000, qint64(next.loseLife) + sub.loseLife));
            next.handSize = sub.handSize;
            next.librarySize = sub.librarySize;
            next.drawnInDrawStep = sub.drawnInDrawStep;
        }
        next.settled = true;
        return next;
    };

    const auto better = [](const SingleStepState &a, const SingleStepState &b) {
        if (a.failure != DrawOrderFailure::None || b.failure != DrawOrderFailure::None) {
            return false;
        }
        return a.draws >= b.draws && a.loseLife <= b.loseLife;
    };

    const auto stateKey = [](const SingleStepState &s) {
        return QStringLiteral("%1:%2:%3:%4:%5:%6:%7")
            .arg(s.settled ? 1 : 0)
            .arg(s.draws)
            .arg(s.loseLife)
            .arg(s.handSize)
            .arg(s.librarySize)
            .arg(s.drawnInDrawStep)
            .arg(int(s.failure));
    };

    const auto lineKind = [](const DrawLine &line) { return line.kind; };

    const OrderResult<SingleStepState> result =
        orderReplacements(start, lines, applies, apply, better, stateKey, lineKind);
    if (subFailure != DrawOrderFailure::None) {
        out.failure = subFailure;
        out.failedCard = subFailedCard;
        return out;
    }
    if (result.kind != OrderResult<SingleStepState>::Kind::Unique) {
        out.failure = result.kind == OrderResult<SingleStepState>::Kind::Choice
                          ? DrawOrderFailure::Choice
                          : (result.kind == OrderResult<SingleStepState>::Kind::TooMany ? DrawOrderFailure::TooMany
                                                                                        : DrawOrderFailure::Unknown);
        out.failedCard = result.unknownLine >= 0 ? lines.value(result.unknownLine).holder
                                                 : (lines.isEmpty() ? nullptr : lines.first().holder);
        return out;
    }
    if (!result.state.settled) {
        out.draws = 1;
        out.loseLife = 0;
        if (out.librarySize > 0) {
            --out.librarySize;
            ++out.handSize;
            ++out.drawnInDrawStep;
        }
        return out;
    }
    return result.state;
}

bool g_drawBodiesTrusted = false;

} // namespace

void setDrawBodiesTrustedForTest(bool trusted)
{
    g_drawBodiesTrusted = trusted;
}

DrawReplacementPlan planDrawReplacement(Server_Game *game,
                                        const rules::CardScriptLibrary &library,
                                        const Server_Player *drawer,
                                        int count,
                                        const DrawCheckContext &ctx,
                                        DrawBodies bodies)
{
    DrawReplacementPlan out;
    if (count <= 0 || !drawer) {
        return out;
    }
    if (!game || !game->getAutomateCardEffects()) {
        out.draws = count;
        return out;
    }

    const Server_CardZone *deck = drawer->getZones().value(ZoneNames::DECK);
    const Server_CardZone *hand = drawer->getZones().value(ZoneNames::HAND);
    const int initialLibrarySize = qMax(0, (deck ? int(deck->getCards().size()) : 0) + ctx.librarySizeDelta);
    const int initialHandSize = qMax(0, (hand ? int(hand->getCards().size()) : 0) + ctx.handSizeDelta);

    // 1. Usable Dredge N in the drawer's public graveyard refuses the draw (CR 702.52a, 702.52b).
    const Server_CardZone *graveyard = drawer->getZones().value(ZoneNames::GRAVE);
    for (const Server_Card *card : graveyard ? graveyard->getCards() : QList<Server_Card *>()) {
        if (card->getFaceDown()) {
            continue;
        }
        const rules::CardFace *face = faceOf(library, card);
        for (const QString &keyword : face ? face->keywords : QStringList()) {
            if (!keyword.startsWith(QLatin1String("Dredge:"))) {
                continue;
            }
            bool ok = false;
            const int n = keyword.mid(7).split(QLatin1Char(' ')).first().toInt(&ok);
            if (!ok || initialLibrarySize >= n) {
                out.refusedBy = card;
                out.gapApi = QStringLiteral("Dredge");
                out.refusalReason = QStringLiteral("%1 may change this draw; draw by hand").arg(card->getName());
                return out;
            }
        }
    }

    // 2. Collect supported DrawAmountLines for the drawer and any unsupported DrawEvent candidates.
    struct Candidate
    {
        const Server_Card *card = nullptr;
        const Server_Player *controller = nullptr;
        rules::ScriptAbility line;
        int lineIndex = -1;
        bool bodyOk = false;   ///< C1-4: a permanent's own supported `ReplaceWith$ <DB$>` body (never an Effect's)
        bool optional = false; ///< C1-7: the line says `Optional$ True`
        std::optional<rules::ReplacementSpec::DrawBody> drawBody; ///< C1-9: the body is itself a draw
        std::optional<rules::ReplacementSpec::RunChain> chain;    ///< C1-9: the body line's own conditions
        bool wholeCount = false; ///< C1-9: `Event$ DrawCards`: the body replaces the whole instruction
    };
    QList<DrawLine> lines;
    QList<Candidate> unsupported;
    // C1-1: with a scope active, no DrawEvent line anywhere means neither scan below finds a candidate.
    bool noDrawReplacement = false;
    if (serverrules::BoardEvalCache *cache = serverrules::activeEvalCache(game, library)) {
        serverrules::ensureReplacementIndex(*cache);
        noDrawReplacement = (cache->replacementEventsMask & rules::ReplacementSpec::DrawEvent) == 0;
    }
    const QList<Server_Player *> players =
        noDrawReplacement ? QList<Server_Player *>() : serverrules::livePlayers(game);
    for (Server_Player *holder : players) {
        const Server_CardZone *table = holder->getZones().value(ZoneNames::TABLE);
        for (const Server_Card *permanent : table ? table->getCards() : QList<Server_Card *>()) {
            if (permanent->getFaceDown() || permanent->getPhasedOut() || permanent->isOfferedTrigger()) {
                continue;
            }
            const rules::CardFace *face = faceOf(library, permanent);
            const QList<rules::ScriptAbility> faceLines = face ? face->replacements : QList<rules::ScriptAbility>();
            for (int lineIndex = 0; lineIndex < faceLines.size(); ++lineIndex) {
                const rules::ScriptAbility &r = faceLines.at(lineIndex);
                const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*face, r);
                if (!(spec.events & rules::ReplacementSpec::DrawEvent) || spec.kind == rules::ReplacementSpec::Inert) {
                    continue;
                }
                // CR 614.5: a line already applied to this event gets no second opportunity.
                if (ctx.usedReplacements.contains({permanent, permanent->getZoneChanges(), lineIndex})) {
                    continue;
                }
                if (spec.kind == rules::ReplacementSpec::DrawAmountLine) {
                    if (holder == drawer) {
                        const auto &da = spec.drawAmount;
                        lines.append({int(lines.size()), da.numCards, da.loseLife, da.notFirstInDrawStep, da.hellbent,
                                      0,
                                      QStringLiteral("%1:%2:%3:%4")
                                          .arg(da.numCards)
                                          .arg(da.loseLife)
                                          .arg(da.notFirstInDrawStep ? 1 : 0)
                                          .arg(da.hellbent ? 1 : 0),
                                      permanent});
                    }
                } else {
                    const bool bodyOk = bodies == DrawBodies::Allow && spec.runChain &&
                                        (g_drawBodiesTrusted || spec.bodySupported(*face));
                    Candidate cand{permanent, holder, r, lineIndex, bodyOk, bodyOk && spec.runChain->optional};
                    if (bodyOk) {
                        cand.chain = spec.runChain;
                        cand.wholeCount = r.api == QLatin1String("DrawCards");
                        if (spec.runChain->body.api == QLatin1String("Draw")) {
                            cand.drawBody = rules::ReplacementSpec::parseDrawBody(*face, spec.runChain->body);
                            cand.bodyOk = cand.drawBody.has_value();
                        }
                    }
                    unsupported.append(cand);
                }
            }
        }
    }
    for (const serverrules::EffectReplacementSource &source :
         noDrawReplacement ? QList<serverrules::EffectReplacementSource>()
                           : serverrules::effectReplacementSources(game, library)) {
        for (const rules::ScriptAbility &r : source.lines) {
            const rules::ReplacementSpec spec = rules::cachedReplacementSpec(*source.face, r);
            if ((spec.events & rules::ReplacementSpec::DrawEvent) && spec.kind != rules::ReplacementSpec::Inert) {
                unsupported.append({source.card, source.controller, r});
            }
        }
    }

    QList<Candidate> deferredEmptyLibrary;
    QList<Candidate> bodyLines; // C1-4: body lines that apply to every draw
    for (const Candidate &c : unsupported) {
        bool deferred = false;
        if (drawLineMayApply(game, c.line, c.controller, drawer, count, !lines.isEmpty(), ctx, initialHandSize,
                             initialLibrarySize, deferred)) {
            if (c.bodyOk) {
                // C1-9: `Number$ GE2` is a minimum on the whole instruction's original count.
                if (c.chain && c.chain->number == QLatin1String("GE2") && count < 2) {
                    continue;
                }
                // C1-9: "one or fewer cards in hand" is read for the line's controller as the draw happens.
                if (c.chain && c.chain->handMax >= 0) {
                    const Server_CardZone *holderHand = c.controller->getZones().value(ZoneNames::HAND);
                    const bool holderIsDrawer = c.controller == drawer;
                    if (holderIsDrawer && ctx.assumeUnknownHand) {
                        out.refusedBy = c.card;
                        out.gapApi = c.line.api;
                        out.refusalReason =
                            QStringLiteral("%1 may change this draw; draw by hand").arg(c.card->getName());
                        return out;
                    }
                    const int heldCards =
                        holderIsDrawer ? initialHandSize : (holderHand ? int(holderHand->getCards().size()) : 0);
                    if (heldCards > c.chain->handMax) {
                        continue; // the condition fails: the line does not apply to this draw
                    }
                }
                bodyLines.append(c);
                continue;
            }
            out.refusedBy = c.card;
            out.gapApi = c.line.api;
            out.refusalReason = QStringLiteral("%1 may change this draw; draw by hand").arg(c.card->getName());
            return out;
        }
        if (deferred) {
            deferredEmptyLibrary.append(c);
        }
    }

    // C1-4: a second body line, or a body beside a DrawAmountLine, leaves the order to the drawing player.
    const auto refuseBody = [&](const Candidate &c) {
        out.refusedBy = c.card;
        out.gapApi = c.line.api;
        out.refusalReason = QStringLiteral("%1 may change this draw; draw by hand").arg(c.card->getName());
    };
    if (bodyLines.size() > 1 || (!bodyLines.isEmpty() && (!lines.isEmpty() || !deferredEmptyLibrary.isEmpty()))) {
        refuseBody(bodyLines.first());
        return out;
    }
    if (!bodyLines.isEmpty()) {
        const Candidate &c = bodyLines.first();
        // C1-9: the first card a player draws in their own draw step is not replaced. When earlier draws may already
        // have been the first one, which card that is cannot be told: refuse (the same history DrawAmountLine reads).
        bool skipFirst = false;
        if (c.chain && c.chain->notFirstInDrawStep && game->getActivePlayer() == drawer->getPlayerId() &&
            game->getActivePhase() == 2) {
            const auto history = game->getTurnHistory();
            const int drawnBefore =
                (history ? history->drawn.value(drawer->getPlayerId(), 0) : 0) + ctx.drawnThisTurnDelta;
            if (drawnBefore > 0 || ctx.assumeUnknownDrawStep || c.wholeCount) {
                refuseBody(c);
                return out;
            }
            skipFirst = true;
        }
        if (!c.drawBody) {
            // `Event$ DrawCards` replaces the whole instruction: one body run that stands for all @c count cards.
            const int step = c.wholeCount ? std::max(1, count) : 1;
            for (int i = 0; i < count; i += step) {
                if (skipFirst && i == 0) {
                    out.outcomes.append({1, nullptr, nullptr, -1});
                    continue;
                }
                out.outcomes.append({0, c.card, c.controller, c.lineIndex, c.optional, nullptr, step});
            }
            out.draws = skipFirst ? 1 : 0;
            return out;
        }
        // C1-9: a body that draws is planned again for each new drawer with this line used up (CR 614.5), so the
        // permanents that replace each other's draws finish; a draw that another body changes stays manual.
        constexpr int kMaxBodyDepth = 4;
        if (ctx.bodyDepth >= kMaxBodyDepth) {
            refuseBody(c);
            return out;
        }
        QHash<const Server_Player *, int> extraDrawn;
        int totalDrawn = 0;
        const auto drawFor = [&](const Server_Player *who, int amount) {
            DrawCheckContext nested;
            nested.isCycling = ctx.isCycling;
            nested.bodyDepth = ctx.bodyDepth + 1;
            nested.usedReplacements = ctx.usedReplacements;
            nested.usedReplacements.insert({c.card, c.card->getZoneChanges(), c.lineIndex});
            const int extra = extraDrawn.value(who);
            const bool same = who == drawer;
            nested.handSizeDelta = (same ? ctx.handSizeDelta : 0) + extra;
            nested.librarySizeDelta = (same ? ctx.librarySizeDelta : 0) - extra;
            nested.drawnThisTurnDelta = (same ? ctx.drawnThisTurnDelta : 0) + extra;
            nested.assumeUnknownDrawStep = ctx.assumeUnknownDrawStep || !same;
            nested.assumeUnknownHand = ctx.assumeUnknownHand || !same;
            const DrawReplacementPlan sub = planDrawReplacement(game, library, who, amount, nested, bodies);
            const auto fail = [&](const Server_Card *by, const QString &why) {
                out = DrawReplacementPlan();
                out.refusedBy = by ? by : c.card;
                out.gapApi = c.line.api;
                out.refusalReason = why;
                return false;
            };
            if (sub.refusedBy) {
                return fail(sub.refusedBy, sub.refusalReason);
            }
            if (sub.loseLife > 0) {
                return fail(c.card, QStringLiteral("%1 may change this draw; draw by hand").arg(c.card->getName()));
            }
            const auto add = [&](int draws, const Server_Player *owner) {
                out.outcomes.append({draws, nullptr, nullptr, -1, false, owner == drawer ? nullptr : owner});
                totalDrawn += draws;
                extraDrawn[owner] += draws;
            };
            if (sub.outcomes.isEmpty()) {
                add(sub.draws, who);
                return true;
            }
            for (const DrawOutcome &o : sub.outcomes) {
                if (o.body) {
                    return fail(o.body, QStringLiteral("%1 may change this draw; draw by hand").arg(o.body->getName()));
                }
                add(o.draws, o.drawer ? o.drawer : who); // a nested body may have handed the draw on again
            }
            return true;
        };
        const int replaced = c.wholeCount ? count : 1;
        for (int i = 0; i < count; i += replaced) {
            if (skipFirst && i == 0) {
                out.outcomes.append({1, nullptr, nullptr, -1});
                ++totalDrawn;
                extraDrawn[drawer] += 1;
                continue;
            }
            const int amount = c.drawBody->plusReplaced ? replaced + c.drawBody->numCards : c.drawBody->numCards;
            for (const bool replacedPlayer : c.drawBody->order) {
                if (!drawFor(replacedPlayer ? drawer : c.controller, amount)) {
                    return out;
                }
            }
        }
        out.draws = totalDrawn;
        return out;
    }

    int totalDraws = count;
    int totalLoseLife = 0;
    if (!lines.isEmpty()) {
        if (lines.size() > 60) {
            out.refusedBy = lines.first().holder;
            out.gapApi = QStringLiteral("Draw");
            out.refusalReason = QStringLiteral("%1 and too many other draw replacements apply; draw by hand")
                                    .arg(lines.first().holder->getName());
            return out;
        }
        const bool inDrawStep = game->getActivePlayer() == drawer->getPlayerId() && game->getActivePhase() == 2;
        const auto history = game->getTurnHistory();
        const int initialTurnDrawn =
            (history ? history->drawn.value(drawer->getPlayerId(), 0) : 0) + ctx.drawnThisTurnDelta;
        const bool drawStepHistoryUncertain = inDrawStep && (initialTurnDrawn > 0 || ctx.assumeUnknownDrawStep);
        bool hasHellbent = false;
        bool hasNotFirst = false;
        for (const DrawLine &line : lines) {
            hasHellbent = hasHellbent || line.hellbent;
            hasNotFirst = hasNotFirst || line.notFirstInDrawStep;
        }

        const quint64 allMask = (quint64(1) << lines.size()) - 1;
        int handSize = initialHandSize;
        int librarySize = initialLibrarySize;
        int drawnInDrawStep = drawStepHistoryUncertain ? 1 : 0;
        int budget = 4096;
        totalDraws = 0;

        for (int i = 0; i < count; ++i) {
            const bool handSettled = handSize > 0 || !hasHellbent || librarySize == 0;
            const bool drawStepSettled =
                !inDrawStep || !hasNotFirst || (!drawStepHistoryUncertain && drawnInDrawStep >= 1) || librarySize == 0;
            const SingleStepState step = solveSingleDraw(lines, allMask, handSize, librarySize, drawnInDrawStep,
                                                         inDrawStep, drawStepHistoryUncertain, budget);
            if (step.failure != DrawOrderFailure::None) {
                const Server_Card *card = step.failedCard ? step.failedCard : lines.first().holder;
                out.refusedBy = card;
                out.gapApi = QStringLiteral("Draw");
                out.refusalReason =
                    step.failure == DrawOrderFailure::Choice
                        ? QStringLiteral("%1 and another draw replacement apply; choose their order and draw by hand")
                              .arg(card->getName())
                        : QStringLiteral("%1 may change this draw; draw by hand").arg(card->getName());
                return out;
            }
            if (handSettled && drawStepSettled) {
                const int remaining = count - i;
                totalDraws = int(std::min<qint64>(100000, qint64(totalDraws) + qint64(remaining) * step.draws));
                totalLoseLife =
                    int(std::min<qint64>(100000, qint64(totalLoseLife) + qint64(remaining) * step.loseLife));
                break;
            }
            totalDraws = int(std::min<qint64>(100000, qint64(totalDraws) + step.draws));
            totalLoseLife = int(std::min<qint64>(100000, qint64(totalLoseLife) + step.loseLife));
            handSize = step.handSize;
            librarySize = step.librarySize;
            drawnInDrawStep = step.drawnInDrawStep;
        }
    }

    // 3. Empty-library draw replacements (Laboratory Maniac) apply if the library runs out before the last draw.
    if (!deferredEmptyLibrary.isEmpty() && totalDraws > initialLibrarySize) {
        const Candidate &c = deferredEmptyLibrary.first();
        // C1-4: one body line draws what the library holds, then runs once. Life lost may belong to a replaced draw.
        if (deferredEmptyLibrary.size() == 1 && c.bodyOk && !c.drawBody && totalLoseLife == 0) {
            if (initialLibrarySize > 0) {
                out.outcomes.append({initialLibrarySize, nullptr, nullptr, -1});
            }
            out.outcomes.append({0, c.card, c.controller, c.lineIndex});
            out.draws = initialLibrarySize;
            return out;
        }
        out.refusedBy = c.card;
        out.gapApi = c.line.api;
        out.refusalReason = QStringLiteral("%1 may change this draw; draw by hand").arg(c.card->getName());
        return out;
    }

    // 4. Blood Scrivener life loss cannot automate if an unsupported life-loss replacement is present.
    if (totalLoseLife > 0) {
        if (const Server_Card *lifeReplacer =
                blockingReplacer(library, players, rules::ReplacementSpec::LifeLossEvent)) {
            out.refusedBy = lifeReplacer;
            out.gapApi = QStringLiteral("LoseLife");
            out.refusalReason =
                QStringLiteral("%1 changes how life is lost from this draw; draw by hand").arg(lifeReplacer->getName());
            return out;
        }
    }

    out.draws = totalDraws;
    out.loseLife = totalLoseLife;
    return out;
}

} // namespace effectsupport
