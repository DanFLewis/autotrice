#ifndef SERVER_RULES_SUPPORT_H
#define SERVER_RULES_SUPPORT_H

#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <libcockatrice/rules/count_expr.h>
#include <libcockatrice/rules/mana_ability.h>
#include <libcockatrice/rules/trigger_spec.h>
#include <libcockatrice/rules/trigger_spellcast.h>
#include <libcockatrice/rules/valid_selector.h>
#include <memory>
#include <optional>

class GameEventStorage;
class CombatState;
class Server_Card;
class Server_Game;
class Server_Player;

namespace rules
{
class CardScriptLibrary;
struct CardFace;
struct CardScript;
struct StaticCondition;
struct TurnHistory;
} // namespace rules

/**
 * Helpers shared by the server's card automation (server_card_effects.cpp, server_pt_statics.cpp):
 * the adapter between Server_Card and the rules library.
 */
namespace serverrules
{

/// Players still in the game: everyone who has not conceded.
QList<Server_Player *> livePlayers(Server_Game *game);

/// PHASING: false for a phased-out permanent, which the rules treat as though it does not exist. True for every other
/// card, in any zone. Automation code tests this on a card it reaches by an arrow, a stored id or a pointer, and
/// enumerates the battlefield through permanentsOf.
bool exists(const Server_Card *card);

/// E5: the creature @p card is soulbond-paired with, or nullptr. A recorded pair still counts only while both are
/// creatures on the same player's battlefield (CR 702.95e: the pair ends when either leaves, changes controller or
/// stops being a creature). A partner whose creature-ness can't be told keeps the pair.
Server_Card *livePartnerOf(const rules::CardScriptLibrary &library, const Server_Card *card);

/// PHASING: the permanents on @p player's battlefield that exist (phased-out ones left out).
QList<Server_Card *> permanentsOf(const Server_Player *player);

/// PHASING: every card physically on @p player's battlefield, phased out or not. For protocol and manual-play code.
QList<Server_Card *> tableCardsOf(const Server_Player *player);

/// ZONE-SET: the `AffectedZone$` word of a protocol zone name (table -> Battlefield, grave -> Graveyard, ...), or empty
/// for a zone no Continuous line names (sideboard).
QString affectedZoneWordOf(const QString &zoneName);

/// A script and the index of the face of it that a card is showing; face is -1 when that is ambiguous.
struct FaceChoice
{
    std::shared_ptr<const rules::CardScript> script;
    int face = -1;
    explicit operator bool() const
    {
        return script != nullptr && face >= 0;
    }
};

/// Which face of the card's script it is: @p faceName if it names one of the script's faces, else the card's
/// active face, else the face its own name is, else the front face of a card that is not split. A split card
/// named "A // B" with no usable face name is ambiguous (face -1). With no script, no script at all.
FaceChoice chooseFace(const rules::CardScriptLibrary &library, const Server_Card *card, const QString &faceName = {});

/// The card's printed script face (ignoring Layer 6 ability removal), or nullptr for cards without one (most tokens)
/// or an unpicked half of a split card. Serves layers 2-5 (including Changeling/Devoid), the removal check itself,
/// Layer 1 copy sources, off-battlefield zones, and abilities already on the stack.
const rules::CardFace *printedFaceOf(const rules::CardScriptLibrary &library, const Server_Card *card);

/// The card's effective script face: for a face-up battlefield permanent that lost all abilities (`RemoveAllAbilities$
/// True`), returns an ability-stripped copy of `printedFaceOf` (keywords, abilities, triggers, statics, replacements
/// cleared; types, cost, P/T and SVars kept).
const rules::CardFace *faceOf(const rules::CardScriptLibrary &library, const Server_Card *card);

/// The script of a split card that is away from the stack and the battlefield and has no half picked, whose
/// characteristics are both halves combined (709.4); else nullptr.
std::shared_ptr<const rules::CardScript> splitAwayFromStack(const rules::CardScriptLibrary &library,
                                                            const Server_Card *card);

/// Types that plain `AddType$` statics of face-up permanents give @p card (MANA-S7), e.g. a land type. A line with
/// `AffectedZone$ All` (or a list naming the card's zone) also applies off the battlefield; battlefield-only lines
/// give nothing there. Empty for statics the server cannot read in full (those leave type tests unknown, see
/// anyTypeChangingStatic).
QStringList grantedTypesOf(const rules::CardScriptLibrary &library, const Server_Card *card);

/// One type grant that applies to a card: its types, and what it removes first: the land subtypes
/// (`RemoveLandTypes$ True`, Blood Moon, "enchanted land is an Island") or the types of a rules::TypeRemoval.
struct TypeGrantStep
{
    QStringList types;
    bool removesLand = false;
    rules::TypeRemoval removal;
    /// CONT-GRANTS-4: `AddAllCreatureTypes$ True`: the card is every creature type while it is a creature.
    bool allCreatureTypes = false;
};

/// The grants that apply to @p card, in layer order: the order of the sources on the battlefield (the server keeps no
/// timestamps, so players in seat order, then each table in entry order). The flat list grantedTypesOf reads. A line
/// applies only in the zones its `AffectedZone$` names, so an `All` grant also changes a card in a graveyard, hand,
/// library or on the stack.
QList<TypeGrantStep> typeGrantsOf(const rules::CardScriptLibrary &library, const Server_Card *card);

/// Layers @p steps over @p types in order: a removing step clears the land subtypes (also earlier grants') before
/// adding its own, an additive one just adds. @p losesAbilities is set when a removing step sets a basic land type
/// (CR 305.7): the land's own rules-text abilities go and the intrinsic ones of the new type stand.
void applyTypeGrants(QStringList &types, const QList<TypeGrantStep> &steps, bool *losesAbilities = nullptr);

/// The changeling flag after @p steps over @p types, in layer order: a grant of every creature type sets it, a later
/// removal of the creature types clears it (CR 613.7), and it holds only while the card is a creature or Kindred
/// (CR 205.3m). @p changeling is the flag from the printed keywords.
bool changelingAfter(const QStringList &types, bool changeling, const QList<TypeGrantStep> &steps);

/// True when a removing grant makes @p card a basic land type (it loses its printed abilities and triggers).
bool losesIntrinsicAbilities(const rules::CardScriptLibrary &library, const Server_Card *card);

/// A plain type grant, reading `RemoveLandTypes$ True` beside `AddType$` (Blood Moon, Conversion, "enchanted land is
/// an Island") as part of it: @p removesLandTypes says the land subtypes go before the grant's types are added.
/// `removal` holds the RemoveType, RemoveCardTypes, RemoveCreatureTypes and RemoveArtifactTypes keys; any other Remove
/// key (RemoveAllAbilities ...) leaves the grant unsupported.
rules::TypeGrant
typeGrantOf(const rules::ScriptAbility &ability, const QMap<QString, QString> &svars, bool *removesLandTypes = nullptr);
rules::TypeGrant
typeGrantOf(const rules::CardFace &face, const rules::ScriptAbility &ability, bool *removesLandTypes = nullptr);

/// E3: names the card an effect targets and/or the card that set a trigger off, for the duration of a resolve, so
/// `sharesNameWith Targeted|TriggeredCard` (and the creature/card type forms) read them in factsOf. Without a scope the
/// references stay unknown. A null card with the matching `has` flag set means "none": nothing shares with nothing.
/// Q1b adds the resolve's memory: the cards an earlier link remembered or exiled and the facts of the cards its cost
/// sacrificed or discarded, so `shares...With Remembered|Exiled|Sacrificed|Discarded` read them too.
class RefCardsScope
{
public:
    RefCardsScope(const Server_Card *targetedCard,
                  bool hasTargeted,
                  const Server_Card *triggeredCard,
                  bool hasTriggered,
                  const QList<Server_Card *> *rememberedCards = nullptr,
                  const QList<rules::CardFacts> *sacrificedFacts = nullptr,
                  const QList<rules::CardFacts> *discardedFacts = nullptr,
                  const QList<Server_Card *> *exiledCards = nullptr);
    ~RefCardsScope();
    RefCardsScope(const RefCardsScope &) = delete;
    RefCardsScope &operator=(const RefCardsScope &) = delete;
    static const RefCardsScope *current();

    const Server_Card *targeted;
    const Server_Card *triggered;
    bool targetedSet;
    bool triggeredSet;
    /// The resolve's live memory lists; a pointer stays valid while the resolve runs and its list grows.
    const QList<Server_Card *> *rememberedCards = nullptr;
    const QList<rules::CardFacts> *sacrificedFacts = nullptr;
    const QList<rules::CardFacts> *discardedFacts = nullptr;
    const QList<Server_Card *> *exiledCards = nullptr;

private:
    const RefCardsScope *previous;
};

/// Q1b: the offered trigger's objects for the selector properties `TriggeredCard`, `TriggeredAttacker`,
/// `TriggeredNewCard` and `TriggeredTarget`, for the duration of that trigger's resolve (and its target query).
/// The server opens it around an offer's resolve; buildFacts then marks every candidate card that is one of them
/// (the BoardView's facts too), and the turn history overlays them on its stored move snapshots.
/// A null object with its known flag set means the event had none of that kind (a damage trigger that hit a player
/// has no target card), which answers No; a null object that is not known leaves the property unanswerable.
/// Like RefCardsScope it is thread-local and nests (the innermost resolve wins).
class TriggeredObjectsScope
{
public:
    TriggeredObjectsScope(const Server_Card *triggeredCard,
                          const Server_Card *triggeredAttacker,
                          const Server_Card *triggeredNewCard,
                          const Server_Card *triggeredTarget,
                          bool triggeredTargetKnown,
                          const QList<Server_Card *> &triggeredCards = {},
                          bool triggeredCardsKnown = false,
                          std::optional<int> xValue = std::nullopt);
    ~TriggeredObjectsScope();
    TriggeredObjectsScope(const TriggeredObjectsScope &) = delete;
    TriggeredObjectsScope &operator=(const TriggeredObjectsScope &) = delete;
    static const TriggeredObjectsScope *current();

    const Server_Card *triggeredCard = nullptr;
    const Server_Card *triggeredAttacker = nullptr;
    const Server_Card *triggeredNewCard = nullptr;
    const Server_Card *triggeredTarget = nullptr;
    bool triggeredTargetKnown = false;
    /// `TriggeredCards`: the batch cards of a ChangesZoneAll trigger (`Defined$ TriggeredCards`), so a ValidCard$
    /// selector can tell whether it is judging one of them. The event's batch (ChangesZoneAll and kin) is every
    /// card the trigger is about together.
    QList<const Server_Card *> triggeredCards;
    bool triggeredCardsKnown = false;
    /// The trigger's count value (Forge's X: the amount of a life/damage/counter event, the batch size), read by
    /// `cmcEQX`-style tests in selectors the resolve evaluates.
    std::optional<int> xValue;
    /// Q1b: the shares-<Attr> reference sets, the same for every judged card of this resolve. factsOf builds them
    /// on first use (mutable: the scope is read through a const pointer).
    mutable bool refsBuilt = false;
    mutable rules::CardFacts::CardSetRef triggeredCardRefCache;
    mutable rules::CardFacts::CardSetRef triggeredAttackerRefCache;
    mutable rules::CardFacts::CardSetRef triggeredCardsRefCache;

private:
    const TriggeredObjectsScope *previous;
};

/// What selectors need to know about @p card. @p isSource marks the card whose effect is being
/// evaluated and @p sourceAttachedTo that the source is attached to @p card. With @p source, the type and colour
/// that card chose (ChooseType / ChooseColor) are in the facts for `ChosenType` selectors.
rules::CardFacts factsOf(const rules::CardScriptLibrary &library,
                         const Server_Card *card,
                         bool youControl,
                         bool isSource = false,
                         bool sourceAttachedTo = false,
                         const Server_Card *source = nullptr,
                         bool needKeywords = true);

/// The cards imprinted on @p source as count facts (`Imprinted$Amount`, `Imprinted$CardManaCost`, ...), owned
/// relative to @p viewer. Empty when nothing is imprinted; a face-down card keeps its hidden values unknown.
QList<rules::CardFacts>
imprintedFacts(const rules::CardScriptLibrary &library, const Server_Card *source, const Server_Player *viewer);

/// COMBAT-SELECTOR-PROPS: fills `blockingSource`, `blockedBySource` (from @p source) and `blockingTriggeredAttacker`
/// (from @p triggerAttacker, the attacker of an offered attack or block trigger) on the facts of battlefield card
/// @p card. Each stays unknown unless its reference is a permanent on a battlefield, has a combat entry (the attacker)
/// and the blocks are settled. @p remembered (the cards an Effect remembered) fills `blockingRemembered`,
/// `blockedRemembered` and `blockedByRemembered`; `blockedThisTurn` reads the current combat. Only boards built for
/// ValidSelector::parse(..., allowCombatRefs) call it.
void fillCombatRelations(rules::CardFacts &facts,
                         const Server_Card *card,
                         const Server_Card *source,
                         const Server_Card *triggerAttacker,
                         const CombatState &combat,
                         const Server_Player *you = nullptr,
                         const QList<Server_Card *> *remembered = nullptr);

/// What a `Mode$ SpellCast` trigger sees of @p card just cast: factsOf plus its colours (the script's `Colors:` line,
/// else those of its mana cost; a `Colors:colorless` card has none). Colours are unknown for a card with no script.
rules::SpellFacts spellFactsOf(const rules::CardScriptLibrary &library, const Server_Card *card, bool youControl);

/// The card's printed P/T as integers: the script's for a card with one, otherwise the P/T the client
/// supplied when the card entered. False for a script P/T like `*` or a card with no integer base.
/// ETB-CLONE-MODS: lets a copy's set power / toughness replace the copied values in @p power / @p toughness.
void applyCopyPt(const Server_Card *card, int &power, int &toughness);
bool basePtOf(const rules::CardScriptLibrary &library, const Server_Card *card, int &power, int &toughness);

/// Fills every player's public numbers and whether @p controller is the monarch into @p board.
void fillPlayerNumbers(rules::BoardView &board, const QList<Server_Player *> &players, const Server_Player *controller);

/// The times @p player has cast their commanders from the command zone (each cast adds one step of commander tax);
/// unset when a tax counter was deleted by hand.
std::optional<int> commanderCastCount(const Server_Player *player);

/// What counts and conditions can see from @p source's side of the table: the battlefield, graveyards and
/// hand sizes. Face-down permanents carry no types.
rules::BoardView buildBoard(const QList<Server_Player *> &players,
                            const rules::CardScriptLibrary &library,
                            const Server_Player *controller,
                            const Server_Card *source,
                            bool typesMutable);

/// Same as buildBoard(), returning a shared pointer reused from the active BoardEvalCache when available.
/// When @p includeKeywords is false, battlefield facts carry printed keywords only (useful for gates that never
/// inspect keywords).
std::shared_ptr<const rules::BoardView> buildBoardShared(const QList<Server_Player *> &players,
                                                         const rules::CardScriptLibrary &library,
                                                         const Server_Player *controller,
                                                         const Server_Card *source,
                                                         bool typesMutable,
                                                         bool includeKeywords = true);

/// The game's turn history as selectors see it: the game's own history, or while a trigger resolves a shallow copy
/// carrying that trigger's objects (`TriggeredCard` and kin) for the stored move snapshots. Null when the game keeps
/// no history.
std::shared_ptr<const rules::TurnHistory> turnHistoryFor(Server_Game *game);

/// Whether measuring @p condition can depend on the specific source permanent (vs only its controller and the board).
bool conditionNeedsSource(const rules::StaticCondition &condition, const QMap<QString, QString> &svars);

/// Whether measuring @p condition can read keyword facts on battlefield permanents.
bool conditionReadsKeywords(const rules::StaticCondition &condition, const QMap<QString, QString> &svars);

/// A trigger's intervening-if gate (spec.gate: `CheckSVar$`, `IsPresent$`, `Condition$`) measured from @p controller's
/// side of the table now. Yes when the trigger has no gate. Unknown when something it reads can't be known; the caller
/// then still offers or resolves.
rules::Match phaseGateHolds(Server_Game *game,
                            const rules::CardScriptLibrary &library,
                            const rules::TriggerSpec &spec,
                            const rules::CardFace &face,
                            const Server_Player *controller,
                            const Server_Card *source);

/// True while a Layer 4/5 type or colour walk is judging a selector (printed types/keywords only).
bool isGrantingTypes();

/// True when any face-up permanent has a static that adds, removes or sets types. Then no type test
/// on a battlefield card can be trusted.
bool anyTypeChangingStatic(const QList<Server_Player *> &players, const rules::CardScriptLibrary &library);

/// CR 702.131: number of permanents @p player controls (live battlefield cards excluding phased-out and ability
/// tokens).
int countControlledPermanents(const Server_Player *player);

/// CR 702.131b: grants the city's blessing to any live player controlling 10+ permanents and a face-up Ascend
/// permanent.
void checkPermanentAscend(Server_Game *game, const rules::CardScriptLibrary &library, GameEventStorage &ges);

} // namespace serverrules

#endif
