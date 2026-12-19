#ifndef COCKATRICE_RULES_TURN_HISTORY_H
#define COCKATRICE_RULES_TURN_HISTORY_H

#include "trigger_spellcast.h"
#include "valid_selector.h"

#include <QHash>
#include <QList>
#include <QPair>
#include <QSet>
#include <QString>
#include <optional>

namespace rules
{

/// A card that changed zones this turn, as it was when it left (last-known facts).
struct TurnMove
{
    QString from;          ///< the zone name left (`table`, `grave`, `hand`, ...)
    QString to;            ///< the zone name entered
    int controllerId = -1; ///< who controlled it on the battlefield side of the move, or the owner otherwise
    int ownerId = -1;      ///< -1 when not known
    CardFacts facts;       ///< typesKnown is false when the card was hidden (a face-down card, a hand or library move)
    /// The moved card's identity (only compared, never followed), for the Triggered* selector overlay. 0: unknown.
    quintptr card = 0;
    /// A created token's identity and zone-change count ({0, 0}: not a created token). It is noted before its script is
    /// set, so its facts are filled in again when its enters replacements apply.
    QPair<quintptr, int> token = {0, 0};
};

/// A spell cast this turn.
struct TurnCast
{
    int casterId = -1;
    SpellFacts spell;
    /// The cast card's identity (only compared, never followed), for `CastSaSource`; 0 when not recorded.
    quintptr card = 0;
};

/// A permanent sacrificed this turn, as it was when sacrificed (last-known facts).
struct TurnSacrifice
{
    int playerId = -1; ///< the player who sacrificed it
    int ownerId = -1;  ///< -1 when not known
    CardFacts facts;   ///< typesKnown is false when hidden (face-down)
};

/// Noncombat damage one source dealt this turn, with the source as it was when it dealt it (last-known facts).
struct TurnDamage
{
    int controllerId = -1; ///< who controlled the source then
    int amount = 0;        ///< damage actually dealt (prevented damage is not recorded)
    CardFacts facts;
};

/// Counters put on a permanent this turn, with the permanent as it was then.
struct TurnCounters
{
    int putterId = -1;     ///< who put them
    int controllerId = -1; ///< who controlled the permanent
    QString kind;          ///< the Forge counter name (`P1P1`, `LORE`, ...)
    int amount = 0;
    QPair<quintptr, int> card; ///< identity and zone-change count
    CardFacts facts;
};

/// The trigger objects a resolving ability is about, as identities (card addresses, only compared), for the
/// `TriggeredCard` / `TriggeredAttacker` / `TriggeredNewCard` / `TriggeredTarget` selector properties when a
/// selector matches this turn's stored snapshots. 0 is not that object; targetKnown says the event supplied a
/// target at all (a damage trigger that hit a player has none, so `!TriggeredTarget` holds for every card).
struct TriggeredObjectIds
{
    quintptr card = 0;
    quintptr attacker = 0;
    quintptr newCard = 0;
    quintptr target = 0;
    bool targetKnown = false;
};

/**
 * What happened this turn, for the Forge counts that look back (`Count$LifeYouGainedThisTurn`, `Count$Morbid`,
 * `Count$ThisTurnEntered_...`, `Count$ThisTurnCast_...`, `Count$YouDrewThisTurn`, `Count$AttackersDeclared`,
 * `Count$LifeOppsLostThisTurn`). The server keeps one per game, clears it when a turn begins, and restores it when a
 * resolve is undone. Plain data, so a copy is a snapshot. Anything it could not keep (more moves than kMaxEntries)
 * makes the move and cast counts unknown rather than wrong.
 */
struct TurnHistory
{
    static constexpr int kMaxEntries = 400;

    enum class SacrificeScope
    {
        AnyPlayer,
        You,
        Opponents,
    };

    /// The trigger objects matched selectors should see (`Count$ThisTurnEntered_... +!TriggeredCard`). The server
    /// sets it on the shallow copy a BoardView holds while a trigger resolves, never on the game's own history.
    TriggeredObjectIds triggeredObjects;

    QHash<int, int> lifeGained; ///< by player id
    QHash<int, int> lifeLost;
    QHash<int, int> drawn;
    QHash<int, int> landPlays; ///< lands each player has played this turn (PLAY-PERMISSION); advisory, see Server_Game
    QHash<int, int> attackersDeclared; ///< creatures declared as attackers by each player
    QHash<int, int> discarded;         ///< cards each player discarded this turn
    QHash<int, int> crimes;            ///< crimes each player committed this turn (CR 700.13, `CommittedCrimeThisTurn`)
    /// TokenCreatedOnce (OnlyFirst$): each player's first token-creation batch id this turn (absent if none yet).
    QHash<int, int> firstTokenBatch;
    /// ManaExpend (CR 700.14): total mana each player has spent this turn to cast spells.
    QHash<int, int> manaSpentCastingSpells;
    /// The previous turn's lifeLost and drawn, carried over when a turn begins.
    QHash<int, int> lifeLostLastTurn;
    QHash<int, int> drawnLastTurn;
    QList<TurnMove> moves;
    QList<TurnCast> casts;
    QList<TurnSacrifice> sacrifices;
    QList<TurnDamage> nonCombatDamage;
    QList<TurnCounters> countersAdded;
    /// Damage dealt to each player this turn, and the combat part of it.
    QHash<int, int> damageTaken;
    QHash<int, int> combatDamageTaken;
    /// PROWL: for each player dealt combat damage this turn, the creature type words of the sources that dealt it
    /// (`*` for a Changeling, `?` for a source whose types were unreadable).
    QHash<int, QSet<QString>> combatDamageTypesTaken;
    /// Damage each object dealt and was dealt this turn, keyed by card identity and zone-change count.
    QHash<QPair<quintptr, int>, int> damageDoneBy;
    QHash<QPair<quintptr, int>, int> damageReceived;
    /// THIS-TURN-ENTERED: the zone each object that changed zone this turn came from (ZoneNames; empty: no zone, as a
    /// token), keyed by the card's identity (its address, which is only compared, never followed). A card absent here
    /// did not enter its zone this turn. Being part of the history it is cleared when a turn begins and put back with
    /// it when a resolve is undone.
    QHash<quintptr, QString> entered;
    /// J5d (`DrawnThisTurn`): cards drawn this turn that have not changed zone since, keyed by card identity (only
    /// compared). A card leaving the hand is dropped (noteCardEntered), so one that comes back is a new object.
    QSet<quintptr> drawnCards;
    /// DAMAGED-BY: for each creature damaged this turn, the sources that damaged it (`Creature.DamagedBy`). Both are
    /// keyed by card identity and zone-change count, so a card that left and came back is a new object.
    QHash<QPair<quintptr, int>, QList<QPair<quintptr, int>>> damagedBy;
    /// ATTACKED-BY-SOURCE: the players each attacking source (keyed by identity and zone-change count, as above) has
    /// declared an attack against this turn (`Player.attackedBySourceThisTurn`), whether the attack targeted the
    /// player directly or a planeswalker/battle of theirs.
    QHash<QPair<quintptr, int>, QSet<int>> attackedPlayersBySource;
    /// Distinct opponent player ids each player declared an attack against this turn (persists if attackers die or
    /// change controllers, cleared if undeclared; `PlayerCountPropertyYou$OpponentsAttackedThisTurn`).
    QHash<int, QHash<int, QSet<QPair<quintptr, int>>>> attackedOpponentsByPlayer;
    /// Combat phases begun this turn (a beginning of combat step, or a jump into the combat steps), so a second combat
    /// can be told from the first (ActivationFirstCombat$).
    int combatsBegun = 0;
    bool movesTruncated = false;
    bool castsTruncated = false;
    bool sacrificesTruncated = false;
    bool damageTruncated = false;
    bool countersTruncated = false;

    void addMove(const TurnMove &move);
    void addCast(const TurnCast &cast);
    void addSacrifice(const TurnSacrifice &sac);
    void addNonCombatDamage(const TurnDamage &damage);
    void addCounters(const TurnCounters &counters);
    /// Counters of @p kind (`Any`: every kind) put this turn, by @p viewerId only when @p byViewer, on permanents
    /// matching @p selector (@p source is `Self`); nullopt when one could not be judged or entries were dropped.
    [[nodiscard]] std::optional<int> countCounters(const QString &kind,
                                                   bool byViewer,
                                                   const ValidSelector &selector,
                                                   int viewerId,
                                                   const std::optional<QPair<quintptr, int>> &source) const;

    /// Total noncombat damage dealt this turn by sources matching @p source as seen by @p viewerId; nullopt when a
    /// source could not be judged or entries were dropped.
    [[nodiscard]] std::optional<int> countNonCombatDamage(const ValidSelector &source, int viewerId) const;

    /// Moves into zone @p to (and out of @p from unless it is empty) whose card matches @p selector, as seen by
    /// @p viewerId; nullopt when a move's card could not be judged or entries were dropped.
    [[nodiscard]] std::optional<int>
    countMoves(const QString &to, const QString &from, const ValidSelector &selector, int viewerId) const;
    /// Whether any such move happened: true as soon as one matches, nullopt when none did but one could not be judged.
    [[nodiscard]] std::optional<bool>
    anyMove(const QString &to, const QString &from, const ValidSelector &selector, int viewerId) const;
    /// Spells cast by anyone this turn that match @p filter as seen by @p viewerId. @p sourceCard, the resolving
    /// source's identity, answers `CastSaSource` for each cast entry (its mana cost is read from the source's own
    /// entry for the `$CardManaCost` form).
    [[nodiscard]] std::optional<int>
    countCasts(const SpellFilter &filter, int viewerId, std::optional<quintptr> sourceCard = std::nullopt) const;
    /// True when no spell cast this turn could have been warped: every cast card's printed keywords are known and none
    /// is Warp, and no cast was dropped. False when one may have been (the server does not record the cost a spell was
    /// cast with).
    [[nodiscard]] bool noWarpCast() const;
    /// Permanents sacrificed this turn (filtered by @p scope relative to @p viewerId) matching @p selector;
    /// nullopt when an in-scope sacrifice could not be judged or entries were dropped.
    [[nodiscard]] std::optional<int> countSacrifices(const ValidSelector &selector,
                                                     int viewerId,
                                                     SacrificeScope scope = SacrificeScope::AnyPlayer) const;
};

} // namespace rules

#endif
