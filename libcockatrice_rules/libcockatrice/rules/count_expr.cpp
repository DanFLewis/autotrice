#include "count_expr.h"

#include "animate_spec.h"
#include "cost.h"

#include <QRegularExpression>
#include <QSet>
#include <cmath>
#include <limits>

namespace rules
{

namespace
{
constexpr int kMaxSvarDepth = 4;

enum class OpKind
{
    Plus,
    Minus,
    Times,
    NMinus,
    LimitMax,
    LimitMin,
    Twice,
    Thrice,
    HalfUp,
    HalfDown,
    DivideDown,
    DivideUp,
    Mod,
    Pow,
    Abs,
};
} // namespace

struct CountExpr::Node
{
    enum Kind
    {
        Number,
        Cards,
        Hand,
        AllHands,
        Domain,
        Ref,
        TargetPower,
        ParentTargetPower,
        SourcePower,
        SourceToughness,
        YourLife,
        YourSpeed,
        StartingLife,
        XPaid,
        ChosenNumber,
        TimesKicked,
        ManaSpentColors,
        ManaSpentTotal,
        ManaSpentFrom, ///< CS9: Count$CastTotalManaSpent <Snow|Treasure|...>: `number` is the ManaOrigin fact index
        TriggeredSpellManaSpent, ///< TriggeredCard$CastTotalManaSpent: mana spent on the triggering spell
        PromisedGift,
        Kicked,
        OptionalCostPaid,
        AltCostPaid,     ///< Count$AltCost.A.B
        EachSpentToCast, ///< Count$EachSpentToCast.<colour>: `number` is the colour's index in `manaSpent`
        Adamant,         ///< Count$Adamant.<Color>.A.B: `number` is the colour's index in `manaSpent`
        TriggerRememberedCmc,
        TriggerLifeAmount,
        TriggerDamageAmount,
        TriggerStormCount,             ///< TriggerCount$CurrentStormCount
        TriggerRollResult,             ///< TriggerCount$Result (a RolledDie trigger)
        TriggerScryNum,                ///< TriggerCount$ScryNum (a Scry trigger)
        TriggerAmount,                 ///< TriggerCount$Amount
        ResolvedThisTurn,              ///< Count$ResolvedThisTurn
        TriggerAttackerCount,          ///< TriggerObjectsAttackers$Amount
        TriggerOpponentsAttackedCount, ///< PlayerCountPropertyYou$OpponentsAttackedThisCombat
        Compare,
        ListProp,
        SourceCounters,
        PlayerCount,
        PlayerCountersAll, ///< PlayerCountPlayers$Counters.ALL: every player counter (poison, energy, ...) of every
                           ///< player
        HighestGraveyard,  ///< PlayerCountPlayers$HighestValidGraveyard Card.YouOwn: the biggest graveyard
        HighestDiscarded, ///< PlayerCountPlayers$HighestValid<zones> Card.IsRemembered+YouOwn after a RememberDiscarded
                          ///< Discard
        OpponentCount,
        TargetHand,
        TargetedControllerZone, ///< TargetedController$CardsInHand / Library / Graveyard (`listProp`)
        TargetHistory,          ///< TargetedPlayer$LifeLostThisTurn / $CardsDrawn (listProp)
        TargetView,             ///< TargetedPlayer$Valid...: `ref` counted with the targeted player as "you" (listName)
        YouActive,              ///< PlayerCountPropertyYou$HasPropertyActive: 1 on your turn, else 0
        YourHand,
        HistoryLifeGained,   ///< Count$LifeYouGainedThisTurn
        HistoryOppLifeLost,  ///< Count$LifeOppsLostThisTurn
        HistoryDrew,         ///< Count$YouDrewThisTurn
        HistoryOppsDrew,     ///< PlayerCountOpponents$CardsDrawn: cards your opponents drew this turn
        HistoryAttackers,    ///< Count$AttackersDeclared
        HistoryAttackersAll, ///< PlayerCountPlayers$AttackersDeclared: creatures declared as attackers by every player
        Party, ///< Count$Party: how many of Cleric, Rogue, Warrior, Wizard your creatures can fill, one creature each
        CastFromHand,      ///< Count$wasCastFromYourHandByYou.A.B
        CastFromGraveyard, ///< Count$wasCastFromGraveyard.A.B
        CastFromExile,     ///< Count$wasCastFromExile.A.B
        CastFromLibrary,   ///< Count$wasCastFromYourLibrary.A.B
        CastOwnMainPhase,  ///< Count$IfCastInOwnMainPhase.A.B
        CommanderCasts,    ///< Count$TotalCommanderCastFromCommandZone
        HistoryRevolt,     ///< Count$Revolt.A.B: a permanent you controlled left the battlefield this turn
        HistoryVoid,       ///< Count$Void.A.B: a nonland permanent left the battlefield or a spell was warped this turn
        HistoryLeftGrave,  ///< Count$LeftGraveyardThisTurn <valid>: cards that left a graveyard this turn
        HistoryLifeLost,   ///< Count$LifeYouLostThisTurn
        HistoryPlayerSum,  ///< PlayerCount*$CardsDiscardedThisTurn / $LifeLostLastTurn, Count$YouDrewLastTurn: the
                           ///< `statName` tally summed over the `listName` players (PropertyYou, Opponents, Players)
        HistoryNonCombatDamage, ///< Count$NonCombatDamageThisTurn <source> Any
        HistoryCounters,        ///< Count$CountersAddedThisTurn <listProp> <listName> <selector>
        HistoryDamageTaken,     ///< damage to players; `listName` says whose, `listProp` Combat / NonCombat / empty
        HistorySourceDamage,    ///< Count$TotalDamage{DoneBy,Received}ThisTurn (listProp DoneBy / Received)
        HistoryMorbid,          ///< Count$Morbid.A.B: a creature died this turn
        HistoryCrime,           ///< Count$CommittedCrimeThisTurn.A.B: you committed a crime this turn
        HistoryEntered,         ///< Count$ThisTurnEntered_<To>[_from_<From>]_<Valid>
        HistoryCast,            ///< Count$ThisTurnCast_<Valid>
        HistorySacrificed,      ///< PlayerCount*$SacrificedThisTurn <Valid>
        HighestOppControlled,   ///< PlayerCountOpponents$HighestValid <Valid>: most matching permanents one opponent
                                ///< controls
        HighestOppLifeLost,     ///< PlayerCount*Opponents$HighestLifeLostThisTurn
        HighestAnyLifeLost,     ///< PlayerCountDefinedRegistered$HighestLifeLostThisTurn (any player, incl. eliminated)
        HighestLifeTotal,   ///< PlayerCountPlayers$HighestLifeTotal: the biggest life total among players in the game
        TiedForHighestLife, ///< PlayerCountPlayers$TiedForHighestLife: how many players share that life total
        PlayersLostLife,    ///< PlayerCount*$HasPropertyLostLifeThisTurn: `listName` players who lost life
        Devotion,           ///< Count$Devotion.<Color>, Count$DevotionDual.<Color>.<Color>: coloured symbols in the
                            ///< mana costs of permanents you control
        HandCards,          ///< Count$ValidHand <sel>: the cards of your hand matching the selector
        LibraryCards,       ///< Count$ValidLibrary <sel>: the cards of your library matching the selector
        PlayersMoreLands,   ///< PlayerCountPropertywithAtLeastNMoreLandsThanYou$Amount: players with N+ more lands than
                            ///< you
        PlayerStat,         ///< the highest or lowest of one public number (`listProp`) among `listName` players
        PlayersStatTest, ///< PlayerCount*$HasProperty<stat><op><n>: `listName` players whose `listProp` passes `cmpOp`
        PlayersControl,  ///< PlayerCountOpponents$HasPropertycontrols<sel>: opponents controlling a match
        OppPoison,       ///< Count$TotalOppPoisonCounters
        Monarch,         ///< Count$Monarch.A.B
        Blessing,        ///< Count$Blessing.A.B
        DefenderHand,    ///< TriggeredDefendingPlayer$CardsInHand
        TriggeredTargetStat,   ///< TriggeredTarget$LifeTotal / $CardsInHand: the player a DamageDone trigger hit
                               ///< (listProp)
        TriggeredPlayerStat,   ///< TriggeredPlayer$CardsInHand / $LifeTotal: the player whose phase began (listProp)
        TriggeredPlayerDomain, ///< TriggeredPlayer$DomainPlayer: basic land types among that player's lands
        HighestNonTriggered,   ///< PlayerCountDefinedNonTriggeredPlayer$HighestValid <Valid>: most matching permanents
                               ///< any other player controls
        HistoryLandsPlayed,    ///< PlayerCountPropertyYou$LandsPlayed
        HistoryOpponentsAttacked,     ///< PlayerCountPropertyYou$OpponentsAttackedThisTurn
        DungeonsCompleted,            ///< DungeonsCompleted$Amount / $DifferentCardNames / $Valid Card.named<Name>
        EnchantedControllerCreatures, ///< Count$EnchantedControllerCreatures
        SecondMostProminentColor,     ///< Count$SecondMostProminentColor <selector>
    };
    struct Op
    {
        OpKind kind = OpKind::Plus;
        int n = 0;
        std::shared_ptr<const Node> operand; ///< set when the operand names an SVar
    };

    Kind kind = Number;
    int number = 0;
    int number2 = 0; ///< Kicked: the amount when not kicked
    ValidSelector selector;
    bool battlefield = false;
    bool exile = false; ///< `Count$ValidExile <selector>`: count the cards in exile
    bool graveyard = false;
    bool oppHands = false;
    bool colors = false; ///< `$Colors`: the number of distinct colours among the matching cards instead of their count
    QString namedCard;   ///< Cards: `Card.namedAncestral Anger`: only cards with exactly this name count
    QString devotionColors;      ///< Devotion: colour letters in WUBRG whose symbols count
    bool devotionChosen = false; ///< `Count$Devotion.Chosen`: the colour comes from BoardView::chosenColor
    bool cardTypes = false; ///< `$CardTypes`: the number of distinct card types among the matching cards (delirium)
    bool distinctCounterKinds = false; ///< `DifferentCounterKinds_<sel>`: the distinct counter kinds among the cards
    QString counterType; ///< non-empty: add up this counter type (`ALL` for every type) instead of counting cards
    std::shared_ptr<const Node> ref;
    QString cmpOp; ///< Compare: EQ NE GE GT LE LT
    int cmpN = 0;  ///< Compare: what the referenced value is tested against
    int thenValue = 0;
    int elseValue = 0;
    /// Compare, Kicked, PromisedGift, Adamant: set when that result names an SVar instead of being a number.
    std::shared_ptr<const Node> thenRef;
    std::shared_ptr<const Node> elseRef;
    QList<Op> ops;
    /// ListProp: which list (`Remembered` or `Targeted`) and what to read from it (`Amount`, `CardPower`,
    /// `CardToughness`, `CardManaCost`, or `Valid` with `selector`).
    QString listName;
    QString listProp;
    /// ListProp over TriggeredCard written `TriggeredSpellAbility$`, or TriggeredSpellManaSpent: only a SpellCast
    /// trigger has it.
    bool triggeredSpell = false;
    /// Cards: `$GreatestCardPower`, `$GreatestCardToughness`, `$GreatestCardManaCost`: the largest value instead of the
    /// count.
    QString greatest;
    /// Cards: `$CardPower`, `$CardToughness`, `$CardManaCost`: the sum of that value over the matching cards.
    QString sumProp;
    /// Cards: `$DifferentCardPower`, ...: how many different values of that stat the matching cards have.
    QString distinctProp;
    QString toZone;                     ///< HistoryEntered: zone name entered
    QString fromZone;                   ///< HistoryEntered: zone name left, empty for any
    SpellFilter spellFilter;            ///< HistoryCast
    bool castByTriggeredPlayer = false; ///< HistoryCast: only the triggered player's spells
    bool needsSource = false;           ///< HistoryCounters: the selector says Self or Other
    /// Cards: `greatestPower` / `greatestCMC_<Type>`: only cards whose `CardPower` / `CardManaCost` is the largest
    /// among the permanents matching `extremePool`.
    QString extremeProp;
    ValidSelector extremePool;
    TurnHistory::SacrificeScope sacScope = TurnHistory::SacrificeScope::AnyPlayer; ///< HistorySacrificed
};

namespace
{

using Node = CountExpr::Node;
using NodePtr = std::shared_ptr<Node>;

std::optional<int> evaluateNode(const Node &node, const BoardView &board);
const QStringList &cardTypeWords();

/// One value of a card, summed over a list the way Forge adds up `Remembered$CardPower` and its kin.
int devotionSymbols(const QString &manaCost, const QString &colors);

std::optional<int> listProp(const QList<CardFacts> &cards, const Node &node)
{
    if (node.listProp == QLatin1String("Amount")) {
        return static_cast<int>(cards.size());
    }
    if (node.listProp == QLatin1String("CardTypes")) {
        // EXPR-AMOUNTS-4 `Remembered$CardTypes`: how many different card types the cards of the list have between them.
        QSet<QString> typesSeen;
        for (const CardFacts &card : cards) {
            if (!card.typesKnown || card.typesMutable) {
                return std::nullopt; // the type line can't be trusted, so the count would be a guess
            }
            for (const QString &word : cardTypeWords()) {
                if (card.types.contains(word)) {
                    typesSeen.insert(word);
                }
            }
        }
        return static_cast<int>(typesSeen.size());
    }
    int total = 0;
    for (const CardFacts &card : cards) {
        if (node.listProp.startsWith(QLatin1String("GreatestCard"))) {
            // `Remembered$GreatestCardManaCost`: the largest value in the list (0 for an empty list).
            const QString stat = node.listProp.mid(8);
            const bool cmc = stat == QLatin1String("CardManaCost");
            if (cmc ? !card.cmcKnown : !card.powerKnown) {
                return std::nullopt;
            }
            total = qMax(total, cmc ? card.cmc : stat == QLatin1String("CardPower") ? card.power : card.toughness);
            continue;
        }
        if (node.listProp == QLatin1String("CardSumPT")) {
            if (!card.powerKnown) {
                return std::nullopt;
            }
            total += card.power + card.toughness;
            continue;
        }
        if (node.listProp == QLatin1String("Valid")) {
            const Match m = node.selector.matches(card);
            if (m == Match::Unknown) {
                return std::nullopt;
            }
            total += m == Match::Yes ? 1 : 0;
            continue;
        }
        if (node.listProp.startsWith(QLatin1String("CardCounters."))) {
            // `TriggeredCard$CardCounters.P1P1`, `...ALL`: the counters of that type on the card, as last known.
            if (!card.countersKnown) {
                return std::nullopt;
            }
            const QString type = node.listProp.mid(13);
            if (type == QLatin1String("ALL")) {
                for (int n : card.counters) {
                    total += n;
                }
            } else {
                total += card.counters.value(type, 0);
            }
            continue;
        }
        if (node.listProp == QLatin1String("ChromaSource")) {
            // `Count$ChromaSource.White`: the symbols of that colour in the card's own mana cost.
            if (!card.manaCostKnown) {
                return std::nullopt;
            }
            const int symbols = devotionSymbols(card.manaCost, node.devotionColors);
            if (symbols < 0) {
                return std::nullopt;
            }
            total += symbols;
            continue;
        }
        if (node.listProp == QLatin1String("CardNumColors")) {
            if (!card.colorsKnown) {
                return std::nullopt;
            }
            total += static_cast<int>(card.colors.size());
            continue;
        }
        const bool cmc = node.listProp == QLatin1String("CardManaCost");
        if (cmc ? !card.cmcKnown : !card.powerKnown) {
            return std::nullopt;
        }
        total += cmc ? card.cmc : node.listProp == QLatin1String("CardPower") ? card.power : card.toughness;
    }
    return total;
}

/// EXPR-AMOUNTS-3: the card types `$CardTypes` counts (CR 205.2a); subtypes and supertypes don't count.
const QStringList &cardTypeWords()
{
    static const QStringList words = {"Artifact", "Battle", "Creature",     "Enchantment", "Instant",
                                      "Kindred",  "Land",   "Planeswalker", "Sorcery"};
    return words;
}

/// The planeswalker types (CR 205.3j), which tell them apart from the creature types of a planeswalker that is also a
/// creature.
const QSet<QString> &planeswalkerTypes()
{
    static const QSet<QString> words = {
        "Ajani",   "Aminatou", "Angrath",   "Arlinn",  "Ashiok",  "Bahamut",    "Basri",   "Bolas",        "Calix",
        "Chandra", "Comet",    "Dack",      "Dakkon",  "Daretti", "Davriel",    "Dellian", "Dihada",       "Domri",
        "Dovin",   "Ellywick", "Elminster", "Elspeth", "Estrid",  "Freyalise",  "Garruk",  "Gideon",       "Grist",
        "Guff",    "Huatli",   "Jace",      "Jared",   "Jaya",    "Jeska",      "Kaito",   "Karn",         "Kasmina",
        "Kaya",    "Kiora",    "Koth",      "Liliana", "Lolth",   "Lukka",      "Minsc",   "Mordenkainen", "Nahiri",
        "Narset",  "Niko",     "Nissa",     "Nixilis", "Oko",     "Quintorius", "Ral",     "Rowan",        "Saheeli",
        "Samut",   "Sarkhan",  "Serra",     "Sivitri", "Sorin",   "Szat",       "Tamiyo",  "Tasha",        "Teferi",
        "Teyo",    "Tezzeret", "Tibalt",    "Tyvar",   "Ugin",    "Urza",       "Venser",  "Vivien",       "Vraska",
        "Vronos",  "Will",     "Windgrace", "Wrenn",   "Xenagos", "Yanggu",     "Yanling", "Zariel"};
    return words;
}

std::optional<int> countCards(const Node &node, const BoardView &board)
{
    QSet<QString> namesSeen;
    int total = 0;
    QSet<QString> colorsSeen;
    QSet<int> distinctSeen;
    QSet<QString> typesSeen;
    QSet<QString> counterKindsSeen;
    const auto statKnown = [&node](const CardFacts &card) {
        return node.extremeProp == QLatin1String("CardPower") ? card.powerKnown : card.cmcKnown;
    };
    const auto stat = [&node](const CardFacts &card) {
        return node.extremeProp == QLatin1String("CardPower") ? card.power : card.cmc;
    };
    std::optional<int> extreme;
    if (!node.extremeProp.isEmpty()) {
        for (const CardFacts &card : board.battlefield) {
            const Match m = node.extremePool.matches(card);
            if (m == Match::Unknown || (m == Match::Yes && !statKnown(card))) {
                return std::nullopt; // it might be the largest
            }
            if (m == Match::Yes) {
                extreme = extreme ? qMax(*extreme, stat(card)) : stat(card);
            }
        }
    }
    const bool controllersKnown =
        board.triggeredPlayerId && board.battlefieldControllers.size() == board.battlefield.size();
    const auto scan = [&](const QList<CardFacts> &cards, bool offField = false) {
        for (qsizetype i = 0; i < cards.size(); ++i) {
            const CardFacts &card = cards[i];
            CardFacts seen = card;
            seen.offBattlefield = seen.offBattlefield || offField;
            if (!offField && controllersKnown) {
                seen.triggeredPlayerKnown = true;
                seen.controlledByTriggeredPlayer = board.battlefieldControllers[i] == *board.triggeredPlayerId;
            }
            const Match m = node.selector.matches(seen);
            if (m == Match::Unknown) {
                return false;
            }
            if (m != Match::Yes) {
                continue;
            }
            if (!node.extremeProp.isEmpty() && (!extreme || stat(card) != *extreme)) {
                continue;
            }
            if (!node.namedCard.isEmpty()) {
                if (!card.nameKnown) {
                    return false; // a face-down card or one without a script: its name can't be told
                }
                if (card.name != node.namedCard) {
                    continue;
                }
            }
            if (node.cardTypes) {
                if (!card.typesKnown || card.typesMutable) {
                    return false; // the type line can't be trusted, so the count would be a guess
                }
                for (const QString &word : cardTypeWords()) {
                    if (card.types.contains(word)) {
                        typesSeen.insert(word);
                    }
                }
                continue;
            }
            if (node.distinctCounterKinds) {
                if (!card.countersKnown) {
                    return false; // an unnamed counter could be a new kind
                }
                for (auto it = card.counters.cbegin(); it != card.counters.cend(); ++it) {
                    if (it.value() > 0) {
                        counterKindsSeen.insert(it.key());
                    }
                }
                continue;
            }
            if (node.colors) {
                if (!card.colorsKnown) {
                    return false; // the colours can't be told, so the count would be a guess
                }
                for (const QString &color : card.colors) {
                    colorsSeen.insert(color);
                }
                continue;
            }
            if (node.distinctProp == QLatin1String("CardNames")) {
                if (!card.nameKnown) {
                    return false;
                }
                namesSeen.insert(card.name);
                continue;
            }
            if (node.distinctProp == QLatin1String("CreatureType")) {
                // EXPR-AMOUNTS-4 `$CreatureType`: the different creature types the matching creatures have. A
                // changeling has every type, which the count can't list, and a mutable type line can't be trusted.
                if (!card.typesKnown || card.typesMutable || card.changeling) {
                    return false;
                }
                // Card types, supertypes and other types' subtypes (Dryad Arbor's Forest, an Equipment) don't count.
                static const QStringList otherSupertypes = {"Ongoing", "Elite", "Host"};
                if (!card.types.contains(QLatin1String("Creature"))) {
                    continue;
                }
                for (const QString &word : card.types) {
                    if (!isCardTypeWord(word) && !otherSupertypes.contains(word) &&
                        subtypeOwner(word) == QLatin1String("Creature")) {
                        typesSeen.insert(word);
                    }
                }
                continue;
            }
            if (node.distinctProp == QLatin1String("PlaneswalkerType")) {
                if (!card.typesKnown || card.typesMutable) {
                    return false;
                }
                if (!card.types.contains(QLatin1String("Planeswalker"))) {
                    continue;
                }
                // A subtype newer than the list still counts unless the card is a creature too.
                const bool creature = card.types.contains(QLatin1String("Creature"));
                for (const QString &word : card.types) {
                    if (planeswalkerTypes().contains(word) ||
                        (!creature && !isCardTypeWord(word) && subtypeOwner(word) == QLatin1String("Creature"))) {
                        typesSeen.insert(word);
                    }
                }
                continue;
            }
            if (!node.distinctProp.isEmpty()) {
                const bool cmc = node.distinctProp == QLatin1String("CardManaCost");
                if (cmc ? !card.cmcKnown : !card.powerKnown) {
                    return false;
                }
                distinctSeen.insert(cmc                                               ? card.cmc
                                    : node.distinctProp == QLatin1String("CardPower") ? card.power
                                                                                      : card.toughness);
            } else if (!node.sumProp.isEmpty()) {
                const bool cmc = node.sumProp == QLatin1String("CardManaCost");
                if (cmc ? !card.cmcKnown : !card.powerKnown) {
                    return false;
                }
                total += cmc ? card.cmc : node.sumProp == QLatin1String("CardPower") ? card.power : card.toughness;
            } else if (!node.greatest.isEmpty()) {
                const bool known = node.greatest == QLatin1String("CardManaCost") ? card.cmcKnown : card.powerKnown;
                if (!known) {
                    return false;
                }
                const int v = node.greatest == QLatin1String("CardPower")       ? card.power
                              : node.greatest == QLatin1String("CardToughness") ? card.toughness
                                                                                : card.cmc;
                total = qMax(total, v);
            } else if (node.counterType.isEmpty()) {
                total += 1;
            } else if (node.counterType == QLatin1String("ALL")) {
                for (int n : card.counters) {
                    total += n;
                }
            } else {
                total += card.counters.value(node.counterType, 0);
            }
        }
        return true;
    };
    if (node.exile && (!board.exileKnown || !scan(board.yourExile, true) || !scan(board.oppExiles, true))) {
        return std::nullopt; // the server didn't list exile, so a count would be a guess
    }
    if ((node.battlefield && !scan(board.battlefield)) || (node.graveyard && !scan(board.yourGraveyard, true)) ||
        (node.graveyard && !scan(board.oppGraveyards, true))) {
        return std::nullopt;
    }
    if (node.distinctProp == QLatin1String("CardNames")) {
        return static_cast<int>(namesSeen.size());
    }
    if (node.distinctProp == QLatin1String("CreatureType") || node.distinctProp == QLatin1String("PlaneswalkerType")) {
        return static_cast<int>(typesSeen.size());
    }
    if (!node.distinctProp.isEmpty()) {
        return static_cast<int>(distinctSeen.size());
    }
    if (node.cardTypes) {
        return static_cast<int>(typesSeen.size());
    }
    if (node.distinctCounterKinds) {
        return static_cast<int>(counterKindsSeen.size());
    }
    return node.colors ? static_cast<int>(colorsSeen.size()) : total;
}

/// The coloured symbols of @p manaCost whose colour is among @p colors (WUBRG letters), each symbol counting once even
/// when it has several asked colours (CR 700.5a); -1 when the cost can't be read. Generic, X, snow and colourless
/// symbols never count.
int devotionSymbols(const QString &manaCost, const QString &colors)
{
    const QString trimmed = manaCost.trimmed();
    if (trimmed.isEmpty() || trimmed == QLatin1String("no cost")) {
        return 0;
    }
    const ManaCost cost = ManaCost::parse(trimmed);
    if (!cost.valid) {
        return -1;
    }
    int total = 0;
    for (const ManaShard &shard : cost.shards) {
        if (shard.kind == ManaShard::Generic || shard.kind == ManaShard::X || shard.kind == ManaShard::Snow ||
            shard.kind == ManaShard::Colorless) {
            continue;
        }
        for (const QChar letter : colors) {
            if (shard.colors.contains(letter)) {
                ++total;
                break;
            }
        }
    }
    return total;
}

/// `Count$Devotion.<Color>`: the symbols of the asked colours among the mana costs of the permanents you control. A
/// hybrid or Phyrexian symbol counts once if it has any asked colour (CR 700.5a); generic, X, snow and colourless
/// symbols never count. Unknown when a permanent's mana cost isn't known.
std::optional<int> countDevotion(const Node &node, const BoardView &board)
{
    QString colors = node.devotionColors;
    if (node.devotionChosen) {
        colors = board.chosenColor; // one colour letter; unknown until a ChooseColor link has stored it
        if (colors.size() != 1 || !QStringLiteral("WUBRG").contains(colors)) {
            return std::nullopt;
        }
    }
    int total = 0;
    for (const CardFacts &card : board.battlefield) {
        const Match m = node.selector.matches(card);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        if (m != Match::Yes) {
            continue;
        }
        if (!card.manaCostKnown) {
            return std::nullopt;
        }
        const int symbols = devotionSymbols(card.manaCost, colors);
        if (symbols < 0) {
            return std::nullopt;
        }
        total += symbols;
    }
    return total;
}

/// `Count$Party`: the size of the caster's party, each creature filling at most one of the four roles. Unknown when
/// a creature's types can't be trusted.
std::optional<int> partySize(const BoardView &board)
{
    static const QStringList roles = {"Cleric", "Rogue", "Warrior", "Wizard"};
    QList<int> reachable = {0}; // role sets some assignment of the creatures seen so far can fill
    bool seen[16] = {};
    seen[0] = true;
    for (const CardFacts &card : board.battlefield) {
        if (!card.youControl) {
            continue;
        }
        if (!card.typesKnown || card.typesMutable) {
            return std::nullopt;
        }
        if (!card.types.contains(QStringLiteral("Creature"))) {
            continue;
        }
        const QList<int> before = reachable;
        for (int mask : before) {
            for (int r = 0; r < 4; ++r) {
                if ((mask & (1 << r)) || !(card.changeling || card.types.contains(roles[r]))) {
                    continue;
                }
                const int next = mask | (1 << r);
                if (!seen[next]) {
                    seen[next] = true;
                    reachable.append(next);
                }
            }
        }
    }
    int best = 0;
    for (int mask : reachable) {
        int bits = 0;
        for (int r = 0; r < 4; ++r) {
            bits += (mask >> r) & 1;
        }
        best = qMax(best, bits);
    }
    return best;
}

/// `Count$EnchantedControllerCreatures`: the creatures the controller of the enchanted permanent controls (the host
/// itself included). Unknown when the host isn't known or, with several opponents, when the host isn't yours.
std::optional<int> enchantedControllerCreatures(const BoardView &board)
{
    if (!board.attachedHostCard) {
        return std::nullopt;
    }
    const bool hostIsYours = board.attachedHostCard->youControl;
    if (!hostIsYours && board.opponentCount != 1) {
        return std::nullopt; // can't tell which opponent controls the host
    }
    int total = 0;
    for (const CardFacts &card : board.battlefield) {
        if (card.youControl != hostIsYours) {
            continue;
        }
        if (!card.typesKnown || card.typesMutable) {
            return std::nullopt;
        }
        if (card.types.contains(QStringLiteral("Creature"))) {
            ++total;
        }
    }
    return total;
}

/// `Count$SecondMostProminentColor <selector>`: the number of matching permanents of the second most common colour.
/// A multicolour permanent counts for each of its colours; a tie for most common makes the second value equal the
/// first. 0 when fewer than two colours appear.
std::optional<int> secondMostProminentColor(const Node &node, const BoardView &board)
{
    QMap<QString, int> byColor;
    for (const CardFacts &card : board.battlefield) {
        const Match m = node.selector.matches(card);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        if (m != Match::Yes) {
            continue;
        }
        if (!card.colorsKnown) {
            return std::nullopt;
        }
        for (const QString &color : card.colors) {
            ++byColor[color];
        }
    }
    int best = 0;
    int second = 0;
    for (int n : byColor) {
        if (n > best) {
            second = best;
            best = n;
        } else if (n > second) {
            second = n;
        }
    }
    return second;
}

/// The highest or lowest of one public number among the players the node names; unknown when no player has it.
std::optional<int> playerStat(const Node &node, const BoardView &board)
{
    std::optional<int> best;
    for (const PlayerStats &player : board.playerStats) {
        if ((node.listName == QLatin1String("You") && !player.you) ||
            (node.listName.endsWith(QLatin1String("Opponents")) && player.you)) {
            continue;
        }
        std::optional<int> value;
        if (node.listProp == QLatin1String("LifeTotal")) {
            value = player.life;
        } else if (node.listProp == QLatin1String("CardsInHand")) {
            value = player.hand;
        } else if (node.listProp == QLatin1String("CardsInGraveyard")) {
            value = player.graveyard;
        } else if (node.listProp == QLatin1String("CardsInLibrary")) {
            value = player.library;
        } else {
            value = player.counters.value(node.listProp.section(QLatin1Char('.'), 1).toLower(), 0);
        }
        if (!value) {
            return std::nullopt; // one unknown number makes the comparison unknown
        }
        const bool better = !best || (node.cmpOp == QLatin1String("Lowest") ? *value < *best : *value > *best);
        if (better) {
            best = value;
        }
    }
    return best;
}

/// Every player counter of every player added up. Life is not a counter; a kind the server does not name (a custom
/// counter) makes the total unknown rather than a guess.
std::optional<int> allPlayerCounters(const BoardView &board)
{
    if (board.playerStats.isEmpty()) {
        return std::nullopt;
    }
    static const QSet<QString> known = {QStringLiteral("life"),   QStringLiteral("poison"),
                                        QStringLiteral("energy"), QStringLiteral("experience"),
                                        QStringLiteral("ticket"), QStringLiteral("rad")};
    int total = 0;
    for (const PlayerStats &player : board.playerStats) {
        for (auto it = player.counters.cbegin(); it != player.counters.cend(); ++it) {
            if (!known.contains(it.key())) {
                return std::nullopt;
            }
            if (it.key() != QLatin1String("life")) {
                total += it.value();
            }
        }
    }
    return total;
}

/// The most permanents matching the selector that any one opponent controls, "you" being that opponent.
std::optional<int> highestControlled(const Node &node, const BoardView &board, const QList<int> &playerIds)
{
    if (playerIds.isEmpty() || board.battlefieldControllers.size() != board.battlefield.size()) {
        return std::nullopt;
    }
    int best = 0;
    for (int opp : playerIds) {
        int count = 0;
        for (int i = 0; i < board.battlefield.size(); ++i) {
            CardFacts card = board.battlefield[i];
            card.youControl = board.battlefieldControllers[i] == opp;
            const Match m = node.selector.matches(card);
            if (m == Match::Unknown) {
                return std::nullopt;
            }
            count += m == Match::Yes ? 1 : 0;
        }
        best = qMax(best, count);
    }
    return best;
}

/// CHANGEZONE-NUM: how many cards of the caster's hand match the selector; unknown when the server did not list the
/// hand.
std::optional<int> countHandCards(const Node &node, const BoardView &board)
{
    if (!board.yourHand) {
        return std::nullopt;
    }
    int total = 0;
    for (const CardFacts &card : *board.yourHand) {
        CardFacts inHand = card;
        inHand.offBattlefield = true;
        const Match m = node.selector.matches(inHand);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        total += m == Match::Yes ? 1 : 0;
    }
    return total;
}

/// CHANGEZONE-NUM: how many cards of the caster's library match the selector; unknown when the server did not list
/// the library. Only the number leaves this function.
std::optional<int> countLibraryCards(const Node &node, const BoardView &board)
{
    if (!board.yourLibrary) {
        return std::nullopt;
    }
    int total = 0;
    for (const CardFacts &card : *board.yourLibrary) {
        CardFacts inLibrary = card;
        inLibrary.offBattlefield = true;
        const Match m = node.selector.matches(inLibrary);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        total += m == Match::Yes ? 1 : 0;
    }
    return total;
}

/// CHANGEZONE-NUM: the number of opponents who control at least `number` more permanents matching the selector (lands,
/// creatures) than the caster does.
std::optional<int> playersWithMoreLands(const Node &node, const BoardView &board)
{
    if (board.allOpponentIds.isEmpty() || board.battlefieldControllers.size() != board.battlefield.size()) {
        return std::nullopt;
    }
    int mine = 0;
    for (const CardFacts &card : board.battlefield) {
        if (!card.youControl) {
            continue;
        }
        const Match m = node.selector.matches(card);
        if (m == Match::Unknown) {
            return std::nullopt;
        }
        mine += m == Match::Yes ? 1 : 0;
    }
    int players = 0;
    for (int opp : board.allOpponentIds) {
        int theirs = 0;
        for (int i = 0; i < board.battlefield.size(); ++i) {
            if (board.battlefieldControllers[i] != opp) {
                continue;
            }
            CardFacts card = board.battlefield[i];
            card.youControl = true;
            const Match m = node.selector.matches(card);
            if (m == Match::Unknown) {
                return std::nullopt;
            }
            theirs += m == Match::Yes ? 1 : 0;
        }
        players += theirs >= mine + node.number ? 1 : 0;
    }
    return players;
}

bool passes(const QString &op, int v, int n)
{
    return op == QLatin1String("EQ")   ? v == n
           : op == QLatin1String("NE") ? v != n
           : op == QLatin1String("GE") ? v >= n
           : op == QLatin1String("GT") ? v > n
           : op == QLatin1String("LE") ? v <= n
                                       : v < n;
}

/// How many of the `listName` players have a public number (`listProp`) that passes the node's test against @p n.
std::optional<int> playersPassing(const Node &node, const BoardView &board, int n)
{
    if (board.playerStats.isEmpty()) {
        return std::nullopt;
    }
    int players = 0;
    for (const PlayerStats &player : board.playerStats) {
        if (node.listName == QLatin1String("Opponents") && player.you) {
            continue;
        }
        std::optional<int> value;
        if (node.listProp == QLatin1String("life")) {
            value = player.life;
        } else if (node.listProp == QLatin1String("Hand")) {
            value = player.hand;
        } else if (node.listProp == QLatin1String("Graveyard")) {
            value = player.graveyard;
        } else {
            value = player.counters.value(node.listProp, 0);
        }
        if (!value) {
            return std::nullopt;
        }
        players += passes(node.cmpOp, *value, n) ? 1 : 0;
    }
    return players;
}

/// How many opponents control at least one permanent matching the selector, "you" being that opponent.
std::optional<int> opponentsControlling(const Node &node, const BoardView &board)
{
    if (board.allOpponentIds.isEmpty() || board.battlefieldControllers.size() != board.battlefield.size()) {
        return std::nullopt;
    }
    int players = 0;
    for (int opp : board.allOpponentIds) {
        bool found = false;
        bool unknown = false;
        for (int i = 0; i < board.battlefield.size() && !found; ++i) {
            if (board.battlefieldControllers[i] != opp) {
                continue;
            }
            CardFacts card = board.battlefield[i];
            card.youControl = true;
            const Match m = node.selector.matches(card);
            found = m == Match::Yes;
            unknown = unknown || m == Match::Unknown;
        }
        if (!found && unknown) {
            return std::nullopt;
        }
        players += found ? 1 : 0;
    }
    return players;
}

std::optional<int> opponentPoison(const BoardView &board)
{
    if (board.playerStats.isEmpty()) {
        return std::nullopt;
    }
    int total = 0;
    for (const PlayerStats &player : board.playerStats) {
        total += player.you ? 0 : player.counters.value(QStringLiteral("poison"), 0);
    }
    return total;
}

std::optional<int> countDomain(const BoardView &board)
{
    static const QStringList basicTypes = {"Plains", "Island", "Swamp", "Mountain", "Forest"};
    QSet<QString> seen;
    for (const CardFacts &card : board.battlefield) {
        if (!card.youControl) {
            continue;
        }
        if (!card.typesKnown || card.typesMutable) {
            return std::nullopt; // it might be a land, or a static may have changed basic land types
        }
        if (!card.types.contains(QLatin1String("Land"))) {
            continue;
        }
        for (const QString &type : basicTypes) {
            if (card.types.contains(type)) {
                seen.insert(type);
            }
        }
    }
    return static_cast<int>(seen.size());
}

std::optional<int> applyOp(const Node::Op &op, int value, const BoardView &board)
{
    int n = op.n;
    if (op.operand) {
        const std::optional<int> operand = evaluateNode(*op.operand, board);
        if (!operand) {
            return std::nullopt;
        }
        n = *operand;
    }
    switch (op.kind) {
        case OpKind::Plus:
            return value + n;
        case OpKind::Minus:
            return value - n;
        case OpKind::Times:
            return value * n;
        case OpKind::NMinus:
            return n - value;
        case OpKind::LimitMax:
            return qMin(value, n);
        case OpKind::LimitMin:
            return qMax(value, n);
        case OpKind::Twice:
            return value * 2;
        case OpKind::Thrice:
            return value * 3;
        case OpKind::HalfUp:
            // Rounding of negative halves isn't pinned down, so only non-negative values are known.
            return value < 0 ? std::nullopt : std::optional<int>((value + 1) / 2);
        case OpKind::HalfDown:
            return value < 0 ? std::nullopt : std::optional<int>(value / 2);
        case OpKind::DivideDown:
            // `/DivideEvenlyDown.N`: whole division, rounding down; only non-negative values over a positive N.
            return (value < 0 || n <= 0) ? std::nullopt : std::optional<int>(value / n);
        case OpKind::DivideUp:
            return (value < 0 || n <= 0)
                       ? std::nullopt
                       : std::optional<int>(static_cast<int>((static_cast<qint64>(value) + n - 1) / n));
        case OpKind::Mod:
            return (value < 0 || n <= 0) ? std::nullopt : std::optional<int>(value % n);
        case OpKind::Pow: {
            // `Number$2/Pow.X`: the value raised to N; refuse anything that would overflow.
            if (n < 0 || n > 30) {
                return std::nullopt;
            }
            qint64 result = 1;
            for (int i = 0; i < n; ++i) {
                result *= value;
                if (result > 1000000000 || result < -1000000000) {
                    return std::nullopt;
                }
            }
            return static_cast<int>(result);
        }
        case OpKind::Abs:
            // -INT_MIN is not representable: stay manual rather than overflow.
            if (value == std::numeric_limits<int>::min()) {
                return std::nullopt;
            }
            return value < 0 ? -value : value;
    }
    return std::nullopt;
}

/// The result a two-way count picks: its SVar's value when it names one, else the number.
std::optional<int> branch(const Node &node, bool yes, const BoardView &board)
{
    const auto &ref = yes ? node.thenRef : node.elseRef;
    if (ref) {
        return evaluateNode(*ref, board);
    }
    return yes ? node.thenValue : node.elseValue;
}

std::optional<int> evaluateNode(const Node &node, const BoardView &board)
{
    std::optional<int> value;
    switch (node.kind) {
        case Node::Number:
            value = node.number;
            break;
        case Node::Cards:
            value = countCards(node, board);
            break;
        case Node::Devotion:
            value = countDevotion(node, board);
            break;
        case Node::Hand: {
            int size = board.yourHandSize;
            if (node.oppHands) {
                size = 0;
                for (int s : board.oppHandSizes) {
                    size += s;
                }
            }
            value = size;
            break;
        }
        case Node::AllHands: {
            int size = board.yourHandSize;
            for (int s : board.oppHandSizes) {
                size += s;
            }
            value = size;
            break;
        }
        case Node::Domain:
            value = countDomain(board);
            break;
        case Node::ListProp:
            if (node.listName == QLatin1String("Remembered")) {
                if ((node.listProp == QLatin1String("Amount") || node.listProp == QLatin1String("Number")) &&
                    board.rememberedAmount.has_value()) {
                    value = *board.rememberedAmount;
                } else if (node.listProp == QLatin1String("Number")) {
                    // nothing recorded: unknown
                } else if (board.remembered) {
                    value = listProp(*board.remembered, node);
                }
            } else if (node.listName == QLatin1String("Imprinted")) {
                // The cards imprinted on the source; an empty list is a real zero, an unset one stays manual.
                if (board.imprinted) {
                    value = listProp(*board.imprinted, node);
                }
            } else if (node.listName == QLatin1String("TriggerRemembered")) {
                // The cards a reflexive trigger carried (ImmediateTrigger RememberObjects$ Remembered); unset
                // elsewhere.
                if (board.triggerRememberedCards) {
                    value = listProp(*board.triggerRememberedCards, node);
                }
            } else if (node.listName == QLatin1String("TriggeredCard")) {
                if (board.triggeredCard) {
                    value = listProp(QList<CardFacts>{*board.triggeredCard}, node);
                }
            } else if (node.listName == QLatin1String("TriggeredAttacker")) {
                if (board.triggeredAttacker) {
                    value = listProp(QList<CardFacts>{*board.triggeredAttacker}, node);
                }
            } else if (node.listName == QLatin1String("Source")) {
                if (board.sourceCard) {
                    value = listProp(QList<CardFacts>{*board.sourceCard}, node);
                }
            } else if (node.listName == QLatin1String("Enchanted") || node.listName == QLatin1String("Equipped")) {
                if (board.attachedHostCard) {
                    value = listProp(QList<CardFacts>{*board.attachedHostCard}, node);
                }
            } else if (node.listName == QLatin1String("Sacrificed") || node.listName == QLatin1String("Discarded") ||
                       node.listName == QLatin1String("Exiled")) {
                // COST-PAID-LKI: the cards the ability's cost sacrificed, discarded or exiled, as they were when paid.
                const std::optional<QList<CardFacts>> &paid =
                    node.listName == QLatin1String("Sacrificed")  ? board.paidSacrificed
                    : node.listName == QLatin1String("Discarded") ? board.paidDiscarded
                                                                  : board.paidExiled;
                if (paid) {
                    value = listProp(*paid, node);
                }
            } else if (node.listName == QLatin1String("TriggerObjectsAttackers")) {
                // The attackers of the declaration, as the watcher's counts see them; unset outside an attack trigger.
                if (board.triggeredAttackers) {
                    value = listProp(*board.triggeredAttackers, node);
                }
            } else if (node.listName == QLatin1String("ParentTargeted")) {
                if (board.parentTargetedCard) {
                    value = listProp(QList<CardFacts>{*board.parentTargetedCard}, node);
                }
            } else if (board.targetedCard) {
                value = listProp(QList<CardFacts>{*board.targetedCard}, node);
            }
            break;
        case Node::SourceCounters:
            if (board.sourceCounters) {
                if (node.counterType == QLatin1String("ALL")) {
                    int total = 0;
                    for (int n : *board.sourceCounters) {
                        total += n;
                    }
                    value = total;
                } else {
                    value = board.sourceCounters->value(node.counterType, 0);
                }
            }
            break;
        case Node::PlayerCount:
            value = board.playerCount;
            break;
        case Node::PlayerCountersAll:
            value = allPlayerCounters(board);
            break;
        case Node::PlayerStat:
            value = playerStat(node, board);
            break;
        case Node::Monarch:
            if (board.youAreMonarch) {
                value = *board.youAreMonarch ? node.number : node.number2;
            }
            break;
        case Node::Blessing:
            if (board.youHaveCitysBlessing) {
                value = *board.youHaveCitysBlessing ? node.number : node.number2;
            }
            break;
        case Node::DungeonsCompleted:
            if (board.completedDungeons) {
                if (node.listProp == QLatin1String("Amount")) {
                    value = int(board.completedDungeons->size());
                } else if (node.listProp == QLatin1String("DifferentCardNames")) {
                    QSet<QString> distinct;
                    for (const QString &name : *board.completedDungeons) {
                        distinct.insert(name.toLower());
                    }
                    value = int(distinct.size());
                } else if (!node.namedCard.isEmpty()) {
                    int n = 0;
                    for (const QString &name : *board.completedDungeons) {
                        if (name.compare(node.namedCard, Qt::CaseInsensitive) == 0) {
                            ++n;
                        }
                    }
                    value = n;
                }
            }
            break;
        case Node::HighestOppControlled:
            value = highestControlled(node, board, board.allOpponentIds);
            break;
        case Node::EnchantedControllerCreatures:
            value = enchantedControllerCreatures(board);
            break;
        case Node::SecondMostProminentColor:
            value = secondMostProminentColor(node, board);
            break;
        case Node::HighestNonTriggered:
            // You and your opponents, less the triggered player; viewerId says who "you" are.
            if (board.triggeredPlayerId && board.viewerId >= 0) {
                QList<int> others = board.allOpponentIds;
                others.append(board.viewerId);
                others.removeAll(*board.triggeredPlayerId);
                value = highestControlled(node, board, others);
            }
            break;
        case Node::TriggeredPlayerDomain:
            if (board.triggeredPlayerId && board.battlefieldControllers.size() == board.battlefield.size()) {
                BoardView theirs;
                theirs.battlefield = board.battlefield;
                for (qsizetype i = 0; i < theirs.battlefield.size(); ++i) {
                    theirs.battlefield[i].youControl = board.battlefieldControllers[i] == *board.triggeredPlayerId;
                }
                value = countDomain(theirs);
            }
            break;
        case Node::HistoryLandsPlayed:
            if (board.turnHistory) {
                value = board.turnHistory->landPlays.value(board.viewerId, 0);
            }
            break;
        case Node::HistoryOpponentsAttacked:
            if (board.turnHistory) {
                // Distinct other players the viewer's creatures attacked this turn (a planeswalker counts for its
                // owner).
                int count = 0;
                const auto byDefender = board.turnHistory->attackedOpponentsByPlayer.value(board.viewerId);
                for (auto it = byDefender.cbegin(); it != byDefender.cend(); ++it) {
                    count += (it.key() != board.viewerId && !it.value().isEmpty()) ? 1 : 0;
                }
                value = count;
            }
            break;
        case Node::HighestOppLifeLost:
            if (board.turnHistory && !board.opponentIds.isEmpty()) {
                int best = 0;
                for (int id : board.opponentIds) {
                    best = qMax(best, board.turnHistory->lifeLost.value(id, 0));
                }
                value = best;
            }
            break;
        case Node::HighestLifeTotal:
            value = board.highestLife;
            break;
        case Node::TiedForHighestLife:
            value = board.tiedForHighestLife;
            break;
        case Node::HighestAnyLifeLost:
            if (board.turnHistory) {
                int best = 0;
                for (auto it = board.turnHistory->lifeLost.cbegin(); it != board.turnHistory->lifeLost.cend(); ++it) {
                    best = qMax(best, it.value());
                }
                value = best;
            }
            break;
        case Node::PlayersLostLife:
            if (board.turnHistory) {
                // Only players still in the game: opponentIds, plus you for `Players`.
                QList<int> ids = board.opponentIds;
                if (node.listName == QLatin1String("Players")) {
                    ids.append(board.viewerId);
                }
                int total = 0;
                for (int id : ids) {
                    total += board.turnHistory->lifeLost.value(id, 0) > 0 ? 1 : 0;
                }
                value = total;
            }
            break;
        case Node::HighestDiscarded:
            value = board.highestDiscarded;
            break;
        case Node::HighestGraveyard:
            value = board.highestGraveyard;
            break;
        case Node::OpponentCount:
            value = board.opponentCount;
            break;
        case Node::TargetHand:
            value = node.listProp == QLatin1String("Life")        ? board.targetPlayerLife
                    : node.listProp == QLatin1String("Library")   ? board.targetPlayerLibrary
                    : node.listProp == QLatin1String("Graveyard") ? board.targetPlayerGraveyard
                                                                  : board.targetPlayerHand;
            break;
        case Node::TargetedControllerZone:
            value = node.listProp == QLatin1String("Library")     ? board.targetedControllerLibrary
                    : node.listProp == QLatin1String("Graveyard") ? board.targetedControllerGraveyard
                                                                  : board.targetedControllerHand;
            break;
        case Node::TargetHistory:
            if (board.turnHistory && board.targetPlayerId) {
                const auto &seen = node.listProp == QLatin1String("CardsDrawn") ? board.turnHistory->drawn
                                                                                : board.turnHistory->lifeLost;
                value = seen.value(*board.targetPlayerId, 0);
            }
            break;
        case Node::TargetView: {
            if (!board.targetPlayerId) {
                break;
            }
            BoardView theirs = board;
            if (node.listName == QLatin1String("Graveyard")) {
                if (!board.targetPlayerGraveyardCards) {
                    break;
                }
                theirs.yourGraveyard = *board.targetPlayerGraveyardCards;
                theirs.oppGraveyards.clear();
            } else {
                if (board.battlefieldControllers.size() != board.battlefield.size()) {
                    break;
                }
                for (qsizetype i = 0; i < theirs.battlefield.size(); ++i) {
                    theirs.battlefield[i].youControl = board.battlefieldControllers[i] == *board.targetPlayerId;
                    theirs.battlefield[i].ownerKnown = false; // ownership is only known relative to the caster
                }
            }
            value = evaluateNode(*node.ref, theirs);
            break;
        }
        case Node::YouActive:
            if (board.yourTurn) {
                value = *board.yourTurn ? 1 : 0;
            }
            break;
        case Node::DefenderHand:
            value = board.defendingPlayerHand;
            break;
        case Node::TriggeredTargetStat:
            value = node.listProp == QLatin1String("Life") ? board.triggeredTargetLife : board.triggeredTargetHand;
            break;
        case Node::TriggeredPlayerStat:
            value = node.listProp == QLatin1String("Life") ? board.triggeredPlayerLife : board.triggeredPlayerHand;
            break;
        case Node::YourHand:
            value = board.yourHandSize;
            break;
        case Node::HandCards:
            value = countHandCards(node, board);
            break;
        case Node::LibraryCards:
            value = countLibraryCards(node, board);
            break;
        case Node::PlayersMoreLands:
            value = playersWithMoreLands(node, board);
            break;
        case Node::HistoryLifeGained:
            if (board.turnHistory) {
                value = board.turnHistory->lifeGained.value(board.viewerId, 0);
            }
            break;
        case Node::HistoryOppLifeLost:
            if (board.turnHistory) {
                int total = 0;
                for (int id : board.opponentIds) {
                    total += board.turnHistory->lifeLost.value(id, 0);
                }
                value = total;
            }
            break;
        case Node::HistoryDrew:
            if (board.turnHistory) {
                value = board.turnHistory->drawn.value(board.viewerId, 0);
            }
            break;
        case Node::HistoryOppsDrew:
            if (board.turnHistory) {
                int total = 0;
                for (int id : board.opponentIds) {
                    total += board.turnHistory->drawn.value(id, 0);
                }
                value = total;
            }
            break;
        case Node::HistoryAttackers:
            if (board.turnHistory) {
                value = board.turnHistory->attackersDeclared.value(board.viewerId, 0);
            }
            break;
        case Node::HistoryAttackersAll:
            if (board.turnHistory) {
                int total = 0;
                for (int n : board.turnHistory->attackersDeclared) {
                    total += n;
                }
                value = total;
            }
            break;
        case Node::Party:
            value = partySize(board);
            break;
        case Node::CastFromHand:
            if (board.castFromHand) {
                value = *board.castFromHand ? node.number : node.number2;
            }
            break;
        case Node::CastFromGraveyard:
            if (board.castFromGraveyard) {
                value = branch(node, *board.castFromGraveyard, board);
            }
            break;
        case Node::CastFromExile:
            if (board.castFromExile) {
                value = branch(node, *board.castFromExile, board);
            }
            break;
        case Node::CastFromLibrary:
            if (board.castFromLibrary) {
                value = branch(node, *board.castFromLibrary, board);
            }
            break;
        case Node::CastOwnMainPhase:
            if (board.castInOwnMainPhase) {
                value = branch(node, *board.castInOwnMainPhase, board);
            }
            break;
        case Node::CommanderCasts:
            value = board.commanderCasts;
            break;
        case Node::HistoryRevolt:
            if (board.turnHistory) {
                const std::optional<bool> left =
                    board.turnHistory->anyMove(QString(), QStringLiteral("table"), node.selector, board.viewerId);
                if (left) {
                    value = *left ? node.number : node.number2;
                }
            }
            break;
        case Node::HistoryLifeLost:
            if (board.turnHistory) {
                value = board.turnHistory->lifeLost.value(board.viewerId, 0);
            }
            break;
        case Node::HistoryPlayerSum:
            if (board.turnHistory) {
                const auto &tally =
                    node.listProp == QLatin1String("CardsDiscardedThisTurn") ? board.turnHistory->discarded
                    : node.listProp == QLatin1String("LifeLostLastTurn")     ? board.turnHistory->lifeLostLastTurn
                                                                             : board.turnHistory->drawnLastTurn;
                int total = 0;
                for (auto it = tally.cbegin(); it != tally.cend(); ++it) {
                    const bool counted =
                        node.listName == QLatin1String("Players") ||
                        (node.listName == QLatin1String("PropertyYou") && it.key() == board.viewerId) ||
                        (node.listName == QLatin1String("Opponents") && board.opponentIds.contains(it.key()));
                    total += counted ? it.value() : 0;
                }
                value = total;
            }
            break;
        case Node::HistoryCounters:
            if (board.turnHistory && (board.sourceKey || !node.needsSource)) {
                value = board.turnHistory->countCounters(node.listProp, node.listName == QLatin1String("You"),
                                                         node.selector, board.viewerId, board.sourceKey);
            }
            break;
        case Node::HistoryDamageTaken:
            if (board.turnHistory) {
                auto taken = [&](int id) {
                    const int all = board.turnHistory->damageTaken.value(id, 0);
                    const int combat = board.turnHistory->combatDamageTaken.value(id, 0);
                    return node.listProp == QLatin1String("Combat")      ? combat
                           : node.listProp == QLatin1String("NonCombat") ? all - combat
                                                                         : all;
                };
                if (node.listName == QLatin1String("You")) {
                    value = taken(board.viewerId);
                } else if (node.listName == QLatin1String("Target")) {
                    if (board.targetPlayerId) {
                        value = taken(*board.targetPlayerId);
                    }
                } else if (node.listName == QLatin1String("OppTotal")) {
                    int sum = 0;
                    for (int id : board.opponentIds) {
                        sum += taken(id);
                    }
                    value = sum;
                } else if (node.listName == QLatin1String("MaxOpp") || node.listName == QLatin1String("MaxAny")) {
                    int best = node.listName == QLatin1String("MaxAny") ? taken(board.viewerId) : 0;
                    for (int id : board.opponentIds) {
                        best = qMax(best, taken(id));
                    }
                    value = best;
                } else {
                    // The number of players dealt damage: opponents, plus you for `Players`.
                    QList<int> ids = board.opponentIds;
                    if (node.listName == QLatin1String("Players")) {
                        ids.append(board.viewerId);
                    }
                    int total = 0;
                    for (int id : ids) {
                        total += taken(id) > 0 ? 1 : 0;
                    }
                    value = total;
                }
            }
            break;
        case Node::HistorySourceDamage:
            if (board.turnHistory && board.sourceKey) {
                const auto &tally = node.listProp == QLatin1String("DoneBy") ? board.turnHistory->damageDoneBy
                                                                             : board.turnHistory->damageReceived;
                value = tally.value(*board.sourceKey, 0);
            }
            break;
        case Node::HistoryNonCombatDamage:
            if (board.turnHistory) {
                value = board.turnHistory->countNonCombatDamage(node.selector, board.viewerId);
            }
            break;
        case Node::HistoryLeftGrave:
            if (board.turnHistory) {
                value =
                    board.turnHistory->countMoves(QString(), QStringLiteral("grave"), node.selector, board.viewerId);
            }
            break;
        case Node::HistoryVoid:
            if (board.turnHistory) {
                // Any move out of the battlefield, whatever the destination, of a nonland permanent.
                const std::optional<bool> left =
                    board.turnHistory->anyMove(QString(), QStringLiteral("table"), node.selector, board.viewerId);
                if (left && *left) {
                    value = node.number;
                } else if (left && board.turnHistory->noWarpCast()) {
                    value = node.number2;
                }
            }
            break;
        case Node::HistoryMorbid:
            if (board.turnHistory) {
                const std::optional<bool> died = board.turnHistory->anyMove(
                    QStringLiteral("grave"), QStringLiteral("table"), node.selector, board.viewerId);
                if (died) {
                    value = *died ? node.number : node.number2;
                }
            }
            break;
        case Node::HistoryCrime:
            if (board.turnHistory) {
                value = board.turnHistory->crimes.value(board.viewerId, 0) > 0 ? node.number : node.number2;
            }
            break;
        case Node::HistoryEntered:
            if (board.turnHistory) {
                value = board.turnHistory->countMoves(node.toZone, node.fromZone, node.selector, board.viewerId);
            }
            break;
        case Node::HistoryCast:
            if (board.turnHistory) {
                if (!node.castByTriggeredPlayer) {
                    value = board.turnHistory->countCasts(node.spellFilter, board.viewerId, board.sourceIdentity);
                } else if (board.triggeredPlayerId) {
                    TurnHistory theirs;
                    theirs.castsTruncated = board.turnHistory->castsTruncated;
                    for (const TurnCast &cast : board.turnHistory->casts) {
                        if (cast.casterId == *board.triggeredPlayerId) {
                            theirs.casts.append(cast);
                        }
                    }
                    value = theirs.countCasts(node.spellFilter, board.viewerId, board.sourceIdentity);
                }
            }
            break;
        case Node::HistorySacrificed:
            if (board.turnHistory) {
                value = board.turnHistory->countSacrifices(node.selector, board.viewerId, node.sacScope);
            }
            break;
        case Node::Ref:
            value = evaluateNode(*node.ref, board);
            break;
        case Node::TargetPower:
            value = board.targetPower;
            break;
        case Node::ParentTargetPower:
            value = board.parentTargetPower;
            break;
        case Node::SourcePower:
            value = board.sourcePower;
            break;
        case Node::SourceToughness:
            value = board.sourceToughness;
            break;
        case Node::YourLife:
            value = board.yourLife;
            break;
        case Node::YourSpeed:
            value = board.yourSpeed;
            break;
        case Node::StartingLife:
            value = board.startingLife;
            break;
        case Node::XPaid:
            value = board.xPaid;
            break;
        case Node::ChosenNumber:
            value = board.chosenNumber;
            break;
        case Node::TimesKicked:
            value = board.timesKicked;
            break;
        case Node::ManaSpentColors:
        case Node::ManaSpentTotal:
            if (board.manaSpent) {
                int n = 0;
                for (int i = 0; i < board.manaSpent->size(); ++i) {
                    const int spent = board.manaSpent->at(i);
                    // Converge counts the colours (W U B R G, the first five), the total counts every mana.
                    n += node.kind == Node::ManaSpentTotal ? spent : (i < 5 && spent > 0 ? 1 : 0);
                }
                value = n;
            }
            break;
        case Node::ManaSpentFrom:
            // A range that does not settle the count (floating mana of mixed origin) stays unknown.
            if (board.spentFrom && board.spentFrom->known && node.number >= 0 && node.number < ManaOrigin::FactCount &&
                board.spentFrom->low[node.number] == board.spentFrom->high[node.number]) {
                value = board.spentFrom->low[node.number];
            }
            break;
        case Node::TriggeredSpellManaSpent:
            if (board.triggeredSpellManaSpent) {
                value = *board.triggeredSpellManaSpent;
            }
            break;
        case Node::Kicked:
            if (board.timesKicked) {
                value = branch(node, *board.timesKicked > 0, board);
            }
            break;
        case Node::AltCostPaid:
            if (board.altCostPaid) {
                value = branch(node, *board.altCostPaid, board);
            }
            break;
        case Node::EachSpentToCast:
            if (board.manaSpent && node.number < board.manaSpent->size()) {
                value = board.manaSpent->at(node.number);
            }
            break;
        case Node::OptionalCostPaid:
            if (board.optionalCostPaid) {
                value = branch(node, *board.optionalCostPaid, board);
            }
            break;
        case Node::PromisedGift:
            if (board.giftPromised) {
                value = branch(node, *board.giftPromised, board);
            }
            break;
        case Node::Adamant:
            // At least `cmpN` (three, CR 207.2c, unless `Adamant_N` says otherwise) mana of the asked colour was spent.
            if (board.manaSpent && node.number < board.manaSpent->size()) {
                value = branch(node, board.manaSpent->at(node.number) >= node.cmpN, board);
            }
            break;
        case Node::TriggerRememberedCmc:
            value = board.triggerRememberedCmc;
            break;
        case Node::TriggerLifeAmount:
            value = board.triggerLifeAmount;
            break;
        case Node::TriggerDamageAmount:
            value = board.triggerDamageAmount;
            break;
        case Node::TriggerAmount:
            value = board.triggerAmount;
            break;
        case Node::ResolvedThisTurn:
            value = board.resolvedThisTurn;
            break;
        case Node::TriggerStormCount:
            value = board.triggerStormCount;
            break;
        case Node::TriggerRollResult:
        case Node::TriggerScryNum:
            value = board.triggerAmount; // the event's own number; the trigger scope says which event carries it
            break;
        case Node::TriggerAttackerCount:
            value = board.triggerAttackerCount;
            break;
        case Node::TriggerOpponentsAttackedCount:
            value = board.triggerOpponentsAttackedCount;
            break;
        case Node::Compare: {
            const std::optional<int> tested = evaluateNode(*node.ref, board);
            if (!tested) {
                break;
            }
            value = branch(node, passes(node.cmpOp, *tested, node.cmpN), board);
            break;
        }
        case Node::PlayersStatTest: {
            const std::optional<int> against = node.ref ? evaluateNode(*node.ref, board) : node.cmpN;
            if (against) {
                value = playersPassing(node, board, *against);
            }
            break;
        }
        case Node::PlayersControl:
            value = opponentsControlling(node, board);
            break;
        case Node::OppPoison:
            value = opponentPoison(board);
            break;
    }
    for (const Node::Op &op : node.ops) {
        if (!value) {
            return std::nullopt;
        }
        value = applyOp(op, *value, board);
    }
    return value;
}

NodePtr parseNode(const QString &text, const QMap<QString, QString> &svars, int depth, QStringList &reasons);

/// An integer, or the name of an SVar holding an expression.
bool parseOperand(const QString &arg,
                  const QMap<QString, QString> &svars,
                  int depth,
                  QStringList &reasons,
                  Node::Op &op)
{
    bool ok = false;
    const int n = arg.trimmed().toInt(&ok);
    if (ok) {
        op.n = n;
        return true;
    }
    const QString name = arg.trimmed();
    if (!svars.contains(name) && name.contains(QLatin1Char('$'))) {
        // Forge reads an operand that is no SVar name as an expression itself: `Minus.Remembered$Amount`.
        op.operand = parseNode(name, svars, depth + 1, reasons);
        return op.operand != nullptr;
    }
    if (!svars.contains(name)) {
        reasons.append(QStringLiteral("svar-missing:") + name);
        return false;
    }
    op.operand = parseNode(svars.value(name), svars, depth + 1, reasons);
    return op.operand != nullptr;
}

bool parseSuffix(const QString &suffix,
                 const QMap<QString, QString> &svars,
                 int depth,
                 QStringList &reasons,
                 Node::Op &op)
{
    const int dot = suffix.indexOf(QLatin1Char('.'));
    const QString name = (dot < 0 ? suffix : suffix.left(dot)).trimmed();
    const QString arg = dot < 0 ? QString() : suffix.mid(dot + 1);
    struct Entry
    {
        const char *name;
        OpKind kind;
        bool takesArg;
    };
    static const Entry table[] = {
        {"Plus", OpKind::Plus, true},
        {"Minus", OpKind::Minus, true},
        {"Times", OpKind::Times, true},
        {"NMinus", OpKind::NMinus, true},
        {"LimitMax", OpKind::LimitMax, true},
        {"LimitMin", OpKind::LimitMin, true},
        {"Twice", OpKind::Twice, false},
        {"Thrice", OpKind::Thrice, false},
        {"HalfUp", OpKind::HalfUp, false},
        {"HalfDown", OpKind::HalfDown, false},
        {"DivideEvenlyDown", OpKind::DivideDown, true},
        {"DivideEvenlyUp", OpKind::DivideUp, true},
        {"Mod", OpKind::Mod, true},
        {"Pow", OpKind::Pow, true},
        {"Abs", OpKind::Abs, false},
    };
    for (const Entry &entry : table) {
        if (name == QLatin1String(entry.name)) {
            op.kind = entry.kind;
            if (entry.takesArg != (dot >= 0)) {
                break; // `Plus` with no operand, `Twice.3`
            }
            return !entry.takesArg || parseOperand(arg, svars, depth, reasons, op);
        }
    }
    reasons.append(QStringLiteral("count-math:") + name);
    return false;
}

/// A selector over cards in zones, checked for what the server can count.
bool parseCountSelector(const QString &arg, bool offBattlefield, Node &node, QStringList &reasons)
{
    if (arg.contains(QLatin1Char('$'))) {
        reasons.append(QStringLiteral("valid:") + arg.mid(arg.indexOf(QLatin1Char('$'))));
        return false;
    }
    bool ok = true;
    for (const QString &alternative : arg.split(QLatin1Char(','))) {
        const QString part = alternative.trimmed();
        const int dot = part.indexOf(QLatin1Char('.'));
        QStringList words = {dot < 0 ? part : part.left(dot)};
        if (dot >= 0) {
            words.append(part.mid(dot + 1).split(QLatin1Char('+')));
        }
        for (const QString &word : words) {
            // A graveyard or hand card has no tapped state. (`Permanent` off the battlefield means a card with a
            // permanent type; see CardFacts::offBattlefield.)
            const bool offOnly = word == QLatin1String("tapped") || word == QLatin1String("untapped");
            if (offBattlefield && offOnly) {
                reasons.append(QStringLiteral("valid:") + word);
                ok = false;
            }
        }
    }
    // Count$Valid reads a board the server fills the combat references of and refuses an Unknown answer.
    node.selector = ValidSelector::parse(arg, false, false, true);
    for (const QString &part : node.selector.unsupported) {
        reasons.append(QStringLiteral("valid:") + part);
        ok = false;
    }
    return ok;
}

/// One result of a two-way count: an integer, or the name of an SVar holding an expression. False (with a reason
/// added) when it is neither or the SVar can't be read.
bool parseResult(const QString &text,
                 const QMap<QString, QString> &svars,
                 int depth,
                 QStringList &reasons,
                 int &value,
                 std::shared_ptr<const Node> &ref)
{
    Node::Op op;
    if (!parseOperand(text, svars, depth, reasons, op)) {
        return false;
    }
    value = op.n;
    ref = op.operand;
    return true;
}

/// The `<if so>.<if not>` pair of a two-way count; @p keyword names it in the reason for a wrong arity.
bool parseResults(const QStringList &amounts,
                  const char *keyword,
                  const QMap<QString, QString> &svars,
                  int depth,
                  QStringList &reasons,
                  Node &node)
{
    if (amounts.size() != 2) {
        reasons.append(QStringLiteral("count:") + QLatin1String(keyword));
        return false;
    }
    return parseResult(amounts[0], svars, depth, reasons, node.thenValue, node.thenRef) &&
           parseResult(amounts[1], svars, depth, reasons, node.elseValue, node.elseRef);
}

/// EXPR-AMOUNTS-3: Forge's board-state conditionals `Count$Threshold.A.B`, `Metalcraft`, `Delirium`, `Hellbent` and
/// `Landfall`: A when the state holds, else B. Each is a Compare over a count the server already makes.
/// Returns false when @p keyword is none of them; true with @p node filled (or with reasons set and Compare unset).
bool parseStateCondition(const QString &keyword,
                         const QMap<QString, QString> &svars,
                         int depth,
                         QStringList &reasons,
                         Node &node)
{
    struct State
    {
        const char *name;
        const char *count; ///< the count that is tested
        const char *op;
        int n;
    };
    static const State states[] = {
        {"Threshold", "Count$ValidGraveyard Card.YouOwn", "GE", 7},
        {"Metalcraft", "Count$Valid Artifact.YouCtrl", "GE", 3},
        {"Delirium", "Count$ValidGraveyard Card.YouOwn$CardTypes", "GE", 4},
        {"Hellbent", "Count$ValidHand Card.YouOwn", "EQ", 0},
        {"Landfall", "Count$ThisTurnEntered_Battlefield_Land.YouCtrl", "GE", 1},
        // "You descended": a permanent card (never a token, an instant or a sorcery) went to your graveyard from
        // anywhere. The owner's graveyard, so the cards are the ones you own whoever controlled them.
        {"Descended",
         "Count$ThisTurnEntered_Graveyard_Artifact.nonToken+YouOwn,Creature.nonToken+YouOwn,"
         "Enchantment.nonToken+YouOwn,Land.nonToken+YouOwn,Planeswalker.nonToken+YouOwn,Battle.nonToken+YouOwn",
         "GE", 1},
        {"FatefulHour", "Count$YourLifeTotal", "LE", 5},
    };
    for (const State &state : states) {
        const QString prefix = QLatin1String(state.name) + QLatin1Char('.');
        if (!keyword.startsWith(prefix)) {
            continue;
        }
        const QStringList amounts = keyword.mid(prefix.size()).split(QLatin1Char('.'));
        bool okA = false;
        bool okB = false;
        const int a = amounts.size() == 2 ? amounts[0].toInt(&okA) : 0;
        const int b = amounts.size() == 2 ? amounts[1].toInt(&okB) : 0;
        if (!okA || !okB) {
            reasons.append(QStringLiteral("count:") + QLatin1String(state.name));
            return true;
        }
        node.ref = parseNode(QLatin1String(state.count), svars, depth + 1, reasons);
        if (!node.ref) {
            return true;
        }
        node.kind = Node::Compare;
        node.cmpOp = QLatin1String(state.op);
        node.cmpN = state.n;
        node.thenValue = a;
        node.elseValue = b;
        return true;
    }
    return false;
}

NodePtr parseHead(const QString &head, const QMap<QString, QString> &svars, int depth, QStringList &reasons)
{
    auto node = std::make_shared<Node>();
    if (head.startsWith(QLatin1String("Number$"))) {
        bool ok = false;
        node->number = head.mid(7).trimmed().toInt(&ok);
        if (!ok) {
            reasons.append(QStringLiteral("count:Number"));
            return nullptr;
        }
        node->kind = Node::Number;
        return node;
    }
    if (head == QLatin1String("Targeted$CardPower")) {
        node->kind = Node::TargetPower;
        return node;
    }
    if (head == QLatin1String("ParentTargeted$CardPower")) {
        // TARGET-DAMAGE-SOURCE: the power of the card an earlier targeted link of the chain chose.
        node->kind = Node::ParentTargetPower;
        return node;
    }
    if (head == QLatin1String("TriggerRemembered$CardManaCost")) {
        node->kind = Node::TriggerRememberedCmc;
        return node;
    }
    if (head == QLatin1String("TriggerCount$LifeAmount")) {
        node->kind = Node::TriggerLifeAmount;
        return node;
    }
    if (head == QLatin1String("TriggerCount$DamageAmount")) {
        node->kind = Node::TriggerDamageAmount;
        return node;
    }
    if (head == QLatin1String("TriggerCount$Amount")) {
        node->kind = Node::TriggerAmount;
        return node;
    }
    if (head == QLatin1String("TriggerCount$Result")) {
        node->kind = Node::TriggerRollResult;
        return node;
    }
    if (head == QLatin1String("TriggerCount$ScryNum")) {
        node->kind = Node::TriggerScryNum;
        return node;
    }
    if (head == QLatin1String("TriggerCount$CurrentStormCount")) {
        node->kind = Node::TriggerStormCount;
        return node;
    }
    if (head == QLatin1String("TriggerObjectsAttackers$Amount")) {
        node->kind = Node::TriggerAttackerCount;
        return node;
    }
    if (head.startsWith(QLatin1String("TriggerObjectsAttackers$Valid "))) {
        // P2b: `TriggerObjectsAttackers$Valid Creature.!token`: the declaration's attackers matching a selector.
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("TriggerObjectsAttackers");
        node->listProp = QStringLiteral("Valid");
        QStringList sub;
        if (!parseCountSelector(head.section(QLatin1Char(' '), 1).trimmed(), false, *node, sub)) {
            reasons.append(sub);
            return nullptr;
        }
        return node;
    }
    if (head.startsWith(QLatin1String("TriggeredCard$"))) {
        // TRIG-CTX-b: one value read from the permanent that set the trigger off (`TriggeredCard$CardPower`).
        const QString prop = head.mid(14).trimmed();
        static const QStringList known = {"CardPower", "CardToughness", "CardManaCost", "CardNumColors"};
        if (prop.startsWith(QLatin1String("CardCounters.")) && prop.size() > 13) {
            node->kind = Node::ListProp;
            node->listName = QStringLiteral("TriggeredCard");
            node->listProp = prop.left(13) + prop.mid(13).toUpper();
            return node;
        }
        if (prop.startsWith(QLatin1String("Valid "))) {
            // EXPR-AMOUNTS-4 `TriggeredCard$Valid Mountain`: 1 when the triggering permanent matches, else 0.
            node->kind = Node::ListProp;
            node->listName = QStringLiteral("TriggeredCard");
            node->listProp = QStringLiteral("Valid");
            QStringList sub;
            if (!parseCountSelector(prop.mid(6).trimmed(), false, *node, sub)) {
                reasons.append(sub);
                return nullptr;
            }
            return node;
        }
        if (prop == QLatin1String("CastTotalManaSpent")) {
            // The total mana spent to cast the spell that set a SpellCast trigger off; unknown for a manual cast.
            node->kind = Node::TriggeredSpellManaSpent;
            node->triggeredSpell = true;
            return node;
        }
        if (!known.contains(prop)) {
            reasons.append(QStringLiteral("count:TriggeredCard$%1").arg(prop.section(QLatin1Char('.'), 0, 0)));
            return nullptr;
        }
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("TriggeredCard");
        node->listProp = prop;
        return node;
    }
    if (head.startsWith(QLatin1String("TriggeredAttacker$"))) {
        // TRIG-CTX-c: one value read from the attacking creature of an attack or block trigger (Shape Stealer).
        const QString prop = head.mid(18).trimmed();
        static const QStringList known = {"CardPower", "CardToughness", "CardManaCost"};
        if (!known.contains(prop)) {
            reasons.append(QStringLiteral("count:TriggeredAttacker$%1").arg(prop.section(QLatin1Char('.'), 0, 0)));
            return nullptr;
        }
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("TriggeredAttacker");
        node->listProp = prop;
        return node;
    }
    if (head.startsWith(QLatin1String("Enchanted$")) || head.startsWith(QLatin1String("Equipped$"))) {
        // The permanent the source (an Aura or Equipment) is attached to (Hedron Matrix, Soul Tithe, Snowblind).
        const QString listName = head.section(QLatin1Char('$'), 0, 0);
        const QString prop = head.section(QLatin1Char('$'), 1).trimmed();
        static const QStringList known = {"CardPower", "CardToughness", "CardManaCost"};
        if (!known.contains(prop)) {
            reasons.append(QStringLiteral("count:%1$%2").arg(listName, prop.section(QLatin1Char('.'), 0, 0)));
            return nullptr;
        }
        node->kind = Node::ListProp;
        node->listName = listName;
        node->listProp = prop;
        return node;
    }
    if (head == QLatin1String("TriggeredSpellAbility$CardManaCostLKI") ||
        head == QLatin1String("TriggeredSpellAbility$CardManaCost")) {
        // The spell that set a SpellCast trigger off, read as its last-known mana value.
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("TriggeredCard");
        node->listProp = QStringLiteral("CardManaCost");
        node->triggeredSpell = true;
        return node;
    }
    if (head.startsWith(QLatin1String("Count$Sacrificed$")) || head.startsWith(QLatin1String("Count$Discarded$")) ||
        head.startsWith(QLatin1String("Count$Exiled$"))) {
        return parseHead(head.mid(6), svars, depth, reasons); // written with the Count$ prefix: the same list read
    }
    if (head.startsWith(QLatin1String("RememberedLKI$"))) {
        // REANIMATE-LKI: the remembered list holds plan-time (last-known) values
        return parseHead(QStringLiteral("Remembered$") + head.mid(14), svars, depth, reasons);
    }
    if (head.startsWith(QLatin1String("Remembered$")) || head.startsWith(QLatin1String("TriggerRemembered$")) ||
        head.startsWith(QLatin1String("Targeted$")) || head.startsWith(QLatin1String("ParentTargeted$")) ||
        head.startsWith(QLatin1String("Sacrificed$")) || head.startsWith(QLatin1String("Discarded$")) ||
        head.startsWith(QLatin1String("Exiled$")) || head.startsWith(QLatin1String("Imprinted$"))) {
        // `Remembered$CardPower`, `Targeted$CardManaCost`, `Remembered$Valid Card.nonLand`: one value summed over the
        // cards of the list.
        node->kind = Node::ListProp;
        node->listName = head.section(QLatin1Char('$'), 0, 0);
        const QString prop = head.section(QLatin1Char('$'), 1).trimmed();
        static const QStringList known = {
            "Amount",    "CardPower", "CardToughness",     "CardManaCost",          "CardNumColors",
            "CardSumPT", "CardTypes", "GreatestCardPower", "GreatestCardToughness", "GreatestCardManaCost"};
        if (known.contains(prop)) {
            node->listProp = prop;
            return node;
        }
        if (prop.startsWith(QLatin1String("CardCounters.")) && prop.size() > 13) {
            node->listProp = prop.left(13) + prop.mid(13).toUpper(); // EXPR-AMOUNTS-4 `Targeted$CardCounters.ALL`
            return node;
        }
        if (prop.startsWith(QLatin1String("Valid "))) {
            node->listProp = QStringLiteral("Valid");
            QStringList sub;
            if (!parseCountSelector(prop.mid(6).trimmed(), false, *node, sub)) {
                reasons.append(sub);
                return nullptr;
            }
            return node;
        }
        reasons.append(QStringLiteral("count:%1$%2").arg(node->listName, prop.section(QLatin1Char('.'), 0, 0)));
        return nullptr;
    }
    if (head.startsWith(QLatin1String("PlayerCountOpponents$HighestValid ")) ||
        head.startsWith(QLatin1String("PlayerCountRegisteredOpponents$HighestValid "))) {
        // The selector names permanents (no zone word): the battlefield is where Forge looks.
        const QString selText = head.section(QLatin1Char(' '), 1).trimmed();
        if (selText.isEmpty() || !parseCountSelector(selText, false, *node, reasons)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count:PlayerCountOpponents$HighestValid"));
            }
            return nullptr;
        }
        node->kind = Node::HighestOppControlled;
        return node;
    }
    if (head == QLatin1String("PlayerCountPlayers$LowestValidLibrary Card.YouOwn")) {
        // Every card of a player's library is one they own, so the smallest valid library is the smallest library.
        node->kind = Node::PlayerStat;
        node->listName = QStringLiteral("Players");
        node->cmpOp = QStringLiteral("Lowest");
        node->listProp = QStringLiteral("CardsInLibrary");
        return node;
    }
    if (head.startsWith(QLatin1String("PlayerCountDefinedNonTriggeredPlayer$HighestValid "))) {
        const QString selText = head.section(QLatin1Char(' '), 1).trimmed();
        if (selText.isEmpty() || !parseCountSelector(selText, false, *node, reasons)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count:PlayerCountDefinedNonTriggeredPlayer$HighestValid"));
            }
            return nullptr;
        }
        node->kind = Node::HighestNonTriggered;
        return node;
    }
    if (head == QLatin1String("TriggeredPlayer$DomainPlayer")) {
        node->kind = Node::TriggeredPlayerDomain;
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$DamageThisTurn") ||
        head == QLatin1String("TargetedPlayer$DamageThisTurn")) {
        node->kind = Node::HistoryDamageTaken;
        node->listName = head.startsWith(QLatin1String("Targeted")) ? QStringLiteral("Target") : QStringLiteral("You");
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$DamageToOppsThisTurn")) {
        node->kind = Node::HistoryDamageTaken; // total damage dealt to your opponents this turn
        node->listName = QStringLiteral("OppTotal");
        return node;
    }
    static const QRegularExpression damagedForm{QStringLiteral(
        "^PlayerCount(Players|Opponents|RegisteredOpponents)\\$HasPropertywasDealt(Combat|NonCombat)?DamageThisTurn$")};
    if (const auto damaged = damagedForm.match(head); damaged.hasMatch()) {
        node->kind = Node::HistoryDamageTaken;
        node->listName = damaged.captured(1);
        node->listProp = damaged.captured(2);
        return node;
    }
    if (head == QLatin1String("Count$YouDescendedThisTurn")) {
        // How many permanent cards went to your graveyard this turn (the number behind "you descended").
        return parseNode(QLatin1String("Count$ThisTurnEntered_Graveyard_Artifact.nonToken+YouOwn,"
                                       "Creature.nonToken+YouOwn,Enchantment.nonToken+YouOwn,Land.nonToken+YouOwn,"
                                       "Planeswalker.nonToken+YouOwn,Battle.nonToken+YouOwn"),
                         svars, depth + 1, reasons);
    }
    if (head == QLatin1String("PlayerCountPropertyYou$LandsPlayed")) {
        node->kind = Node::HistoryLandsPlayed;
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$OpponentsAttackedThisTurn")) {
        node->kind = Node::HistoryOpponentsAttacked;
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$LifeLostThisTurn")) {
        node->kind = Node::HistoryLifeLost; // the same read as Count$LifeYouLostThisTurn
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$HasPropertyActive")) {
        node->kind = Node::YouActive;
        return node;
    }
    if (head == QLatin1String("PlayerCountPropertyYou$OpponentsAttackedThisCombat")) {
        node->kind = Node::TriggerOpponentsAttackedCount;
        return node;
    }
    {
        // Other `PlayerCountPropertyYou$` forms are a `Count$` the server already reads.
        const QString mine = QStringLiteral("PlayerCountPropertyYou$");
        const QString prop = head.startsWith(mine) ? head.mid(mine.size()) : QString();
        const QString count = prop == QLatin1String("CardsInLibrary")    ? QStringLiteral("ValidLibrary Card.YouOwn")
                              : prop == QLatin1String("DomainPlayer")    ? QStringLiteral("Domain")
                              : prop.startsWith(QLatin1String("Valid ")) ? prop
                                                                         : QString();
        if (!count.isEmpty()) {
            node->ref = parseNode(QStringLiteral("Count$") + count, svars, depth + 1, reasons);
            if (!node->ref) {
                return nullptr;
            }
            node->kind = Node::Ref;
            return node;
        }
    }
    if (head == QLatin1String("PlayerCountOpponents$HighestLifeLostThisTurn") ||
        head == QLatin1String("PlayerCountRegisteredOpponents$HighestLifeLostThisTurn")) {
        node->kind = Node::HighestOppLifeLost;
        return node;
    }
    if (head == QLatin1String("PlayerCountDefinedRegistered$HighestLifeLostThisTurn") ||
        head == QLatin1String("PlayerCountPlayers$HighestLifeLostThisTurn") ||
        head == QLatin1String("PlayerCountRegisteredPlayers$HighestLifeLostThisTurn")) {
        node->kind = Node::HighestAnyLifeLost;
        return node;
    }
    if (head == QLatin1String("PlayerCountPlayers$HighestLifeTotal")) {
        node->kind = Node::HighestLifeTotal;
        return node;
    }
    if (head == QLatin1String("PlayerCountPlayers$TiedForHighestLife")) {
        node->kind = Node::TiedForHighestLife;
        return node;
    }
    static const QRegularExpression tallyForm{
        QStringLiteral("^PlayerCount(PropertyYou|Opponents|Players)\\$(CardsDiscardedThisTurn|LifeLostLastTurn)$")};
    if (const auto tally = tallyForm.match(head); tally.hasMatch()) {
        node->kind = Node::HistoryPlayerSum;
        node->listName = tally.captured(1);
        node->listProp = tally.captured(2);
        return node;
    }
    static const QRegularExpression lostLifeForm{
        QStringLiteral("^PlayerCount(Players|Opponents|RegisteredOpponents)\\$HasPropertyLostLifeThisTurn$")};
    if (const auto lost = lostLifeForm.match(head); lost.hasMatch()) {
        node->kind = Node::PlayersLostLife;
        node->listName = lost.captured(1);
        return node;
    }
    // `PlayerCountOpponents$HasPropertyIsCorrupted` (CR: three or more poison counters).
    static const QRegularExpression corruptedForm{
        QStringLiteral("^PlayerCount(Players|Opponents)?\\$HasPropertyIsCorrupted$")};
    if (const auto corrupted = corruptedForm.match(head); corrupted.hasMatch()) {
        node->kind = Node::PlayersStatTest;
        node->listName = corrupted.captured(1);
        node->listProp = QStringLiteral("poison");
        node->cmpOp = QStringLiteral("GE");
        node->cmpN = 3;
        return node;
    }
    // `...$HasPropertyHasCardsInHand_Card_GE4`, `...$HasPropertylifeLTCount$YourLifeTotal`: players whose public number
    // passes a test against an integer, an SVar or an inline count.
    static const QRegularExpression statTestForm{
        QStringLiteral("^PlayerCount(Players|Opponents)?\\$HasProperty(?:HasCardsIn(Hand|Graveyard)_Card_|(life))"
                       "(EQ|NE|GE|GT|LE|LT)(.+)$")};
    if (const auto test = statTestForm.match(head); test.hasMatch()) {
        node->kind = Node::PlayersStatTest;
        node->listName = test.captured(1);
        node->listProp = test.captured(2) + test.captured(3);
        node->cmpOp = test.captured(4);
        const QString against = test.captured(5).trimmed();
        bool isNumber = false;
        node->cmpN = against.toInt(&isNumber);
        if (!isNumber) {
            const bool isInline = against.startsWith(QLatin1String("Count$"));
            if (!isInline && !svars.contains(against)) {
                reasons.append(QStringLiteral("svar-missing:") + against);
                return nullptr;
            }
            node->ref = parseNode(isInline ? against : svars.value(against), svars, depth + 1, reasons);
            if (!node->ref) {
                return nullptr;
            }
        }
        return node;
    }
    // `PlayerCountOpponents$HasPropertycontrolsArtifact`: how many opponents control a matching permanent.
    static const QString controlsHead = QStringLiteral("PlayerCountOpponents$HasPropertycontrols");
    if (head.startsWith(controlsHead)) {
        const QString selector = head.mid(controlsHead.size()).trimmed();
        // an effect's remembered objects are not part of this count's facts
        if (selector.isEmpty() || selector.contains(QLatin1String("Remembered")) ||
            !parseCountSelector(selector, false, *node, reasons)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count:HasPropertycontrols"));
            }
            return nullptr;
        }
        node->kind = Node::PlayersControl;
        return node;
    }
    static const QRegularExpression playerStatForm{QStringLiteral(
        "^PlayerCount(Players|Opponents|RegisteredOpponents)\\$(Highest|Lowest)"
        "(LifeTotal|CardsInHand|CardsInGraveyard|CardsInLibrary|Counters\\.(?:Poison|Energy|Experience|Ticket))$")};
    if (const auto stat = playerStatForm.match(head); stat.hasMatch()) {
        node->kind = Node::PlayerStat;
        node->listName = stat.captured(1);
        node->cmpOp = stat.captured(2);
        node->listProp = stat.captured(3);
        return node;
    }
    if (head == QLatin1String("PlayerCountPlayers$AttackersDeclared")) {
        node->kind = Node::HistoryAttackersAll;
        return node;
    }
    if (head == QLatin1String("PlayerCountOpponents$CardsDrawn")) {
        node->kind = Node::HistoryOppsDrew;
        return node;
    }
    if (head == QLatin1String("PlayerCountOpponents$Amount")) {
        node->kind = Node::OpponentCount;
        return node;
    }
    if (head.startsWith(QLatin1String("PlayerCountPlayers$HighestValid"))) {
        // The most cards of the remembered (discarded) set any one player owns: Windfall. Only the remembered set is
        // understood; the zone list in front of it names where Forge looks for the cards and does not change the count.
        if (head == QLatin1String("PlayerCountPlayers$HighestValidGraveyard Card.YouOwn")) {
            // Every card in a graveyard is its owner's, so the count is the size of the biggest graveyard.
            node->kind = Node::HighestGraveyard;
            return node;
        }
        if (head.endsWith(QLatin1String(" Card.IsRemembered+YouOwn"))) {
            node->kind = Node::HighestDiscarded;
            return node;
        }
        reasons.append(QStringLiteral("count:PlayerCountPlayers$HighestValid"));
        return nullptr;
    }
    {
        static const QRegularExpression moreLands{
            QStringLiteral("^PlayerCountPropertywithAtLeast(\\d+)MoreLandsThanYou\\$Amount$")};
        const QRegularExpressionMatch m = moreLands.match(head);
        if (m.hasMatch()) {
            node->kind = Node::PlayersMoreLands;
            node->number = m.captured(1).toInt();
            node->selector = ValidSelector::parse(QStringLiteral("Land"));
            return node;
        }
        // `PlayerCountOpponents$HasPropertywithMoreLandsThanYou` / `...MoreCreaturesThanYou`.
        static const QRegularExpression moreThanYou{
            QStringLiteral("^PlayerCountOpponents\\$HasPropertywithMore(Land|Creature)sThanYou$")};
        const QRegularExpressionMatch more = moreThanYou.match(head);
        if (more.hasMatch()) {
            node->kind = Node::PlayersMoreLands;
            node->number = 1;
            node->selector = ValidSelector::parse(more.captured(1));
            return node;
        }
    }
    if (head == QLatin1String("PlayerCountPlayers$Amount")) {
        node->kind = Node::PlayerCount;
        return node;
    }
    if (head == QLatin1String("PlayerCountPlayers$Counters.ALL")) {
        node->kind = Node::PlayerCountersAll;
        return node;
    }
    if (head.startsWith(QLatin1String("PlayerCount$SacrificedThisTurn ")) ||
        head.startsWith(QLatin1String("PlayerCountPlayers$SacrificedThisTurn ")) ||
        head.startsWith(QLatin1String("PlayerCountPropertyYou$SacrificedThisTurn ")) ||
        head.startsWith(QLatin1String("PlayerCountOpponents$SacrificedThisTurn "))) {
        const QString prefix = head.section(QLatin1Char('$'), 0, 0);
        const QString selText = head.section(QLatin1Char(' '), 1).trimmed();
        if (selText.isEmpty() || !parseCountSelector(selText, false, *node, reasons)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count:SacrificedThisTurn"));
            }
            return nullptr;
        }
        node->kind = Node::HistorySacrificed;
        node->sacScope = prefix == QLatin1String("PlayerCountPropertyYou") ? TurnHistory::SacrificeScope::You
                         : prefix == QLatin1String("PlayerCountOpponents") ? TurnHistory::SacrificeScope::Opponents
                                                                           : TurnHistory::SacrificeScope::AnyPlayer;
        return node;
    }
    if (head == QLatin1String("TargetedPlayer$CardsInHand") || head == QLatin1String("TargetedPlayer$CardsInLibrary") ||
        head == QLatin1String("TargetedPlayer$CardsInGraveyard")) {
        node->kind = Node::TargetHand;
        node->listProp = head.mid(head.indexOf(QLatin1String("CardsIn")) + 7);
        return node;
    }
    if (head == QLatin1String("TargetedController$CardsInHand") ||
        head == QLatin1String("TargetedController$CardsInLibrary") ||
        head == QLatin1String("TargetedController$CardsInGraveyard")) {
        node->kind = Node::TargetedControllerZone;
        node->listProp = head.mid(head.indexOf(QLatin1String("CardsIn")) + 7);
        return node;
    }
    if (head == QLatin1String("TargetedPlayer$LifeTotal")) {
        node->kind = Node::TargetHand;
        node->listProp = QStringLiteral("Life");
        return node;
    }
    if (head == QLatin1String("TargetedPlayer$LifeLostThisTurn") ||
        head == QLatin1String("TargetedPlayer$CardsDrawn")) {
        node->kind = Node::TargetHistory;
        node->listProp = head.section(QLatin1Char('$'), 1);
        return node;
    }
    {
        const QString theirs = QStringLiteral("TargetedPlayer$");
        const QString prop = head.startsWith(theirs) ? head.mid(theirs.size()) : QString();
        const bool grave = prop.startsWith(QLatin1String("ValidGraveyard "));
        // Only the targeted player's graveyard is listed, so every alternative has to be limited to it.
        bool ownedOnly = grave;
        for (const QString &alternative : prop.split(QLatin1Char(','))) {
            ownedOnly = ownedOnly && alternative.contains(QLatin1String("YouOwn"));
        }
        const QString count = prop == QLatin1String("CreaturesInPlay") ? QStringLiteral("Valid Creature.YouCtrl")
                              : prop == QLatin1String("DomainPlayer")  ? QStringLiteral("Domain")
                              : prop.startsWith(QLatin1String("Valid ")) || ownedOnly ? prop
                                                                                      : QString();
        if (!count.isEmpty()) {
            node->ref = parseNode(QStringLiteral("Count$") + count, svars, depth + 1, reasons);
            if (!node->ref) {
                return nullptr;
            }
            node->kind = Node::TargetView;
            node->listName = grave ? QStringLiteral("Graveyard") : QStringLiteral("Battlefield");
            return node;
        }
    }
    if (head.startsWith(QLatin1String("DungeonsCompleted$"))) {
        const QString prop = head.mid(18).trimmed();
        if (prop == QLatin1String("Amount") || prop == QLatin1String("DifferentCardNames")) {
            node->kind = Node::DungeonsCompleted;
            node->listProp = prop;
            return node;
        }
        if (prop.startsWith(QLatin1String("Valid Card.named")) && prop.size() > 16) {
            node->kind = Node::DungeonsCompleted;
            node->namedCard = prop.mid(16).trimmed();
            return node;
        }
        reasons.append(QStringLiteral("count:DungeonsCompleted$") + prop);
        return nullptr;
    }
    if (head == QLatin1String("TriggeredDefendingPlayer$CardsInHand")) {
        node->kind = Node::DefenderHand;
        return node;
    }
    if (head == QLatin1String("TriggeredTarget$CardsInHand") || head == QLatin1String("TriggeredTarget$LifeTotal")) {
        // H11: the player a DamageDone trigger's damage went to (script_support gates it on TriggerScope).
        node->kind = Node::TriggeredTargetStat;
        node->listProp = head.endsWith(QLatin1String("LifeTotal")) ? QStringLiteral("Life") : QStringLiteral("Hand");
        return node;
    }
    if (head == QLatin1String("TriggeredPlayer$CardsInHand") || head == QLatin1String("TriggeredPlayer$LifeTotal")) {
        node->kind = Node::TriggeredPlayerStat;
        node->listProp = head.endsWith(QLatin1String("LifeTotal")) ? QStringLiteral("Life") : QStringLiteral("Hand");
        return node;
    }
    if (head.startsWith(QLatin1String("SVar$"))) {
        const QString name = head.mid(5).trimmed();
        if (!svars.contains(name)) {
            reasons.append(QStringLiteral("svar-missing:") + name);
            return nullptr;
        }
        node->ref = parseNode(svars.value(name), svars, depth + 1, reasons);
        if (!node->ref) {
            return nullptr;
        }
        node->kind = Node::Ref;
        return node;
    }
    // `CastSA>Count$Adamant_N...`: the count read off the spell that was cast. Only the Adamant count means it here
    // (`CastSA>Count$xPaid` and the like stay manual).
    const bool castSaPrefixed = head.startsWith(QLatin1String("CastSA>Count$Adamant_"));
    if (head.startsWith(QLatin1String("CastSA>")) && !castSaPrefixed) {
        reasons.append(QStringLiteral("count:CastSA"));
        return nullptr;
    }
    if (!castSaPrefixed && !head.startsWith(QLatin1String("Count$"))) {
        reasons.append(QStringLiteral("count:") + head.section(QLatin1Char('.'), 0, 0).section(QLatin1Char('$'), 0, 0));
        return nullptr;
    }
    const QString body = head.mid(castSaPrefixed ? 13 : 6);
    const int space = body.indexOf(QLatin1Char(' '));
    const QString keyword = (space < 0 ? body : body.left(space)).trimmed();
    const QString arg = space < 0 ? QString() : body.mid(space + 1).trimmed();
    // DifferentCounterKinds_<selector>: how many different counter kinds the matching cards have between them.
    if (keyword.startsWith(QLatin1String("DifferentCounterKinds_")) && arg.isEmpty()) {
        const QString selector = keyword.mid(22);
        if (!parseCountSelector(selector, false, *node, reasons)) {
            return nullptr;
        }
        node->kind = Node::Cards;
        node->battlefield = true;
        node->distinctCounterKinds = true;
        return node;
    }
    // The creatures controlled by the enchanted permanent's controller (an Aura's own host).
    if (keyword == QLatin1String("EnchantedControllerCreatures") && arg.isEmpty()) {
        node->kind = Node::EnchantedControllerCreatures;
        return node;
    }
    // The size of the second most common colour among the permanents matching the selector.
    if (keyword == QLatin1String("SecondMostProminentColor")) {
        if (!parseCountSelector(arg, false, *node, reasons)) {
            return nullptr;
        }
        node->kind = Node::SecondMostProminentColor;
        return node;
    }
    if ((keyword.startsWith(QLatin1String("Devotion")) || keyword.startsWith(QLatin1String("Chroma."))) &&
        arg.isEmpty()) {
        // `Count$Devotion.Blue`, `Count$DevotionDual.White.Black`; `Count$Chroma.White` counts the same symbols.
        const QStringList words = keyword.split(QLatin1Char('.'));
        const bool dual = words[0] == QLatin1String("DevotionDual");
        if ((words[0] != QLatin1String("Devotion") && words[0] != QLatin1String("Chroma") && !dual) ||
            words.size() != (dual ? 3 : 2)) {
            reasons.append(QStringLiteral("count:") + keyword.section(QLatin1Char('.'), 0, 0));
            return nullptr;
        }
        if (!dual && words.size() == 2 && words[1] == QLatin1String("Chosen")) {
            // `Count$Devotion.Chosen`: the colour the source permanent chose (ChooseColor); read when evaluated.
            node->kind = Node::Devotion;
            node->devotionChosen = true;
            node->selector = ValidSelector::parse(QStringLiteral("Permanent.YouCtrl"));
            return node;
        }
        for (int i = 1; i < words.size(); ++i) {
            static const QMap<QString, QChar> letters = {
                {"White", 'W'}, {"Blue", 'U'}, {"Black", 'B'}, {"Red", 'R'}, {"Green", 'G'}};
            if (!letters.contains(words[i])) {
                reasons.append(QStringLiteral("count:") + keyword);
                return nullptr;
            }
            node->devotionColors.append(letters.value(words[i]));
        }
        node->kind = Node::Devotion;
        node->selector = ValidSelector::parse(QStringLiteral("Permanent.YouCtrl"));
        return node;
    }
    if (keyword == QLatin1String("CardNumColors") && arg.isEmpty()) {
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Source");
        node->listProp = QStringLiteral("CardNumColors");
        return node;
    }
    if (keyword.startsWith(QLatin1String("ChromaSource.")) && arg.isEmpty()) {
        static const QMap<QString, QString> letters = {
            {"White", "W"}, {"Blue", "U"}, {"Black", "B"}, {"Red", "R"}, {"Green", "G"}};
        const QString letter = letters.value(keyword.mid(13));
        if (letter.isEmpty()) {
            reasons.append(QStringLiteral("count:") + keyword);
            return nullptr;
        }
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Source");
        node->listProp = QStringLiteral("ChromaSource");
        node->devotionColors = letter;
        return node;
    }
    if (keyword == QLatin1String("CardManaCost") && arg.isEmpty()) {
        // `Count$CardManaCost`: the mana value of the card the count is read from (the source, or the affected card
        // of a per-card static).
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Source");
        node->listProp = QStringLiteral("CardManaCost");
        return node;
    }
    if (keyword == QLatin1String("CardPower") && arg.isEmpty()) {
        node->kind = Node::SourcePower;
        return node;
    }
    if (keyword == QLatin1String("CardToughness") && arg.isEmpty()) {
        node->kind = Node::SourceToughness;
        return node;
    }
    if (keyword == QLatin1String("RememberedSize") && arg.isEmpty()) {
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Remembered");
        node->listProp = QStringLiteral("Amount");
        return node;
    }
    if (keyword == QLatin1String("ImprintedSize") && arg.isEmpty()) {
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Imprinted");
        node->listProp = QStringLiteral("Amount");
        return node;
    }
    // `Count$TriggerRememberAmount` is how a DelayedTrigger | RememberNumber$ True chain reads the number it carries.
    if ((keyword == QLatin1String("RememberedNumber") || keyword == QLatin1String("TriggerRememberAmount")) &&
        arg.isEmpty()) {
        // The number an earlier link remembered (a Counter's RememberCounteredCMC$, or a delayed trigger's
        // RememberNumber$): read only when one was recorded, never guessed from the remembered cards.
        node->kind = Node::ListProp;
        node->listName = QStringLiteral("Remembered");
        node->listProp = QStringLiteral("Number");
        return node;
    }
    if (keyword == QLatin1String("CardsInYourHand") && arg.isEmpty()) {
        node->kind = Node::YourHand;
        return node;
    }
    if (keyword.startsWith(QLatin1String("CardCounters.")) && arg.isEmpty()) {
        node->kind = Node::SourceCounters;
        node->counterType = keyword.mid(13).trimmed().toUpper();
        if (node->counterType.isEmpty()) {
            reasons.append(QStringLiteral("count:CardCounters"));
            return nullptr;
        }
        return node;
    }
    if (keyword == QLatin1String("TimesKicked") && arg.isEmpty()) {
        node->kind = Node::TimesKicked;
        return node;
    }
    if (keyword.startsWith(QLatin1String("AltCost.")) && arg.isEmpty()) {
        // CS3: Count$AltCost.<if an alternative cost was paid>.<if not>
        if (!parseResults(keyword.mid(8).split(QLatin1Char('.')), "AltCost", svars, depth, reasons, *node)) {
            return nullptr;
        }
        node->kind = Node::AltCostPaid;
        return node;
    }
    if (keyword.startsWith(QLatin1String("EachSpentToCast.")) && arg.isEmpty()) {
        // CS3: Count$EachSpentToCast.<W|U|B|R|G|C>: how much mana of that type was spent to cast it
        const int color = QStringLiteral("WUBRGC").indexOf(keyword.mid(16));
        if (keyword.mid(16).size() != 1 || color < 0) {
            reasons.append(QStringLiteral("count:EachSpentToCast"));
            return nullptr;
        }
        node->kind = Node::EachSpentToCast;
        node->number = color;
        return node;
    }
    if (keyword == QLatin1String("ManaColorsPaid") && arg.isEmpty()) {
        node->kind = Node::ManaSpentColors; // CS3: how many colours of mana were spent, as Converge counts them
        return node;
    }
    if ((keyword == QLatin1String("CastTotalManaSpent") || keyword == QLatin1String("TotalManaSpent")) &&
        !arg.isEmpty()) {
        // CS9: the mana of one source kind spent to cast it, read from the provenance record (CS8).
        static const QStringList kinds = {"Treasure", "Artifact", "Creature", "Snow", "Cave", "Desert"};
        const int fact = kinds.indexOf(arg);
        if (fact < 0) {
            reasons.append(QStringLiteral("count:CastTotalManaSpent.") + arg);
            return nullptr;
        }
        node->kind = Node::ManaSpentFrom;
        node->number = fact;
        return node;
    }
    if ((keyword == QLatin1String("Converge") || keyword == QLatin1String("CastTotalManaSpent")) && arg.isEmpty()) {
        // K-TAIL: the colours of mana / the mana spent to cast it, as CostPayer recorded; unknown for a manual cast.
        node->kind = keyword == QLatin1String("Converge") ? Node::ManaSpentColors : Node::ManaSpentTotal;
        return node;
    }
    if (keyword.startsWith(QLatin1String("PromisedGift.")) && arg.isEmpty()) {
        // Count$PromisedGift.<if promised>.<if not>
        if (!parseResults(keyword.mid(13).split(QLatin1Char('.')), "PromisedGift", svars, depth, reasons, *node)) {
            return nullptr;
        }
        node->kind = Node::PromisedGift;
        return node;
    }
    if (keyword.startsWith(QLatin1String("OptionalGenericCostPaid.")) && arg.isEmpty()) {
        // STATIC-OPTIONAL-COST: Count$OptionalGenericCostPaid.<if paid>.<if not>
        if (!parseResults(keyword.mid(24).split(QLatin1Char('.')), "OptionalGenericCostPaid", svars, depth, reasons,
                          *node)) {
            return nullptr;
        }
        node->kind = Node::OptionalCostPaid;
        return node;
    }
    if (keyword.startsWith(QLatin1String("Kicked.")) && arg.isEmpty()) {
        // Count$Kicked.<if kicked>.<if not>
        if (!parseResults(keyword.mid(7).split(QLatin1Char('.')), "Kicked", svars, depth, reasons, *node)) {
            return nullptr;
        }
        node->kind = Node::Kicked;
        return node;
    }
    if (keyword.startsWith(QLatin1String("Adamant.")) && arg.isEmpty()) {
        // Count$Adamant.<Color>.<if adamant>.<if not>
        static const QStringList colorOrder = {"White", "Blue", "Black", "Red", "Green"};
        const QStringList words = keyword.mid(8).split(QLatin1Char('.'));
        const int color = static_cast<int>(colorOrder.indexOf(words[0]));
        if (color < 0 || !parseResults(words.mid(1), "Adamant", svars, depth, reasons, *node)) {
            if (color < 0) {
                reasons.append(QStringLiteral("count:Adamant"));
            }
            return nullptr;
        }
        node->kind = Node::Adamant;
        node->number = color;
        node->cmpN = 3;
        return node;
    }
    if (keyword.startsWith(QLatin1String("Adamant_")) && arg.isEmpty() && castSaPrefixed) {
        // CheckSVar$ CastSA>Count$Adamant_<N>.<Color>.<if so>.<if not>: at least N mana of that colour was spent
        static const QStringList colorOrder = {"White", "Blue", "Black", "Red", "Green", "Colorless"};
        const QStringList words = keyword.mid(8).split(QLatin1Char('.'));
        bool okMin = false;
        const int minimum = words.value(0).toInt(&okMin);
        const int color = words.size() > 1 ? static_cast<int>(colorOrder.indexOf(words[1])) : -1;
        if (!okMin || minimum < 1 || color < 0 ||
            !parseResults(words.mid(2), "Adamant", svars, depth, reasons, *node)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count:Adamant"));
            }
            return nullptr;
        }
        node->kind = Node::Adamant;
        node->number = color;
        node->cmpN = minimum;
        return node;
    }
    if (keyword == QLatin1String("xPaid") && arg.isEmpty()) {
        node->kind = Node::XPaid; // the X the server recorded when it charged the cost; unknown otherwise
        return node;
    }
    if (keyword == QLatin1String("ChosenNumber") && arg.isEmpty()) {
        node->kind = Node::ChosenNumber; // the number a ChooseNumber link of this resolve picked; unknown otherwise
        return node;
    }
    if (keyword == QLatin1String("LifeYouGainedThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryLifeGained;
        return node;
    }
    if (keyword == QLatin1String("LifeYourTeamGainedThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryLifeGained; // no team formats: your team is you
        return node;
    }
    if (keyword == QLatin1String("LifeOppsLostThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryOppLifeLost;
        return node;
    }
    if (keyword == QLatin1String("LifeYouLostThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryLifeLost;
        return node;
    }
    if (keyword == QLatin1String("NonCombatDamageThisTurn")) {
        // `Count$NonCombatDamageThisTurn Card.Red+YouCtrl Any`: the sources, then what was damaged. The history does
        // not keep the damaged side, so only `Any` is counted.
        const QStringList parts = arg.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.size() != 2 || parts.at(1) != QLatin1String("Any")) {
            reasons.append(QStringLiteral("count:NonCombatDamageThisTurn"));
            return nullptr;
        }
        node->kind = Node::HistoryNonCombatDamage;
        if (!parseCountSelector(parts.at(0), false, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    if (keyword == QLatin1String("CountersAddedThisTurn")) {
        // `Count$CountersAddedThisTurn P1P1 You Creature.YouCtrl`: the kind, who put them, on what.
        const QStringList parts = arg.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.size() != 3 || (parts.at(1) != QLatin1String("You") && parts.at(1) != QLatin1String("Player"))) {
            reasons.append(QStringLiteral("count:CountersAddedThisTurn"));
            return nullptr;
        }
        node->kind = Node::HistoryCounters;
        node->listProp = parts.at(0) == QLatin1String("Any") ? parts.at(0) : parts.at(0).toUpper();
        node->listName = parts.at(1);
        node->needsSource = parts.at(2).contains(QLatin1String("Self")) || parts.at(2).contains(QLatin1String("Other"));
        if (!parseCountSelector(parts.at(2), false, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    if (keyword == QLatin1String("MaxCombatDamageThisTurn") && arg.isEmpty()) {
        // The most combat damage any one player was dealt this turn ("if a player was dealt 6 or more").
        node->kind = Node::HistoryDamageTaken;
        node->listName = QStringLiteral("MaxAny");
        node->listProp = QStringLiteral("Combat");
        return node;
    }
    if (keyword == QLatin1String("MaxOppDamageThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryDamageTaken;
        node->listName = QStringLiteral("MaxOpp");
        return node;
    }
    if ((keyword == QLatin1String("TotalDamageDoneByThisTurn") ||
         keyword == QLatin1String("TotalDamageReceivedThisTurn")) &&
        arg.isEmpty()) {
        node->kind = Node::HistorySourceDamage;
        node->listProp =
            keyword.contains(QLatin1String("DoneBy")) ? QStringLiteral("DoneBy") : QStringLiteral("Received");
        return node;
    }
    if (keyword == QLatin1String("LeftGraveyardThisTurn") && !arg.isEmpty()) {
        // `Count$LeftGraveyardThisTurn Card.YouOwn`: every card that moved out of a graveyard this turn.
        node->kind = Node::HistoryLeftGrave;
        if (!parseCountSelector(arg, true, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    static const QRegularExpression ownCounters{QStringLiteral("^YourCounters([A-Za-z]+)$")};
    if (const auto own = ownCounters.match(keyword);
        own.hasMatch() && arg.isEmpty() && own.captured(1) != QLatin1String("Life")) {
        // Any player counter kind (poison, energy, experience, ticket, rad, ...): the server lists the
        // counters it keeps for players, and a kind a player doesn't have is 0.
        node->kind = Node::PlayerStat;
        node->listName = QStringLiteral("You");
        node->cmpOp = QStringLiteral("Highest");
        node->listProp = QStringLiteral("Counters.") + own.captured(1);
        return node;
    }
    // Only the size of a library is known.
    if (keyword == QLatin1String("ValidLibrary") && arg == QLatin1String("Card.YouOwn")) {
        node->kind = Node::PlayerStat;
        node->listName = QStringLiteral("You");
        node->cmpOp = QStringLiteral("Highest");
        node->listProp = QStringLiteral("CardsInLibrary");
        return node;
    }
    // CHANGEZONE-NUM: any other selector looks inside the caster's own library, which the server lists for the caster
    // only when an expression needs it.
    if (keyword == QLatin1String("ValidLibrary")) {
        if (!arg.isEmpty() && !arg.contains(QLatin1String("OppCtrl")) && !arg.contains(QLatin1String("OppOwn")) &&
            parseCountSelector(arg, true, *node, reasons)) {
            node->kind = Node::LibraryCards;
            return node;
        }
        if (reasons.isEmpty()) {
            reasons.append(QStringLiteral("count:ValidLibrary"));
        }
        return nullptr;
    }
    static const QRegularExpression monarchForm{QStringLiteral("^Monarch\\.(\\d+)\\.(\\d+)$")};
    if (const auto crown = monarchForm.match(keyword); crown.hasMatch() && arg.isEmpty()) {
        node->kind = Node::Monarch;
        node->number = crown.captured(1).toInt();
        node->number2 = crown.captured(2).toInt();
        return node;
    }
    static const QRegularExpression blessingForm{QStringLiteral("^Blessing\\.(\\d+)\\.(\\d+)$")};
    if (const auto city = blessingForm.match(keyword); city.hasMatch() && arg.isEmpty()) {
        node->kind = Node::Blessing;
        node->number = city.captured(1).toInt();
        node->number2 = city.captured(2).toInt();
        return node;
    }
    static const QRegularExpression crimeForm{QStringLiteral("^CommittedCrimeThisTurn\\.(\\d+)\\.(\\d+)$")};
    if (const auto crime = crimeForm.match(keyword); crime.hasMatch() && arg.isEmpty()) {
        node->kind = Node::HistoryCrime;
        node->number = crime.captured(1).toInt();
        node->number2 = crime.captured(2).toInt();
        return node;
    }
    if (keyword.startsWith(QLatin1String("Void.")) && arg.isEmpty()) {
        // Count$Void.<if void>.<if not>: void is a nonland permanent leaving the battlefield or a spell being warped.
        const QStringList amounts = keyword.mid(5).split(QLatin1Char('.'));
        bool okA = false;
        bool okB = false;
        const int a = amounts.size() == 2 ? amounts[0].toInt(&okA) : 0;
        const int b = amounts.size() == 2 ? amounts[1].toInt(&okB) : 0;
        if (!okA || !okB) {
            reasons.append(QStringLiteral("count:Void"));
            return nullptr;
        }
        node->kind = Node::HistoryVoid;
        node->number = a;
        node->number2 = b;
        node->selector = ValidSelector::parse(QStringLiteral("Permanent.nonLand"));
        return node;
    }
    if (keyword == QLatin1String("YouDrewLastTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryPlayerSum;
        node->listName = QStringLiteral("PropertyYou");
        node->listProp = QStringLiteral("DrewLastTurn");
        return node;
    }
    if (keyword == QLatin1String("YouDrewThisTurn") && arg.isEmpty()) {
        node->kind = Node::HistoryDrew;
        return node;
    }
    if (keyword == QLatin1String("AttackersDeclared") && arg.isEmpty()) {
        node->kind = Node::HistoryAttackers;
        return node;
    }
    if (keyword == QLatin1String("ResolvedThisTurn") && arg.isEmpty()) {
        node->kind = Node::ResolvedThisTurn;
        return node;
    }
    if (keyword == QLatin1String("Party") && arg.isEmpty()) {
        node->kind = Node::Party;
        return node;
    }
    if (keyword.startsWith(QLatin1String("wasCastFromGraveyard.")) && arg.isEmpty()) {
        // Count$wasCastFromGraveyard.<if so>.<if not>; either result may name an SVar.
        const QStringList amounts = keyword.section(QLatin1Char('.'), 1).split(QLatin1Char('.'));
        if (!parseResults(amounts, "wasCastFromGraveyard", svars, depth, reasons, *node)) {
            return nullptr;
        }
        node->kind = Node::CastFromGraveyard;
        return node;
    }
    // CS4: the same two-way count for the other cast facts.
    for (const auto &[name, kind] : {std::pair{"wasCastFromExile", Node::CastFromExile},
                                     std::pair{"wasCastFromYourLibrary", Node::CastFromLibrary},
                                     std::pair{"IfCastInOwnMainPhase", Node::CastOwnMainPhase}}) {
        if (keyword.startsWith(QLatin1String(name) + QLatin1Char('.')) && arg.isEmpty()) {
            const QStringList amounts = keyword.section(QLatin1Char('.'), 1).split(QLatin1Char('.'));
            if (!parseResults(amounts, name, svars, depth, reasons, *node)) {
                return nullptr;
            }
            node->kind = kind;
            return node;
        }
    }
    if (keyword == QLatin1String("TotalCommanderCastFromCommandZone") && arg.isEmpty()) {
        node->kind = Node::CommanderCasts;
        return node;
    }
    for (const char *name : {"wasCastFromYourHandByYou.", "Revolt."}) {
        const QString prefix = QLatin1String(name);
        if (keyword.startsWith(prefix) && arg.isEmpty()) {
            // Count$<name>.<if so>.<if not>
            const QStringList amounts = keyword.mid(prefix.size()).split(QLatin1Char('.'));
            bool okA = false;
            bool okB = false;
            const int a = amounts.size() == 2 ? amounts[0].toInt(&okA) : 0;
            const int b = amounts.size() == 2 ? amounts[1].toInt(&okB) : 0;
            if (!okA || !okB) {
                reasons.append(QStringLiteral("count:") + prefix.chopped(1));
                return nullptr;
            }
            const bool revolt = prefix == QLatin1String("Revolt.");
            node->kind = revolt ? Node::HistoryRevolt : Node::CastFromHand;
            node->number = a;
            node->number2 = b;
            if (revolt) {
                node->selector = ValidSelector::parse(QStringLiteral("Card.YouCtrl"));
            }
            return node;
        }
    }
    if (arg.isEmpty() && parseStateCondition(keyword, svars, depth, reasons, *node)) {
        return node->ref ? node : nullptr;
    }
    if (keyword.startsWith(QLatin1String("Morbid.")) && arg.isEmpty()) {
        // Count$Morbid.<if a creature died this turn>.<if not>
        const QStringList amounts = keyword.mid(7).split(QLatin1Char('.'));
        bool okA = false;
        bool okB = false;
        const int a = amounts.size() == 2 ? amounts[0].toInt(&okA) : 0;
        const int b = amounts.size() == 2 ? amounts[1].toInt(&okB) : 0;
        if (!okA || !okB) {
            reasons.append(QStringLiteral("count:Morbid"));
            return nullptr;
        }
        node->kind = Node::HistoryMorbid;
        node->number = a;
        node->number2 = b;
        node->selector = ValidSelector::parse(QStringLiteral("Creature"));
        return node;
    }
    if (keyword.startsWith(QLatin1String("ThisTurnEntered_")) && arg.isEmpty()) {
        // Count$ThisTurnEntered_<To>[_from_<From>]_<Valid>
        static const QHash<QString, QString> zones = {
            {"Battlefield", "table"}, {"Graveyard", "grave"}, {"Hand", "hand"},      {"Library", "deck"},
            {"Exile", "rfg"},         {"Stack", "stack"},     {"Command", "command"}};
        const QStringList parts = keyword.mid(16).split(QLatin1Char('_'));
        const bool hasFrom = parts.size() >= 4 && parts[1] == QLatin1String("from");
        QString validText = parts.mid(hasFrom ? 3 : 1).join(QLatin1Char('_'));
        if (parts[0] == QLatin1String("Battlefield") && !hasFrom) {
            // A token reaches the battlefield by being created, so `tokenCreated` is `token` among these entries.
            static const QRegularExpression created{QStringLiteral("(?<=[.+])tokenCreated\\b")};
            validText.replace(created, QStringLiteral("token"));
        }
        if (parts.size() < 2 || !zones.contains(parts[0]) || (hasFrom && !zones.contains(parts[2])) ||
            validText.isEmpty()) {
            reasons.append(QStringLiteral("count:ThisTurnEntered"));
            return nullptr;
        }
        node->kind = Node::HistoryEntered;
        node->toZone = zones.value(parts[0]);
        node->fromZone = hasFrom ? zones.value(parts[2]) : QString();
        if (!parseCountSelector(validText, false, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    // `ThisTurnCast_<Valid>.ControlledBy TriggeredPlayer`: the caster is judged here, the rest by the spell filter.
    const bool theirCasts = keyword.startsWith(QLatin1String("ThisTurnCast_")) &&
                            keyword.endsWith(QLatin1String(".ControlledBy")) && arg == QLatin1String("TriggeredPlayer");
    if (keyword.startsWith(QLatin1String("ThisTurnCast_")) && (arg.isEmpty() || theirCasts)) {
        node->kind = Node::HistoryCast;
        node->castByTriggeredPlayer = theirCasts;
        node->spellFilter = SpellFilter::parse(keyword.mid(13).chopped(theirCasts ? 13 : 0));
        if (!node->spellFilter.isSupported()) {
            for (const QString &part : node->spellFilter.unsupported) {
                reasons.append(QStringLiteral("valid:") + part);
            }
            return nullptr;
        }
        return node;
    }
    if (keyword == QLatin1String("YourLifeTotal") && arg.isEmpty()) {
        node->kind = Node::YourLife;
        return node;
    }
    if (keyword == QLatin1String("YourSpeed") && arg.isEmpty()) { // SPEED: 0 when the player has none
        node->kind = Node::YourSpeed;
        return node;
    }
    if (keyword == QLatin1String("YourStartingLife") && arg.isEmpty()) {
        node->kind = Node::StartingLife;
        return node;
    }
    if (keyword == QLatin1String("Compare")) {
        // `Count$Compare Y GE1.5.3`: the SVar (or `X`) on the left, then the test and the two results.
        static const QRegularExpression form{
            QStringLiteral("^(\\w+)\\s+(EQ|NE|GE|GT|LE|LT)(-?\\d+)\\.(-?\\w+)\\.(-?\\w+)$")};
        const QRegularExpressionMatch m = form.match(arg);
        if (!m.hasMatch()) {
            reasons.append(QStringLiteral("count:Compare"));
            return nullptr;
        }
        if (!svars.contains(m.captured(1))) {
            reasons.append(QStringLiteral("svar-missing:") + m.captured(1));
            return nullptr;
        }
        node->ref = parseNode(svars.value(m.captured(1)), svars, depth + 1, reasons);
        if (!node->ref) {
            return nullptr;
        }
        node->kind = Node::Compare;
        node->cmpOp = m.captured(2);
        node->cmpN = m.captured(3).toInt();
        if (!parseResults({m.captured(4), m.captured(5)}, "Compare", svars, depth, reasons, *node)) {
            return nullptr;
        }
        return node;
    }
    if (keyword == QLatin1String("TotalOppPoisonCounters") && arg.isEmpty()) {
        node->kind = Node::OppPoison;
        return node;
    }
    if (keyword == QLatin1String("NumInAllHands")) {
        node->kind = Node::AllHands;
        return node;
    }
    if (keyword == QLatin1String("Domain")) {
        node->kind = Node::Domain;
        return node;
    }
    if (keyword == QLatin1String("ValidHand")) {
        // Only the size of a hand is known, so only selectors that don't look inside it.
        if (arg == QLatin1String("Card.YouOwn") || arg == QLatin1String("Card.YouCtrl")) {
            node->kind = Node::Hand;
            return node;
        }
        if (arg == QLatin1String("Card.OppOwn")) {
            node->kind = Node::Hand;
            node->oppHands = true;
            return node;
        }
        // CHANGEZONE-NUM: any other selector looks inside the caster's hand, which the server lists for the caster
        // only.
        if (!arg.isEmpty() && !arg.contains(QLatin1String("OppCtrl")) && !arg.contains(QLatin1String("OppOwn")) &&
            parseCountSelector(arg, true, *node, reasons)) {
            node->kind = Node::HandCards;
            return node;
        }
        if (reasons.isEmpty()) {
            reasons.append(QStringLiteral("count:ValidHand"));
        }
        return nullptr;
    }
    if (keyword == QLatin1String("ValidExile") && !arg.isEmpty()) {
        // `Count$ValidExile Card.YouOwn`: the matching cards in exile (a plain count only).
        node->kind = Node::Cards;
        node->exile = true;
        // P2a `Count$ValidExile Card.YouOwn$CardManaCost`: the total mana value (power, toughness) of the matching
        // cards in exile.
        QString exileSelector = arg;
        for (const char *prop : {"CardPower", "CardToughness", "CardManaCost"}) {
            const QString suffix = QLatin1Char('$') + QLatin1String(prop);
            if (arg.endsWith(suffix)) {
                node->sumProp = QLatin1String(prop);
                exileSelector = arg.left(arg.size() - suffix.size()).trimmed();
                break;
            }
        }
        if (exileSelector.isEmpty() || !parseCountSelector(exileSelector, true, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    // `Count$LastStateBattlefieldWithFallback <valid>`: the battlefield as it was when the spell resolved; the
    // BoardView is that board (the source's own departure is not modelled), i.e. the fallback to the current count.
    const bool plain = keyword == QLatin1String("Valid") || keyword == QLatin1String("ValidBattlefield") ||
                       keyword == QLatin1String("LastStateBattlefieldWithFallback");
    const bool grave = keyword == QLatin1String("ValidGraveyard");
    const bool both = keyword == QLatin1String("ValidBattlefield,Graveyard") ||
                      keyword == QLatin1String("ValidGraveyard,Battlefield");
    if ((!plain && !grave && !both) || arg.isEmpty()) {
        reasons.append(QStringLiteral("count:") + keyword.section(QLatin1Char('.'), 0, 0));
        return nullptr;
    }
    node->kind = Node::Cards;
    node->battlefield = plain || both;
    node->graveyard = grave || both;
    // `Count$Valid Saga.YouCtrl$CardCounters.LORE`: the counters of one type on the matching permanents.
    QString selectorText = arg;
    const int greatestAt = arg.indexOf(QLatin1String("$Greatest"));
    if (greatestAt >= 0) {
        node->greatest = arg.mid(greatestAt + 9).trimmed();
        selectorText = arg.left(greatestAt).trimmed();
        static const QStringList stats = {"CardPower", "CardToughness", "CardManaCost"};
        if (!stats.contains(node->greatest) || selectorText.isEmpty() || !(plain || grave)) {
            reasons.append(QStringLiteral("valid:") + arg.mid(greatestAt));
            return nullptr;
        }
        if (!parseCountSelector(selectorText, grave, *node, reasons)) {
            return nullptr;
        }
        return node;
    }
    // EXPR-AMOUNTS-3 `Count$ValidGraveyard Card.YouOwn$CardTypes`: how many different card types the matching cards
    // have.
    if (arg.endsWith(QLatin1String("$CardTypes"))) {
        selectorText = arg.left(arg.size() - 10).trimmed();
        node->cardTypes = true;
        if (selectorText.isEmpty() ||
            !parseCountSelector(selectorText, node->graveyard && !node->battlefield, *node, reasons)) {
            if (selectorText.isEmpty()) {
                reasons.append(QStringLiteral("valid:") + arg);
            }
            return nullptr;
        }
        return node;
    }
    // `Count$Valid Permanent.YouCtrl$Colors`: how many colours the matching permanents have between them.
    if (arg.endsWith(QLatin1String("$Colors")) && plain) {
        selectorText = arg.left(arg.size() - 7).trimmed();
        node->colors = true;
        if (selectorText.isEmpty() || !parseCountSelector(selectorText, false, *node, reasons)) {
            if (selectorText.isEmpty()) {
                reasons.append(QStringLiteral("valid:") + arg);
            }
            return nullptr;
        }
        return node;
    }
    // `Count$Valid Land.YouCtrl$DifferentCardNames`: how many different card names the matching cards have.
    if (arg.endsWith(QLatin1String("$DifferentCardNames"))) {
        selectorText = arg.left(arg.size() - 19).trimmed();
        node->distinctProp = QStringLiteral("CardNames");
        if (selectorText.isEmpty() ||
            !parseCountSelector(selectorText, node->graveyard && !node->battlefield, *node, reasons)) {
            if (selectorText.isEmpty()) {
                reasons.append(QStringLiteral("valid:") + arg);
            }
            return nullptr;
        }
        return node;
    }
    // `Count$Valid Creature.YouCtrl$DifferentCardPower`: how many different powers (or toughnesses, mana values) there
    // are.
    for (const char *prop : {"CardPower", "CardToughness", "CardManaCost"}) {
        const QString suffix = QStringLiteral("$Different") + QLatin1String(prop);
        if (arg.endsWith(suffix)) {
            selectorText = arg.left(arg.size() - suffix.size()).trimmed();
            node->distinctProp = QLatin1String(prop);
            // EXPR-AMOUNTS-4: a graveyard count (`Count$ValidGraveyard Card.YouOwn$DifferentCardManaCost`) reads the
            // same way.
            if (selectorText.isEmpty() ||
                !parseCountSelector(selectorText, node->graveyard && !node->battlefield, *node, reasons)) {
                if (selectorText.isEmpty()) {
                    reasons.append(QStringLiteral("valid:") + arg);
                }
                return nullptr;
            }
            return node;
        }
    }
    // `Count$Valid Creature.nonBorg+YouCtrl$CreatureType`: how many different creature types the matching creatures
    // have.
    if (arg.endsWith(QLatin1String("$CreatureType")) && plain) {
        selectorText = arg.left(arg.size() - 13).trimmed();
        node->distinctProp = QStringLiteral("CreatureType");
        if (selectorText.isEmpty() || !parseCountSelector(selectorText, false, *node, reasons)) {
            if (selectorText.isEmpty()) {
                reasons.append(QStringLiteral("valid:") + arg);
            }
            return nullptr;
        }
        return node;
    }
    // `Count$Valid Planeswalker.YouCtrl$PlaneswalkerType`: how many different planeswalker types there are.
    if (arg.endsWith(QLatin1String("$PlaneswalkerType")) && plain) {
        selectorText = arg.left(arg.size() - 17).trimmed();
        node->distinctProp = QStringLiteral("PlaneswalkerType");
        if (selectorText.isEmpty() || !parseCountSelector(selectorText, false, *node, reasons)) {
            if (selectorText.isEmpty()) {
                reasons.append(QStringLiteral("valid:") + arg);
            }
            return nullptr;
        }
        return node;
    }
    // `Count$Valid Creature.YouCtrl$CardPower`: the total power, toughness or mana value of the matching permanents.
    for (const char *prop : {"CardPower", "CardToughness", "CardManaCost"}) {
        const QString suffix = QLatin1Char('$') + QLatin1String(prop);
        if (arg.endsWith(suffix) && plain) {
            selectorText = arg.left(arg.size() - suffix.size()).trimmed();
            node->sumProp = QLatin1String(prop);
            if (selectorText.isEmpty() || !parseCountSelector(selectorText, false, *node, reasons)) {
                if (selectorText.isEmpty()) {
                    reasons.append(QStringLiteral("valid:") + arg);
                }
                return nullptr;
            }
            return node;
        }
    }
    const int counterAt = arg.indexOf(QLatin1String("$CardCounters."));
    if (counterAt >= 0) {
        node->counterType = arg.mid(counterAt + 14).trimmed().toUpper();
        selectorText = arg.left(counterAt).trimmed();
        if (node->counterType.isEmpty() || selectorText.isEmpty() || !plain) {
            reasons.append(QStringLiteral("valid:") + arg.mid(counterAt));
            return nullptr;
        }
    }
    // W12-EXPR-PUMP-AND-TAP: `Card.namedMuscle Burst` ("for each card named ... in your graveyard"): the name test is
    // read here against CardFacts::name; the rest of the selector goes to ValidSelector.
    if (!arg.contains(QLatin1Char(','))) {
        const int dot = selectorText.indexOf(QLatin1Char('.'));
        if (dot > 0) {
            QStringList words = selectorText.mid(dot + 1).split(QLatin1Char('+'));
            for (int i = 0; i < words.size(); ++i) {
                if (words[i].startsWith(QLatin1String("named"))) {
                    const QString name = words[i].mid(5).trimmed();
                    if (!name.isEmpty()) {
                        node->namedCard = name;
                        words.removeAt(i);
                        selectorText = selectorText.left(dot) +
                                       (words.isEmpty() ? QString() : QLatin1Char('.') + words.join(QLatin1Char('+')));
                    }
                    break;
                }
            }
        }
    }
    // `Count$Valid Creature.greatestPower+YouDontCtrl`, `Artifact.greatestCMC_Artifact+YouCtrl`: of the permanents of
    // the selector's own type, only those with the largest value. Battlefield only, one alternative.
    static const QRegularExpression extremeForm{
        QStringLiteral("^(\\w+)\\.(?:(.*)\\+)?(greatestPower|greatestCMC_\\1)(?:\\+(.*))?$")};
    if (const auto m = extremeForm.match(selectorText);
        m.hasMatch() && node->battlefield && !node->graveyard && !selectorText.contains(QLatin1Char(','))) {
        node->extremeProp = m.captured(3) == QLatin1String("greatestPower") ? QStringLiteral("CardPower")
                                                                            : QStringLiteral("CardManaCost");
        node->extremePool = ValidSelector::parse(m.captured(1));
        QStringList rest;
        for (const QString &words : {m.captured(2), m.captured(4)}) {
            if (!words.isEmpty()) {
                rest.append(words);
            }
        }
        selectorText = m.captured(1) + (rest.isEmpty() ? QString() : QLatin1Char('.') + rest.join(QLatin1Char('+')));
    }
    if (!parseCountSelector(selectorText, node->graveyard, *node, reasons)) {
        return nullptr;
    }
    return node;
}

NodePtr parseNode(const QString &text, const QMap<QString, QString> &svars, int depth, QStringList &reasons)
{
    if (depth > kMaxSvarDepth) {
        reasons.append(QStringLiteral("count:svar-depth"));
        return nullptr;
    }
    const QStringList parts = text.trimmed().split(QLatin1Char('/'));
    if (parts.size() > 2) {
        reasons.append(QStringLiteral("count-math:chained")); // the order of chained operations isn't modelled
        return nullptr;
    }
    NodePtr node = parseHead(parts[0].trimmed(), svars, depth, reasons);
    if (!node) {
        return nullptr;
    }
    for (int i = 1; i < parts.size(); ++i) {
        Node::Op op;
        if (!parseSuffix(parts[i], svars, depth, reasons, op)) {
            if (reasons.isEmpty()) {
                reasons.append(QStringLiteral("count-math:") + parts[i].trimmed());
            }
            return nullptr;
        }
        node->ops.append(op);
    }
    return node;
}

} // namespace

CountExpr CountExpr::parse(const QString &text, const QMap<QString, QString> &svars)
{
    CountExpr expr;
    expr.root = parseNode(text, svars, 0, expr.unsupported);
    if (!expr.root && expr.unsupported.isEmpty()) {
        expr.unsupported.append(QStringLiteral("count:?"));
    }
    return expr;
}

std::optional<QString> CountExpr::altCostResult(const QString &text, bool altCostPaid)
{
    const QString trimmed = text.trimmed();
    static const QString prefix = QStringLiteral("Count$AltCost.");
    if (!trimmed.startsWith(prefix)) {
        return std::nullopt;
    }
    const QStringList results = trimmed.mid(prefix.size()).split(QLatin1Char('.'));
    if (results.size() != 2 || results[0].isEmpty() || results[1].isEmpty()) {
        return std::nullopt;
    }
    return altCostPaid ? results[0] : results[1];
}

CountExpr CountExpr::parseAmount(const QString &text, const QMap<QString, QString> &svars)
{
    QString trimmed = text.trimmed();
    // `-X` negates, `+X` is `X`. An integer keeps its sign (the caller reads integers itself).
    bool negate = false;
    bool ok = false;
    trimmed.toInt(&ok);
    if (!ok && (trimmed.startsWith(QLatin1Char('-')) || trimmed.startsWith(QLatin1Char('+')))) {
        negate = trimmed.startsWith(QLatin1Char('-'));
        trimmed = trimmed.mid(1).trimmed();
    }
    const bool inlineExpr =
        trimmed.startsWith(QLatin1String("Count$")) || trimmed.startsWith(QLatin1String("CastSA>Count$")) ||
        trimmed.startsWith(QLatin1String("Targeted$")) || trimmed.startsWith(QLatin1String("ParentTargeted$")) ||
        trimmed.startsWith(QLatin1String("TriggerRemembered$")) || trimmed.startsWith(QLatin1String("TriggerCount$")) ||
        trimmed.startsWith(QLatin1String("TriggerObjectsAttackers$")) ||
        trimmed.startsWith(QLatin1String("TriggeredCard$")) ||
        trimmed.startsWith(QLatin1String("TriggeredSpellAbility$")) || trimmed.startsWith(QLatin1String("Number$")) ||
        trimmed.startsWith(QLatin1String("SVar$")) || trimmed.startsWith(QLatin1String("Remembered$")) ||
        trimmed.startsWith(QLatin1String("PlayerCount")) || trimmed.startsWith(QLatin1String("Sacrificed$")) ||
        trimmed.startsWith(QLatin1String("Discarded$")) || trimmed.startsWith(QLatin1String("Exiled$")) ||
        trimmed.startsWith(QLatin1String("Imprinted$")) || trimmed.startsWith(QLatin1String("TargetedPlayer$")) ||
        trimmed.startsWith(QLatin1String("TriggeredDefendingPlayer$")) ||
        trimmed.startsWith(QLatin1String("TriggeredPlayer$")) ||
        trimmed.startsWith(QLatin1String("TriggeredTarget$")) ||
        trimmed.startsWith(QLatin1String("TriggeredAttacker$")) || trimmed.startsWith(QLatin1String("Enchanted$")) ||
        trimmed.startsWith(QLatin1String("Equipped$"));
    CountExpr expr = parse(inlineExpr ? trimmed : QStringLiteral("SVar$") + trimmed, svars);
    if (negate && expr.root) {
        auto wrap = std::make_shared<Node>();
        wrap->kind = Node::Ref;
        wrap->ref = expr.root;
        Node::Op times;
        times.kind = OpKind::Times;
        times.n = -1;
        wrap->ops.append(times);
        expr.root = wrap;
    }
    return expr;
}

namespace
{
/// True when @p node or anything it reads (a referenced SVar, a two-way count's results, an operand) passes @p test.
template <typename Test> bool anyNode(const Node &node, const Test &test)
{
    if (test(node)) {
        return true;
    }
    for (const auto &child : {node.ref, node.thenRef, node.elseRef}) {
        if (child && anyNode(*child, test)) {
            return true;
        }
    }
    for (const Node::Op &op : node.ops) {
        if (op.operand && anyNode(*op.operand, test)) {
            return true;
        }
    }
    return false;
}
bool nodeUsesTarget(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::TargetPower || node.kind == Node::ParentTargetPower ||
               (node.kind == Node::ListProp &&
                (node.listName == QLatin1String("Targeted") || node.listName == QLatin1String("ParentTargeted"))) ||
               node.kind == Node::TargetHand || node.kind == Node::TargetedControllerZone ||
               node.kind == Node::TargetHistory || node.kind == Node::TargetView;
    });
}
bool nodeUsesTargetBeyondController(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::TargetPower || node.kind == Node::ParentTargetPower ||
               (node.kind == Node::ListProp &&
                (node.listName == QLatin1String("Targeted") || node.listName == QLatin1String("ParentTargeted"))) ||
               node.kind == Node::TargetHand || node.kind == Node::TargetHistory || node.kind == Node::TargetView;
    });
}
bool nodeUsesParentTarget(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::ParentTargetPower ||
               (node.kind == Node::ListProp && node.listName == QLatin1String("ParentTargeted"));
    });
}
bool nodeUsesTriggerRememberedCmc(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::TriggerRememberedCmc ||
               (node.kind == Node::ListProp && node.listName == QLatin1String("TriggerRemembered"));
    });
}
bool nodeUsesTriggerLifeAmount(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.kind == Node::TriggerLifeAmount; });
}
bool nodeUsesTriggerDamageAmount(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.kind == Node::TriggerDamageAmount; });
}
bool nodeUsesTriggerAmount(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::TriggerAmount || node.kind == Node::TriggerRollResult ||
               node.kind == Node::TriggerScryNum;
    });
}
bool nodeUsesKind(const Node &root, Node::Kind kind)
{
    return anyNode(root, [kind](const Node &node) { return node.kind == kind; });
}
bool nodeUsesTriggerStormCount(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.kind == Node::TriggerStormCount; });
}
bool nodeUsesTriggerAttackerCount(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::TriggerAttackerCount ||
               (node.kind == Node::ListProp && node.listName == QLatin1String("TriggerObjectsAttackers"));
    });
}
bool nodeUsesTriggerOpponentsAttackedCount(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.kind == Node::TriggerOpponentsAttackedCount; });
}
bool nodeUsesTriggeredCard(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::ListProp && node.listName == QLatin1String("TriggeredCard");
    });
}
bool nodeUsesChosenColor(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.devotionChosen; });
}
bool nodeUsesTriggeredAttacker(const Node &root)
{
    return anyNode(root, [](const Node &node) {
        return node.kind == Node::ListProp && node.listName == QLatin1String("TriggeredAttacker");
    });
}
bool nodeUsesTriggeredSpell(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.triggeredSpell; });
}
bool nodeUsesSacrificedThisTurn(const Node &root)
{
    return anyNode(root, [](const Node &node) { return node.kind == Node::HistorySacrificed; });
}
} // namespace

bool CountExpr::usesCastTimeValue() const
{
    // XPaid: the X chosen while casting. Number$0: the placeholder an `Announce$` fills in while casting.
    return root && anyNode(*root, [](const Node &node) {
               return node.kind == Node::XPaid || (node.kind == Node::Number && node.number == 0);
           });
}

bool CountExpr::usesTarget() const
{
    return root && nodeUsesTarget(*root);
}

bool CountExpr::usesTargetBeyondController() const
{
    return root && nodeUsesTargetBeyondController(*root);
}

bool CountExpr::usesParentTarget() const
{
    return root && nodeUsesParentTarget(*root);
}

bool CountExpr::usesTriggerRememberedCmc() const
{
    return root && nodeUsesTriggerRememberedCmc(*root);
}

bool CountExpr::usesTriggerLifeAmount() const
{
    return root && nodeUsesTriggerLifeAmount(*root);
}

bool CountExpr::usesTriggerDamageAmount() const
{
    return root && nodeUsesTriggerDamageAmount(*root);
}

bool CountExpr::usesTriggerAmount() const
{
    return root && nodeUsesTriggerAmount(*root);
}

bool CountExpr::usesPlainTriggerAmount() const
{
    return root && nodeUsesKind(*root, Node::TriggerAmount);
}

bool CountExpr::usesTriggerRollResult() const
{
    return root && nodeUsesKind(*root, Node::TriggerRollResult);
}

bool CountExpr::usesTriggerScryNum() const
{
    return root && nodeUsesKind(*root, Node::TriggerScryNum);
}

bool CountExpr::usesTriggerStormCount() const
{
    return root && nodeUsesTriggerStormCount(*root);
}

bool CountExpr::usesTriggerAttackerCount() const
{
    return root && nodeUsesTriggerAttackerCount(*root);
}

bool CountExpr::usesTriggerOpponentsAttackedCount() const
{
    return root && nodeUsesTriggerOpponentsAttackedCount(*root);
}

bool CountExpr::usesChosenColor() const
{
    return root && nodeUsesChosenColor(*root);
}

bool CountExpr::usesTriggeredCard() const
{
    return root && nodeUsesTriggeredCard(*root);
}

bool CountExpr::usesTriggeredAttacker() const
{
    return root && nodeUsesTriggeredAttacker(*root);
}

bool CountExpr::usesTriggeredDefendingPlayer() const
{
    return root && anyNode(*root, [](const Node &node) { return node.kind == Node::DefenderHand; });
}

bool CountExpr::usesTriggeredTargetPlayer() const
{
    return root && anyNode(*root, [](const Node &node) { return node.kind == Node::TriggeredTargetStat; });
}

bool CountExpr::usesTriggeredPlayer() const
{
    return usesTriggeredTargetPlayer() || usesTriggeredPlayerNamed();
}

bool CountExpr::usesTriggeredPlayerNamed() const
{
    return root && anyNode(*root, [](const Node &node) {
               return node.kind == Node::TriggeredPlayerStat || node.kind == Node::TriggeredPlayerDomain ||
                      node.kind == Node::HighestNonTriggered ||
                      (node.kind == Node::HistoryCast && node.castByTriggeredPlayer);
           });
}

bool CountExpr::usesLibraryCards() const
{
    return root && anyNode(*root, [](const Node &node) { return node.kind == Node::LibraryCards; });
}

bool CountExpr::usesTriggeredSpell() const
{
    return root && nodeUsesTriggeredSpell(*root);
}

bool CountExpr::usesSacrificedThisTurn() const
{
    return root && nodeUsesSacrificedThisTurn(*root);
}

std::optional<int> CountExpr::evaluate(const BoardView &board) const
{
    return root ? evaluateNode(*root, board) : std::nullopt;
}

} // namespace rules
