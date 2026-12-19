#include "turn_history.h"

namespace rules
{

namespace
{
/// Overlays the trigger objects a resolve is about onto one stored move snapshot, so `TriggeredCard` and kin answer
/// there as they do on live facts. An unknown card identity leaves the property unanswerable rather than guessing.
void overlayTriggeredObjects(CardFacts &facts, quintptr card, const TriggeredObjectIds &objects)
{
    if (card == 0) {
        return;
    }
    if (objects.card != 0) {
        facts.triggeredCardObject.known = true;
        facts.triggeredCardObject.isObject = objects.card == card;
    }
    if (objects.attacker != 0) {
        facts.triggeredAttackerObject.known = true;
        facts.triggeredAttackerObject.isObject = objects.attacker == card;
    }
    if (objects.newCard != 0) {
        facts.triggeredNewCardObject.known = true;
        facts.triggeredNewCardObject.isObject = objects.newCard == card;
    }
    if (objects.targetKnown) {
        facts.triggeredTargetObject.known = true;
        facts.triggeredTargetObject.isObject = objects.target != 0 && objects.target == card;
    }
}
} // namespace

void TurnHistory::addMove(const TurnMove &move)
{
    if (moves.size() >= kMaxEntries) {
        movesTruncated = true;
        return;
    }
    moves.append(move);
}

void TurnHistory::addCast(const TurnCast &cast)
{
    if (casts.size() >= kMaxEntries) {
        castsTruncated = true;
        return;
    }
    casts.append(cast);
}

void TurnHistory::addSacrifice(const TurnSacrifice &sac)
{
    if (sacrifices.size() >= kMaxEntries) {
        sacrificesTruncated = true;
        return;
    }
    sacrifices.append(sac);
}

std::optional<int>
TurnHistory::countMoves(const QString &to, const QString &from, const ValidSelector &selector, int viewerId) const
{
    int total = 0;
    bool unknown = false;
    for (const TurnMove &move : moves) {
        if ((!to.isEmpty() && move.to != to) || (!from.isEmpty() && move.from != from)) {
            continue;
        }
        CardFacts facts = move.facts;
        facts.youControl = move.controllerId == viewerId;
        facts.ownerKnown = move.ownerId >= 0;
        facts.youOwn = move.ownerId == viewerId;
        overlayTriggeredObjects(facts, move.card, triggeredObjects);
        const Match m = selector.matches(facts);
        if (m == Match::Unknown) {
            unknown = true;
        } else if (m == Match::Yes) {
            ++total;
        }
    }
    // A move that could not be judged may or may not have counted: only an answer that no unknown can change stands.
    if (unknown || movesTruncated) {
        return std::nullopt;
    }
    return total;
}

std::optional<bool>
TurnHistory::anyMove(const QString &to, const QString &from, const ValidSelector &selector, int viewerId) const
{
    bool unknown = movesTruncated;
    for (const TurnMove &move : moves) {
        if ((!to.isEmpty() && move.to != to) || (!from.isEmpty() && move.from != from)) {
            continue;
        }
        CardFacts facts = move.facts;
        facts.youControl = move.controllerId == viewerId;
        facts.ownerKnown = move.ownerId >= 0;
        facts.youOwn = move.ownerId == viewerId;
        overlayTriggeredObjects(facts, move.card, triggeredObjects);
        const Match m = selector.matches(facts);
        if (m == Match::Yes) {
            return true;
        }
        unknown = unknown || m == Match::Unknown;
    }
    if (unknown) {
        return std::nullopt;
    }
    return false;
}

std::optional<int>
TurnHistory::countCasts(const SpellFilter &filter, int viewerId, std::optional<quintptr> sourceCard) const
{
    // Q1b: `CastSaSource` compares a cast entry with the resolving source. The source's mana cost is read from its
    // own cast entry (a resolving spell was cast this turn), so the `$CardManaCost` form needs no board.
    QString sourceManaCost;
    bool sourceManaCostKnown = false;
    if (sourceCard) {
        for (const TurnCast &cast : casts) {
            if (cast.card == *sourceCard) {
                sourceManaCost = cast.spell.card.manaCost;
                sourceManaCostKnown = cast.spell.card.manaCostKnown;
                break;
            }
        }
    }
    int total = 0;
    for (const TurnCast &cast : casts) {
        SpellFacts spell = cast.spell;
        spell.card.youControl = cast.casterId == viewerId;
        if (sourceCard && cast.card) {
            const bool isSource = cast.card == *sourceCard;
            spell.card.castSaSourceKnown = true;
            spell.card.castSaSource = isSource;
            spell.card.castSaSourceManaCostKnown = true;
            spell.card.castSaSourceManaCost = isSource;
        } else if (sourceManaCostKnown && spell.card.manaCostKnown) {
            spell.card.castSaSourceManaCostKnown = true;
            spell.card.castSaSourceManaCost = spell.card.manaCost == sourceManaCost;
        }
        const Match m = filter.matches(spell);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        total += m == Match::Yes ? 1 : 0;
    }
    if (castsTruncated) {
        return std::nullopt;
    }
    return total;
}

bool TurnHistory::noWarpCast() const
{
    if (castsTruncated) {
        return false;
    }
    for (const TurnCast &cast : casts) {
        if (!cast.spell.card.keywordsKnown) {
            return false;
        }
        for (const QString &keyword : cast.spell.card.keywords) {
            if (keyword.startsWith(QLatin1String("Warp"))) {
                return false;
            }
        }
    }
    return true;
}

std::optional<int> TurnHistory::countSacrifices(const ValidSelector &selector, int viewerId, SacrificeScope scope) const
{
    int total = 0;
    bool unknown = false;
    for (const TurnSacrifice &sac : sacrifices) {
        if ((scope == SacrificeScope::You && sac.playerId != viewerId) ||
            (scope == SacrificeScope::Opponents && sac.playerId == viewerId)) {
            continue;
        }
        CardFacts facts = sac.facts;
        facts.youControl = sac.playerId == viewerId;
        facts.ownerKnown = sac.ownerId >= 0;
        facts.youOwn = sac.ownerId == viewerId;
        const Match m = selector.matches(facts);
        if (m == Match::Unknown) {
            unknown = true;
        } else if (m == Match::Yes) {
            ++total;
        }
    }
    if (unknown || sacrificesTruncated) {
        return std::nullopt;
    }
    return total;
}

void TurnHistory::addNonCombatDamage(const TurnDamage &damage)
{
    if (nonCombatDamage.size() >= kMaxEntries) {
        damageTruncated = true;
        return;
    }
    nonCombatDamage.append(damage);
}

void TurnHistory::addCounters(const TurnCounters &counters)
{
    if (countersAdded.size() >= kMaxEntries) {
        countersTruncated = true;
        return;
    }
    countersAdded.append(counters);
}

std::optional<int> TurnHistory::countCounters(const QString &kind,
                                              bool byViewer,
                                              const ValidSelector &selector,
                                              int viewerId,
                                              const std::optional<QPair<quintptr, int>> &source) const
{
    int total = 0;
    for (const TurnCounters &entry : countersAdded) {
        if ((byViewer && entry.putterId != viewerId) || (kind != QLatin1String("Any") && entry.kind != kind)) {
            continue;
        }
        CardFacts facts = entry.facts;
        facts.youControl = entry.controllerId == viewerId;
        facts.isSource = source && entry.card == *source;
        const Match m = selector.matches(facts);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        total += m == Match::Yes ? entry.amount : 0;
    }
    if (countersTruncated) {
        return std::nullopt;
    }
    return total;
}

std::optional<int> TurnHistory::countNonCombatDamage(const ValidSelector &source, int viewerId) const
{
    int total = 0;
    bool unknown = false;
    for (const TurnDamage &damage : nonCombatDamage) {
        CardFacts facts = damage.facts;
        facts.youControl = damage.controllerId == viewerId;
        const Match m = source.matches(facts);
        if (m == Match::Unknown) {
            unknown = true;
        } else if (m == Match::Yes) {
            total += damage.amount;
        }
    }
    if (unknown || damageTruncated) {
        return std::nullopt;
    }
    return total;
}

} // namespace rules
