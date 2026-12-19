#include "server_trigger_offers.h"

#include "../server.h"
#include "../server_room.h"
#include "effect_support.h"
#include "server_card.h"
#include "server_cardzone.h"
#include "server_combat.h"
#include "server_effect_statics.h"
#include "server_eval_cache.h"
#include "server_game.h"
#include "server_gap_recorder.h"
#include "server_granted_abilities.h"
#include "server_lost_abilities.h"
#include "server_player.h"
#include "server_prompt.h"
#include "server_rules_support.h"

#include <QHash>
#include <QSet>
#include <algorithm>
#include <libcockatrice/protocol/pb/command_set_designation.pb.h>
#include <libcockatrice/protocol/pb/event_game_log_notice.pb.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/effect_registry.h>
#include <libcockatrice/rules/effects/effect_static.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/optional_attack_cost.h>
#include <libcockatrice/rules/panharmonicon_static.h>
#include <libcockatrice/rules/parsed_specs.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/trigger_mode.h>
#include <libcockatrice/utility/string_limits.h>
#include <libcockatrice/utility/zone_names.h>

namespace
{

/// One card's triggers, checked once per offerTriggers() call however many events and copies there are.
struct Prepared
{
    const rules::CardFace *face = nullptr;
    QList<rules::TriggerSpec> specs; ///< parallel to face->triggers; empty when the face is vetoed or has no script
};

/// A card that may have a trigger set off: a face-up permanent on a battlefield, or one that left it during this
/// command (its last-known self, which is what "when a creature dies" sees: Blood Artist in a wipe).
struct Watcher
{
    QPointer<Server_Card> card; ///< null for a leaver
    int leaverEvent = -1;       ///< index into the events for a leaver
    QString name;
    QString providerId;
    QString activeFace; ///< the face of a transforming or modal card that was up
    Server_Player *controller = nullptr;
    int leaverCard = -1; ///< ChangesZoneAll leaver: index into the event's batch
    // FX-S3: a watcher that stands for a resolved Effect with triggers (no card of its own; the name is its source's).
    int effectId = -1;
    QStringList effectSvars; ///< the trigger SVars of the source face, parallel to effectPrep.specs
    Prepared effectPrep;
    // ANIM-TRIG: a watcher for a trigger an Animate granted to this permanent (effectPrep holds the granter's trigger
    // lines). Judged like a printed trigger of the permanent: "Self" is the permanent.
    bool granted = false;
    QStringList grantSvars; ///< the trigger SVars of the granting face, parallel to effectPrep.specs
    QString grantName;      ///< the granting card, whose face holds the SVars
    QString grantProviderId;
    /// The zone the card sits in. A printed trigger names the zones it watches from (`TriggerZones$`); battlefield by
    /// default.
    QString zone = ZoneNames::TABLE;
    bool printedLost = false;
    bool lossUnknown = false;
};

struct Candidate
{
    int event;
    int watcher;
    int trigger;
    int rank;        ///< seat distance from the active player
    int ward = -1;   ///< a Ward trigger (TARGET-KW): the ordinal of the Ward keyword; trigger is unused
    int amount = -1; ///< DamageDealtOnce total or AttackersDeclared matched attackers; -1 keeps the event's own
    /// Defined$ TriggeredCards: indices into the batch event's event.batch this trigger's own ValidCards$ matched
    /// (watcher-relative, computed once alongside the match). Empty for every trigger but a ChangesZoneAll one.
    QList<int> matchedBatch;
    /// AttackersDeclared: the distinct players this watcher's controller attacked (PlayerCountPropertyYou$
    /// OpponentsAttackedThisCombat); -1 outside that event.
    int opponentsAttacked = -1;
    /// AttackersDeclared: the declaration's attackers as this watcher sees them (TriggerObjectsAttackers$Valid);
    /// unset outside that event.
    std::optional<QList<rules::CardFacts>> attackers;
};

/// The name CARDNAME and NICKNAME stand for in an offer's text: the face that is up (a transformed or modal card's
/// back face), not the card's front name. The token itself keeps the card's name, which clients look it up by.
QString textNameOf(const Watcher &watcher, const rules::CardFace *face)
{
    if (!watcher.activeFace.isEmpty() && !watcher.granted && watcher.effectId < 0 && face && !face->name.isEmpty()) {
        return face->name;
    }
    return watcher.name;
}

QString annotationFor(const rules::ScriptAbility &trigger, const QString &name, rules::TriggerSpec::Event kind)
{
    QString text = trigger.param(QStringLiteral("TriggerDescription")).trimmed();
    text.replace(QLatin1String("CARDNAME"), name);
    text.replace(QLatin1String("NICKNAME"), name);
    if (text.isEmpty()) {
        const rules::TriggerEventRule *rule = rules::TriggerModeRegistry::instance().ruleFor(kind);
        text = rule ? rule->defaultText : QStringLiteral("When a permanent enters.");
    }
    text = QStringLiteral("Trigger: %1 Resolve to run it, or move it away to decline.").arg(text);
    return text.left(MAX_TEXT_LENGTH);
}

/// TRIG-CTX: the record an ordinary trigger offer carries about @p event (see TriggerEventRecord). @p matchedBatch
/// is this trigger's own ValidCards$ matches within event.batch (ChangesZoneAll only; see Candidate::matchedBatch).
TriggerEventRecord eventRecordFor(const TriggerEvent &event,
                                  const QList<int> &matchedBatch = {},
                                  int opponentsAttacked = -1,
                                  const std::optional<QList<rules::CardFacts>> &attackers = std::nullopt)
{
    TriggerEventRecord record;
    record.player = event.controllerId;
    record.cmc = event.eventCmc;
    record.owner = event.ownerId;
    record.amount = event.eventAmount;
    record.opponentsAttacked = opponentsAttacked;
    record.attackers = attackers;
    // PLAYER-SUBJECTS S2: each Triggered* player name reads its own field, filled only where the mode supplies it
    // (the rules-side TriggerScope says where; see rules::triggerScopeFor).
    const rules::TriggerScope scope = rules::triggerScopeFor(event.kind);
    if (scope.hasTriggeredActivator) {
        record.activator = event.controllerId;
    }
    if (scope.hasTriggeredCardController) {
        record.cardController = event.controllerId;
    }
    if (scope.hasTriggeredDefendingPlayer) {
        record.defendingPlayer = event.defenderPlayerId;
    }
    if (scope.hasTriggeredTarget && event.kind == rules::TriggerSpec::Event::DamageDone && event.damageToPlayer) {
        record.damagedPlayer = event.damagedPlayerId;
    }
    if (scope.hasTriggeredTargetCard && event.kind == rules::TriggerSpec::Event::DamageDone && !event.damageToPlayer) {
        auto *damaged = qobject_cast<Server_Card *>(event.damagedCard.data());
        record.damagedCard = damaged;
        record.damagedCardZoneChanges = damaged ? damaged->getZoneChanges() : -1;
    }
    if (event.kind == rules::TriggerSpec::Event::Attached) {
        // Attached: TriggeredTarget names the host (TriggeredTargetController its controller), TriggeredCard the
        // attachment.
        auto *host = qobject_cast<Server_Card *>(event.attachedTo.data());
        record.damagedPlayer = event.attachedToControllerId;
        record.damagedCard = host;
        record.damagedCardZoneChanges = host ? host->getZoneChanges() : -1;
    }
    if (scope.hasTriggeredAttackerController) {
        // Blocks: the subject is the blocker, so the attacker's controller is the other party.
        record.attackerController =
            event.kind == rules::TriggerSpec::Event::Blocks ? event.blockerControllerId : event.controllerId;
    }
    if (scope.hasTriggeredCardFacts) {
        // EVENT-CARD-AMOUNTS: the card as it was when the event happened.
        const rules::CardFacts &seen =
            event.kind == rules::TriggerSpec::Event::SpellCast ? event.spell.card : event.facts;
        if (seen.typesKnown || seen.powerKnown || seen.cmcKnown) {
            record.cardLki = seen;
            record.cardLkiController = event.controllerId;
        }
    }
    if (scope.hasTriggeredCard) {
        record.card = qobject_cast<Server_Card *>(event.subject.data()); // Defined$ TriggeredCard
        record.cardZoneChanges = event.subjectZoneChanges;
    }
    if (event.kind == rules::TriggerSpec::Event::DamageDone) {
        record.damageSource = qobject_cast<Server_Card *>(event.subject.data()); // Defined$ TriggeredSource
        record.damageSourceZoneChanges = event.damageSourceZoneChanges;
    }
    if (scope.hasTriggeredSourceController) {
        record.damageSourceController =
            event.kind == rules::TriggerSpec::Event::BecomesTarget ? event.sourceControllerId : event.controllerId;
    }
    if (event.kind == rules::TriggerSpec::Event::BecomesTarget && scope.hasTriggeredTargetCard &&
        !event.playerSubject) {
        // The targeted permanent: Defined$ TriggeredTarget names it (the record's damagedCard doubles as "the thing
        // the event was aimed at").
        auto *targeted = qobject_cast<Server_Card *>(event.subject.data());
        record.damagedCard = targeted;
        record.damagedCardZoneChanges = targeted ? targeted->getZoneChanges() : -1;
    }
    // LKI-TRIGGERED: the card in its new zone. A leaving card's event is noted before the move, so the new object is
    // one zone change later; a token that ceased to exist leaves the pointer null.
    if (scope.hasTriggeredCard) {
        record.newCard = record.card;
        record.newCardZoneChanges = record.cardZoneChanges;
    } else if (scope.hasTriggeredNewCard && event.newCardZoneChanges >= 0) {
        // A discarded or sacrificed card: the count the event noted for the object in the graveyard.
        record.newCard = qobject_cast<Server_Card *>(event.subject.data());
        record.newCardZoneChanges = event.newCardZoneChanges;
    } else if (scope.hasTriggeredNewCard && event.subjectZoneChanges >= 0) {
        record.newCard = qobject_cast<Server_Card *>(event.subject.data());
        record.newCardZoneChanges = event.subjectZoneChanges + 1;
    }
    // LKI-TRIGGERED: the attacker (for Blocks the subject is the blocker and blockerCard the attacker). Attackers do
    // not move between the declaration and the offer, so the live count is the event's.
    if (scope.hasTriggeredAttacker) {
        auto *attacker = qobject_cast<Server_Card *>(
            (event.kind == rules::TriggerSpec::Event::Blocks ? event.blockerCard : event.subject).data());
        record.attacker = attacker;
        record.attackerZoneChanges = attacker ? attacker->getZoneChanges() : -1;
    }
    // TRIGGERED-BLOCKER: this event's own blocker (one event per attacker and blocker), unmoved since the declaration
    // like the attacker above.
    if (scope.hasTriggeredBlocker) {
        auto *blocker = qobject_cast<Server_Card *>(event.blockerCard.data());
        record.blocker = blocker;
        record.blockerZoneChanges = blocker ? blocker->getZoneChanges() : -1;
        record.blockerController = event.blockerControllerId;
    }
    if (event.kind == rules::TriggerSpec::Event::SpellCast) {
        record.spell = qobject_cast<Server_Card *>(event.subject.data()); // Defined$ TriggeredSpellAbility
    } else if (event.kind == rules::TriggerSpec::Event::AbilityActivated) {
        record.spell = qobject_cast<Server_Card *>(event.abilityToken.data());
    }
    if (scope.hasTriggeredCards) {
        for (int idx : matchedBatch) {
            auto *card = qobject_cast<Server_Card *>(event.batch.value(idx).card.data());
            record.batch.append(card);
            record.batchZoneChanges.append(card ? card->getZoneChanges() : -1);
        }
    }
    return record;
}

/// The record a Ward offer carries: the targeting spell and its controller (who pays or has it countered).
TriggerEventRecord wardEventRecordFor(const TriggerEvent &event)
{
    TriggerEventRecord record;
    record.player = event.sourceControllerId;
    record.card = qobject_cast<Server_Card *>(event.sourceCard.data());
    return record;
}

/// CS7: whether @p watcher's own play permission is the one @p subject was played through. @p sources are every
/// permanent whose permission covered the play: the watcher among several is Unknown (sourceKnown unset).
void setThroughSource(rules::SpellFacts &spell,
                      const Server_Card *subject,
                      const QList<const Server_Card *> &sources,
                      const Server_Card *watcher)
{
    const bool listed = watcher && sources.contains(watcher);
    spell.sourceKnown = subject != nullptr && !(listed && sources.size() > 1);
    spell.throughSource = listed;
}
} // namespace

/// STATIC-ENDS: the Effect @p effectId exiles itself as its `Static$` trigger matches, in the same command. Nothing is
/// offered. The undo step rides with the resolve this command made (not a combat record), else a record of its own.
static void endEffectStatic(Server_Game *game, int effectId, const QString &sourceName)
{
    const QList<EffectStatic> &entries = game->getEffectStatics();
    int index = -1;
    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].id == effectId) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        return;
    }
    const EffectStatic entry = entries[index];
    game->removeEffectStaticById(effectId);
    serverrules::invalidateActiveEvalCache(game);
    ResolveUndoStep step;
    step.kind = ResolveUndoStep::Handler;
    step.handler = QStringLiteral("EffectStatic");
    step.playerId = entry.controllerId;
    step.cardId = entry.sourceCardId;
    step.data.insert(QStringLiteral("ended"), true);
    step.data.insert(QStringLiteral("endedIndex"), index);
    step.data.insert(QStringLiteral("endedEntry"), QVariant::fromValue(entry));
    if (game->getCommandResolveDepth() > 0 && game->hasResolveHistory() &&
        game->lastResolveRecord().kind == ResolveRecord::Spell) {
        game->addToResolve(game->getResolveDepth(), {}, {step});
        return;
    }
    ResolveRecord record;
    record.noSpell = true;
    record.spellName = sourceName;
    record.casterPlayerId = entry.controllerId;
    record.steps.append(step);
    game->pushResolveRecord(record);
}

void offerTriggers(Server_Game *game,
                   const QList<TriggerEvent> &rawEvents,
                   GameEventStorage &ges,
                   QList<QPair<int, int>> *createdOut)
{
    if (rawEvents.isEmpty() || !game->getAutomateCardEffects()) {
        return;
    }
    Server_Room *room = game->getRoom();
    const rules::CardScriptLibrary *library = room ? room->getServer()->getCardScriptLibrary() : nullptr;
    if (!library) {
        return;
    }

    std::optional<serverrules::BoardEvalScope> evalScope;
    evalScope.emplace(game, *library);

    QList<TriggerEvent> expandedEvents;
    const QList<TriggerEvent> *eventsPtr = &rawEvents;
    const bool hasCreatedToken = std::any_of(rawEvents.cbegin(), rawEvents.cend(), [](const TriggerEvent &e) {
        return e.kind == rules::TriggerSpec::Event::Entered && e.token && !e.faceDown;
    });
    if (hasCreatedToken) {
        expandedEvents.reserve(rawEvents.size() * 3);
        for (const TriggerEvent &e : rawEvents) {
            expandedEvents.append(e);
            if (e.kind == rules::TriggerSpec::Event::Entered && e.token && !e.faceDown) {
                TriggerEvent created = e;
                created.kind = rules::TriggerSpec::Event::TokenCreated;
                if (created.ownerId < 0) {
                    created.ownerId = created.controllerId;
                }
                if (const auto *card = qobject_cast<const Server_Card *>(created.subject.data());
                    card && card->getZone() && card->getZone()->getName() == ZoneNames::TABLE &&
                    card->getZoneChanges() == created.subjectZoneChanges) {
                    created.facts = serverrules::factsOf(*library, card, true);
                }
                expandedEvents.append(created);
                TriggerEvent createdOnce = created;
                createdOnce.kind = rules::TriggerSpec::Event::TokenCreatedOnce;
                expandedEvents.append(createdOnce);
            }
        }
        eventsPtr = &expandedEvents;
    }
    const QList<TriggerEvent> &events = *eventsPtr;

    gaplog::GapScope gapScope(game, QString(), QStringLiteral("trigger-offers")); // GAP-LOG
    // The state check runs after every command, so it records no gaps of its own.
    const bool stateCheck = events.first().kind == rules::TriggerSpec::Event::State;
    // PhaseCount$: how many times each phase (and the mains together) has begun this turn. The tally lives on the game
    // so it dies with it, and restarts when the turn number moves on.
    QList<QPair<int, int>> phaseCounts(events.size(), {-1, -1}); // {this phase, either main}
    for (int e = 0; e < events.size(); ++e) {
        if (events[e].kind != rules::TriggerSpec::Event::Phase || events[e].phase < 0 || events[e].phase > 15) {
            continue;
        }
        static const char *turnKey = "phaseTallyTurn";
        static const char *countsKey = "phaseTallyCounts";
        const int turn = game->getTurnNumber();
        QVariantList tally = game->property(countsKey).toList();
        if (game->property(turnKey).toInt() != turn || tally.size() != 16) {
            tally.clear();
            for (int i = 0; i < 16; ++i) {
                tally.append(0);
            }
            game->setProperty(turnKey, turn);
        }
        const int phase = events[e].phase;
        tally[phase] = tally[phase].toInt() + 1;
        game->setProperty(countsKey, tally);
        const bool isMain = phase == 3 || phase == 9;
        phaseCounts[e] = {tally[phase].toInt(), isMain ? tally[3].toInt() + tally[9].toInt() : -1};
    }
    // DAMAGED-BY: damage to a permanent is remembered before state-based actions see it die.
    for (const TriggerEvent &event : events) {
        if (event.kind == rules::TriggerSpec::Event::DamageDone && !event.combatDamage && event.eventAmount > 0) {
            game->noteNonCombatDamage({event.controllerId, event.eventAmount, event.facts});
        }
        if (event.kind == rules::TriggerSpec::Event::DamageDone && event.eventAmount > 0) {
            game->noteDamageTally(event);
        }
        if (event.kind == rules::TriggerSpec::Event::CounterAddedOnce && event.eventAmount > 0) {
            const auto *card = qobject_cast<const Server_Card *>(event.subject.data());
            if (card) {
                const QString &type = event.counterType;
                const QString forge = type == QLatin1String("+1/+1")   ? QStringLiteral("P1P1")
                                      : type == QLatin1String("-1/-1") ? QStringLiteral("M1M1")
                                                                       : type.toUpper();
                game->noteCountersAdded({event.counterPutter, event.controllerId, forge, event.eventAmount,
                                         qMakePair(quintptr(card), event.subjectZoneChanges),
                                         serverrules::factsOf(*library, card, true)});
            }
        }
        const auto *source = qobject_cast<const Server_Card *>(event.subject.data());
        const auto *victim = qobject_cast<const Server_Card *>(event.damagedCard.data());
        if (event.kind == rules::TriggerSpec::Event::DamageDone && source && victim && event.eventAmount > 0) {
            game->noteDamagedBy({quintptr(victim), victim->getZoneChanges()},
                                {quintptr(source), source->getZoneChanges()});
        }
    }
    const QList<int> &seats = game->getSeatOrder();
    const int active = seats.indexOf(game->getActivePlayer());
    auto rankOf = [&](int playerId) -> int {
        const int seat = seats.indexOf(playerId);
        if (seat < 0 || active < 0) {
            return 0;
        }
        return int((seat - active + seats.size()) % seats.size());
    };

    QHash<QString, Prepared> prepared;
    auto prepare = [&](const QString &name, const QString &activeFace) -> const Prepared & {
        const QString key = name + QLatin1Char('') + activeFace;
        auto it = prepared.find(key);
        if (it != prepared.end()) {
            return it.value();
        }
        Prepared entry;
        auto lookup = library->find(name);
        if (lookup && !activeFace.isEmpty()) {
            for (int f = 0; f < lookup.script->faces.size(); ++f) {
                if (lookup.script->faces[f].name == activeFace) {
                    lookup.face = f;
                    break;
                }
            }
        }
        // No script, or a split card, where the server doesn't know which half it was.
        if (lookup && lookup.face >= 0) {
            const rules::CardFace &face = lookup.script->faces[lookup.face];
            const rules::FaceSupport support = rules::checkSupport(face);
            if (support.vetoed && !stateCheck) {
                gaplog::recordGaps(game, support.vetoReasons, name, QStringLiteral("veto"), {},
                                   QStringLiteral("trigger"));
            }
            if (!support.abilitiesVetoed) {
                entry.face = &face;
                for (int i = 0; i < face.triggers.size(); ++i) {
                    const QString source = QStringLiteral("T:%1").arg(i);
                    bool supported = false;
                    QStringList reasons;
                    for (const rules::AbilitySupport &a : support.abilities) {
                        supported = supported || (a.source == source && a.supported);
                        if (a.source == source && !a.supported) {
                            reasons += a.reasons;
                        }
                    }
                    rules::TriggerSpec spec = rules::cachedTriggerSpec(face, face.triggers[i]);
                    // M1-2: a `Static$ True` line whose chain asks nothing is offered, then run at the end of the
                    // command (runStaticOffers). The refusal stays on every other static line.
                    if (spec.staticRuns) {
                        if (supported && rules::staticTriggerRuns(face, face.triggers[i])) {
                            spec.staticCleanup = false;
                        } else {
                            spec.staticRuns = false;
                        }
                    }
                    // M1-3: Untap and Cleanup have no priority, so a line there that the runner cannot run is never an
                    // ordinary offer either.
                    if (spec.event == rules::TriggerSpec::Event::Phase && (spec.phase == 0 || spec.phase == 11) &&
                        !spec.staticRuns) {
                        spec.unsupported.append(QStringLiteral("chain"));
                    }
                    // GAP-LOG: a trigger the server offers only as a manual reminder, or not at all.
                    if (!stateCheck && (!supported || !spec.unsupported.isEmpty())) {
                        reasons += spec.unsupported;
                        if (reasons.isEmpty()) {
                            reasons << QStringLiteral("trigger:unsupported");
                        }
                        for (const QString &reason : reasons) {
                            gaplog::recordGap(game, reason, name, source, {}, {}, QStringLiteral("trigger"), spec.mode);
                        }
                    }
                    if (!supported) {
                        spec.unsupported.append(QStringLiteral("chain")); // never matches
                    }
                    entry.specs.append(spec);
                }
            }
        }
        return prepared.insert(key, entry).value();
    };

    // AU1: a permanent that became a copy is watched as the card it copies, the face serverrules::faceOf reads, and
    // its offers carry that name (the resolver finds the trigger line by the offer's name). Copy modifications change
    // types, colours, keywords and P/T only, never trigger lines. A script token is still looked up by its own
    // name: the resolver finds an offer's line by name, so a token offer would not resolve (still manual).
    auto watcherOf = [](Server_Card *card, Server_Player *player) -> Watcher {
        if (card->getCopyOf().isEmpty() || !card->getTokenScript().isEmpty()) {
            return {card, -1, card->getName(), card->getProviderId(), card->getActiveFace(), player};
        }
        return {card, -1, card->getCopyOf(), QString(), QString(), player};
    };
    // Every candidate watcher: face-up, scripted permanents of players still in the game, then the cards that left
    // in this command. Offers are ordered by seat afterwards, so only the order within one player matters.
    QList<Watcher> watchers;
    for (Server_AbstractPlayer *abstractPlayer : game->getPlayers()) {
        auto *player = qobject_cast<Server_Player *>(abstractPlayer);
        Server_CardZone *table = player ? player->getZones().value(ZoneNames::TABLE) : nullptr;
        if (!table || player->getConceded()) {
            continue;
        }
        for (Server_Card *card : table->getCards()) {
            if (!card->getFaceDown() && !card->isOfferedTrigger() && serverrules::exists(card)) {
                Watcher w = watcherOf(card, player);
                const AbilityLoss loss = abilityLossOf(game, *library, card);
                w.printedLost = (loss.kind == AbilityLossKind::Lost);
                w.lossUnknown = (loss.kind == AbilityLossKind::Unknown);
                watchers.append(w);
            }
        }
    }
    // Triggers an Animate granted to a permanent for as long as its buff lasts (ANIM-TRIG). One watcher per buff.
    for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
        if (buff.addTriggers.isEmpty()) {
            continue;
        }
        auto *player = qobject_cast<Server_Player *>(game->getPlayers().value(buff.targetPlayerId, nullptr));
        Server_CardZone *table =
            player && !player->getConceded() ? player->getZones().value(ZoneNames::TABLE) : nullptr;
        Server_Card *card = table ? table->getCard(buff.targetCardId) : nullptr;
        if (!card || card->isOfferedTrigger() ||
            grantedSurvives(abilityLossOf(game, *library, card), buff.timestamp) != GrantedSurvival::Survives) {
            continue;
        }
        const Prepared &granter = prepare(buff.sourceName, QString());
        if (!granter.face) {
            continue;
        }
        // A face-down permanent has what it was granted too; its offer must not say which card it is.
        Watcher watcher{card, -1, card->getName(), card->getProviderId(), card->getActiveFace(), player};
        if (card->getFaceDown()) {
            watcher = {card, -1, QStringLiteral("Face-down card"), QString(), QString(), player};
        }
        watcher.granted = true;
        watcher.grantSvars = buff.addTriggers;
        watcher.grantName = buff.sourceName;
        watcher.grantProviderId = buff.grantProviderId;
        watcher.effectPrep.face = granter.face;
        for (const QString &name : buff.addTriggers) {
            const rules::ScriptAbility line = rules::effectTriggerLine(granter.face->svars.value(name));
            rules::TriggerSpec spec = rules::TriggerSpec::parse(line);
            if (!rules::checkTriggerLine(*granter.face, line).isEmpty()) {
                spec.unsupported.append(QStringLiteral("chain")); // never matches
            }
            watcher.effectPrep.specs.append(spec);
        }
        watchers.append(watcher);
    }
    // CONT-ADDTRIGGER: triggers a continuous static grants to a permanent while it is on and the permanent is in its
    // affected set. Derived from the live board each call (nothing stored, so nothing to undo). One watcher per grant
    // line, judged like an Animate-granted trigger.
    {
        const int printedWatchers = watchers.size();
        for (int w = 0; w < printedWatchers; ++w) {
            Server_Card *card = watchers[w].card.data();
            if (!card || watchers[w].granted || watchers[w].effectId >= 0) {
                continue;
            }
            const GrantedTriggerSet grants = grantedTriggersOf(game, *library, card);
            for (const GrantedTriggerSet::Line &line : grants.lines) {
                Watcher watcher{
                    card, -1, card->getName(), card->getProviderId(), card->getActiveFace(), watchers[w].controller};
                watcher.granted = true;
                watcher.grantSvars = line.svars;
                watcher.grantName = line.grantor->getName();
                watcher.grantProviderId = line.grantor->getProviderId();
                watcher.effectPrep.face = line.face;
                for (const QString &name : line.svars) {
                    const rules::ScriptAbility trigger = rules::effectTriggerLine(line.face->svars.value(name));
                    rules::TriggerSpec spec = rules::TriggerSpec::parse(trigger);
                    if (!rules::checkTriggerLine(*line.face, trigger).isEmpty()) {
                        spec.unsupported.append(QStringLiteral("chain")); // never matches
                    }
                    watcher.effectPrep.specs.append(spec);
                }
                watchers.append(watcher);
            }
        }
    }
    // The Effects with triggers still running (FX-S3): each is a watcher whose triggers come from SVars.
    for (const serverrules::EffectTriggerSource &source : serverrules::effectTriggerSources(game, *library)) {
        if (source.controller->getConceded()) {
            continue;
        }
        Watcher watcher{
            nullptr,          -1, source.card->getName(), source.card->getProviderId(), source.card->getActiveFace(),
            source.controller};
        watcher.effectId = source.effectId;
        watcher.effectSvars = source.triggers;
        watcher.effectPrep.face = source.face;
        for (const QString &name : source.triggers) {
            // STATIC-ENDS: a `Static$` trigger that exiles its Effect is matched like a watcher; the match ends it.
            const QString svarValue = source.face->svars.value(name);
            const bool endsEffect = rules::effectTriggerEndsEffect(source.face->svars, name);
            const rules::ScriptAbility line =
                endsEffect ? rules::effectEndsTriggerLine(svarValue) : rules::effectTriggerLine(svarValue, true);
            rules::TriggerSpec spec = rules::TriggerSpec::parse(line);
            const bool remembers = rules::effectTriggerRemembers(svarValue);
            if (!endsEffect) {
                // P3b: an Effect's `Static$ True` line whose chain asks nothing is offered, then run at the end of the
                // command (runStaticOffers), as a printed one is.
                if (!rules::checkEffectTriggerLine(*source.face, line, remembers).isEmpty()) {
                    spec.unsupported.append(QStringLiteral("chain")); // never matches
                } else if (rules::effectStaticTriggerRuns(*source.face, line, remembers)) {
                    spec.staticCleanup = false;
                }
            }
            watcher.effectPrep.specs.append(spec);
        }
        watchers.append(watcher);
    }
    // TriggerZones$ Graveyard / Command / Exile: a card in its owner's graveyard, command zone or exile is a watcher
    // too, but only for the triggers that name that zone (the candidate loop checks). Cards whose face names none of
    // them are skipped before they are prepared. A face-down exiled card (foretold, hideaway) has no abilities
    // (KW-SUSPEND).
    for (Server_AbstractPlayer *abstractPlayer : game->getPlayers()) {
        auto *player = qobject_cast<Server_Player *>(abstractPlayer);
        if (!player || player->getConceded()) {
            continue;
        }
        for (const char *zoneName : {ZoneNames::GRAVE, ZoneNames::COMMAND, ZoneNames::EXILE}) {
            Server_CardZone *zone = player->getZones().value(zoneName);
            if (!zone) {
                continue;
            }
            const QString forgeZone =
                QLatin1String(zoneName) == QLatin1String(ZoneNames::GRAVE)     ? QStringLiteral("Graveyard")
                : QLatin1String(zoneName) == QLatin1String(ZoneNames::COMMAND) ? QStringLiteral("Command")
                                                                               : QStringLiteral("Exile");
            for (Server_Card *card : zone->getCards()) {
                if (card->isOfferedTrigger() || !serverrules::exists(card) || card->getFaceDown()) {
                    continue;
                }
                const auto lookup = library->find(card->getName());
                bool names = false;
                for (int f = 0; lookup && f < lookup.script->faces.size() && !names; ++f) {
                    for (const rules::ScriptAbility &trigger : lookup.script->faces[f].triggers) {
                        const QStringList listed =
                            trigger.param(QStringLiteral("TriggerZones")).split(QLatin1Char(','));
                        for (const QString &raw : listed) {
                            names = names || raw.trimmed() == forgeZone;
                        }
                    }
                }
                if (!names) {
                    continue;
                }
                Watcher watcher{card, -1, card->getName(), card->getProviderId(), card->getActiveFace(), player};
                watcher.zone = QLatin1String(zoneName);
                watchers.append(watcher);
            }
        }
    }
    const int tableWatchers = watchers.size();
    // Panharmonicon statics on face-up permanents: a trigger of a permanent they cover, caused by a matching card
    // entering, is offered one more time per static.
    struct Doubler
    {
        Server_Card *card;
        Server_Player *controller;
        rules::PanharmoniconStatic spec;
        bool lossUnknown = false;
    };
    QList<Doubler> doublers;
    // DisableTriggers statics (the inverse): a trigger they cover is not offered at all. Same source rules as a
    // doubler.
    QList<Doubler> disablers;
    for (int w = 0; w < tableWatchers; ++w) {
        const Watcher &watcher = watchers[w];
        if (watcher.granted || watcher.zone != QLatin1String(ZoneNames::TABLE) || watcher.printedLost) {
            continue; // a granted trigger's host is already a watcher of its own; statics only work on the battlefield
        }
        const Prepared &prep = prepare(watcher.name, watcher.activeFace);
        for (const rules::ScriptAbility &ability : prep.face ? prep.face->statics : QList<rules::ScriptAbility>()) {
            const rules::PanharmoniconStatic st = rules::PanharmoniconStatic::parse(ability);
            if (!st.isSupported() || !watcher.card) {
                continue;
            }
            // A StaticCondition gate (`Condition$`, `IsPresent$`, `CheckSVar$`) on the line: the static applies
            // only while it holds. Unknown still applies it, as a trigger's gate does.
            if (st.condition.conditional) {
                rules::TriggerSpec gate;
                gate.gate = st.condition;
                if (serverrules::phaseGateHolds(game, *library, gate, *prep.face, watcher.controller,
                                                watcher.card.data()) == rules::Match::No) {
                    continue;
                }
            }
            (st.disable ? disablers : doublers)
                .append({watcher.card.data(), watcher.controller, st, watcher.lossUnknown});
        }
    }
    // S4-2: a card that left while its question was open did enter, and it is judged as it was when it did. The same
    // card back on the battlefield is another object.
    const auto leftWhileHeld = [](const TriggerEvent &event) {
        const auto *card = qobject_cast<const Server_Card *>(event.subject.data());
        const Server_CardZone *zone = card ? card->getZone() : nullptr;
        return event.kind == rules::TriggerSpec::Event::Entered && event.enterHeld &&
               (!zone || zone->getName() != QLatin1String(ZoneNames::TABLE) ||
                card->getZoneChanges() != event.subjectZoneChanges);
    };
    for (int e = 0; e < events.size(); ++e) {
        const TriggerEvent &event = events[e];
        const rules::TriggerEventRule *rule = rules::TriggerModeRegistry::instance().ruleFor(event.kind);
        if (leftWhileHeld(event)) {
            auto *player = qobject_cast<Server_Player *>(game->getPlayers().value(event.controllerId));
            if (player && !player->getConceded() && !event.faceDown) {
                watchers.append({nullptr, e, event.name, event.providerId, event.activeFace, player});
            }
            continue;
        }
        if (rule && rule->subjectIsBatch && rule->watchesLeavers) {
            // Every face-up card of the batch that left a battlefield sees the others leave with it.
            for (int b = 0; b < event.batch.size(); ++b) {
                const ZoneBatchCard &entry = event.batch[b];
                auto *player = qobject_cast<Server_Player *>(game->getPlayers().value(entry.controllerId));
                if (entry.leftBattlefield && player && !player->getConceded()) {
                    Watcher leaver{nullptr, e, entry.name, entry.providerId, entry.activeFace, player, b};
                    leaver.printedLost = entry.abilitiesLost;
                    leaver.lossUnknown = entry.abilitiesLossUnknown;
                    if (!leaver.printedLost) {
                        watchers.append(leaver);
                    }
                }
            }
            continue;
        }
        // Exploited has no leaver watchers of its own: a sacrificed exploiter watches through its Sacrificed event.
        if (!rule || !rule->watchesLeavers || event.faceDown || event.kind == rules::TriggerSpec::Event::Exploited) {
            continue;
        }
        if (event.kind == rules::TriggerSpec::Event::ZoneChanged && event.originZone != ZoneNames::TABLE) {
            continue; // only a card that left a battlefield can watch as a leaver
        }
        auto *player = qobject_cast<Server_Player *>(game->getPlayers().value(event.controllerId));
        if (player && !player->getConceded()) {
            Watcher leaver{nullptr, e, event.name, event.providerId, event.activeFace, player};
            leaver.printedLost = event.abilitiesLost;
            leaver.lossUnknown = event.abilitiesLossUnknown;
            // AU1-LKI: a copy that left is judged as the copy it was, as the battlefield copy is.
            if (const auto *left = qobject_cast<const Server_Card *>(event.subject.data())) {
                const QString copied = left->departedCopyOf(event.subjectZoneChanges);
                if (!copied.isEmpty()) {
                    leaver.name = copied;
                    leaver.providerId.clear();
                    leaver.activeFace.clear();
                }
            }
            if (!leaver.printedLost) {
                watchers.append(leaver);
            }
            // A trigger an Animate granted to the card that left ("when this dies"): the buff ended as the card moved,
            // so the game kept it for this command (Server_Game::departedTriggerBuffs). Only Self-judged leaver events.
            if (event.kind != rules::TriggerSpec::Event::Dies && event.kind != rules::TriggerSpec::Event::ZoneChanged) {
                continue;
            }
            for (const auto &departed : game->getDepartedTriggerBuffs()) {
                const EndOfTurnBuff &buff = departed.second;
                if (departed.first != event.subjectKey || buff.targetPlayerId != event.controllerId) {
                    continue;
                }
                const Prepared &granter = prepare(buff.sourceName, QString());
                if (!granter.face) {
                    continue;
                }
                Watcher watcher{nullptr, e, event.name, event.providerId, event.activeFace, player};
                watcher.granted = true;
                watcher.grantSvars = buff.addTriggers;
                watcher.grantName = buff.sourceName;
                watcher.grantProviderId = buff.grantProviderId;
                watcher.effectPrep.face = granter.face;
                for (const QString &name : buff.addTriggers) {
                    const rules::ScriptAbility line = rules::effectTriggerLine(granter.face->svars.value(name));
                    rules::TriggerSpec spec = rules::TriggerSpec::parse(line);
                    if (!rules::checkTriggerLine(*granter.face, line).isEmpty()) {
                        spec.unsupported.append(QStringLiteral("chain")); // never matches
                    }
                    watcher.effectPrep.specs.append(spec);
                }
                watchers.append(watcher);
            }
        }
    }

    // State triggers (CR 603.8): one latch per watcher object and trigger line.
    auto stateKey = [&](int w, int i) {
        const Watcher &watcher = watchers[w];
        const Server_Card *card = watcher.card.data();
        return QStringLiteral("%1/%2/%3/%4/%5")
            .arg(quintptr(card))
            .arg(card ? card->getZoneChanges() : 0)
            .arg(watcher.effectId)
            .arg(i)
            .arg(watcher.granted ? watcher.grantName + QLatin1Char('/') + watcher.grantSvars.value(i) : QString());
    };
    auto statePending = [&](const Watcher &watcher, int i) {
        const int index = watcher.effectId >= 0 ? rules::effectTriggerOfferIndex(watcher.effectId, i)
                          : watcher.granted     ? rules::kGrantedTriggerOffer
                                                : i;
        const Server_Card *source = watcher.effectId >= 0 ? nullptr : watcher.card.data();
        for (Server_AbstractPlayer *player : game->getPlayers()) {
            const Server_CardZone *stack = player->getZones().value(ZoneNames::STACK);
            for (int c = 0; stack && c < stack->getCards().size(); ++c) {
                const Server_Card *card = stack->getCards()[c];
                if (card->getOfferedTrigger() == index && card->getOfferedTriggerSource() == source &&
                    (!watcher.granted || card->getOfferedTriggerSvar() == watcher.grantSvars.value(i))) {
                    return true;
                }
            }
        }
        return false;
    };
    // True when the state trigger should be offered now.
    auto stateTriggers = [&](int w, int i, rules::Match gate) {
        QHash<QString, int> &latches = game->getStateTriggerLatches();
        const QString key = stateKey(w, i);
        if (gate != rules::Match::Yes) {
            latches.remove(key); // an unknown state is not offered: it would be asked again after every command
            return false;
        }
        if (statePending(watchers[w], i)) {
            latches.insert(key, game->getResolvesRecorded());
            return false;
        }
        const auto latch = latches.find(key);
        if (latch == latches.end()) {
            return true;
        }
        // Gone from the stack: after a resolve it triggers again; moved away by hand, it was declined.
        if (latch.value() >= 0 && game->getResolvesRecorded() > latch.value()) {
            return true;
        }
        latch.value() = -1;
        return false;
    };

    QList<Candidate> candidates;
    QHash<QString, QList<int>>
        dealtOnceCandidate; // DamageDealtOnce: candidates (and doubled copies) of a watcher, trigger, batch and source
    QHash<QString, QList<int>>
        onceCandidate; // DamageDoneOnce: candidates (and doubled copies) of a watcher, trigger, batch and target
    QHash<QString, QList<int>>
        allCandidate;          // DamageAll: candidates (and doubled copies) of a watcher, trigger and damage batch
    QSet<QString> offeredOnce; // DamageDoneOnce: one offer per watcher, trigger, damage batch and damaged thing
    QSet<QPair<quintptr, int>> reportedUnknownLoss;
    auto unknownLossKey = [&](int w, const Watcher &watcher) -> QPair<quintptr, int> {
        if (watcher.card) {
            return {quintptr(watcher.card.data()), -1};
        }
        if (watcher.leaverEvent >= 0) {
            const TriggerEvent &ev = events[watcher.leaverEvent];
            const quintptr key = watcher.leaverCard >= 0 ? ev.batch.value(watcher.leaverCard).cardKey : ev.subjectKey;
            if (key != 0) {
                return {key, -1};
            }
        }
        return {0, w};
    };
    auto reportUnknownLoss = [&](QPair<quintptr, int> key, const QString &cardName, const QString &source,
                                 const QString &mode, int playerId) {
        if (stateCheck || reportedUnknownLoss.contains(key)) {
            return;
        }
        reportedUnknownLoss.insert(key);
        gaplog::recordGap(game, QStringLiteral("trigger:lose-abilities-unknown"), cardName, source, {}, {},
                          QStringLiteral("trigger"), mode);
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::RESOLVE_REFUSED);
        notice.set_card_name(cardName.toStdString());
        notice.set_reason(
            QStringLiteral("%1 may have lost its abilities; resolve its trigger by hand").arg(cardName).toStdString());
        ges.enqueueGameEvent(notice, playerId);
    };
    auto watcherFactsOf = [&](const Watcher &watcher) {
        if (watcher.card) {
            return serverrules::factsOf(*library, watcher.card.data(), true);
        }
        if (watcher.leaverCard >= 0) {
            return events[watcher.leaverEvent].batch.value(watcher.leaverCard).facts;
        }
        return events[watcher.leaverEvent].facts;
    };
    auto watcherMatchesStatic = [](const Doubler &st, const Watcher &watcher, const rules::CardFacts &watcherFacts) {
        rules::CardFacts watched = watcherFacts;
        watched.youControl = watcher.controller == st.controller;
        watched.isSource = watcher.card && watcher.card.data() == st.card;
        watched.sourceChosenKnown = true; // `ChosenType` is the static's own choice
        watched.sourceChosenType = st.card->getChosenType();
        watched.sourceChosenColor = st.card->getChosenColor();
        return st.spec.validCard.matches(watched) == rules::Match::Yes;
    };
    auto causeMatchesStatic = [](const Doubler &st, rules::CardFacts cause, int causeController,
                                 const QObject *causeCard, bool attacking = false) {
        if (st.spec.validCause.source.isEmpty()) {
            return true; // no ValidCause$: every cause matches (Forge's matchesValidParam with no param)
        }
        cause.youControl = causeController == st.controller->getPlayerId();
        cause.isSource = st.card && causeCard == st.card;
        cause.sourceChosenKnown = true;
        cause.sourceChosenType = st.card->getChosenType();
        cause.sourceChosenColor = st.card->getChosenColor();
        if (attacking) {
            cause.attacking = true;
        }
        return st.spec.validCause.matches(cause) == rules::Match::Yes;
    };
    auto playerMatchesStatic = [](rules::ValidSelector::PlayerWord word, bool isController) {
        switch (word) {
            case rules::ValidSelector::PlayerWord::You:
                return isController;
            case rules::ValidSelector::PlayerWord::Opponent:
                return !isController;
            case rules::ValidSelector::PlayerWord::Player:
            case rules::ValidSelector::PlayerWord::None:
                return true;
        }
        return true;
    };
    auto zoneMatchesStatic = [](const QStringList &filter, const QString &zone) {
        return filter.isEmpty() || filter.contains(zone);
    };
    for (int e = 0; e < events.size(); ++e) {
        const TriggerEvent &event = events[e];
        // What the event kind needs is in its rules::TriggerEventRule (R/triggers/<mode>.cpp), not here.
        const rules::TriggerEventRule *rule = rules::TriggerModeRegistry::instance().ruleFor(event.kind);
        if (!rule) {
            continue;
        }
        rules::TriggerContext context;
        context.phase = event.phase;
        context.phaseCount = phaseCounts[e].first;
        context.mainPhaseCount = phaseCounts[e].second;
        context.produced = event.produced;
        context.counterType = event.counterType;
        context.activationKinds = event.activationKinds;
        context.counterTotal = event.kind == rules::TriggerSpec::Event::CounterAdded ||
                                       event.kind == rules::TriggerSpec::Event::CounterRemoved
                                   ? event.eventAmount
                                   : 0;
        auto *subject = qobject_cast<Server_Card *>(event.subject.data());
        int subjectController = event.controllerId;
        rules::CardFacts subjectFacts = event.facts;
        if (rule->subjectIsSpell) {
            // A spell on the stack is not a permanent: its facts were captured when it was cast.
            context.spell = event.spell;
        }
        const bool departedEntry = leftWhileHeld(event);
        if (departedEntry) {
            subject = nullptr; // judged by the facts captured as it entered
        } else if (rule->subjectIsLive && !event.playerSubject) {
            // Still on its mover's battlefield, and not itself an offer.
            Server_CardZone *table = subject ? subject->getZone() : nullptr;
            Server_Player *owner = table ? qobject_cast<Server_Player *>(table->getPlayer()) : nullptr;
            // A counter taken off a face-up exiled card (suspend's time counters) is judged where the card sits.
            const bool exileCounter = table && table->getName() == QLatin1String(ZoneNames::EXILE) && subject &&
                                      !subject->getFaceDown() &&
                                      (event.kind == rules::TriggerSpec::Event::CounterRemoved ||
                                       event.kind == rules::TriggerSpec::Event::CounterRemovedOnce);
            if (!owner || (table->getName() != QLatin1String(ZoneNames::TABLE) && !exileCounter) ||
                subject->isOfferedTrigger()) {
                continue;
            }
            subjectController = owner->getPlayerId();
            subjectFacts = serverrules::factsOf(*library, subject, true);
            if (rule->subjectIsAttacker) {
                subjectFacts.attacking = true; // declared and confirmed: combat state is not visible to factsOf
            }
            if (rule->subjectIsBlocker) {
                subjectFacts.blockingKnown = true;
                subjectFacts.blocking = true;
            }
        }
        if (rule->subjectIsDamage) {
            // The source's facts were captured when it dealt the damage.
            context.damageToPlayer = event.damageToPlayer;
            context.damageCombat = event.combatDamage;
            context.damageAmount = event.eventAmount;
        }
        // M1-4: the permanents whose permission the spell was cast through (noted before it moved).
        QList<const Server_Card *> castSources;
        if ((rule->subjectIsSpell || event.kind == rules::TriggerSpec::Event::LandPlayed) && subject) {
            castSources = game->getPlayBook().castSourcesOf(subject);
        }
        const int count = rule->watchesLeavers || departedEntry ? watchers.size() : tableWatchers;
        for (int w = 0; w < count; ++w) {
            const Watcher &watcher = watchers[w];
            // A cycled card sees its own cycling only, never the other events of the command. So does a card that left
            // before its held entry was offered: its own entry only.
            if (watcher.leaverEvent >= 0 && watcher.leaverEvent != e &&
                (departedEntry || events[watcher.leaverEvent].kind == rules::TriggerSpec::Event::Cycled ||
                 events[watcher.leaverEvent].kind == rules::TriggerSpec::Event::Entered)) {
                continue;
            }
            // Each leaver family (ChangesZoneAll, ZoneChanged, Dies) watches only events of its own kind, so a card
            // leaving the battlefield to a graveyard is never counted twice across Dies, ZoneChanged and batches.
            if (watcher.leaverEvent >= 0) {
                const auto leaverKind = events[watcher.leaverEvent].kind;
                if ((leaverKind == rules::TriggerSpec::Event::ChangesZoneAll) != rule->subjectIsBatch) {
                    continue;
                }
                if ((leaverKind == rules::TriggerSpec::Event::ZoneChanged) !=
                    (event.kind == rules::TriggerSpec::Event::ZoneChanged)) {
                    continue;
                }
                // A sacrificed permanent's own watcher judges the sacrifices only, and its dies triggers stay with its
                // dies event.
                if ((leaverKind == rules::TriggerSpec::Event::Sacrificed) !=
                    (event.kind == rules::TriggerSpec::Event::Sacrificed ||
                     event.kind == rules::TriggerSpec::Event::Exploited)) {
                    continue;
                }
            }
            // Damage a face-down permanent deals is seen only by what that permanent was granted.
            if (event.kind == rules::TriggerSpec::Event::DamageDone && event.faceDown &&
                !(watcher.granted && watcher.card && watcher.card.data() == event.subject.data())) {
                continue;
            }
            const Prepared &prep = watcher.effectId >= 0 || watcher.granted ? watcher.effectPrep
                                                                            : prepare(watcher.name, watcher.activeFace);
            if (!prep.face) {
                continue;
            }
            // `Card.AttachedBy`, `.EquippedBy`, `.EnchantedBy`: the card judged has this watcher attached to it. The
            // attachers were recorded with the facts, so a card that already left still answers.
            const auto attachedToWatcher = [&watcher](const rules::CardFacts &judged) {
                return watcher.card && judged.attachedBy.contains(reinterpret_cast<quintptr>(watcher.card.data()));
            };
            if (event.kind == rules::TriggerSpec::Event::CounterAddedOnce ||
                event.kind == rules::TriggerSpec::Event::CounterAdded) {
                // ValidSource$ (Mode$ CounterPlayerAddedAll, CounterAdded): who put the counters on.
                context.sourceKnown = event.counterPutter >= 0;
                context.sourceIsController = event.counterPutter == watcher.controller->getPlayerId();
            }
            if (rule->subjectIsSpell) {
                context.casterIsController = event.controllerId == watcher.controller->getPlayerId();
                context.turnPlayerKnown = event.turnPlayerId >= 0;
                context.casterIsTurnPlayer = event.turnPlayerId >= 0 && event.controllerId == event.turnPlayerId;
                context.spell.card.youControl = context.casterIsController;
                // M1-4: `MayPlaySource` asks whether this watcher's own permission let the spell be cast.
                // CS7: two permissions covering the cast leave the answer Unknown for each of them (CR 601.2: the
                // player picks); `castSources` lists them, so a watcher not in it is a plain No.
                setThroughSource(context.spell, subject, castSources, watcher.card.data());
                // Q1b: `CastSaSource`: the cast card is the watcher itself (an Otter spell that is Alania), or costs
                // what the watcher costs (`$CardManaCost`). Only a watcher card can be compared; else it is Unknown.
                context.spell.card.castSaSourceKnown = subject != nullptr && watcher.card != nullptr;
                context.spell.card.castSaSource =
                    context.spell.card.castSaSourceKnown && subject == watcher.card.data();
                context.spell.card.castSaSourceManaCostKnown =
                    context.spell.card.manaCostKnown && prep.face != nullptr && !prep.face->manaCost.isEmpty();
                context.spell.card.castSaSourceManaCost =
                    context.spell.card.castSaSourceManaCostKnown && context.spell.card.manaCost == prep.face->manaCost;
                // CS8: `ManaFromCard.StrictlySelf` asks about the watcher's own permanent.
                context.spell.hostKnown = watcher.card && watcher.effectId < 0;
                context.spell.hostId = watcher.card ? watcher.card->getId() : -1;
                context.spell.hostZoneChanges = watcher.card ? watcher.card->getZoneChanges() : 0;
                // F3-10: "whenever you cast one of those cards": only an effect's own watcher knows the set.
                context.spell.card.rememberedKnown = context.spell.card.imprintedKnown = false;
                context.spell.card.isRemembered = context.spell.card.isImprinted = false;
                if (watcher.effectId >= 0) {
                    serverrules::markTriggerRemembered(context.spell.card, game, watcher.effectId, subject,
                                                       event.originZone);
                }
                context.controllerIsTurnPlayer = watcher.controller->getPlayerId() == event.turnPlayerId;
                context.castHistory = event.castHistory;
                context.spellPaidEvent = event.spellPaidEvent;
                if (event.spellTargetEvent) {
                    const int watcherId = watcher.controller->getPlayerId();
                    auto toFacts = [&](const SpellTargetRecord &record) {
                        rules::SpellTargetFacts out;
                        out.isPlayer = record.isPlayer;
                        out.playerIsYou = record.isPlayer && record.playerId == watcherId;
                        out.card = record.facts;
                        out.card.youControl = record.controllerId == watcherId;
                        out.card.isSource = watcher.card && record.card && watcher.card.data() == record.card.data();
                        return out;
                    };
                    context.spellTargetEvent = true;
                    context.spellTarget = toFacts(event.target);
                    context.spellOnlyTarget = event.spellOnlyTarget;
                    context.priorTargets.clear();
                    for (const SpellTargetRecord &prior : event.priorTargets) {
                        context.priorTargets.append(toFacts(prior));
                    }
                }
                for (rules::SpellFacts &past : context.castHistory) {
                    past.card.youControl = context.casterIsController;
                }
            } else if (rule->subjectIsBatch) {
                // Cards moved together: each is judged as this watcher's controller sees it.
                const int watcherId = watcher.controller->getPlayerId();
                context.originZone = event.originZone;
                context.destinationZone = event.destinationZone;
                context.controllerIsTurnPlayer = watcherId == event.turnPlayerId;
                context.batch.clear();
                for (int b = 0; b < event.batch.size(); ++b) {
                    const ZoneBatchCard &entry = event.batch[b];
                    rules::CardFacts facts = entry.facts;
                    facts.youControl = entry.controllerId == watcherId;
                    facts.ownerKnown = entry.ownerId >= 0;
                    facts.youOwn = entry.ownerId == watcherId;
                    facts.sourceAttachedTo = attachedToWatcher(facts);
                    facts.isSource = watcher.card ? (entry.card && entry.card.data() == watcher.card.data())
                                                  : (watcher.leaverEvent == e && watcher.leaverCard == b);
                    context.batch.append(facts);
                }
            } else if (rule->subjectIsPlayer) {
                // A player drew or gained life: no card is named, only whose it happened to.
                context.subjectIsController = event.controllerId == watcher.controller->getPlayerId();
                context.drawNumber = event.kind == rules::TriggerSpec::Event::Drawn ? event.eventAmount : -1;
                context.priorLifeGained =
                    event.kind == rules::TriggerSpec::Event::LifeGained ? event.priorThisTurn : -1;
                const bool rollEvent = event.kind == rules::TriggerSpec::Event::RolledDie ||
                                       event.kind == rules::TriggerSpec::Event::FlippedCoin;
                context.rolledResult = rollEvent ? event.eventAmount : -1;
                context.rolledSides = event.kind == rules::TriggerSpec::Event::RolledDie ? event.rollSides : 0;
                context.clashWon = event.kind == rules::TriggerSpec::Event::Clashed && event.eventAmount == 1;
                context.expendBefore = event.expendBefore;
                context.expendAfter = event.kind == rules::TriggerSpec::Event::ManaExpend ? event.eventAmount : 0;
                context.controllerIsTurnPlayer = watcher.controller->getPlayerId() == event.turnPlayerId;
            } else if (rule->subjectless) {
                // No card moved: there is no subject to judge, only whose turn it is.
                context.controllerIsTurnPlayer = watcher.controller->getPlayerId() == event.turnPlayerId;
                context.turnPlayerIsMonarch =
                    event.turnPlayerId >= 0 &&
                    game->getDesignationHolder(Command_SetDesignation::MONARCH) == event.turnPlayerId;
                const Server_Card *source = watcher.card.data();
                const Server_Card *host = source ? source->getParentCard() : nullptr;
                context.turnPlayerIsEnchanted =
                    source && event.turnPlayerId >= 0 && source->getEnchantedPlayerId() == event.turnPlayerId;
                context.turnPlayerControlsEnchanted = host && host->getZone() && host->getZone()->getPlayer() &&
                                                      host->getZone()->getPlayer()->getPlayerId() == event.turnPlayerId;
                // F3-10: "at the beginning of that player's untap step": the player an effect remembered.
                context.turnPlayerIsRemembered = false;
                if (watcher.effectId >= 0 && event.turnPlayerId >= 0) {
                    for (const EffectStatic &entry : game->getEffectStatics()) {
                        if (entry.id == watcher.effectId) {
                            context.turnPlayerIsRemembered =
                                entry.remembersPlayer && entry.rememberedPlayers.contains(event.turnPlayerId);
                            break;
                        }
                    }
                }
            } else {
                // An effect is not a permanent: nothing is its "Self". A delayed trigger is the exception: its `Self`
                // is the card that registered it ("when this Aura leaves the battlefield").
                bool delayedHostMoved = false;
                if (watcher.effectId >= 0 && subject) {
                    for (const EffectStatic &entry : game->getEffectStatics()) {
                        if (entry.id == watcher.effectId) {
                            delayedHostMoved = entry.delayed && entry.sourceCard == subject;
                            break;
                        }
                    }
                }
                const bool isSource = watcher.effectId >= 0 ? delayedHostMoved
                                      : watcher.card        ? (subject && watcher.card.data() == subject)
                                                            : watcher.leaverEvent == e;
                context.destinationZone = event.destinationZone;
                // DAMAGED-BY: the watcher as it is now, or as it left in this command.
                context.damagedBySource =
                    watcher.effectId < 0 &&
                    event.damagedBy.contains(
                        watcher.card ? qMakePair(quintptr(watcher.card.data()), watcher.card->getZoneChanges())
                                     : qMakePair(events[watcher.leaverEvent].subjectKey,
                                                 events[watcher.leaverEvent].subjectZoneChanges));
                context.facts = subjectFacts;
                context.facts.youControl = subjectController == watcher.controller->getPlayerId();
                context.facts.isSource = isSource;
                if (watcher.effectId >=
                    0) { // DELAYED-TRIGGER: "when that creature dies": the cards the trigger carries
                    serverrules::markTriggerRemembered(
                        context.facts, game, watcher.effectId, subject,
                        event.kind == rules::TriggerSpec::Event::Dies ? QString(ZoneNames::TABLE) : event.originZone);
                }
                context.facts.sourceAttachedTo = attachedToWatcher(subjectFacts);
                if (event.kind == rules::TriggerSpec::Event::Attached) {
                    // ValidTarget$ judges the host as this watcher sees it: Self is the host when the watcher is the
                    // permanent something attached to.
                    context.attachedTarget = event.attachedToFacts;
                    context.attachedTarget.youControl =
                        event.attachedToControllerId == watcher.controller->getPlayerId();
                    context.attachedTarget.isSource = watcher.card && watcher.card.data() == event.attachedTo.data();
                    context.controllerIsTurnPlayer = watcher.controller->getPlayerId() == event.turnPlayerId;
                }
                if (event.ownerId >= 0) {
                    context.facts.ownerKnown = true;
                    context.facts.youOwn = event.ownerId == watcher.controller->getPlayerId();
                } else if (rule->subjectOwnedByController) {
                    context.facts.ownerKnown = true; // it was in its controller's hand
                    context.facts.youOwn = context.facts.youControl;
                }
                if (event.kind == rules::TriggerSpec::Event::TokenCreated ||
                    event.kind == rules::TriggerSpec::Event::TokenCreatedOnce) {
                    context.subjectIsController = subjectController == watcher.controller->getPlayerId();
                    context.firstTokenBatch = event.firstTokenBatch;
                }
                if (event.kind == rules::TriggerSpec::Event::AbilityActivated) {
                    context.originZone = event.originZone; // the zone the ability was activated from
                }
                if (event.kind == rules::TriggerSpec::Event::LandPlayed) {
                    context.originZone = event.originZone; // the zone the land was played from
                    // CS7: `ValidSA$ SpellAbility.MayPlaySource`: the permission the land was played through.
                    setThroughSource(context.spell, subject, castSources, watcher.card.data());
                }
                if (event.kind == rules::TriggerSpec::Event::ZoneChanged) {
                    context.originZone = event.originZone;
                    context.destinationZone = event.destinationZone;
                    context.controllerIsTurnPlayer = watcher.controller->getPlayerId() == event.turnPlayerId;
                }
                if (rule->subjectIsDamage) {
                    const int watcherId = watcher.controller->getPlayerId();
                    context.damageTargetYours = event.damagedPlayerId == watcherId;
                    context.damageTarget = event.damagedFacts;
                    context.damageTarget.youControl = context.damageTargetYours;
                    context.damageTarget.sourceAttachedTo = attachedToWatcher(event.damagedFacts);
                    context.damageTarget.isSource = watcher.card && watcher.card.data() == event.damagedCard.data();
                    // F3-10: "whenever that creature is dealt damage": an effect's own watcher knows the set.
                    context.damageTarget.rememberedKnown = context.damageTarget.imprintedKnown = false;
                    context.damageTarget.isRemembered = context.damageTarget.isImprinted = false;
                    if (watcher.effectId >= 0) {
                        serverrules::markTriggerRemembered(context.damageTarget, game, watcher.effectId,
                                                           qobject_cast<const Server_Card *>(event.damagedCard.data()),
                                                           QString());
                    }
                    context.controllerIsTurnPlayer = watcherId == game->getActivePlayer();
                }
                if (event.kind != rules::TriggerSpec::Event::CounterAddedOnce &&
                    event.kind != rules::TriggerSpec::Event::CounterAdded) {
                    context.sourceKnown = event.sourceControllerId >= 0;
                    context.sourceIsController = event.sourceControllerId == watcher.controller->getPlayerId();
                    if (event.kind == rules::TriggerSpec::Event::BecomesTarget) {
                        // ValidSource$ Spell: the stack object that targets is a spell, not an ability.
                        // isOfferedTrigger() is true for trigger offers and activated-ability tokens alike.
                        const auto *source = qobject_cast<const Server_Card *>(event.sourceCard.data());
                        context.sourceIsSpell = source && !source->isOfferedTrigger();
                        context.targetIsPlayer = event.playerSubject;
                        context.targetPlayerIsYou =
                            event.playerSubject && event.controllerId == watcher.controller->getPlayerId();
                    }
                }
                if (rule->subjectIsAttacker) {
                    const int watcherId = watcher.controller->getPlayerId();
                    context.attackedKnown = !event.defenderIsBattle;
                    context.attackedIsPlaneswalker = event.defenderIsPlaneswalker;
                    context.attackedYours = event.defenderPlayerId == watcherId;
                    context.attackAlone = event.attackAlone;
                    // ValidAttackersAmount$: the declaration's attackers (OneTarget: those at this target) as this
                    // watcher sees them.
                    context.declared.clear();
                    for (const auto &other : event.declared) {
                        if (other.controllerId != event.controllerId ||
                            (event.kind == rules::TriggerSpec::Event::AttackersDeclaredOneTarget &&
                             (other.defenderPlayerId != event.defenderPlayerId ||
                              other.defenderCardId != event.defenderCardId))) {
                            continue;
                        }
                        rules::CardFacts seen = other.facts;
                        seen.youControl = other.controllerId == watcher.controller->getPlayerId();
                        seen.isSource = watcher.card && watcher.card.data() == other.card.data();
                        seen.attacking = true;
                        context.declared.append(seen);
                    }
                }
                if (rule->subjectHasBlocker) {
                    context.blocker = event.blockerFacts;
                    context.blocker.youControl = event.blockerControllerId == watcher.controller->getPlayerId();
                    context.blocker.sourceAttachedTo = attachedToWatcher(event.blockerFacts);
                    context.blocker.isSource = watcher.card && watcher.card.data() == event.blockerCard.data();
                    if (event.kind == rules::TriggerSpec::Event::Exploited && watcher.leaverEvent >= 0) {
                        // The exploiter sacrificed itself.
                        context.blocker.isSource =
                            events[watcher.leaverEvent].subjectKey == quintptr(event.blockerCard.data());
                    }
                }
            }
            for (int i = 0; i < prep.specs.size(); ++i) {
                if (!watcher.granted && watcher.effectId < 0 && watcher.printedLost) {
                    continue; // printed triggers removed in layer 6
                }
                const rules::TriggerSpec &spec = prep.specs[i];
                // A printed trigger fires only from the zones it names (TriggerZones$, the battlefield by default; a
                // card that left it was a battlefield watcher); an effect's or a granted trigger has no zone of its
                // own.
                if (!watcher.granted && watcher.effectId < 0 && !spec.watchesFrom(watcher.zone)) {
                    continue;
                }
                // ChangesZone `Phase$`: the card moved while the game is in one of those phases. A phase cannot end
                // with this trigger waiting on the stack (CR 500.2), so the intervening-if of "if it's your main
                // phase" (CR 603.4) holds again when it resolves and needs no second check.
                if (spec.matches(event.kind) && !spec.eventPhases.isEmpty() &&
                    !spec.eventPhases.contains(game->getActivePhase())) {
                    continue;
                }
                if (spec.matches(event.kind) && rule->matches(spec, context) &&
                    watcher.controller->getZones().value(ZoneNames::STACK)) {
                    if (!watcher.granted && watcher.effectId < 0 && watcher.lossUnknown) {
                        reportUnknownLoss(unknownLossKey(w, watcher), watcher.name, QStringLiteral("T:%1").arg(i),
                                          spec.mode, watcher.controller->getPlayerId());
                        continue;
                    }
                    // The intervening-if gate (CheckSVar$, IsPresent$, Condition$) of any mode: when it is false
                    // the trigger is never offered. Unknown still offers it.
                    if ((spec.werewolf == rules::TriggerSpec::WerewolfCondition::NoSpellsLastTurn &&
                         !game->noSpellsCastLastTurn()) ||
                        (spec.werewolf == rules::TriggerSpec::WerewolfCondition::TwoSpellsLastTurn &&
                         !game->aPlayerCastTwoSpellsLastTurn())) {
                        continue; // a werewolf transforms only on its own condition
                    }
                    if (spec.revolt) {
                        // Revolt: a permanent its controller had left the battlefield this turn (CR 603.4).
                        const auto left =
                            game->getTurnHistory()->anyMove(QString(), QStringLiteral("table"),
                                                            rules::ValidSelector::parse(QStringLiteral("Card.YouCtrl")),
                                                            watcher.controller->getPlayerId());
                        if (left && !*left) {
                            continue;
                        }
                    }
                    const rules::Match gate = spec.gate.conditional
                                                  ? serverrules::phaseGateHolds(game, *library, spec, *prep.face,
                                                                                watcher.controller, watcher.card.data())
                                                  : rules::Match::Yes;
                    if (event.kind == rules::TriggerSpec::Event::State ? !stateTriggers(w, i, gate)
                                                                       : gate == rules::Match::No) {
                        continue;
                    }
                    // DisableTriggers: a zone change a static covers causes no trigger of a permanent it covers. Judged
                    // before any doubling or once-per-event bookkeeping, so a disabled trigger leaves no trace and
                    // never gains an extra copy. A ChangesZoneAll batch loses only the cards the static covers.
                    const bool isBatch = event.kind == rules::TriggerSpec::Event::ChangesZoneAll;
                    const bool isMove = isBatch || event.kind == rules::TriggerSpec::Event::Entered ||
                                        event.kind == rules::TriggerSpec::Event::Dies ||
                                        event.kind == rules::TriggerSpec::Event::ZoneChanged;
                    const QString table = ZoneNames::TABLE;
                    const QString origin = event.kind == rules::TriggerSpec::Event::Dies ? table : event.originZone;
                    const QString destination =
                        event.kind == rules::TriggerSpec::Event::Entered ? table : event.destinationZone;
                    QSet<int> disabledBatch;
                    if (!disablers.isEmpty() && watcher.effectId < 0 && (watcher.card || watcher.leaverEvent >= 0)) {
                        const rules::CardFacts watcherFacts = watcherFactsOf(watcher);
                        for (const Doubler &disabler : disablers) {
                            const bool covers =
                                (destination == table && origin != table &&
                                 disabler.spec.destinationZones.contains(table)) ||
                                (origin == table && destination == QLatin1String(ZoneNames::GRAVE) &&
                                 disabler.spec.originZones.contains(table) &&
                                 disabler.spec.destinationZones.contains(QLatin1String(ZoneNames::GRAVE)));
                            if (!isMove || !covers || !watcherFacts.typesKnown ||
                                (disabler.spec.watcherOnBattlefield && (!watcher.card || watcher.zone != table)) ||
                                !watcherMatchesStatic(disabler, watcher, watcherFacts)) {
                                continue;
                            }
                            if (isBatch) {
                                for (int b = 0; b < event.batch.size(); ++b) {
                                    const ZoneBatchCard &entry = event.batch[b];
                                    if (causeMatchesStatic(disabler, entry.facts, entry.controllerId,
                                                           entry.card.data())) {
                                        if (disabler.lossUnknown) {
                                            reportUnknownLoss({quintptr(disabler.card), -1}, disabler.card->getName(),
                                                              QStringLiteral("S:DisableTriggers"), {},
                                                              disabler.controller->getPlayerId());
                                        } else {
                                            disabledBatch.insert(b);
                                        }
                                    }
                                }
                            } else if (causeMatchesStatic(disabler, subjectFacts, subjectController, subject)) {
                                if (disabler.lossUnknown) {
                                    reportUnknownLoss({quintptr(disabler.card), -1}, disabler.card->getName(),
                                                      QStringLiteral("S:DisableTriggers"), {},
                                                      disabler.controller->getPlayerId());
                                } else {
                                    disabledBatch.insert(-1); // the single cause
                                }
                            }
                        }
                        if (disabledBatch.contains(-1)) {
                            continue;
                        }
                        if (!disabledBatch.isEmpty()) {
                            // Every card of the batch this trigger matches is disabled: nothing is left to trigger it.
                            bool anyLeft = false;
                            for (int b = 0; b < context.batch.size() && !anyLeft; ++b) {
                                anyLeft = !disabledBatch.contains(b) &&
                                          spec.validCard.matches(context.batch[b]) == rules::Match::Yes;
                            }
                            if (!anyLeft) {
                                continue;
                            }
                        }
                    }
                    int dealtAmount = -1; // the offer's own event amount, when it is not the event's
                    QString dealtKey;
                    if (event.kind == rules::TriggerSpec::Event::DamageDone && spec.damageDone.once) {
                        // DamageDoneOnce: one offer per watcher, trigger, batch and damaged thing, however many
                        // sources hit it at once; DamageAmount is the total it was dealt in the batch.
                        const QString key = QStringLiteral("%1/%2/%3/%4/%5")
                                                .arg(w)
                                                .arg(i)
                                                .arg(event.damageBatch)
                                                .arg(event.damageToPlayer ? event.damagedPlayerId : -1)
                                                .arg(quintptr(event.damagedCard.data()));
                        const auto seen = onceCandidate.constFind(key);
                        if (seen != onceCandidate.constEnd()) {
                            for (int idx : *seen) {
                                candidates[idx].amount += event.eventAmount;
                            }
                            continue;
                        }
                        dealtKey = key; // recorded into onceCandidate once the candidate is appended below
                        dealtAmount = event.eventAmount;
                    } else if (event.kind == rules::TriggerSpec::Event::DamageDone && spec.damageDone.dealtOnce) {
                        // DamageDealtOnce: one offer per watcher, trigger, damage batch and source, however many
                        // things it hit; DamageAmount is what it dealt in all (only the damage the trigger matches).
                        const QString key = QStringLiteral("dealt/%1/%2/%3/%4")
                                                .arg(w)
                                                .arg(i)
                                                .arg(event.damageBatch)
                                                .arg(quintptr(event.subject.data()));
                        const auto seen = dealtOnceCandidate.constFind(key);
                        if (seen != dealtOnceCandidate.constEnd()) {
                            for (int idx : *seen) {
                                candidates[idx].amount += event.eventAmount;
                            }
                            continue;
                        }
                        dealtKey = key; // recorded only once the candidate is appended below
                        dealtAmount = event.eventAmount;
                    } else if (event.kind == rules::TriggerSpec::Event::DamageDone && spec.damageDone.all) {
                        // DamageAll: one offer per watcher, trigger and simultaneous damage batch; the amount is every
                        // matching hit's damage and the event record names the first matching thing hit.
                        const QString key = QStringLiteral("all/%1/%2/%3").arg(w).arg(i).arg(event.damageBatch);
                        const auto seen = allCandidate.constFind(key);
                        if (seen != allCandidate.constEnd()) {
                            for (int idx : *seen) {
                                candidates[idx].amount += event.eventAmount;
                            }
                            continue;
                        }
                        dealtKey = key;
                        dealtAmount = event.eventAmount;
                    }
                    // TriggerObjectsAttackers$Amount: the declaration's attackers this trigger's ValidAttackers$
                    // matches.
                    int opponentsAttacked = -1;
                    if (event.kind == rules::TriggerSpec::Event::AttackersDeclared ||
                        event.kind == rules::TriggerSpec::Event::AttackersDeclaredOneTarget) {
                        dealtAmount = static_cast<int>(std::count_if(context.declared.cbegin(), context.declared.cend(),
                                                                     [&spec](const rules::CardFacts &attacker) {
                                                                         return spec.validCard.matches(attacker) ==
                                                                                rules::Match::Yes;
                                                                     }));
                        // PlayerCountPropertyYou$OpponentsAttackedThisCombat: the distinct players (or planeswalker
                        // controllers) this watcher's controller attacked in this declaration.
                        QSet<int> defenders;
                        for (const auto &declared : event.declared) {
                            if (declared.controllerId == event.controllerId) {
                                defenders.insert(declared.defenderPlayerId);
                            }
                        }
                        opponentsAttacked = defenders.size();
                    }
                    if (rule->once != rules::TriggerEventRule::Once::Never) {
                        QString key = QStringLiteral("once/%1/%2/%3/%4")
                                          .arg(int(event.kind))
                                          .arg(w)
                                          .arg(i)
                                          .arg(rule->once == rules::TriggerEventRule::Once::PerSubject
                                                   ? quintptr(event.subject.data())
                                                   : quintptr(0));
                        if (rule->once == rules::TriggerEventRule::Once::PerDefender) {
                            // One offer per attacking player and attacked player or planeswalker.
                            key.append(QStringLiteral("/%1/%2/%3")
                                           .arg(event.controllerId)
                                           .arg(event.defenderPlayerId)
                                           .arg(event.defenderCardId));
                        } else if (rule->once == rules::TriggerEventRule::Once::PerTokenBatch) {
                            key.append(QStringLiteral("/%1/%2").arg(event.tokenBatch).arg(event.controllerId));
                        }
                        if (offeredOnce.contains(key)) {
                            continue;
                        }
                        offeredOnce.insert(key);
                    }
                    auto recordOnceIndex = [&](int idx) {
                        if (dealtKey.isEmpty()) {
                            return;
                        }
                        if (event.kind == rules::TriggerSpec::Event::DamageDone && spec.damageDone.once) {
                            onceCandidate[dealtKey].append(idx);
                        } else if (event.kind == rules::TriggerSpec::Event::DamageDone && spec.damageDone.all) {
                            allCandidate[dealtKey].append(idx);
                        } else {
                            dealtOnceCandidate[dealtKey].append(idx);
                        }
                    };
                    QList<int> matchedBatch;
                    if (rule->subjectIsBatch) {
                        // Defined$ TriggeredCards: the batch cards this trigger's own ValidCards$ selector matched.
                        for (int b = 0; b < context.batch.size(); ++b) {
                            if (!disabledBatch.contains(b) &&
                                spec.validCard.matches(context.batch[b]) == rules::Match::Yes) {
                                matchedBatch.append(b);
                            }
                        }
                        dealtAmount = static_cast<int>(matchedBatch.size()); // TriggerCount$Amount
                    }
                    candidates.append({e, w, i, rankOf(watcher.controller->getPlayerId()), -1, dealtAmount,
                                       matchedBatch, opponentsAttacked});
                    if (event.kind == rules::TriggerSpec::Event::AttackersDeclared ||
                        event.kind == rules::TriggerSpec::Event::AttackersDeclaredOneTarget) {
                        // TriggerObjectsAttackers$Valid reads the attackers themselves, filtered at resolve.
                        candidates.last().attackers = context.declared;
                    }
                    recordOnceIndex(int(candidates.size()) - 1);
                    // Panharmonicon: each static whose ValidMode covers this trigger's mode and whose ValidCard (the
                    // watcher) and ValidCause (what caused it) match adds one more offer. Supported statics cover
                    // permanent abilities (battlefield watchers and permanents that just left it, never
                    // graveyard/exile/cycled).
                    const bool permanentWatcher =
                        watcher.effectId < 0 &&
                        (watcher.card ? watcher.zone == table
                                      : (watcher.leaverEvent >= 0 &&
                                         events[watcher.leaverEvent].kind != rules::TriggerSpec::Event::Cycled));
                    if (!doublers.isEmpty() && permanentWatcher) {
                        const rules::CardFacts watcherFacts = watcherFactsOf(watcher);
                        if (watcherFacts.typesKnown) {
                            const bool isDeclared = event.kind == rules::TriggerSpec::Event::AttackersDeclared ||
                                                    event.kind == rules::TriggerSpec::Event::AttackersDeclaredOneTarget;
                            for (const Doubler &doubler : doublers) {
                                using Cause = rules::PanharmoniconStatic::Cause;
                                const rules::PanharmoniconStatic &st = doubler.spec;
                                if (!st.modes.isEmpty() && !st.modes.contains(spec.mode)) {
                                    continue; // ValidMode$ does not cover this trigger
                                }
                                if (st.cause == Cause::Moved &&
                                    !(zoneMatchesStatic(st.originZones, origin) &&
                                      zoneMatchesStatic(st.destinationZones, destination))) {
                                    continue; // Origin$/Destination$ do not cover this move
                                }
                                bool causeOk = true;
                                switch (st.cause) {
                                    case Cause::None:
                                        break;
                                    case Cause::Moved:
                                    case Cause::Subject:
                                        if (rule->subjectIsBatch) {
                                            causeOk = st.validCause.source.isEmpty();
                                            for (int b : matchedBatch) {
                                                const ZoneBatchCard &entry = event.batch[b];
                                                if (causeMatchesStatic(doubler, entry.facts, entry.controllerId,
                                                                       entry.card.data())) {
                                                    causeOk = true;
                                                    break;
                                                }
                                            }
                                        } else {
                                            causeOk =
                                                causeMatchesStatic(doubler, subjectFacts, subjectController, subject);
                                        }
                                        break;
                                    case Cause::Attacker:
                                        if (isDeclared && !event.declared.isEmpty()) {
                                            causeOk = st.validCause.source.isEmpty();
                                            for (const auto &other : event.declared) {
                                                if (other.controllerId != event.controllerId ||
                                                    (event.kind ==
                                                         rules::TriggerSpec::Event::AttackersDeclaredOneTarget &&
                                                     (other.defenderPlayerId != event.defenderPlayerId ||
                                                      other.defenderCardId != event.defenderCardId))) {
                                                    continue;
                                                }
                                                rules::CardFacts seen = other.facts;
                                                seen.youControl =
                                                    other.controllerId == watcher.controller->getPlayerId();
                                                seen.isSource =
                                                    watcher.card && watcher.card.data() == other.card.data();
                                                seen.attacking = true;
                                                if (spec.validCard.matches(seen) == rules::Match::Yes &&
                                                    causeMatchesStatic(doubler, other.facts, other.controllerId,
                                                                       other.card.data(), true)) {
                                                    causeOk = true;
                                                    break;
                                                }
                                            }
                                        } else {
                                            causeOk = causeMatchesStatic(doubler, subjectFacts, subjectController,
                                                                         subject, true);
                                        }
                                        break;
                                    case Cause::Spell:
                                        causeOk = causeMatchesStatic(doubler, event.spell.card, event.controllerId,
                                                                     subject) &&
                                                  playerMatchesStatic(st.validActivator,
                                                                      event.controllerId ==
                                                                          doubler.controller->getPlayerId());
                                        break;
                                    case Cause::Player:
                                        causeOk = playerMatchesStatic(
                                            st.validPlayer, event.controllerId == doubler.controller->getPlayerId());
                                        break;
                                }
                                if (causeOk && watcherMatchesStatic(doubler, watcher, watcherFacts)) {
                                    if (doubler.lossUnknown) {
                                        reportUnknownLoss({quintptr(doubler.card), -1}, doubler.card->getName(),
                                                          QStringLiteral("S:Panharmonicon"), {},
                                                          doubler.controller->getPlayerId());
                                    } else {
                                        candidates.append({e, w, i, rankOf(watcher.controller->getPlayerId()), -1,
                                                           dealtAmount, matchedBatch, opponentsAttacked});
                                        recordOnceIndex(int(candidates.size()) - 1);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // SPELLCAST-SELF: the cast spell is a watcher for its own `ValidCard$ Card.Self` SpellCast triggers ("when you cast
    // this spell": Cascade, Storm-style cards). It is on the stack, not a battlefield watcher, so it is judged here, as
    // a cardless watcher named for the spell, like a leaver.
    for (int e = 0; e < events.size(); ++e) {
        const TriggerEvent &event = events[e];
        auto *caster = qobject_cast<Server_Player *>(game->getPlayers().value(event.controllerId));
        const rules::TriggerEventRule *rule = rules::TriggerModeRegistry::instance().ruleFor(event.kind);
        if (event.kind != rules::TriggerSpec::Event::SpellCast || event.spellTargetEvent || event.spellPaidEvent ||
            !rule || !caster || caster->getConceded() || !caster->getZones().value(ZoneNames::STACK) ||
            event.faceDown) {
            continue;
        }
        // STACK-CASCADE: an `AffectedZone$ Stack | AddKeyword$ Cascade` static gives the spell the cast trigger. One
        // granted watcher per grantor, offered in the grantor's name (its face holds the trigger and `DB$ Cascade`).
        if (auto *spellCard = qobject_cast<Server_Card *>(event.subject.data());
            spellCard && !event.faceDown && spellCard->getZone() &&
            spellCard->getZone()->getName() == QLatin1String(ZoneNames::STACK)) {
            for (const Server_Card *grantor : grantedStackKeywordsOf(game, *library, spellCard).cascadeGrantors) {
                const Prepared &granter = prepare(grantor->getName(), grantor->getActiveFace());
                if (!granter.face || !granter.face->svars.contains(QString::fromLatin1(rules::kStackCascadeTrigger))) {
                    continue;
                }
                Watcher watcher{nullptr, -1, event.name, event.providerId, event.activeFace, caster};
                watcher.granted = true;
                watcher.grantSvars = {QString::fromLatin1(rules::kStackCascadeTrigger)};
                watcher.grantName = grantor->getName();
                watcher.grantProviderId = grantor->getProviderId();
                watcher.effectPrep.face = granter.face;
                const rules::ScriptAbility trigger =
                    rules::effectTriggerLine(granter.face->svars.value(watcher.grantSvars.first()));
                rules::TriggerSpec spec = rules::TriggerSpec::parse(trigger);
                if (!rules::checkTriggerLine(*granter.face, trigger).isEmpty()) {
                    spec.unsupported.append(QStringLiteral("chain")); // never matches
                }
                watcher.effectPrep.specs.append(spec);
                watchers.append(watcher);
                candidates.append({e, int(watchers.size()) - 1, 0, rankOf(caster->getPlayerId())});
            }
        }
        const Prepared &prep = prepare(event.name, event.activeFace);
        if (!prep.face) {
            continue;
        }
        rules::TriggerContext context;
        context.phase = event.phase;
        context.spell = event.spell;
        context.spell.card.isSource = true;
        context.spell.card.youControl = true;
        context.casterIsController = true;
        context.turnPlayerKnown = event.turnPlayerId >= 0;
        context.casterIsTurnPlayer = event.turnPlayerId >= 0 && caster->getPlayerId() == event.turnPlayerId;
        context.controllerIsTurnPlayer = caster->getPlayerId() == event.turnPlayerId;
        context.castHistory = event.castHistory;
        for (rules::SpellFacts &past : context.castHistory) {
            past.card.youControl = true;
        }
        for (int i = 0; i < prep.specs.size(); ++i) {
            const rules::TriggerSpec &spec = prep.specs[i];
            if (!spec.selfOnly || !spec.matches(event.kind) || spec.hasTargetsValid || !rule->matches(spec, context)) {
                continue;
            }
            if (spec.gate.conditional &&
                serverrules::phaseGateHolds(game, *library, spec, *prep.face, caster, nullptr) == rules::Match::No) {
                continue;
            }
            watchers.append({nullptr, e, event.name, event.providerId, event.activeFace, caster});
            candidates.append({e, int(watchers.size()) - 1, i, rankOf(caster->getPlayerId())});
        }
    }
    // Ward (TARGET-KW): a permanent with a Ward keyword, printed or granted, that an opponent's spell now targets. It
    // is a keyword, not a T: line, so it is read from the permanent's effective keywords.
    for (int e = 0; e < events.size(); ++e) {
        const TriggerEvent &event = events[e];
        auto *subject = qobject_cast<Server_Card *>(event.subject.data());
        auto *spell = qobject_cast<Server_Card *>(event.sourceCard.data());
        if (event.kind != rules::TriggerSpec::Event::BecomesTarget || !subject || !spell ||
            event.sourceControllerId < 0 || event.sourceControllerId == event.controllerId ||
            subject->isOfferedTrigger()) {
            continue;
        }
        Server_CardZone *table = subject->getZone();
        auto *owner = table ? qobject_cast<Server_Player *>(table->getPlayer()) : nullptr;
        if (!owner || table->getName() != QLatin1String(ZoneNames::TABLE) || owner->getConceded() ||
            !owner->getZones().value(ZoneNames::STACK)) {
            continue;
        }
        int ordinal = 0;
        for (const QString &keyword : combatKeywordsOf(*library, subject)) {
            QString cost;
            if (!rules::wardCostOf(keyword, cost) || ordinal >= rules::kWardOfferLimit - rules::kWardOfferBase) {
                continue;
            }
            // A face-down Disguise permanent (combatKeywordsOf gives it only Ward {2}) is offered anonymously.
            const bool hidden = subject->getFaceDown();
            watchers.append({subject, -1, hidden ? QStringLiteral("a face-down card") : subject->getName(),
                             hidden ? QString() : subject->getProviderId(),
                             hidden ? QString() : subject->getActiveFace(), owner});
            const int wardOrdinal = ordinal++;
            const int watcherIdx = int(watchers.size()) - 1;
            candidates.append({e, watcherIdx, -1, rankOf(owner->getPlayerId()), wardOrdinal});
            if (!doublers.isEmpty()) {
                const rules::CardFacts subjectFacts = serverrules::factsOf(*library, subject, true);
                if (subjectFacts.typesKnown) {
                    for (const Doubler &doubler : doublers) {
                        if (doubler.spec.modes.isEmpty() &&
                            watcherMatchesStatic(doubler, watchers[watcherIdx], subjectFacts)) {
                            if (doubler.lossUnknown) {
                                reportUnknownLoss({quintptr(doubler.card), -1}, doubler.card->getName(),
                                                  QStringLiteral("S:Panharmonicon"), {},
                                                  doubler.controller->getPlayerId());
                            } else {
                                candidates.append({e, watcherIdx, -1, rankOf(owner->getPlayerId()), wardOrdinal});
                            }
                        }
                    }
                }
            }
        }
    }
    // Every offer, enters triggers included, goes through this APNAP ordering and the flood caps below. Intended.
    evalScope.reset();
    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const Candidate &a, const Candidate &b) { return a.rank < b.rank; });

    const int capPerCommand = room->getServer()->getTriggerOfferCapPerCommand();
    const int capPerPlayer = room->getServer()->getTriggerOfferCapPerPlayer();
    int created = 0, omitted = 0;
    Server_Player *firstCapped = nullptr;
    QHash<QString, int> limitedOffers; // ActivationLimit$ of a watcher with no card left to count on: this command only
    const int turnEpoch = game->getTurnEpoch();
    // G1a: candidates that share a controller, watcher script (name, printing, face up, trigger line) and event kind
    // become one offer token that stands for all of them. The token's current member is its own event record; the
    // others wait in its queue and take its place one resolve at a time. One script's group may span another's
    // candidates within the same player's block (a reordering that player may make anyway); rank changes close all
    // groups, so APNAP order across players is kept.
    struct OpenGroup
    {
        Server_Card *offer = nullptr;
        Server_Player *controller = nullptr;
        QString name, providerId, activeFace;
        int trigger = -1;
        rules::TriggerSpec::Event kind = rules::TriggerSpec::Event::Entered;
        /// A trigger with an ActivationLimit$ or ResolvedLimit$ counts per watcher permanent, so its group is that
        /// permanent's alone (pinned).
        Server_Card *pinned = nullptr;
        /// A granted trigger (AddTrigger$): the granting card and SVar the token stands for.
        bool granted = false;
        QString grantName, grantProviderId, grantSvar;
    };
    // G1a: a player orders their own simultaneous triggers (CR 603.3b), so triggers of one script may group even
    // when another script's triggers sit between them in the sorted list. Never across a player boundary: the
    // open groups are cleared when the seat rank changes.
    QList<OpenGroup> openGroups;
    int openRank = -1;
    const int memberLimit = room->getServer()->getTriggerOfferMemberLimit();
    struct OfferNotice
    {
        Server_Card *offer;
        Server_Player *controller;
        QString name;
    };
    QList<OfferNotice> offerNotices; // sent after the loop, when each group knows its size
    for (const Candidate &c : candidates) {
        if (c.rank != openRank) {
            openGroups.clear();
            openRank = c.rank;
        }
        TriggerEvent dealtCopy;
        if (c.amount >= 0) {
            dealtCopy = events[c.event];
            dealtCopy.eventAmount = c.amount;
        }
        const TriggerEvent &event = c.amount >= 0 ? dealtCopy : events[c.event];
        const Watcher &watcher = watchers[c.watcher];
        Server_Player *controller = watcher.controller;
        const bool fromEffect = watcher.effectId >= 0 && c.ward < 0;
        const bool granted = watcher.granted && c.ward < 0;
        // The trigger's limits and the face its line is on (a ward offer has none of these).
        const rules::CardFace *face = nullptr;
        int limit = 0, limitKey = 0, resolvedLimit = 0;
        QString grantSvar;
        bool staticRun = false; // M1-2: a `Static$ True` line the runner resolves at the end of the command
        if (c.ward < 0) {
            const Prepared &prep =
                fromEffect || granted ? watcher.effectPrep : prepare(watcher.name, watcher.activeFace);
            face = prep.face;
            const rules::TriggerSpec &spec = prep.specs.value(c.trigger);
            grantSvar = granted ? watcher.grantSvars.value(c.trigger) : QString();
            staticRun = !granted && spec.staticRuns && !spec.staticCleanup;
            // M1-4: a spell cast through several permissions gets an ordinary offer from each; the player keeps the
            // right one, so none of them runs by itself.
            if (staticRun && event.kind == rules::TriggerSpec::Event::SpellCast &&
                (spec.spellFilter.usesSource() || spec.spellAbilityFilter.usesSource())) {
                const auto *spellCard = qobject_cast<const Server_Card *>(event.subject.data());
                staticRun = !spellCard || game->getPlayBook().castSourcesOf(spellCard).size() <= 1;
            }
            // TriggerController$ TriggeredCardController: a static run belongs to the controller of the card that
            // moved, not to the watcher's controller (the parser only accepts it for `Static$ True` lines).
            if (staticRun && spec.triggerControllerIsCard) {
                if (auto *movedController =
                        qobject_cast<Server_Player *>(game->getPlayers().value(event.controllerId, nullptr))) {
                    controller = movedController;
                }
            }
            limit = spec.activationLimit;
            limitKey = granted ? grantedActivationKey(watcher.grantName, grantSvar)
                               : rules::TriggerSpec::activationKey(c.trigger);
            resolvedLimit = fromEffect || granted ? 0 : spec.resolvedLimit;
        }
        Server_CardZone *stack = controller->getZones().value(ZoneNames::STACK);
        const QString limitedKey = QStringLiteral("%1/%2/%3")
                                       .arg(controller->getPlayerId())
                                       .arg(fromEffect ? QStringLiteral("fx%1").arg(watcher.effectId) : watcher.name)
                                       .arg(limitKey);
        // ResolvedLimit$ N: the offer is skipped once N of this trigger have resolved this turn (declines don't count;
        // the resolver counts, and checks again for offers made together).
        const bool resolvedFull =
            resolvedLimit > 0 && watcher.card &&
            watcher.card->getActivationCount(rules::TriggerSpec::resolvedKey(c.trigger), turnEpoch) >= resolvedLimit;
        OpenGroup *grp = nullptr;
        if (c.ward < 0 && !fromEffect) {
            for (OpenGroup &open : openGroups) {
                if (open.offer && open.controller == controller && open.name == watcher.name &&
                    open.providerId == watcher.providerId && open.activeFace == watcher.activeFace &&
                    open.trigger == c.trigger && open.kind == event.kind && open.granted == granted &&
                    open.grantName == watcher.grantName && open.grantProviderId == watcher.grantProviderId &&
                    open.grantSvar == grantSvar &&
                    open.pinned == ((limit > 0 || resolvedLimit > 0) ? watcher.card.data() : nullptr)) {
                    grp = &open;
                    break;
                }
            }
        }
        if (grp) {
            if ((limit > 0 && watcher.card->getActivationCount(limitKey, turnEpoch) >= limit) || resolvedFull) {
                continue; // this member would have been skipped on its own
            }
            // Joins the open group: no new token, so no cap counts it; only the member limit does.
            if (grp->offer->getOfferCount() >= memberLimit) {
                ++omitted;
                firstCapped = firstCapped ? firstCapped : controller;
                continue;
            }
            OfferedMember member{eventRecordFor(event, c.matchedBatch, c.opponentsAttacked, c.attackers),
                                 watcher.card.data(), -1};
            if ((event.kind == rules::TriggerSpec::Event::Entered ||
                 event.kind == rules::TriggerSpec::Event::SpellCast) &&
                watcher.card && watcher.card.data() == event.subject.data() && watcher.card->getXPaid() >= 0) {
                member.xPaid = watcher.card->getXPaid();
            }
            if (limit > 0) {
                watcher.card->addActivation(limitKey, turnEpoch);
            }
            grp->offer->appendOfferedMember(member);
            continue;
        }
        int pending = 0;
        for (const Server_Card *card : stack->getCards()) {
            pending += card->isOfferedTrigger() && !card->isOfferedAbility() ? 1 : 0;
        }
        if (created >= capPerCommand || pending >= capPerPlayer) {
            ++omitted;
            firstCapped = firstCapped ? firstCapped : controller;
            continue;
        }
        if (c.ward >= 0) {
            // An undone Ward resolve puts the spell and its Ward offer back on the stack. Targeting again must not
            // add a second offer for the same spell, permanent and Ward; a doubled Ward still gets each of its offers.
            const Server_Card *wardSpell = qobject_cast<Server_Card *>(event.sourceCard.data());
            const Server_Card *wardSubject = watcher.card.data();
            int wanted = 0;
            for (const Candidate &other : candidates) {
                if (other.ward == c.ward && watchers[other.watcher].card.data() == wardSubject &&
                    qobject_cast<Server_Card *>(events[other.event].sourceCard.data()) == wardSpell) {
                    ++wanted;
                }
            }
            int alreadyOffered = 0;
            for (const Server_Card *card : stack->getCards()) {
                if (card->isOfferedTrigger() && card->getOfferedTrigger() == rules::kWardOfferBase + c.ward &&
                    card->getOfferedTriggerSource() == wardSubject && card->getOfferedEventCard() == wardSpell) {
                    ++alreadyOffered;
                }
            }
            // Offers made earlier in this loop are on the stack too, so a doubled Ward stops at `wanted`.
            if (alreadyOffered >= wanted) {
                continue;
            }
            const QString text =
                QStringLiteral(
                    "Trigger: Ward. Resolve it, and the controller of the spell that targeted %1 pays or it is "
                    "countered. Move it away to decline.")
                    .arg(watcher.name)
                    .left(MAX_TEXT_LENGTH);
            Server_Card *offer = controller->createTokenCard(
                stack, {watcher.name, watcher.providerId}, stack->getCards().size(), 0, text, true, ges, false,
                QString(), QString(), AbilityTokenMark{watcher.card.data(), -1, rules::kWardOfferBase + c.ward});
            offer->setOfferedEvent(wardEventRecordFor(event));
            ++created;
            if (createdOut) {
                createdOut->append({controller->getPlayerId(), offer->getId()});
            }
            Event_GameLogNotice notice;
            notice.set_notice_type(Event_GameLogNotice::TRIGGER_OFFERED);
            notice.set_card_id(offer->getId());
            notice.set_card_name(watcher.name.toStdString());
            ges.enqueueGameEvent(notice, controller->getPlayerId());
            continue; // a Ward offer never groups
        }
        // ActivationLimit$ N: a trigger is offered N times a turn at most. The count lives on the watcher
        // (Server_Card::addActivation, per turn, server-only like an ability's), so it is kept across a reconnect; the
        // offer token gives its use back when it is withdrawn by an undo (effectsupport::withdrawOffers).
        if (limit > 0 && (watcher.card ? watcher.card->getActivationCount(limitKey, turnEpoch)
                          : fromEffect ? game->effectOfferCount(limitedKey)
                                       : limitedOffers.value(limitedKey)) >= limit) {
            continue;
        }
        if (resolvedFull) {
            continue;
        }
        if (fromEffect && face && rules::effectTriggerEndsEffect(face->svars, watcher.effectSvars.value(c.trigger))) {
            endEffectStatic(game, watcher.effectId, watcher.name);
            continue;
        }
        const rules::ScriptAbility line =
            fromEffect ? rules::effectTriggerLine(face->svars.value(watcher.effectSvars.value(c.trigger)), true)
            : granted  ? rules::effectTriggerLine(face->svars.value(grantSvar))
                       : face->triggers[c.trigger];
        Server_Card *offer = controller->createTokenCard(
            stack,
            granted ? CardRef{watcher.grantName, watcher.grantProviderId} : CardRef{watcher.name, watcher.providerId},
            stack->getCards().size(), 0, annotationFor(line, textNameOf(watcher, face), event.kind), true, ges, false,
            QString(), QString(),
            AbilityTokenMark{fromEffect ? nullptr : watcher.card.data(), -1,
                             fromEffect ? rules::effectTriggerOfferIndex(watcher.effectId, c.trigger)
                             : granted  ? rules::kGrantedTriggerOffer
                                        : c.trigger});
        // A card that left is no longer a permanent to act on; the resolver finds its face by the token's name.
        // An effect's offer names the effect (the resolver finds its trigger line through the game's effect list) and
        // has no source permanent.
        if (granted) {
            offer->setOfferedTriggerSvar(grantSvar);
        }
        if ((event.kind == rules::TriggerSpec::Event::Entered || event.kind == rules::TriggerSpec::Event::SpellCast) &&
            !fromEffect && watcher.card && watcher.card.data() == event.subject.data() &&
            watcher.card->getXPaid() >= 0) {
            offer->setXPaid(watcher.card->getXPaid());
        }
        offer->setOfferedEvent(eventRecordFor(event, c.matchedBatch, c.opponentsAttacked, c.attackers));
        if (limit > 0) {
            if (watcher.card) {
                watcher.card->addActivation(limitKey, turnEpoch);
                offer->setActivationCounted(true, turnEpoch);
            } else if (fromEffect) {
                game->addEffectOffer(limitedKey);
                offer->setActivationCounted(true, turnEpoch);
                offer->setActivationCountedEffectKey(limitedKey);
            } else {
                ++limitedOffers[limitedKey];
            }
        }
        ++created;
        if (event.kind == rules::TriggerSpec::Event::State) {
            game->getStateTriggerLatches().insert(stateKey(c.watcher, c.trigger), game->getResolvesRecorded());
        }
        if (fromEffect) {
            game->markEffectStaticFired(
                watcher.effectId); // a delayed trigger fires once (an ordinary effect trigger ignores this)
        }
        if (createdOut) {
            createdOut->append({controller->getPlayerId(), offer->getId()});
        }
        offerNotices.append({offer, controller, watcher.name});
        if (staticRun) {
            game->queueStaticOffer(controller->getPlayerId(), offer->getId());
            continue; // never opens or joins a group: it resolves alone
        }
        // A trigger with a plain event can take later candidates into its token; one with a per-watcher limit only
        // from the same watcher permanent.
        const bool limited = limit > 0 || resolvedLimit > 0;
        if (!fromEffect && event.kind != rules::TriggerSpec::Event::State && (!limited || watcher.card)) {
            openGroups.append({offer, controller, watcher.name, watcher.providerId, watcher.activeFace, c.trigger,
                               event.kind, limited ? watcher.card.data() : nullptr, granted,
                               granted ? watcher.grantName : QString(), granted ? watcher.grantProviderId : QString(),
                               grantSvar});
        }
    }
    for (const OfferNotice &entry : offerNotices) {
        if (entry.offer->getOfferCount() > 1) {
            effectsupport::refreshOfferGroupText(entry.controller, entry.offer, ges);
        }
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::TRIGGER_OFFERED);
        notice.set_card_id(entry.offer->getId());
        notice.set_card_name(entry.name.toStdString());
        if (entry.offer->getOfferCount() > 1) {
            notice.set_value(entry.offer->getOfferCount());
        }
        ges.enqueueGameEvent(notice, entry.controller->getPlayerId());
    }
    if (omitted > 0) {
        Event_GameLogNotice notice;
        notice.set_notice_type(Event_GameLogNotice::TRIGGER_FLOOD_CAPPED);
        notice.set_value(omitted);
        notice.set_reason(
            QStringLiteral("%1 additional triggers omitted; resolve manually").arg(omitted).toStdString());
        ges.enqueueGameEvent(notice, firstCapped->getPlayerId());
    }
}

void offerAttackCosts(Server_Game *game,
                      const QList<TriggerEvent> &attackEvents,
                      GameEventStorage &ges,
                      QList<QPair<int, int>> *createdOut)
{
    if (attackEvents.isEmpty() || !game->getAutomateCardEffects()) {
        return;
    }
    Server_Room *room = game->getRoom();
    const rules::CardScriptLibrary *library = room ? room->getServer()->getCardScriptLibrary() : nullptr;
    if (!library) {
        return;
    }
    for (const TriggerEvent &event : attackEvents) {
        if (event.kind != rules::TriggerSpec::Event::Attacks) {
            continue;
        }
        auto *card = qobject_cast<Server_Card *>(event.subject.data());
        Server_CardZone *table = card ? card->getZone() : nullptr;
        auto *controller = table ? qobject_cast<Server_Player *>(table->getPlayer()) : nullptr;
        Server_CardZone *stack = controller ? controller->getZones().value(ZoneNames::STACK) : nullptr;
        const rules::CardFace *face = card && !card->getFaceDown() ? serverrules::faceOf(*library, card) : nullptr;
        if (!stack || !face || controller->getConceded() || table->getName() != QLatin1String(ZoneNames::TABLE)) {
            continue;
        }
        for (const rules::ScriptAbility &line : face->statics) {
            const rules::OptionalAttackCost cost = rules::OptionalAttackCost::parse(line);
            if (!cost.isSupported() || (!cost.triggerSvar.isEmpty() && !face->svars.contains(cost.triggerSvar))) {
                continue;
            }
            QString text = line.param(QStringLiteral("Description")).trimmed();
            text.replace(QLatin1String("CARDNAME"), card->getName());
            text = QStringLiteral("Exert: %1 Resolve to exert it and run the effect, or move it away to decline.")
                       .arg(text)
                       .left(MAX_TEXT_LENGTH);
            Server_Card *offer = controller->createTokenCard(
                stack, {card->getName(), card->getProviderId()}, stack->getCards().size(), 0, text, true, ges, false,
                QString(), QString(), AbilityTokenMark{card, -1, rules::kAttackCostOffer});
            offer->setOfferedTriggerSvar(cost.triggerSvar);
            offer->setOfferedEvent(eventRecordFor(event));
            if (createdOut) {
                createdOut->append({controller->getPlayerId(), offer->getId()});
            }
            Event_GameLogNotice notice;
            notice.set_notice_type(Event_GameLogNotice::TRIGGER_OFFERED);
            notice.set_card_id(offer->getId());
            notice.set_card_name(card->getName().toStdString());
            ges.enqueueGameEvent(notice, controller->getPlayerId());
        }
    }
}

bool offeredByAutomation(const TriggerEvent &event)
{
    using Event = rules::TriggerSpec::Event;
    static const QList<Event> kinds = {
        Event::ChangesZoneAll, Event::ZoneChanged,
        // DESTROYALL-DIES: a permanent an effect (a mass destroy or sacrifice, a destroy, a paid sacrifice) put
        // into a graveyard dies exactly as a hand-made move does; the move hook notes the same event for both.
        Event::Dies, Event::Cycled, Event::Discarded, Event::DiscardedAll, Event::Sacrificed, Event::Exploited,
        Event::TapsForMana, Event::LifeLost,
        Event::Drawn, // a Draw effect's cards
        Event::Taps, Event::Untaps, Event::BecomeMonstrous,
        Event::TurnFaceUp, // a SetState effect turned a face-down permanent up (the flip hook notes the same event)
        // counters an effect or an ability put on or took off (costs too)
        Event::CounterAddedOnce, Event::CounterAdded, Event::CounterRemovedOnce, Event::CounterRemoved,
        Event::Transformed, Event::Scry, Event::Surveil, Event::RingTempts, Event::RingTemptsPlayer,
        Event::DungeonCompleted, // a venture reached a dungeon's bottom room (the venture handler notes it)
        Event::ExhaustActivated, Event::AbilityActivated,
        // CLASHED-TRIGGER: Clash resolves across one or more prompt-answer commands, not a manual move.
        Event::Clashed, Event::RolledDie, Event::RolledDieOnce, Event::FlippedCoin,
        // ManaExpend: mana spent to pay a spell's cost via PAY_COST / PROMPT_RESPONSE.
        Event::ManaExpend,
        // TokenCreated / TokenCreatedOnce: automated or manual token creation (also expanded from Entered tokens).
        Event::TokenCreated, Event::TokenCreatedOnce,
        // Attached: a card an effect (Attach, Equip, a token entering attached, an ETB attached) attached to a host.
        Event::Attached,
        // ETB: a token an effect created, or a card an effect moved there, entered the battlefield.
        Event::Entered};
    // CS3: the cost-paid event of a free cast an effect made (`Spell.ManaSpent EQ0`). The cast event itself stays
    // manual here: only the paid event is raised by the resolve.
    if (event.kind == Event::SpellCast && event.spellPaidEvent) {
        return true;
    }
    return kinds.contains(event.kind);
}

void Server_Game::runStaticOffers(GameEventStorage &ges, bool joinCause)
{
    constexpr int kMaxPasses = 8;
    QList<QPair<int, int>> queue;
    queue.swap(staticOfferQueue);
    if (queue.isEmpty()) {
        return;
    }
    const rules::CardScriptLibrary *library = getRoom()->getServer()->getCardScriptLibrary();
    // An open question leaves the offers as ordinary ones, as does a game that is not automated.
    if (!library || !getAutomateCardEffects() || !getGameStarted() || getPendingResolve()) {
        return;
    }
    joinCause = joinCause && hasResolveHistory() && lastResolveRecord().kind == ResolveRecord::Spell;
    ResolveRecord first;
    ResolveRecord all; // what every resolve here recorded, for one undo unit
    QList<QPair<int, int>> madeOffers;
    bool any = false;
    int firstPlayerId = -1;
    QString firstName;
    for (int pass = 0; pass < kMaxPasses && !queue.isEmpty(); ++pass) {
        bool progressed = false;
        for (const QPair<int, int> &entry : queue) {
            auto *player = qobject_cast<Server_Player *>(getPlayers().value(entry.first, nullptr));
            Server_CardZone *stack = player ? player->getZones().value(ZoneNames::STACK) : nullptr;
            Server_Card *card = stack ? stack->getCard(entry.second) : nullptr;
            if (!card || !card->isOfferedTrigger()) {
                continue; // gone, or taken by something else
            }
            if (getPendingResolve()) {
                break;
            }
            const QString cardName = card->getName();
            ResolveRecord record;
            PromptCursor cursor; // no answers and no pausing: a question leaves the offer as it is
            QString warning;
            const int gapsBefore = gapRecorder().total();
            const QString reason =
                CardEffectResolver(this, player, *library).resolve(card, stack, ges, &record, &warning, &cursor);
            if (!reason.isEmpty() || cursor.needed.valid || cursor.paused) {
                if (gapRecorder().total() == gapsBefore) {
                    gaplog::recordGap(this, QStringLiteral("refused:static"), cardName, {}, {},
                                      reason.isEmpty() ? QStringLiteral("the chain needs an answer") : reason,
                                      QStringLiteral("resolve"));
                }
                continue; // refused or asking: nothing changed, the offer stays an ordinary one
            }
            if (!any) {
                first = record;
                firstPlayerId = player->getPlayerId();
                firstName = cardName;
                any = true;
            } else {
                all.steps.append(record.steps);
            }
            all.offeredTokens.append(record.offeredTokens);
            all.resolvedLimitUses.append(record.resolvedLimitUses);
            all.citysBlessingGrantedTo.append(record.citysBlessingGrantedTo);
            progressed = true;
            Event_GameLogNotice notice;
            notice.set_card_name(cardName.toStdString());
            notice.set_notice_type(Event_GameLogNotice::CARD_RESOLVED);
            if (!warning.isEmpty()) {
                notice.set_notice_type(Event_GameLogNotice::CARD_PARTIALLY_RESOLVED);
                notice.set_reason(warning.toStdString());
            }
            ges.enqueueGameEvent(notice, player->getPlayerId());
            recomputeStatics(ges);
        }
        if (!progressed) {
            break;
        }
        applyEnterReplacements(ges);
        QList<QPair<int, int>> created;
        offerZoneBatches(ges, &created);
        madeOffers.append(created);
        queue.clear();
        queue.swap(staticOfferQueue); // static offers this pass made run in the next one
    }
    // Offers past the last pass stay ordinary.
    staticOfferQueue.clear();
    if (!any) {
        return;
    }
    all.offeredTokens.append(madeOffers);
    openDeferredEnterPrompt(ges);
    if (joinCause) {
        all.steps = first.steps + all.steps;
        joinToLastResolve(all);
        return;
    }
    // After combat damage, a manual move or a phase change there is no spell record to join: one of its own, with
    // no spell to put back (noSpell).
    first.steps.append(all.steps);
    first.offeredTokens = all.offeredTokens;
    first.resolvedLimitUses = all.resolvedLimitUses;
    first.citysBlessingGrantedTo = all.citysBlessingGrantedTo;
    first.kind = ResolveRecord::Spell;
    first.noSpell = true;
    first.spellCardId = -1;
    first.spellWasToken = false;
    first.spellName = firstName;
    first.casterPlayerId = firstPlayerId;
    pushResolveRecord(first);
}
