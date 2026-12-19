#ifndef COCKATRICE_RULES_COUNT_EXPR_H
#define COCKATRICE_RULES_COUNT_EXPR_H

#include "mana_provenance.h"
#include "turn_history.h"
#include "valid_selector.h"

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <memory>
#include <optional>

namespace rules
{

/// The public numbers of one player, for counts that compare players (`PlayerCountOpponents$HighestCardsInHand`).
struct PlayerStats
{
    bool you = false;        ///< the source's controller
    std::optional<int> life; ///< unset when the player has no life total
    int hand = 0;
    int graveyard = 0;
    int library = 0;
    QMap<QString, int> counters; ///< player counters by lower-case kind (poison, energy, experience, ticket)
};

/**
 * What a count can see, seen from one source (docs/forge-rules.md, step 6). "You" is the source's
 * controller. The server fills it per source, because CardFacts::isSource differs for each.
 */
struct BoardView
{
    QList<CardFacts> battlefield; ///< every permanent; face-down ones carry no types
    QList<CardFacts> yourGraveyard;
    QList<CardFacts> oppGraveyards; ///< every opponent's graveyard together
    /// Cards in exile (`Count$ValidExile`); only meaningful when exileKnown, which the server sets once it lists them.
    QList<CardFacts> yourExile;
    QList<CardFacts> oppExiles; ///< every opponent's exile together
    bool exileKnown = false;
    /// The power of the effect's one targeted card, for `Targeted$CardPower`; unset when there is no card target
    /// or its power isn't known.
    std::optional<int> targetPower;
    /// The power of the card an earlier targeted link of the chain chose (`ParentTargeted$CardPower`); unset when none.
    std::optional<int> parentTargetPower;
    /// The effect's source card's power and toughness (`Count$CardPower`, `Count$CardToughness`); unset when
    /// there is no source or its value isn't known.
    std::optional<int> sourcePower;
    std::optional<int> sourceToughness;
    /// The caster's life total (`Count$YourLifeTotal`); unset when the server doesn't know it.
    std::optional<int> yourLife;
    /// The life total each player started the game with (`Count$YourStartingLife`); unset when the server did not fill
    /// it.
    std::optional<int> startingLife;
    /// The X paid for the spell or ability being resolved (`Count$xPaid`); unset when the server didn't charge it
    /// (a manual cast), so the amount stays manual.
    std::optional<int> xPaid;
    /// `Count$ChosenNumber`: the number an earlier ChooseNumber link of this resolve picked; unset when none ran, so
    /// the amount stays manual.
    std::optional<int> chosenNumber;
    /// How many times the spell being resolved was kicked (`Count$Kicked.A.B`, `Count$TimesKicked`); unset when the
    /// server did not record it (a manual cast), so the amount stays manual.
    std::optional<int> timesKicked;
    /// STATIC-OPTIONAL-COST: whether the spell being resolved had its optional additional cost paid
    /// (`Count$OptionalGenericCostPaid.A.B`); unset when nobody has said, so the amount stays manual.
    std::optional<bool> optionalCostPaid;
    /// CS3: whether the spell being resolved was cast for an alternative cost (`Count$AltCost.A.B`: A if so, else B);
    /// unset when the server did not charge the cost (a manual cast), so the amount stays manual.
    std::optional<bool> altCostPaid;
    /// `Count$Devotion.Chosen`: the one colour letter (`WUBRG`) the source permanent chose; empty when not chosen yet,
    /// so the amount stays unknown.
    QString chosenColor;
    /// K-TAIL: the mana spent to cast the spell or permanent being resolved, one count per type in `WUBRGC` order
    /// (`Count$Converge`, `Count$CastTotalManaSpent`, the etbCounter `Adamant$` condition); unset when the server did
    /// not charge the cost (a manual cast), so the amount stays manual. All zero for a permanent that was not cast.
    std::optional<QList<int>> manaSpent;
    /// CS9: the mana spent on the spell or permanent being resolved, by where it came from
    /// (`Count$CastTotalManaSpent Snow`); unset when the server has no record, so the amount stays manual.
    std::optional<SpentProvenance> spentFrom;
    /// The total mana spent to cast the spell that set a SpellCast trigger off (`TriggeredCard$CastTotalManaSpent`);
    /// unset when the server cannot read it (a manual cast, or the spell has left the stack), so the amount stays
    /// manual.
    std::optional<int> triggeredSpellManaSpent;
    /// Whether the spell or permanent being resolved was cast from its owner's hand
    /// (`Count$wasCastFromYourHandByYou.A.B`: A if so, else B); unset when the server doesn't know (a stack object it
    /// has no cast record for).
    std::optional<bool> castFromHand;
    /// Whether it was cast from a graveyard (`Count$wasCastFromGraveyard.A.B`); unset like castFromHand.
    std::optional<bool> castFromGraveyard;
    /// CS4: cast from exile (`Count$wasCastFromExile.A.B`), from the controller's library
    /// (`Count$wasCastFromYourLibrary.A.B`), and cast during its controller's own main phase
    /// (`Count$IfCastInOwnMainPhase.A.B`); unset like castFromHand.
    std::optional<bool> castFromExile;
    std::optional<bool> castFromLibrary;
    std::optional<bool> castInOwnMainPhase;
    /// How often the controller has cast their commanders from the command zone this game
    /// (`Count$TotalCommanderCastFromCommandZone`), read from the commander tax counters; unset when one is missing.
    std::optional<int> commanderCasts;
    /// Whether the gift was promised for the spell being resolved (`Count$PromisedGift.A.B`: A if promised, else B).
    std::optional<bool> giftPromised;
    /// Mana value of the triggering spell/card carried by an ImmediateTrigger (`TriggerRemembered$CardManaCost`).
    std::optional<int> triggerRememberedCmc;
    /// The cards a reflexive trigger carried, as facts (`TriggerRemembered$CardPower`, `$CardToughness`, `$Amount`);
    /// unset outside such a trigger, so those amounts stay manual.
    std::optional<QList<CardFacts>> triggerRememberedCards;
    /// Whether it is the controller's turn (`Condition$ PlayerTurn`); unset when the server did not say.
    std::optional<bool> yourTurn;
    /// The life gained or lost in the LifeGained / LifeLost event (`TriggerCount$LifeAmount`); unset outside those
    /// triggers.
    std::optional<int> triggerLifeAmount;
    /// The damage a DamageDone trigger's event dealt (`TriggerCount$DamageAmount`); unset outside those triggers.
    std::optional<int> triggerDamageAmount;
    /// `TriggerCount$Amount`: the counters a CounterAddedOnce event put on, the N of a BecomeMonstrous one, or the
    /// cards a ChangesZoneAll trigger matched; unset outside those triggers.
    std::optional<int> triggerAmount;
    /// `Count$ResolvedThisTurn`: which resolution of this ability of this permanent it is this turn (1 = the first);
    /// unset for a spell, a non-printed offer (granted, effect, Saga, Ward, etc.) and a trigger with no source
    /// permanent.
    std::optional<int> resolvedThisTurn;
    /// KW-STORM: the spells cast this turn, by every player, before the spell a SpellCast trigger is about, counted
    /// when that spell was cast (`TriggerCount$CurrentStormCount`); unset outside those triggers.
    std::optional<int> triggerStormCount;
    /// The attackers an AttackersDeclared trigger matched (`TriggerObjectsAttackers$Amount`); unset outside those
    /// triggers.
    std::optional<int> triggerAttackerCount;
    /// The attackers an AttackersDeclared trigger's declaration named, as the watcher's counts see them
    /// (`TriggerObjectsAttackers$Valid <selector>`); unset outside those triggers.
    std::optional<QList<CardFacts>> triggeredAttackers;
    /// The distinct players an AttackersDeclared trigger's controller attacked
    /// (`PlayerCountPropertyYou$OpponentsAttackedThisCombat`); unset outside those triggers.
    std::optional<int> triggerOpponentsAttackedCount;
    /// The permanent that set an Entered trigger off, while it is on a battlefield (`TriggeredCard$CardPower`,
    /// `CardToughness`, `CardManaCost`); unset when the trigger has none or it has since left.
    std::optional<CardFacts> triggeredCard;
    /// TRIG-CTX-c: the attacking creature of an attack or block trigger, read live while it is still on a
    /// battlefield (`TriggeredAttacker$CardPower`, `CardToughness`, `CardManaCost`; TriggerEventRecord::attackerPtr());
    /// unset when the trigger has none or it has since left.
    std::optional<CardFacts> triggeredAttacker;
    /// The permanent the source (an Aura or Equipment) is attached to (`Enchanted$CardPower`, `CardToughness`,
    /// `CardManaCost`, the same for `Equipped$`; EffectPlanContext::sourcePermanent's getParentCard()); unset when
    /// the source isn't attached to anything.
    std::optional<CardFacts> attachedHostCard;
    /// The cards an earlier link of this resolve remembered (`Remembered$Amount`, `Remembered$CardPower`,
    /// `Count$RememberedSize`); unset when no earlier link produced a remembering, so the amount stays manual.
    std::optional<QList<CardFacts>> remembered;
    /// Explicit remembered count (e.g. `MoveCounter | RememberPut$ True` remembering how many counters moved);
    /// overrides `remembered->size()` for `Remembered$Amount` when set.
    std::optional<int> rememberedAmount;
    /// The cards imprinted on the source permanent (`Count$ImprintedSize`, `Imprinted$CardManaCost`), as facts; unset
    /// when the server didn't say, so the amount stays manual. An empty list means nothing is imprinted.
    std::optional<QList<CardFacts>> imprinted;
    /// COST-PAID-LKI: the cards the ability's own cost sacrificed, discarded or exiled from a graveyard
    /// (`Sacrificed$CardPower`, `Discarded$CardManaCost`, `Exiled$CardManaCost`), as they were when the cost was
    /// paid; unset when the server did not pay that cost.
    std::optional<QList<CardFacts>> paidSacrificed;
    std::optional<QList<CardFacts>> paidDiscarded;
    std::optional<QList<CardFacts>> paidExiled;
    /// The effect's targeted card as facts (`Targeted$CardToughness`, `Targeted$CardManaCost`); unset when there is
    /// no card target.
    std::optional<CardFacts> targetedCard;
    /// The card the previous link of the chain targeted (`ParentTargeted$CardManaCost`), as it was when planned; unset
    /// when no earlier link had a card target.
    std::optional<CardFacts> parentTargetedCard;
    /// Counters on the source card by Forge name (`Count$CardCounters.P1P1`); unset when the source isn't known.
    std::optional<QMap<QString, int>> sourceCounters;
    /// The source card as facts (`Count$CardNumColors`, `Count$ChromaSource.<Color>`); unset when the source isn't
    /// known. For a per-affected-card amount (`AddPower$ AffectedX`) the "source" is the affected card.
    std::optional<CardFacts> sourceCard;
    /// The number of players in the game and of the caster's opponents (`PlayerCountPlayers$Amount`,
    /// `PlayerCountOpponents$Amount`); unset when the server didn't fill them.
    std::optional<int> playerCount;
    std::optional<int> opponentCount;
    /// Every player's public numbers (`Count$YourCountersEnergy`, `PlayerCountOpponents$LowestLifeTotal`, ...); empty
    /// when the server didn't fill them.
    QList<PlayerStats> playerStats;
    /// Whether you are the monarch (`Count$Monarch.A.B`); unset when the game does not track it.
    std::optional<bool> youAreMonarch;
    /// Whether you have the city's blessing (`Condition$ Blessing`, `Count$Blessing.A.B`); unset when not tracked.
    std::optional<bool> youHaveCitysBlessing;
    /// Your speed, 0..4 (`Count$YourSpeed`, `Condition$ MaxSpeed`); unset when the game does not track it.
    std::optional<int> yourSpeed;
    /// Names of dungeons this player has completed (CR 704.5t, `DungeonsCompleted$Amount` / `$DifferentCardNames` /
    /// `$Valid Card.named...`); unset when the server does not track it.
    std::optional<QStringList> completedDungeons;
    /// The most cards any one player discarded in an earlier `RememberDiscarded$ True` Discard of this resolve
    /// (`PlayerCountPlayers$HighestValid... Card.IsRemembered+YouOwn`); unset when none ran, so the amount stays
    /// manual.
    std::optional<int> highestDiscarded;
    /// The most cards any one player has in their graveyard (`PlayerCountPlayers$HighestValidGraveyard Card.YouOwn`);
    /// unset when the server didn't fill it.
    std::optional<int> highestGraveyard;
    /// The hand size of the effect's targeted player (`TargetedPlayer$CardsInHand`); unset without a player target.
    std::optional<int> targetPlayerHand;
    /// The library and graveyard sizes of the effect's targeted player (`TargetedPlayer$CardsInLibrary`,
    /// `TargetedPlayer$CardsInGraveyard`); unset without a player target.
    std::optional<int> targetPlayerLibrary;
    std::optional<int> targetPlayerGraveyard;
    /// The hand, library and graveyard sizes of the controller of the effect's targeted card
    /// (`TargetedController$CardsInHand`, `$CardsInLibrary`, `$CardsInGraveyard`); unset without a card target.
    std::optional<int> targetedControllerHand;
    std::optional<int> targetedControllerLibrary;
    std::optional<int> targetedControllerGraveyard;
    /// The targeted player's life total (`TargetedPlayer$LifeTotal`), id (`TargetedPlayer$LifeLostThisTurn`,
    /// `$Valid <selector>`) and graveyard cards (`$ValidGraveyard`); unset without a player target.
    std::optional<int> targetPlayerLife;
    std::optional<int> targetPlayerId;
    std::optional<QList<CardFacts>> targetPlayerGraveyardCards;
    /// The hand size of the player the trigger's attacker was attacking (`TriggeredDefendingPlayer$CardsInHand`);
    /// unset outside an attack trigger.
    std::optional<int> defendingPlayerHand;
    /// The hand size and life total of the player whose phase began (`TriggeredPlayer$CardsInHand`, `$LifeTotal`);
    /// unset outside a Phase trigger's gate.
    std::optional<int> triggeredPlayerHand;
    /// That player's id, for the counts of their permanents and spells (`ControlledBy TriggeredPlayer`,
    /// `TriggeredPlayer$DomainPlayer`, `PlayerCountDefinedNonTriggeredPlayer$HighestValid`); unset when the server
    /// doesn't say.
    std::optional<int> triggeredPlayerId;
    std::optional<int> triggeredPlayerLife;
    /// The hand size and life total of the player a DamageDone trigger's damage went to (`TriggeredTarget$CardsInHand`,
    /// `$LifeTotal`); unset when the damage went to a permanent or the trigger has no such target.
    std::optional<int> triggeredTargetHand;
    std::optional<int> triggeredTargetLife;
    /// What happened this turn (`Count$LifeYouGainedThisTurn`, `Count$Morbid`, `Count$ThisTurnEntered_...`, ...), seen
    /// from viewerId with opponentIds as the opposing players; unset when the server does not track it, so those
    /// amounts stay manual.
    std::shared_ptr<const TurnHistory> turnHistory;
    /// The source permanent's identity and zone-change count while it is on a battlefield, for the history counts
    /// about it (`Count$TotalDamageDoneByThisTurn`, `Count$CountersAddedThisTurn ... Card.Self`); unset otherwise.
    std::optional<QPair<quintptr, int>> sourceKey;
    /// The source card's identity (a permanent or a spell), for `CastSaSource` in `Count$ThisTurnCast_...`; unset when
    /// the source isn't a card.
    std::optional<quintptr> sourceIdentity;
    int viewerId = -1;
    QList<int> opponentIds;
    /// The highest life total among players still in the game, and how many share it (`PlayerCountPlayers$
    /// HighestLifeTotal` / `$TiedForHighestLife`); unset when the server did not fill them.
    std::optional<int> highestLife;
    std::optional<int> tiedForHighestLife;
    /// Every opponent's player id whether or not the game keeps history, and the controller of each `battlefield` card
    /// (same index), for `PlayerCountOpponents$HighestValid <sel>`; empty when the server did not fill them.
    QList<int> allOpponentIds;
    QList<int> battlefieldControllers;
    int yourHandSize = 0;
    /// The caster's own hand cards (never an opponent's), for `Count$ValidHand <selector>`; unset when the server did
    /// not list them, so such an amount stays manual.
    std::optional<QList<CardFacts>> yourHand;
    /// The caster's own library cards, for `Count$ValidLibrary <selector>`; unset unless the server listed them (it
    /// does so only for an expression that needs them), so such an amount stays manual. Only the count ever leaves.
    std::optional<QList<CardFacts>> yourLibrary;
    QList<int> oppHandSizes; ///< one entry per opponent; hand contents are hidden, only sizes are known
};

/**
 * A Forge count expression, the subset the server evaluates: `Count$Valid Creature.YouCtrl`,
 * `Count$ValidGraveyard Card.YouOwn`, `Count$ValidBattlefield,Graveyard <sel>`, `Count$ValidHand` (sizes
 * only), `Count$CardPower`, `Count$CardToughness`, `Count$YourLifeTotal`, `Count$xPaid`, `Count$Converge`,
 * `Count$CastTotalManaSpent`, `Count$Compare <SVar> GE1.5.3` (if the SVar compares true to the first number, the first
 * result, else the second; EQ NE GE GT LE LT), `Count$NumInAllHands`, `Count$Domain`, `Targeted$CardPower`, `Number$3`
 * and `SVar$Name`, `Count$YourCounters<Kind>`, `Count$Monarch.A.B`, `Count$Blessing.A.B`, `Count$ValidLibrary
 * Card.YouOwn`,
 * `PlayerCount{Players,Opponents}${Highest,Lowest}{LifeTotal,CardsInHand,CardsInGraveyard,CardsInLibrary,Counters.<Kind>}`,
 * `PlayerCount{Players,Opponents,RegisteredOpponents}$HasPropertyLostLifeThisTurn`,
 * `PlayerCount{Players,Opponents,RegisteredOpponents}$HasPropertywasDealt{,Combat,NonCombat}DamageThisTurn`,
 * `{PlayerCountPropertyYou,TargetedPlayer}$DamageThisTurn`, `Count$MaxOppDamageThisTurn`,
 * `Count$TotalDamage{DoneBy,Received}ThisTurn`, `Count$CountersAddedThisTurn <kind> {You,Player} <sel>`,
 * `TargetedPlayer${LifeTotal,LifeLostThisTurn,CardsDrawn,CreaturesInPlay,DomainPlayer,Valid <sel>,ValidGraveyard
 * <sel>}`, `PlayerCountPropertyYou${Valid <sel>,CardsInLibrary,DomainPlayer,HasPropertyActive,
 * OpponentsAttackedThisCombat}`, each followed by any
 * of the suffixes `/Plus.N`, `/Minus.N`, `/Times.N`, `/NMinus.N`, `/LimitMax.N`,
 * `/LimitMin.N`, `/Twice`,
 * `/Thrice`, `/HalfUp`, `/HalfDown` (N an integer or the name of another SVar).
 *
 * Anything else makes the expression unsupported and the card that uses it stays manual.
 */
class CountExpr
{
public:
    /// @p svars resolves `SVar$Name` and named suffix operands (the face's SVars).
    static CountExpr parse(const QString &text, const QMap<QString, QString> &svars);
    /// Parses an amount parameter such as `NumDmg$ X`: an expression (`Count$...`, `Targeted$CardPower`,
    /// `Number$3`), or the name of an SVar holding one. A leading `-` negates it (`NumAtt$ -X`) and a leading `+`
    /// is ignored (`+X`). Plain integers are the caller's business.
    static CountExpr parseAmount(const QString &text, const QMap<QString, QString> &svars);
    /// CS3: `Count$AltCost.A.B`'s chosen result, A when @p altCostPaid else B. Unset when @p text is not that count.
    /// For callers that hold the alternative-cost fact outside a BoardView (the resolving spell's cost record).
    static std::optional<QString> altCostResult(const QString &text, bool altCostPaid);
    /// The expression reads the targeted card (`Targeted$CardPower`), so it needs the effect to have a target.
    [[nodiscard]] bool usesTarget() const;
    /// True when the amount reads a target other than the controller of the targeted card
    /// (`TargetedController$CardsIn...`, which `ChangeNum$` takes: the earlier link's target is read when it resolves).
    [[nodiscard]] bool usesTargetBeyondController() const;
    /// The expression reads a value chosen or paid while casting (`xPaid`, or a `Number$0` placeholder that an
    /// `Announce$` fills in), anywhere in the tree: referenced SVars, operands, Compare results, a negation.
    [[nodiscard]] bool usesCastTimeValue() const;
    /// The expression reads the card an earlier targeted link chose (`ParentTargeted$CardPower`,
    /// `ParentTargeted$CardManaCost`); its own arrow does not count. Also reported by usesTarget().
    [[nodiscard]] bool usesParentTarget() const;
    /// The expression reads `TriggerRemembered$CardManaCost` (a reflexive trigger's remembered triggering spell) or the
    /// carried cards' `$CardPower` / `$CardToughness` / `$Amount`.
    [[nodiscard]] bool usesTriggerRememberedCmc() const;
    /// The expression reads the life gained or lost in a trigger event (`TriggerCount$LifeAmount`).
    [[nodiscard]] bool usesTriggerLifeAmount() const;
    /// The expression reads the damage dealt in a DamageDone trigger event (`TriggerCount$DamageAmount`).
    [[nodiscard]] bool usesTriggerDamageAmount() const;
    /// The expression reads the count a trigger event carried (`TriggerCount$Amount`).
    [[nodiscard]] bool usesTriggerAmount() const;
    /// Only the plain `TriggerCount$Amount` (not Result or ScryNum, which usesTriggerAmount() also reports).
    [[nodiscard]] bool usesPlainTriggerAmount() const;
    /// `TriggerCount$Result`: the number a RolledDie trigger's die came up.
    [[nodiscard]] bool usesTriggerRollResult() const;
    /// `TriggerCount$ScryNum`: the cards a Scry trigger's scry looked at.
    [[nodiscard]] bool usesTriggerScryNum() const;
    /// The expression reads the spells cast before a SpellCast trigger's spell (`TriggerCount$CurrentStormCount`).
    [[nodiscard]] bool usesTriggerStormCount() const;
    /// The expression reads an AttackersDeclared trigger's matched attackers (`TriggerObjectsAttackers$Amount`) or
    /// the declaration's attackers filtered by a selector (`TriggerObjectsAttackers$Valid <selector>`).
    [[nodiscard]] bool usesTriggerAttackerCount() const;
    /// The expression reads the distinct players an AttackersDeclared trigger's controller attacked
    /// (`PlayerCountPropertyYou$OpponentsAttackedThisCombat`).
    [[nodiscard]] bool usesTriggerOpponentsAttackedCount() const;
    /// The expression reads the permanent that set the trigger off (`TriggeredCard$CardPower`).
    /// `Count$Devotion.Chosen`: the value depends on BoardView::chosenColor.
    [[nodiscard]] bool usesChosenColor() const;
    [[nodiscard]] bool usesTriggeredCard() const;
    /// The expression reads the attacking creature of an attack or block trigger (`TriggeredAttacker$CardPower`).
    [[nodiscard]] bool usesTriggeredAttacker() const;
    /// The expression reads the spell that set a SpellCast trigger off (`TriggeredSpellAbility$CardManaCostLKI`).
    [[nodiscard]] bool usesTriggeredSpell() const;
    /// The expression reads the attacked player of an attack trigger (`TriggeredDefendingPlayer$CardsInHand`).
    [[nodiscard]] bool usesTriggeredDefendingPlayer() const;
    /// The expression reads the player whose phase began (`TriggeredPlayer$CardsInHand`, `TriggeredPlayer$LifeTotal`,
    /// `TriggeredPlayer$DomainPlayer`, a `ThisTurnCast_` count of their spells, the other players' permanents).
    [[nodiscard]] bool usesTriggeredPlayer() const;
    /// Only the `TriggeredPlayer$` forms (the player the event is about), not `TriggeredTarget$`.
    [[nodiscard]] bool usesTriggeredPlayerNamed() const;
    /// The expression reads the player a DamageDone trigger hit (`TriggeredTarget$LifeTotal`); also reported by
    /// usesTriggeredPlayer().
    [[nodiscard]] bool usesTriggeredTargetPlayer() const;
    /// The expression reads permanents sacrificed this turn (`PlayerCount*$SacrificedThisTurn`).
    [[nodiscard]] bool usesSacrificedThisTurn() const;
    /// The expression looks inside the caster's library (`Count$ValidLibrary <selector>`), so the board needs it
    /// listed.
    [[nodiscard]] bool usesLibraryCards() const;

    [[nodiscard]] bool isSupported() const
    {
        return unsupported.isEmpty() && root != nullptr;
    }
    /// Why it can't be evaluated: `count:<head>`, `count-math:<op>`, `svar-missing:<name>`, `valid:<part>`.
    QStringList unsupported;

    /// The value, or nullopt when it can't be known (a counted card of unknown type, hidden cards).
    [[nodiscard]] std::optional<int> evaluate(const BoardView &board) const;

    struct Node;

private:
    std::shared_ptr<const Node> root;
};

} // namespace rules

#endif
