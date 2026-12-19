#ifndef COCKATRICE_RULES_VALID_SELECTOR_H
#define COCKATRICE_RULES_VALID_SELECTOR_H

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>

namespace rules
{

/**
 * What a selector needs to know about one card. The server fills it from Server_Card and the
 * card's script; typesKnown is false when the card has no script (most tokens).
 */
struct CardFacts
{
    bool typesKnown = false;
    QStringList types; ///< every word of the type line: "Legendary", "Creature", "Elf", ...
    bool tapped = false;
    bool youControl = false; ///< controlled by the player resolving the effect
    bool ownerKnown =
        false; ///< youOwn is meaningful (graveyard and hand cards; on the battlefield the owner is not tracked)
    bool youOwn = false;   ///< owned by the player resolving the effect
    bool isSource = false; ///< the card whose effect is resolving
    /// The card is counted from a zone that is not the battlefield (graveyard, hand): `Permanent` then means a card
    /// with a permanent type, not any card (an instant in a graveyard is not a permanent card).
    bool offBattlefield = false;
    bool onStackZone = false; ///< I-009: the object is on a stack (`inZoneStack`); a spell or an ability token alike
    /// J5e: with onStackZone, the object is an ability token (activated or triggered), not a spell: the `Spell` base.
    bool abilityOnStack = false;
    bool targetPlayerKnown = false;  ///< controlledByTarget is meaningful (the effect has a player target)
    bool controlledByTarget = false; ///< controlled by the effect's targeted player (`TargetedPlayerCtrl`)
    /// E1: `ControlledBy TargetedController` / `ChosenPlayer` / `ParentTarget`. Each Known flag is true when the
    /// effect has that player (a single target's zone owner, an earlier ChoosePlayer, an earlier targeted link);
    /// the matching controlledBy flag is then whether this card's controller is that player.
    bool targetedControllerKnown = false;
    bool controlledByTargetedController = false;
    bool chosenPlayerKnown = false;
    bool controlledByChosenPlayer = false;
    bool parentTargetKnown = false;
    bool controlledByParentTarget = false;
    /// J5a: the card the effect targets. `NotDefinedTargeted` / `targetedBy` / a `Targeted` base read isTargetedCard;
    /// unknown unless the caller that resolves the effect supplies it.
    bool targetedCardKnown = false;
    bool isTargetedCard = false;
    /// J5a: `ControlledBy TargetedOrController`: the targeted player, or else the targeted card's controller.
    bool targetedOrControllerKnown = false;
    bool controlledByTargetedOrController = false;
    /// J5a: `TargetedPlayerOwn`: owned by the effect's targeted player (a card's owner, unlike its controller).
    bool ownedByTargetKnown = false;
    bool ownedByTarget = false;
    bool triggeredTargetKnown =
        false; ///< controlledByTriggeredTarget is meaningful (a DamageDone trigger that damaged a player)
    bool controlledByTriggeredTarget =
        false; ///< controlled by the player the trigger's damage went to (`ControlledBy TriggeredTarget`)
    /// `ControlledBy TriggeredDefendingPlayer`: defendingKnown is true for an offered trigger that carries the attacked
    /// player; controlledByTriggeredDefender is then whether this card's controller is that player.
    bool triggeredDefenderKnown = false;
    bool controlledByTriggeredDefender = false;
    /// `ControlledBy TriggeredPlayer`: triggeredPlayerKnown is true for an offered trigger (almost every one carries
    /// the event's player); controlledByTriggeredPlayer is then whether this card's controller is that player.
    bool triggeredPlayerKnown = false;
    bool controlledByTriggeredPlayer = false;
    /// `ControlledBy Spawner>TriggeredTarget` / `Spawner>TriggeredDefendingPlayer` / `Spawner>TriggeredPlayer`: the
    /// same players as the Triggered* forms, read from the trigger that spawned this one. Each Known flag is true only
    /// while a reflexive trigger (`ImmediateTrigger`) resolves, because it carries its spawner's players; a trigger
    /// that spawned nothing leaves them unknown.
    bool spawnerTargetKnown = false;
    bool controlledBySpawnerTarget = false;
    bool spawnerDefenderKnown = false;
    bool controlledBySpawnerDefender = false;
    bool spawnerPlayerKnown = false;
    bool controlledBySpawnerPlayer = false;
    /// `ControlledBy Remembered`: controlled by a player an Effect remembered (`RememberObjects$ TriggeredPlayer`).
    /// rememberedPlayerKnown is true only while that effect's own static is judged (COMBAT-RESTRICT, P/T, keyword
    /// computes); controlledByRememberedPlayer is then whether this card's controller is one of those players.
    bool rememberedPlayerKnown = false;
    bool controlledByRememberedPlayer = false;
    /// `modified`: the card has a counter, or an Equipment or Aura its controller controls is attached to it.
    bool modifiedKnown = false;
    bool modified = false;
    bool sourceAttachedTo = false; ///< the source is attached to this card (EquippedBy, EnchantedBy)
    /// Identities (opaque, compared only) of the cards attached to this card when the facts were taken. A trigger
    /// watcher is attached to the card it judges when its identity is in this list (`Card.AttachedBy` and kin).
    QList<quintptr> attachedBy;
    bool changeling = false;   ///< K:Changeling: is every creature type
    bool typesMutable = false; ///< a static on the battlefield may change types, so type tests can't be answered
    bool powerKnown = false;   ///< power and toughness are meaningful (not `*`, and the card has a P/T)
    int power = 0;
    int toughness = 0;
    /// Q1a: the printed P/T (`basePowerEQ1`), ignoring counters and pumps; false when the card has none readable.
    bool basePowerKnown = false;
    int basePower = 0;
    int baseToughness = 0;
    bool cmcKnown = false; ///< cmc is meaningful (the card's script is known, or it is a token or face-down: 0)
    int cmc = 0;
    bool keywordsKnown = false; ///< keywords lists the card's keywords (a battlefield permanent: its current ones)
    /// KEYWORD-FACTS: the list may be missing keywords (a grant could not be read). A keyword in the list still counts,
    /// but one not in it answers Unknown, for `withX` and `withoutX` alike.
    bool keywordsIncomplete = false;
    QStringList keywords; ///< keyword names as written after `K:`, e.g. "Flying", "Protection:Card.Red"
    bool attacking = false;
    /// COMBAT-REQS-2: `DefenderCtrl`: controlled by the player the attack is aimed at. defenderKnown is false except
    /// when a combat restriction is judged for one attack, which makes the property unanswerable.
    bool defenderKnown = false;
    bool defenderCtrl = false;
    bool blockingKnown = false; ///< blocking is meaningful; the server's combat state is not visible to factsOf
    bool blocking = false;
    bool unblockedKnown = false; ///< KW-NINJUTSU: unblocked is meaningful (set from the server's combat state)
    bool unblocked = false;      ///< an attacking creature no blockers were declared for
    /// COMBAT-SELECTOR-PROPS: `blocked`: an attacking creature blockers were declared for (stays true after they
    /// leave).
    bool blockedKnown = false;
    bool blocked = false;
    /// `blockingSource`: the card blocks the ability's source; `blockedBySource`: the source blocks the card;
    /// `blockingTriggeredAttacker`: the card blocks the attacker that set the trigger off. Each Known flag is set only
    /// by a caller that has that reference and can read the combat state.
    bool blockingSourceKnown = false;
    bool blockingSource = false;
    bool blockedBySourceKnown = false;
    bool blockedBySource = false;
    bool blockingTriggeredAttackerKnown = false;
    bool blockingTriggeredAttacker = false;
    /// Q1c: `blockedThisTurn`: the card is among the blockers of the current combat (the server keeps no block record
    /// past the combat, so it is unknown outside one). `blockingRemembered`: the card blocks a card the effect
    /// remembered; `blockedRemembered`: it blocked one this combat; `blockedByRemembered`: a remembered card blocked
    /// it. Each Known flag is set only by a caller that has the remembered cards and can read the combat state.
    bool blockedThisTurnKnown = false;
    bool blockedThisTurn = false;
    bool blockingRememberedKnown = false;
    bool blockingRemembered = false;
    bool blockedRememberedKnown = false;
    bool blockedRemembered = false;
    bool blockedByRememberedKnown = false;
    bool blockedByRemembered = false;
    /// Q1c: `inZoneHand`, `inZoneGraveyard`, `inZoneExile`: the zone the card is in (`hand`, `grave`, `rfg`, ...);
    /// empty (unknown) where the caller did not read it.
    QString zoneName;
    /// `attackingYou`: the card attacks the resolving player or a planeswalker/battle that player controls.
    bool attackingYouKnown = false;
    bool attackingYou = false;
    bool tokenKnown = false; ///< isToken is meaningful
    bool isToken = false;
    bool isEmblem = false; ///< CR 114.5: an emblem rather than a card or permanent
    /// ALT-S3: `kicked`: the spell was cast with its kicker paid. kickedKnown is false for a card whose cast the server
    /// did not see paid (manual play), which makes the property unanswerable.
    bool kickedKnown = false;
    bool kicked = false;
    /// KW-EVOKE: `evoked`: the spell was cast for its evoke cost (CR 702.74). evokedKnown is false where the server's
    /// card state is not read; on the server a card it never saw evoked is not evoked.
    bool evokedKnown = false;
    bool evoked = false;
    /// `wasCastFromHand`, `wasCastFromYourHand[ByYou]`, `!wasCastFromYourHand`, `wasCastFromExile` (zone `rfg`): the
    /// zone the spell was cast from (`hand`, `command`, ...). castFromKnown is false for a card the server did not see
    /// cast (manual play, or a permanent: the info is dropped when it leaves the stack).
    bool castFromKnown = false;
    QString castFromZone;
    /// CS3: the mana spent to cast the card, per type in `WUBRGC` order (a ChangesZone `ManaSpent$ <colour>` reads it
    /// on the entering permanent); empty when the server did not record a payment, which leaves the question
    /// unanswered.
    QList<int> manaSpent;
    bool commanderKnown = false; ///< isCommander is meaningful (the server knows the card's commander flag)
    bool isCommander = false;
    bool ringbearerKnown = false; ///< isRingbearer is meaningful (the server tracks the Ring-bearer designation)
    bool isRingbearer = false;    ///< `IsRingbearer`: the permanent is its controller's Ring-bearer
    /// The source's chosen type and colour (ChooseType / ChooseColor), for `ChosenType` and `ChosenColor`;
    /// sourceChosenKnown is false when the facts were built without a source, which makes the property unanswerable.
    bool sourceChosenKnown = false;
    QString sourceChosenType;
    QString sourceChosenColor;
    /// E7: the card name the source stored (NameCard, `Server_Card::chosenName`), for `NamedCard`. Read with
    /// sourceChosenKnown; an empty name (nothing named yet) matches nothing.
    QString sourceChosenName;
    /// E3: `ChosenMode<Name>`: the mode the source recorded (GenericChoice `SetChosenMode$ True`);
    /// sourceChosenModeKnown is false when the facts were built without a source.
    bool sourceChosenModeKnown = false;
    QString sourceChosenMode;
    /// E3: Soulbond pair state. `paired`: the card has a recorded partner; `pairedWithSource`: that partner is the
    /// selector's source. Both stay false (the selectors answer Unknown) when no pair was recorded, since a pair made
    /// by hand is invisible to the server.
    bool paired = false;
    bool pairedWithSource = false;
    /// `ChosenCard`: the card is among the cards a ChooseCard link kept on the selector's source. chosenCardKnown is
    /// false when the facts were built without a source, which makes the property unanswerable.
    bool chosenCardKnown = false;
    bool isChosenCard = false;
    /// CHOSEN-STATE: the card's colours as full names ("White", "Blue", ...), from its script's `Color:` line or mana
    /// cost. colorsKnown is false when the server can't tell (no script, or something may change colours).
    bool colorsKnown = false;
    QStringList colors;
    /// FX-S4: `IsRemembered`: the card is among the objects an Effect remembered. rememberedKnown is false everywhere
    /// but when an Effect's own static is judged, which makes the property unanswerable.
    bool rememberedKnown = false;
    bool isRemembered = false;
    /// W22-8: `IsImprinted`: the card is among the cards imprinted on the selector's source. imprintedKnown is false
    /// when the facts were built without a source, which makes the property unanswerable.
    bool imprintedKnown = false;
    bool isImprinted = false;
    /// `ExiledWithSource`: the card is in exile because the selector's source put it there. exiledWithSourceKnown is
    /// false everywhere but when an Effect's remembered-card MayPlay grant is judged for a card now sitting in exile,
    /// which makes the property unanswerable.
    bool exiledWithSourceKnown = false;
    bool exiledWithSource = false;
    /// Counters on the card by Forge name (`P1P1`, `LORE`, upper case); only counters registered by name appear.
    QMap<QString, int> counters;
    /// Value of `X` for dynamic numeric selectors (`cmcLEX`, `powerGEX`), when supplied by the resolving spell.
    std::optional<int> xValue;
    bool countersKnown = false; ///< every counter on the card appears in counters (none unnamed)
    /// VALID-SELECTOR-EXT: `wasDealtDamageThisTurn`: damage is marked on the card (the server keeps no separate "was
    /// dealt damage" record; marked damage clears at cleanup and on a zone change, which is when Forge forgets it too).
    bool dealtDamageKnown = false;
    bool dealtDamage = false;
    /// `equipped`: an Equipment is attached to the card. equippedKnown is false when an attached card's types are
    /// unknown.
    bool equippedKnown = false;
    bool equipped = false;
    /// `enchanted`: an Aura is attached to the card. enchantedKnown is false when an attached card's types are unknown.
    bool enchantedKnown = false;
    bool enchanted = false;
    /// `Attached`: the card is attached to another permanent (an Equipment, Aura or Fortification that is on
    /// something).
    bool attachedKnown = false;
    bool attached = false;
    /// `AttachedTo <card type>`: the CURRENT types of the permanent this card is attached to (animated, type-changed or
    /// face-down hosts included). attachedToTypesKnown is false when the facts were not read from a card (anything
    /// built without factsOf) or the host's types can't be read, which makes the property unanswerable. A card attached
    /// to nothing, or to a player, is not covered: it answers No through `attached`.
    bool attachedToTypesKnown = false;
    QStringList attachedToTypes;
    bool attachedToChangeling = false; ///< the host is every creature type
    /// `IsMonstrous`: the creature has become monstrous. monstrousKnown is false for facts not read from a card.
    bool monstrousKnown = false;
    bool monstrous = false;
    /// THIS-TURN-ENTERED: `ThisTurnEntered` / `ThisTurnEnteredFrom_<Zone>`: the card entered the zone it is in during
    /// the current turn, and the zone it came from (`table`, `grave`, `hand`, `deck`, `rfg`, `stack`, `command`; empty
    /// when it did not move this turn). enteredKnown is false where the server's per-card record is not read.
    bool enteredKnown = false;
    /// `firstTurnControlled`: its controller has controlled it continuously since their most recent turn began (not
    /// summoning sick). controlledSinceTurnKnown is false where the server does not read that flag.
    bool controlledSinceTurnKnown = false;
    bool controlledSinceTurnStart = false;
    /// Q1b: `CastSaSource` / `CastSaSource$CardManaCost`: the card is the source of the resolving spell or ability
    /// (the plain form), or its mana cost is the source's (the `$CardManaCost` form). Each Known flag is set only where
    /// the caller could compare the card with the source; else the property is unanswerable.
    bool castSaSourceKnown = false;
    bool castSaSource = false;
    bool castSaSourceManaCostKnown = false;
    bool castSaSourceManaCost = false;
    /// ATTACKED-THIS-TURN: `attackedThisTurn`: the card was declared as an attacker this turn (read from
    /// TurnHistory::attackedPlayersBySource). attackedKnown is false where the history is not read.
    bool attackedKnown = false;
    bool attackedThisTurn = false;
    /// FACEDOWN-SELECTOR: `faceDown`: the card is face down (Server_Card::getFaceDown). faceDownKnown is false where
    /// the server doesn't read it.
    bool faceDownKnown = false;
    bool faceDown = false;
    /// J5d: `DrawnThisTurn`: the card was drawn this turn and has not changed zone since. drawnKnown is false where the
    /// server doesn't read the turn history (automation off).
    bool drawnKnown = false;
    bool drawnThisTurn = false;
    bool enteredThisTurn = false;
    QString enteredFromZone;
    /// `suspended`: the card is a suspended card: face up in exile with a time counter on it (how the server keeps
    /// suspend; a card that left exile is no longer suspended). Known from the card's zone and counters.
    bool suspendedKnown = false;
    bool suspended = false;
    /// `AdventureCard`: the card has an Adventure half (`AlternateMode: Adventure` in its script). adventureCardKnown
    /// is false when no script could be read (a token, a face-down card).
    bool adventureCardKnown = false;
    bool adventureCard = false;
    /// `ThisTurnEnteredYourHand`: the card entered the resolving player's hand this turn. Known only while it is in
    /// that hand: the turn history records moves by card and owner, not by the hand they went to.
    bool enteredYourHandKnown = false;
    bool enteredYourHand = false;
    /// `CrewedThisTurn`: the Vehicle was crewed this turn (a turn-epoch record on the card, cleared when it leaves the
    /// battlefield). crewedThisTurnKnown is false where the card's game is not read.
    bool crewedThisTurnKnown = false;
    bool crewedThisTurn = false;
    /// CARDFACTS-NAME-MANACOST: the card's name (`Count$Valid ...$DifferentCardNames`) and printed mana cost as written
    /// (`2 W U/B`, empty for a token or land; `Count$Devotion`). Each Known flag is false where the server can't say
    /// (a face-down card's name, a card without a script), which makes the count unanswerable.
    bool nameKnown = false;
    QString name;
    /// The card has no name at all (a face-down card, CR 708.2): it is `named` nothing and shares no name (CR 201.2).
    /// Set where nameKnown is false for that reason, so `namedX` answers No there rather than Unknown.
    bool nameless = false;
    bool manaCostKnown = false;
    QString manaCost;
    /// True when the card is a split/Room card away from the stack and battlefield, so it definitively has both
    /// halves' names (CR 709.4b / 709.5c).
    bool nameBothHalves = false;
    /// Reference card/zone name set for `sharesNameWith <ref>` / `doesNotShareNameWith <ref>`. `known` is true when
    /// every object in the reference set has a known name (or is nameless, CR 201.2, contributing nothing); false when
    /// the reference was not supplied or an entry's name could not be read.
    struct NameRef
    {
        bool known = false;
        QStringList names;
    };
    /// Reference card's types for `sharesCreatureTypeWith <ref>`.
    struct CreatureTypeRef
    {
        bool known = false;
        bool typesMutable = false;
        bool changeling = false;
        QStringList types;
    };
    /// Reference card's colours for `SharesColorWith <ref>` (full names, WUBRG order). `known` is true when every
    /// object of the reference set has known colours; an empty list is a colourless reference.
    struct ColorRef
    {
        bool known = false;
        QStringList colors;
    };
    NameRef sourceNameRef;               ///< bare / `Self`
    NameRef attachedHostNameRef;         ///< `Enchanted` / `Equipped`
    NameRef yourGraveyardNames;          ///< `YourGraveyard`
    NameRef graveyardNames;              ///< `Graveyard`
    NameRef battlefieldNames;            ///< `Battlefield`
    NameRef nonTokenNames;               ///< `NonToken` (nontoken permanents on the battlefield)
    NameRef otherYourBattlefieldNames;   ///< `OtherYourBattlefield` (other permanents you control)
    NameRef roomYouCtrlNames;            ///< `Room.YouCtrl` (unlocked door names of Rooms you control)
    NameRef chosenCardNames;             ///< `ChosenCard` (names of the cards a ChooseCard link kept on the source)
    NameRef imprintedNames;              ///< `Imprinted` (names of the cards imprinted on the source)
    CreatureTypeRef sourceTypeRef;       ///< bare / `Self`
    CreatureTypeRef attachedHostTypeRef; ///< `Enchanted` / `Equipped`
    /// `ChosenCard` / `Imprinted` for `sharesCreatureTypeWith`: the union over every such card (any shared subtype
    /// counts), so known is true only when every card's types are known.
    CreatureTypeRef chosenCardTypeRef;
    CreatureTypeRef imprintedTypeRef;
    /// `Targeted` / `TriggeredCard` for the shares-<Attr> tests: the card the effect targets, and the card that set the
    /// trigger off. Not known unless the caller that resolves the effect supplies it.
    NameRef targetedNames;
    NameRef triggeredCardNames;
    CreatureTypeRef targetedTypeRef;
    CreatureTypeRef triggeredCardTypeRef;
    /// Q1b: one reference set for the shares-<Attr> properties (`sharesCardTypeWith Remembered`, ...): the names
    /// and types of the cards the reference holds. Both stay unknown when the resolve did not supply it, so the
    /// property answers Unknown rather than matching everything.
    struct CardSetRef
    {
        NameRef names;
        CreatureTypeRef types;
    };
    CardSetRef rememberedRef;        ///< `Remembered` (cards an earlier link of this resolve remembered)
    CardSetRef sacrificedRef;        ///< `Sacrificed` (cards the ability's own cost sacrificed)
    CardSetRef exiledRef;            ///< `Exiled` (cards an earlier link of this resolve exiled)
    CardSetRef discardedRef;         ///< `Discarded` (cards the ability's own cost discarded)
    CardSetRef triggeredCardsRef;    ///< `TriggeredCards` (every object of the offered trigger)
    CardSetRef triggeredAttackerRef; ///< `TriggeredAttacker` / `TriggeredAttackerLKICopy`
    /// `SharesColorWith` references: bare / `Self`, `Enchanted` / `Equipped`, `ChosenCard`, `Imprinted`, `Targeted`
    /// and `TriggeredCard` / `TriggeredCardLKICopy`.
    ColorRef sourceColorRef;
    ColorRef attachedHostColorRef;
    ColorRef chosenCardColorRef;
    ColorRef imprintedColorRef;
    ColorRef targetedColorRef;
    ColorRef triggeredCardColorRef;
    /// `TriggeredCards`: the card is one of the batch cards of the ChangesZoneAll trigger being resolved. `known` is
    /// true only while such a trigger resolves; outside one the property is unanswerable, never "every card".
    bool triggeredCardsKnown = false;
    bool isTriggeredCardsMember = false;
    /// Q1b: `TriggeredCard` / `TriggeredAttacker` / `TriggeredNewCard` / `TriggeredTarget` as selector properties: the
    /// card is that object of the offered trigger being resolved. known is true only while that trigger's event
    /// supplied the object (a damage trigger that hit a player supplies no target card: it is known and matches no
    /// card); outside a trigger's resolve it is false, so the property is unanswerable rather than "every card".
    struct TriggerObjectRef
    {
        bool known = false;
        bool isObject = false;
    };
    TriggerObjectRef triggeredCardObject;     ///< `TriggeredCard`: the event's card
    TriggerObjectRef triggeredAttackerObject; ///< `TriggeredAttacker`: the attack or block trigger's attacker
    TriggerObjectRef triggeredNewCardObject;  ///< `TriggeredNewCard`: the event's card in the zone it moved to
    TriggerObjectRef triggeredTargetObject;   ///< `TriggeredTarget`: the permanent the event was aimed at
};

/// CHOSEN-STATE: a face's colours as full names in WUBRG order, from its `Colors:` line (`red`, `white,blue`) when it
/// has one, else from the coloured symbols of its mana cost (hybrid and Phyrexian symbols included). False when the
/// mana cost can't be read.
bool faceColors(const QString &colorsLine, const QString &manaCost, QStringList &out);

/// KW-DEVOID (CR 702.114): true when one of the keyword lines is `Devoid`, a characteristic-defining ability that
/// makes the card colourless in every zone. Callers drop the colours faceColors derived.
bool keywordsHaveDevoid(const QStringList &keywords);

enum class Match
{
    No,
    Yes,
    Unknown, ///< the answer depends on types the server does not know
};

/**
 * Forge's `Valid...` card expressions, the subset the server understands: comma-separated
 * alternatives of `Base[.prop+prop...]`, e.g. `Creature`, `Artifact,Enchantment`,
 * `Permanent.nonLand+OppCtrl`. Numeric tests (powerGE3, toughnessLE2, cmcGE4), withFlying style keyword tests,
 * attacking, blocking, nonToken and IsCommander / IsNotCommander are understood. Anything else (colors, X) makes the
 * selector unsupported, and the ability stays manual.
 */
class ValidSelector
{
public:
    /// @p allowY also accepts `powerLTY`-style tests (CANT-BLOCK-BY); other X readers compute SVar X only.
    /// @p allowCombatRefs accepts `blockingSource`, `blockedBySource`, `blockedBySourceLKI`,
    /// `blockingTriggeredAttacker`, `blockedThisTurn` and the `*Remembered` combat forms: only a caller whose facts
    /// come from a board that fills them (serverrules::fillCombatRelations) and that refuses an Unknown answer may pass
    /// it; everywhere else they stay unsupported, so the ability is reported manual.
    /// @p allowNamedVar also accepts a stat test against any SVar name (`cmcLEFoo`); xVar then names that SVar. Only a
    /// caller that evaluates xVar (not a hardcoded `X`) may pass it.
    /// @p allowSpellBase accepts the `Spell` base (a card spell on the stack): only a caller whose facts are built for
    /// an object that is on the stack when judged may pass it (the target of a link's `ConditionPresent$` gate, which
    /// is planned before any link moves it); a cost-modifier or static caller's card may still be in hand.
    static ValidSelector parse(const QString &text,
                               bool allowX = false,
                               bool allowY = false,
                               bool allowCombatRefs = false,
                               bool allowNamedVar = false,
                               bool allowSpellBase = false);

    /// Unsupported parts of @p text for a caller that evaluates xVar as an SVar of @p svars (X or any named SVar the
    /// count parser reads). A stat test against an SVar that is missing or unreadable is reported as unsupported.
    /// @p allowCombatRefs as in parse().
    static QStringList
    unsupportedWithSVars(const QString &text, const QMap<QString, QString> *svars, bool allowCombatRefs = false);

    /// A selector that names players rather than cards: a bare `You`, `Player` or `Opponent` (Forge's Affected$ of a
    /// static that changes what a player may do). Anything with properties, or any other word, is None.
    enum class PlayerWord
    {
        None,
        You,
        Player,
        Opponent,
    };
    static PlayerWord parsePlayerWord(const QString &text);

    [[nodiscard]] bool isSupported() const
    {
        return unsupported.isEmpty();
    }
    /// True when the selector uses an `X` numeric comparison (`cmcLEX`, `powerGEX`, ...).
    [[nodiscard]] bool usesX() const
    {
        return hasX;
    }
    /// CANT-BLOCK-BY: the SVar a dynamic numeric test names ("X", "Y" or, with allowNamedVar, any SVar; empty without
    /// one).
    QString xVar;
    /// Parts the server can't evaluate, e.g. `cmcLE3`.
    QStringList unsupported;
    /// The selector text as parsed (GAP-LOG: names the selector when matches() answers Unknown).
    QString source;
    /// The selector reads the defending player (`DefenderCtrl`), so it can only be answered per attack.
    [[nodiscard]] bool usesDefender() const
    {
        return source.contains(QLatin1String("DefenderCtrl"));
    }

    [[nodiscard]] Match matches(const CardFacts &card) const;

    /// KEYWORD-FACTS: the keyword names the selector tests with `withX` / `withoutX` (each once).
    [[nodiscard]] QStringList keywordsRead() const;

    /// J5e: a property that holds for a player as it does for any card of the other kind (`!Dinosaur`, `nonCreature`,
    /// `!EnchantedBy`): the one `Any.<props>` of a `ValidTgts$` may keep the players for.
    [[nodiscard]] static bool isPlayerNeutralProp(const QString &prop);

    /// VALID-TAIL: the value of `X` for `cmcLEX` style tests, worked out by the resolver from the ability's SVar. Used
    /// when the card's own facts carry no xValue; without either, an X test answers Unknown.
    void bindX(int value)
    {
        boundX = value;
    }

private:
    struct Term
    {
        QString base;
        QStringList props;
    };
    QList<Term> alternatives;
    bool hasX = false;
    std::optional<int> boundX;

    static Match matchTerm(const Term &term, const CardFacts &card, const std::optional<int> &boundX);
};

} // namespace rules

#endif
