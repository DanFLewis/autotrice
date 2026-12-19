#include "server_rules_support.h"

#include "server_card.h"
#include "server_cardzone.h"
#include "server_combat.h"
#include "server_counter.h"
#include "server_effect_statics.h"
#include "server_eval_cache.h"
#include "server_game.h"
#include "server_granted_abilities.h"
#include "server_keyword_statics.h"
#include "server_lost_abilities.h"
#include "server_player.h"

#include <QHash>
#include <QSet>
#include <algorithm>
#include <libcockatrice/protocol/pb/command_set_designation.pb.h>
#include <libcockatrice/rules/animate_spec.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/card_script_library.h>
#include <libcockatrice/rules/cost.h>
#include <libcockatrice/rules/flow_spec.h>
#include <libcockatrice/rules/keyword_grant.h>
#include <libcockatrice/rules/lose_abilities.h>
#include <libcockatrice/rules/mana_ability.h>
#include <libcockatrice/rules/parsed_specs.h>
#include <libcockatrice/rules/pt_static.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/trigger_self_state.h>
#include <libcockatrice/utility/zone_names.h>
#include <map>
#include <unordered_map>

namespace serverrules
{

bool exists(const Server_Card *card)
{
    return card && !card->getPhasedOut();
}

QString affectedZoneWordOf(const QString &zoneName)
{
    if (zoneName == QLatin1String(ZoneNames::TABLE)) {
        return QStringLiteral("Battlefield");
    }
    if (zoneName == QLatin1String(ZoneNames::STACK)) {
        return QStringLiteral("Stack");
    }
    if (zoneName == QLatin1String(ZoneNames::GRAVE)) {
        return QStringLiteral("Graveyard");
    }
    if (zoneName == QLatin1String(ZoneNames::DECK)) {
        return QStringLiteral("Library");
    }
    if (zoneName == QLatin1String(ZoneNames::HAND)) {
        return QStringLiteral("Hand");
    }
    if (zoneName == QLatin1String(ZoneNames::EXILE)) {
        return QStringLiteral("Exile");
    }
    if (zoneName == QLatin1String(ZoneNames::COMMAND)) {
        return QStringLiteral("Command");
    }
    return {}; // a sideboard and anything else no Continuous line names
}

QList<Server_Card *> permanentsOf(const Server_Player *player)
{
    QList<Server_Card *> out;
    for (Server_Card *card : tableCardsOf(player)) {
        if (exists(card)) {
            out.append(card);
        }
    }
    return out;
}

QList<Server_Card *> tableCardsOf(const Server_Player *player)
{
    const Server_CardZone *table = player ? player->getZones().value(ZoneNames::TABLE, nullptr) : nullptr;
    return table ? table->getCards() : QList<Server_Card *>();
}

QList<Server_Player *> livePlayers(Server_Game *game)
{
    if (BoardEvalCache *cache = activeEvalCache(game)) {
        if (!cache->players) {
            QList<Server_Player *> players;
            for (Server_AbstractPlayer *p : game->getPlayers()) {
                auto *player = dynamic_cast<Server_Player *>(p);
                if (player && !player->getConceded()) {
                    players.append(player);
                }
            }
            cache->players = std::move(players);
        }
        return *cache->players;
    }
    QList<Server_Player *> players;
    for (Server_AbstractPlayer *p : game->getPlayers()) {
        auto *player = dynamic_cast<Server_Player *>(p);
        if (player && !player->getConceded()) {
            players.append(player);
        }
    }
    return players;
}

FaceChoice chooseFace(const rules::CardScriptLibrary &library, const Server_Card *card, const QString &faceName)
{
    BoardEvalCache *cache = faceName.isEmpty() ? activeEvalCache(library, card) : nullptr;
    if (cache) {
        if (const auto it = cache->defaultFaceChoices.constFind(card); it != cache->defaultFaceChoices.cend()) {
            return *it;
        }
    }
    auto store = [cache, card](FaceChoice choice) {
        if (cache) {
            cache->defaultFaceChoices.insert(card, choice);
        }
        return choice;
    };

    // A token made from a script (cockatrice-commander#1199: "Treasure Token") is no cardsfolder card, so its own
    // script is its only source of abilities, as in printedFace(). RING-VENTURE: a dungeon room's trigger is named
    // after the dungeon, also a token script.
    if (!card->getTokenScript().isEmpty()) {
        if (auto script = library.findToken(card->getTokenScript())) {
            return store({script, 0});
        }
    }
    const auto lookup = library.find(card->getName());
    if (!lookup) {
        return store({});
    }
    // The names are client-supplied: only one that is a face of this very script counts.
    for (const QString &name : {faceName, card->getActiveFace()}) {
        if (!name.isEmpty()) {
            if (const int index = lookup.script->faceIndex(name); index >= 0) {
                // A land is played, never cast: on the stack a land face is a stale or wrong face, so the spell is
                // the card's front face (a modal card's land back must not make the spell resolve as a permanent).
                const Server_CardZone *zone = card->getZone();
                if (zone && zone->getName() == ZoneNames::STACK &&
                    lookup.script->faces[index].types.split(' ').contains("Land") && lookup.script->faces.size() > 1) {
                    continue;
                }
                return store({lookup.script, index});
            }
        }
    }
    return store({lookup.script, lookup.face});
}

namespace
{

/// GainThisAbility$: @p copied with the host's activated ability line added ("except it has this ability"). One face
/// per (copied face, line), kept so the pointer stays valid like the library's own faces. The key is the library
/// face's address; the check below (name, ability count, svars) catches a face reloaded at the same address with
/// other contents, and then the entry is rebuilt in place (std::map nodes are stable, so the address a caller holds
/// stays valid and now reads the fresh face). A stale hit needs a reload that keeps name, ability count and svars
/// identical.
const rules::CardFace *withGrantedAbility(const rules::CardFace *copied, const QString &line)
{
    static thread_local std::map<std::pair<const rules::CardFace *, QString>, rules::CardFace> cache;
    // @p line holds one granted item per line: an ability (`AB$ ...`), a trigger (`T:Mode$ ...`) or an SVar
    // (`SVar:<name>:<text>`, Clone's AddSVars$ for the triggered form of GainThisAbility$).
    const QStringList items = line.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    int abilityCount = 0;
    int triggerCount = 0;
    for (const QString &item : items) {
        if (item.startsWith(QLatin1String("T:"))) {
            ++triggerCount;
        } else if (!item.startsWith(QLatin1String("SVar:"))) {
            ++abilityCount;
        }
    }
    const auto key = std::make_pair(copied, line);
    const auto it = cache.find(key);
    if (it != cache.end() && it->second.name == copied->name &&
        it->second.abilities.size() == copied->abilities.size() + abilityCount &&
        it->second.triggers.size() == copied->triggers.size() + triggerCount &&
        it->second.svars.size() >= copied->svars.size()) {
        return &it->second;
    }
    rules::CardFace merged = *copied;
    for (const QString &item : items) {
        if (item.startsWith(QLatin1String("T:"))) {
            merged.triggers.append(rules::ScriptAbility::parse(item.mid(2)));
        } else if (item.startsWith(QLatin1String("SVar:"))) {
            const int colon = item.indexOf(QLatin1Char(':'), 5);
            if (colon > 5) {
                merged.svars.insert(item.mid(5, colon - 5), item.mid(colon + 1));
            }
        } else {
            merged.abilities.append(rules::ScriptAbility::parse(item));
        }
    }
    merged.specCache.parsed.reset();
    merged.specCache.support.reset();
    return &(cache.insert_or_assign(key, std::move(merged)).first->second);
}

} // namespace

const rules::CardFace *printedFaceOf(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    if (!card || card->isOfferedTrigger()) {
        return nullptr; // an offer is a prompt, not a permanent: statics and selectors never count it
    }
    BoardEvalCache *cache = activeEvalCache(library, card);
    if (cache) {
        if (const auto it = cache->printedFaces.constFind(card); it != cache->printedFaces.cend()) {
            return *it;
        }
    }
    auto store = [cache, card](const rules::CardFace *face) {
        if (cache) {
            cache->printedFaces.insert(card, face);
        }
        return face;
    };

    if (!card->getTokenScript().isEmpty()) {
        const auto token = library.findToken(card->getTokenScript());
        return store(token ? &token->faces[0] : nullptr);
    }
    if (!card->getCopyOf().isEmpty()) {
        // COPY-S1b: a copy has the copied card's characteristics. A copied card with no script leaves it unknown; the
        // printed face of a Clone is never read in its place.
        const auto lookup = library.find(card->getCopyOf());
        if (!lookup) {
            return store(nullptr);
        }
        const rules::CardFace *copied = &lookup.script->faces[lookup.face];
        const QString &granted = card->getCopyMods().grantedAbility;
        return store(granted.isEmpty() ? copied : withGrantedAbility(copied, granted));
    }
    if (!card->getManualTypes().isEmpty()) {
        return store(nullptr); // manual token with explicit/agreed types, never falls through to a cardsfolder card
    }
    const FaceChoice choice = chooseFace(library, card);
    return store(choice ? &choice.script->faces[choice.face] : nullptr);
}

namespace
{

const rules::CardFace *strippedFaceFor(const rules::CardFace *printed)
{
    static thread_local std::unordered_map<const rules::CardFace *, rules::CardFace> cache;
    auto it = cache.find(printed);
    if (it == cache.end()) {
        rules::CardFace stripped = *printed;
        stripped.keywords.clear();
        stripped.abilities.clear();
        stripped.triggers.clear();
        stripped.statics.clear();
        stripped.replacements.clear();
        it = cache.emplace(printed, std::move(stripped)).first;
    } else {
        rules::CardFace &cached = it->second;
        if (cached.name != printed->name || cached.manaCost != printed->manaCost || cached.types != printed->types ||
            cached.pt != printed->pt || cached.loyalty != printed->loyalty || cached.colors != printed->colors ||
            cached.oracle != printed->oracle || cached.copyFaceFrom != printed->copyFaceFrom ||
            cached.svars != printed->svars || cached.unknownKeys != printed->unknownKeys ||
            cached.prepareSpell != printed->prepareSpell) {
            cached = *printed;
            cached.keywords.clear();
            cached.abilities.clear();
            cached.triggers.clear();
            cached.statics.clear();
            cached.replacements.clear();
            cached.specCache.parsed.reset();
            cached.specCache.support.reset();
        }
    }
    return &it->second;
}

bool hasReadableStrippedCda(const rules::CardFace &printed)
{
    bool anyReadable = false;
    for (const rules::ScriptAbility &ability : printed.statics) {
        const rules::PtStatic pt = rules::cachedPtStatic(printed, ability);
        if (pt.kind == rules::PtStatic::Cda) {
            anyReadable = true;
        } else if (pt.kind != rules::PtStatic::None && pt.defining) {
            return false; // an unreadable defining static keeps the card manual
        }
    }
    return anyReadable;
}

} // namespace

const rules::CardFace *faceOf(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    const rules::CardFace *printed = printedFaceOf(library, card);
    if (!printed || card->getFaceDown()) {
        return printed;
    }
    const Server_CardZone *zone = card->getZone();
    if (!zone || zone->getName() != ZoneNames::TABLE || !zone->getPlayer() || !exists(card)) {
        return printed;
    }
    Server_Game *game = zone->getPlayer()->getGame();
    if (!game || !game->getAutomateCardEffects()) {
        return printed;
    }
    if (abilityLossOf(game, library, card).kind == AbilityLossKind::Lost) {
        return strippedFaceFor(printed);
    }
    return printed;
}

std::shared_ptr<const rules::CardScript> splitAwayFromStack(const rules::CardScriptLibrary &library,
                                                            const Server_Card *card)
{
    if (card->isOfferedTrigger() || !card->getTokenScript().isEmpty() || !card->getCopyOf().isEmpty()) {
        return nullptr;
    }
    const Server_CardZone *zone = card->getZone();
    if (!zone || zone->getName() == ZoneNames::STACK || zone->getName() == ZoneNames::TABLE) {
        return nullptr; // on the stack one half is cast; a Room on the battlefield has its own rules
    }
    const auto lookup = library.find(card->getName());
    return lookup && lookup.face < 0 && lookup.script->isSplit() ? lookup.script : nullptr;
}

namespace
{
thread_local bool grantingTypes = false; ///< a grant's own selector is being matched: it sees printed types only

/// Creature types belong to creatures and Kindred cards (CR 205.3m).
bool hasCreatureTypes(const QStringList &types)
{
    return types.contains(QLatin1String("Creature")) || types.contains(QLatin1String("Kindred")) ||
           types.contains(QLatin1String("Tribal"));
}

/// The grants over @p facts: the types, and Changeling, which a grant of every creature type gives and a removal of
/// the creature types ends.
void applyTypeGrantsTo(rules::CardFacts &facts, const QList<TypeGrantStep> &steps)
{
    applyTypeGrants(facts.types, steps);
    facts.changeling = changelingAfter(facts.types, facts.changeling, steps);
}
} // namespace

bool changelingAfter(const QStringList &types, bool changeling, const QList<TypeGrantStep> &steps)
{
    bool everyCreatureType = false;
    for (const TypeGrantStep &step : steps) {
        if (step.allCreatureTypes) {
            everyCreatureType = true;
        }
        if (step.removal.creatureTypes || (step.removal.touchesCardTypes() && !hasCreatureTypes(types))) {
            changeling = false;
            everyCreatureType = false;
        }
    }
    // A permanent that is no creature has no creature types at all (CR 205.3m), so the grant gives nothing.
    if (everyCreatureType && hasCreatureTypes(types)) {
        changeling = true;
    }
    return changeling;
}

rules::TypeGrant
typeGrantOf(const rules::ScriptAbility &ability, const QMap<QString, QString> &svars, bool *removesLandTypes)
{
    rules::TypeGrant grant = rules::TypeGrant::parse(ability, svars);
    bool remove = false;
    if (grant.present && rules::TypeGrant::removesLandTypesOf(ability) &&
        grant.unsupported.contains(QStringLiteral("param:RemoveLandTypes"))) {
        grant.unsupported.removeAll(QStringLiteral("param:RemoveLandTypes"));
        remove = true;
    }
    if (removesLandTypes) {
        *removesLandTypes = remove && grant.supported();
    }
    return grant;
}

rules::TypeGrant typeGrantOf(const rules::CardFace &face, const rules::ScriptAbility &ability, bool *removesLandTypes)
{
    rules::TypeGrant grant = rules::cachedTypeGrant(face, ability);
    bool remove = false;
    if (grant.present && rules::TypeGrant::removesLandTypesOf(ability) &&
        grant.unsupported.contains(QStringLiteral("param:RemoveLandTypes"))) {
        grant.unsupported.removeAll(QStringLiteral("param:RemoveLandTypes"));
        remove = true;
    }
    if (removesLandTypes) {
        *removesLandTypes = remove && grant.supported();
    }
    return grant;
}

void applyTypeGrants(QStringList &types, const QList<TypeGrantStep> &steps, bool *losesAbilities)
{
    static const QStringList basicTypes = {QStringLiteral("Plains"), QStringLiteral("Island"), QStringLiteral("Swamp"),
                                           QStringLiteral("Mountain"), QStringLiteral("Forest")};
    if (losesAbilities) {
        *losesAbilities = false;
    }
    // subtypeOwner knows no planeswalker types: on a planeswalker that is no creature, the subtypes it takes for
    // creature types are those (Kaito). Read before any step changes the card types.
    QStringList planeswalkerTypes;
    if (types.contains(QLatin1String("Planeswalker")) && !hasCreatureTypes(types)) {
        for (const QString &type : types) {
            if (!rules::isCardTypeWord(type) && rules::subtypeOwner(type) == QLatin1String("Creature")) {
                planeswalkerTypes.append(type);
            }
        }
    }
    for (const TypeGrantStep &step : steps) {
        if (step.removal.any()) {
            step.removal.apply(types, step.types, planeswalkerTypes);
            continue;
        }
        if (step.removesLand) {
            // CR 305.7: "is a [basic land type]" replaces the land subtypes; an earlier grant's are cleared with them.
            rules::applyTypeChange(types, false, false, false, step.types, true);
            for (const QString &type : step.types) {
                if (losesAbilities && basicTypes.contains(type)) {
                    *losesAbilities = true;
                }
            }
            continue;
        }
        for (const QString &type : step.types) {
            if (!types.contains(type)) {
                types.append(type);
            }
        }
    }
}

QStringList grantedTypesOf(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    QStringList granted;
    for (const TypeGrantStep &step : typeGrantsOf(library, card)) {
        for (const QString &type : step.types) {
            if (!granted.contains(type)) {
                granted.append(type);
            }
        }
    }
    return granted;
}

bool losesIntrinsicAbilities(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    QStringList types;
    bool loses = false;
    applyTypeGrants(types, typeGrantsOf(library, card), &loses);
    return loses;
}

QList<TypeGrantStep> typeGrantsOf(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    QList<TypeGrantStep> granted;
    const Server_CardZone *zone = card->getZone();
    const QString zoneWord = zone ? affectedZoneWordOf(zone->getName()) : QString();
    // ZONE-SET: a card off the battlefield is still judged, for a line whose AffectedZone$ names its zone (`All` or a
    // list); a line that does not name it changes nothing there.
    if (grantingTypes || card->getFaceDown() || !zone || zoneWord.isEmpty() || !zone->getPlayer() ||
        !zone->getPlayer()->getGame()) {
        return granted;
    }
    const bool onTable = zone->getName() == ZoneNames::TABLE;
    Server_Game *game = zone->getPlayer()->getGame();
    BoardEvalCache *cache = activeEvalCache(game, library);
    // EFFECT-TYPES: the active effects whose static line changes types (an Effect's `AddType$`).
    QList<EffectStaticSource> effectTypeSources = effectStaticSources(game, library);
    effectTypeSources.removeIf([](const EffectStaticSource &e) { return !rules::changesTypes(e.ability); });
    // An off-battlefield card's result depends on its zone, which the per-card cache key does not carry: only the
    // battlefield result is cached (the base facts of the card are cached by buildFacts anyway).
    const bool canCacheResult = cache && onTable && !abilityLossWalkActive();
    QHash<const Server_Card *, QList<TypeGrantStep>> *typeCache =
        canCacheResult ? (keywordWalkActive() ? &cache->typeGrantsPrintedKw : &cache->typeGrants) : nullptr;
    if (cache) {
        ensureStaticIndex(*cache);
        if (cache->typeGrantCards.isEmpty() && effectTypeSources.isEmpty()) {
            return granted;
        }
        if (typeCache) {
            if (const auto it = typeCache->constFind(card); it != typeCache->cend()) {
                return *it;
            }
        }
    }
    grantingTypes = true;
    // EFFECT-TYPES: @p effect is set when the line is an Effect's static (read from the card that made it).
    auto visitAbility = [&](const Server_Player *player, const Server_Card *source, const rules::CardFace *face,
                            const rules::ScriptAbility &ability, const EffectStaticSource *effect) {
        {
            if (ability.api != QLatin1String("Continuous") || !rules::TypeGrant::isOn(ability)) {
                return;
            }
            const QString affectedDef = ability.param(QStringLiteral("AffectedDefined")).trimmed();
            if (effect && !affectedDef.isEmpty()) {
                return; // the parser keeps these manual; defensive
            }
            if (affectedDef == QLatin1String("Self") && source != card) {
                return;
            }
            if ((affectedDef == QLatin1String("Enchanted") || affectedDef == QLatin1String("Equipped")) &&
                source->getParentCard() != card) {
                return;
            }
            bool removesLand = false;
            // Off the battlefield the line is read for any zone it names (the cached parse only keeps battlefield
            // lines); on it the cached parse is exactly the grant the other readers see.
            const rules::TypeGrant grant = onTable ? (effect ? typeGrantOf(ability, face->svars, &removesLand)
                                                             : typeGrantOf(*face, ability, &removesLand))
                                                   : rules::TypeGrant::parse(ability, face->svars, true);
            if (!grant.supported() || !grant.zones.names(zoneWord)) {
                return;
            }
            // SET-PT-STATION: `Station$ N` grants only while the source has N or more charge counters.
            if (grant.station > 0 &&
                source->getCounter(source->counterIdForType(QStringLiteral("CHARGE"))) < grant.station) {
                return;
            }
            const bool needKeywords = !grant.affected.keywordsRead().isEmpty();
            rules::CardFacts facts = factsOf(library, card, zone->getPlayer() == player, source == card,
                                             source->getParentCard() == card, source, needKeywords);
            if (!onTable) {
                // A card outside the battlefield is not a permanent (unless it has a permanent type on the stack),
                // and only a graveyard / hand / library / exile / command card belongs to its owner.
                facts.offBattlefield = true;
                if (zone->getName() != ZoneNames::STACK) {
                    facts.ownerKnown = true;
                    facts.youOwn = zone->getPlayer() == player;
                }
            }
            // A selector sees the types the grants before this one gave (Conversion's `Affected$ Mountain` meets
            // a land an earlier grant made a Mountain). Later grants stay hidden, so the read cannot cycle.
            if (effect) {
                markRemembered(facts, *effect, card);
            }
            applyTypeGrantsTo(facts, granted);
            if (grant.affected.matches(facts) != rules::Match::Yes) {
                return;
            }
            // Read on every call, after the selector so only affected cards pay for a board. A gate that fails or
            // can't be decided grants nothing. It sees printed types only (grantingTypes is set).
            if (grant.condition.conditional) {
                const QList<Server_Player *> players = livePlayers(game);
                const Server_Card *boardSource = conditionNeedsSource(grant.condition, face->svars) ? source : nullptr;
                const bool boardKeywords = conditionReadsKeywords(grant.condition, face->svars);
                const std::shared_ptr<const rules::BoardView> board = buildBoardShared(
                    players, library, player, boardSource, anyTypeChangingStatic(players, library), boardKeywords);
                if (grant.condition.evaluate(grant.condition.measure(*board, face->svars)) != rules::Match::Yes) {
                    return;
                }
            }
            QStringList types = grant.types;
            // CHOSEN-TYPE: only a subtype is added; a chosen card type would change what the card-type tests see.
            static const QStringList cardTypes = {"Artifact", "Battle", "Creature",     "Enchantment", "Instant",
                                                  "Kindred",  "Land",   "Planeswalker", "Sorcery",     "Tribal"};
            if (grant.chosenType && !source->getChosenType().isEmpty() &&
                !cardTypes.contains(source->getChosenType())) {
                types.append(source->getChosenType());
            } else if (grant.chosenType && grant.removal.any()) {
                return; // nothing chosen to become yet: it keeps its types
            }
            granted.append({types, removesLand, grant.removal, grant.allCreatureTypes});
        }
    };
    auto visitSource = [&](const Server_Player *player, const Server_Card *source, const rules::CardFace *face) {
        for (const rules::ScriptAbility &ability : face->statics) {
            visitAbility(player, source, face, ability, nullptr);
        }
    };
    if (cache) {
        for (const BoardEvalCache::StaticCardRef &ref : cache->typeGrantCards) {
            visitSource(ref.player, ref.card, ref.printedFace);
        }
    } else {
        for (const Server_Player *player : livePlayers(game)) {
            const Server_CardZone *table = player->getZones().value(ZoneNames::TABLE, nullptr);
            if (!table) {
                continue;
            }
            for (const Server_Card *source : table->getCards()) {
                const rules::CardFace *face =
                    (source->getFaceDown() || !exists(source)) ? nullptr : printedFaceOf(library, source);
                if (face) {
                    visitSource(player, source, face);
                }
            }
        }
    }
    for (const EffectStaticSource &effect : effectTypeSources) {
        if (effect.controller && effect.card && effect.face) {
            visitAbility(effect.controller, effect.card, effect.face, effect.ability, &effect);
        }
    }
    grantingTypes = false;
    if (typeCache) {
        typeCache->insert(card, granted);
    }
    return granted;
}

namespace
{
bool resolveColorSpec(bool all, bool chosen, const QStringList &colors, const Server_Card *source, QStringList &out)
{
    if (all) {
        out = {QStringLiteral("White"), QStringLiteral("Blue"), QStringLiteral("Black"), QStringLiteral("Red"),
               QStringLiteral("Green")};
        return true;
    }
    if (chosen) {
        const QString raw = source ? source->getChosenColor().trimmed() : QString();
        if (raw.isEmpty()) {
            return false; // no colour chosen yet: nothing to set
        }
        QStringList parsed;
        for (const QString &part : raw.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            const QString name = part.trimmed();
            if (name.isEmpty()) {
                continue;
            }
            const QString norm = name.left(1).toUpper() + name.mid(1).toLower();
            if (!parsed.contains(norm)) {
                parsed.append(norm);
            }
        }
        if (parsed.isEmpty()) {
            return false;
        }
        out = std::move(parsed);
        return true;
    }
    out = colors;
    return true;
}

bool resolveStaticColors(const rules::ColorStatic &color, const Server_Card *source, QStringList &out)
{
    return resolveColorSpec(color.all, color.chosen, color.colors, source, out);
}

struct AddColorStatic
{
    bool present = false;
    bool supported = false;
    bool all = false;
    bool chosen = false;
    QStringList colors;
    rules::AffectedZones zones;
    rules::ValidSelector affected;
    rules::StaticCondition condition;
};

AddColorStatic parseAddColorStatic(const rules::ScriptAbility &ability, const QMap<QString, QString> &svars)
{
    AddColorStatic result;
    if (!ability.isValid() || ability.api != QLatin1String("Continuous") || !ability.has(QStringLiteral("AddColor"))) {
        return result;
    }
    static const QSet<QString> forbidden = {QStringLiteral("SetColor"),
                                            QStringLiteral("CharacteristicDefining"),
                                            QStringLiteral("AddPower"),
                                            QStringLiteral("AddToughness"),
                                            QStringLiteral("SetPower"),
                                            QStringLiteral("SetToughness"),
                                            QStringLiteral("AddType"),
                                            QStringLiteral("AddKeyword"),
                                            QStringLiteral("AddAbility"),
                                            QStringLiteral("AddTrigger"),
                                            QStringLiteral("AddStaticAbility"),
                                            QStringLiteral("AddSVar"),
                                            QStringLiteral("Goad"),
                                            QStringLiteral("CanBlockAmount"),
                                            QStringLiteral("CanBlockAny"),
                                            QStringLiteral("GainsAbilitiesOf"),
                                            QStringLiteral("GainControl"),
                                            QStringLiteral("AdjustLandPlays")};
    for (const auto &[key, value] : ability.params) {
        Q_UNUSED(value);
        if (forbidden.contains(key) || rules::TypeRemoval::isKey(key)) {
            return result;
        }
    }
    result.present = true;
    result.zones = rules::AffectedZones::parse(ability);
    if (!result.zones.isSupported() || !result.zones.names(QStringLiteral("Battlefield"))) {
        return result; // the battlefield reader, and the cross-zone one reads All on the card's facts
    }
    if (ability.has(QStringLiteral("EffectZone")) &&
        ability.param(QStringLiteral("EffectZone")).trimmed() != QLatin1String("Battlefield")) {
        return result;
    }
    static const QSet<QString> known = {QStringLiteral("White"), QStringLiteral("Blue"), QStringLiteral("Black"),
                                        QStringLiteral("Red"), QStringLiteral("Green")};
    const QString text = ability.param(QStringLiteral("AddColor")).trimmed();
    if (text == QLatin1String("All")) {
        result.all = true;
    } else if (text == QLatin1String("ChosenColor")) {
        result.chosen = true;
    } else {
        for (const QString &part : text.split(QLatin1Char('&'), Qt::SkipEmptyParts)) {
            const QString name = part.trimmed();
            if (!known.contains(name)) {
                return result;
            }
            if (!result.colors.contains(name)) {
                result.colors.append(name);
            }
        }
        if (result.colors.isEmpty()) {
            return result;
        }
    }
    QStringList why;
    if (ability.has(QStringLiteral("AffectedDefined"))) {
        result.affected = rules::ValidSelector::parse(rules::continuousAffectedSelector(ability, why));
    } else if (ability.has(QStringLiteral("Affected"))) {
        result.affected = rules::ValidSelector::parse(ability.param(QStringLiteral("Affected")));
    } else {
        return result;
    }
    if (!why.isEmpty() || !result.affected.isSupported()) {
        return result;
    }
    result.condition = rules::StaticCondition::parse(ability);
    if (result.condition.conditional &&
        (!result.condition.isSupported() || !result.condition.unmeasurable(svars).isEmpty())) {
        return result;
    }
    result.supported = true;
    return result;
}

QStringList canonicalColors(QStringList colors)
{
    colors.removeDuplicates();
    std::sort(colors.begin(), colors.end());
    return colors;
}

void fillGateBoardStats(rules::BoardView &board, const QList<Server_Player *> &players, const Server_Player *controller)
{
    if (controller) {
        if (const Server_Counter *life = controller->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
            board.yourLife = life->getCount();
        }
    }
    board.playerCount = static_cast<int>(players.size());
    board.opponentCount =
        static_cast<int>(players.size()) - (players.contains(const_cast<Server_Player *>(controller)) ? 1 : 0);
}

/// SET-COLOR-STATIC: layer 5. Applies CR 613.3a characteristic-defining `SetColor$` abilities first, then non-CDA
/// `SetColor$` / standalone `AddColor$` statics and `Animate` color buffs ordered by F3 PR 4 timestamps (CR 613.7);
/// ties or missing stamps stay manual (`colorsKnown = false`) when results differ. A line applies only in the zones
/// its `AffectedZone$` names (Battlefield by default): `All` reaches cards in every zone, read on the card's facts.
void applyColorStatics(const rules::CardScriptLibrary &library, const Server_Card *card, rules::CardFacts &facts)
{
    const Server_CardZone *zone = card->getZone();
    const QString zoneWord = zone ? affectedZoneWordOf(zone->getName()) : QString();
    if (grantingTypes || card->getFaceDown() || !zone || zoneWord.isEmpty() || !zone->getPlayer() ||
        !zone->getPlayer()->getGame()) {
        return;
    }
    const bool onTable = zone->getName() == ZoneNames::TABLE;
    Server_Game *game = zone->getPlayer()->getGame();
    const int playerId = zone->getPlayer()->getPlayerId();
    BoardEvalCache *cache = activeEvalCache(game, library);
    if (cache) {
        ensureStaticIndex(*cache);
    }
    grantingTypes = true;
    const QList<Server_Player *> players = livePlayers(game);
    std::optional<bool> typesMutable;
    auto isTypesMutable = [&]() {
        if (!typesMutable) {
            typesMutable = anyTypeChangingStatic(players, library);
        }
        return *typesMutable;
    };

    // Layer 5a (CR 613.3a): card's own characteristic-defining SetColor$ abilities apply before other layer 5 effects.
    if (const rules::CardFace *ownFace = printedFaceOf(library, card)) {
        std::optional<rules::BoardView> ownBoard;
        bool hasCda = false;
        bool cdaConflict = false;
        QStringList firstCda;
        for (const rules::ScriptAbility &ability : ownFace->statics) {
            if (ability.api != QLatin1String("Continuous") || !ability.has(QStringLiteral("SetColor"))) {
                continue;
            }
            const rules::ColorStatic color = rules::cachedColorStatic(*ownFace, ability);
            if (!color.supported() || !color.defining || (!onTable && color.cdaBattlefieldOnly)) {
                continue; // a CDA restricted to the battlefield does not apply in another zone
            }
            if (color.condition.conditional) {
                if (!ownBoard) {
                    ownBoard = buildBoard(players, library, qobject_cast<Server_Player *>(zone->getPlayer()), card,
                                          isTypesMutable());
                    fillGateBoardStats(*ownBoard, players, qobject_cast<Server_Player *>(zone->getPlayer()));
                }
                const rules::Match gate = color.condition.evaluate(color.condition.measure(*ownBoard, ownFace->svars));
                if (gate == rules::Match::No) {
                    continue;
                }
                if (gate == rules::Match::Unknown) {
                    cdaConflict = true;
                    continue;
                }
            }
            QStringList cdaColors;
            if (resolveStaticColors(color, card, cdaColors)) {
                if (!hasCda) {
                    hasCda = true;
                    firstCda = std::move(cdaColors);
                } else if (canonicalColors(firstCda) != canonicalColors(cdaColors)) {
                    cdaConflict = true;
                }
            }
        }
        if (cdaConflict) {
            facts.colorsKnown = false;
        } else if (hasCda) {
            facts.colors = std::move(firstCda);
            facts.colorsKnown = true;
        }
    }

    // Layer 5b (CR 613.7): non-CDA SetColor$ / AddColor$ statics (permanents and EffectStatics) and EOT Animate color
    // changes ordered by timestamp.
    if (cache && cache->colorStaticCards.isEmpty() && !cache->anyColorEffectOrBuff) {
        grantingTypes = false;
        return;
    }
    struct Layer5Effect
    {
        quint64 timestamp = 0;
        bool overwrite = true;
        QStringList colors;
    };
    QList<Layer5Effect> effects;
    bool hasUnknown = false;
    bool unknownMissingStamp = false;
    quint64 maxUnknownTs = 0;
    auto noteUnknown = [&](quint64 ts) {
        hasUnknown = true;
        if (ts == 0) {
            unknownMissingStamp = true;
        } else if (ts > maxUnknownTs) {
            maxUnknownTs = ts;
        }
    };

    auto evalLine = [&](const Server_Player *owner, const Server_Card *source, const rules::CardFace *face,
                        const rules::ScriptAbility &ability, const EffectStaticSource *effect, quint64 timestamp,
                        std::optional<rules::BoardView> &board) {
        if (ability.api != QLatin1String("Continuous")) {
            return;
        }
        bool isSet = false;
        bool isAdd = false;
        rules::ColorStatic setColor;
        AddColorStatic addColor;
        if (ability.has(QStringLiteral("SetColor"))) {
            setColor = rules::cachedColorStatic(*face, ability);
            if (!setColor.supported() || setColor.defining || !setColor.zones.names(zoneWord)) {
                return;
            }
            isSet = true;
        } else if (ability.has(QStringLiteral("AddColor"))) {
            addColor = parseAddColorStatic(ability, face->svars);
            if (!addColor.supported || !addColor.zones.names(zoneWord)) {
                return;
            }
            isAdd = true;
        } else {
            return;
        }
        rules::CardFacts printed = factsOf(library, card, zone->getPlayer() == owner, source == card,
                                           source && source->getParentCard() == card, source);
        if (effect) {
            markRemembered(printed, *effect, card);
        }
        const rules::ValidSelector &affected = isSet ? setColor.affected : addColor.affected;
        const rules::Match match = affected.matches(printed);
        if (match == rules::Match::No) {
            return;
        }
        if (match != rules::Match::Yes) {
            noteUnknown(timestamp);
            return;
        }
        const rules::StaticCondition &cond = isSet ? setColor.condition : addColor.condition;
        if (cond.conditional) {
            if (!board) {
                board = buildBoard(players, library, owner, source, isTypesMutable());
                fillGateBoardStats(*board, players, owner);
            }
            const rules::Match gate = cond.evaluate(cond.measure(*board, face->svars));
            if (gate == rules::Match::No) {
                return;
            }
            if (gate != rules::Match::Yes) {
                noteUnknown(timestamp);
                return;
            }
        }
        QStringList resolved;
        const bool ok = isSet ? resolveStaticColors(setColor, source, resolved)
                              : resolveColorSpec(addColor.all, addColor.chosen, addColor.colors, source, resolved);
        if (ok) {
            effects.append({timestamp, isSet, std::move(resolved)});
        }
    };

    if (cache) {
        for (const BoardEvalCache::StaticCardRef &ref : cache->colorStaticCards) {
            std::optional<rules::BoardView> board;
            for (const rules::ScriptAbility &ability : liveStaticsOf(ref.card, *ref.printedFace)) {
                evalLine(ref.player, ref.card, ref.printedFace, ability, nullptr, ref.card->getTimestamp(), board);
            }
        }
    } else {
        for (const Server_Player *player : players) {
            const Server_CardZone *table = player->getZones().value(ZoneNames::TABLE, nullptr);
            if (!table) {
                continue;
            }
            for (const Server_Card *source : table->getCards()) {
                const rules::CardFace *face =
                    (source->getFaceDown() || !exists(source)) ? nullptr : printedFaceOf(library, source);
                if (!face) {
                    continue;
                }
                std::optional<rules::BoardView> board;
                for (const rules::ScriptAbility &ability : liveStaticsOf(source, *face)) {
                    evalLine(player, source, face, ability, nullptr, source->getTimestamp(), board);
                }
            }
        }
    }
    for (const EffectStaticSource &effect : effectStaticSources(game, library)) {
        std::optional<rules::BoardView> board;
        evalLine(effect.controller, effect.card, effect.face, effect.ability, &effect, effect.timestamp, board);
    }
    if (onTable) { // an until-end-of-turn colour change is a battlefield buff
        for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
            if (buff.changesColors && buff.targetPlayerId == playerId && buff.targetCardId == card->getId()) {
                effects.append({buff.timestamp, buff.overwriteColors, buff.colors});
            }
        }
    }

    grantingTypes = false;

    if (effects.isEmpty()) {
        if (hasUnknown) {
            facts.colorsKnown = false;
        }
        return;
    }

    bool anyOverwrite = false;
    bool anyMissingStamp = false;
    bool allOverwritesEqual = true;
    QStringList firstOverwriteCanon;
    bool sawOverwrite = false;
    for (const Layer5Effect &e : effects) {
        if (e.timestamp == 0) {
            anyMissingStamp = true;
        }
        if (e.overwrite) {
            anyOverwrite = true;
            const QStringList canon = canonicalColors(e.colors);
            if (!sawOverwrite) {
                sawOverwrite = true;
                firstOverwriteCanon = canon;
            } else if (canon != firstOverwriteCanon) {
                allOverwritesEqual = false;
            }
        }
    }

    if (!anyOverwrite) {
        // Pure additions commute regardless of timestamp.
        for (const Layer5Effect &e : effects) {
            for (const QString &color : e.colors) {
                if (!facts.colors.contains(color)) {
                    facts.colors.append(color);
                }
            }
        }
        if (hasUnknown) {
            facts.colorsKnown = false;
        }
        return;
    }

    if (anyMissingStamp) {
        // Missing timestamps stay manual whenever ordering could change the outcome.
        if (effects.size() == 1 && !hasUnknown) {
            facts.colors = effects.first().colors;
            facts.colorsKnown = true;
        } else if (effects.size() > 1 && allOverwritesEqual && !hasUnknown) {
            bool allAddsInSet = true;
            for (const Layer5Effect &e : effects) {
                if (!e.overwrite) {
                    for (const QString &c : e.colors) {
                        if (!firstOverwriteCanon.contains(c)) {
                            allAddsInSet = false;
                            break;
                        }
                    }
                }
            }
            if (allAddsInSet) {
                for (const Layer5Effect &e : effects) {
                    if (e.overwrite) {
                        facts.colors = e.colors;
                        break;
                    }
                }
                facts.colorsKnown = true;
            } else {
                facts.colorsKnown = false;
            }
        } else {
            facts.colorsKnown = false;
        }
        return;
    }

    std::stable_sort(effects.begin(), effects.end(),
                     [](const Layer5Effect &a, const Layer5Effect &b) { return a.timestamp < b.timestamp; });

    QStringList curColors = facts.colors;
    bool curKnown = facts.colorsKnown;
    quint64 lastResolvedOverwriteTs = 0;
    for (qsizetype i = 0; i < effects.size();) {
        const quint64 ts = effects[i].timestamp;
        qsizetype j = i + 1;
        while (j < effects.size() && effects[j].timestamp == ts) {
            ++j;
        }
        bool hasGroupOverwrite = false;
        bool overwritesMatch = true;
        QStringList groupCanon;
        const QStringList *groupOverwriteColors = nullptr;
        for (qsizetype k = i; k < j; ++k) {
            if (!effects[k].overwrite) {
                continue;
            }
            const QStringList canon = canonicalColors(effects[k].colors);
            if (!hasGroupOverwrite) {
                hasGroupOverwrite = true;
                groupCanon = canon;
                groupOverwriteColors = &effects[k].colors;
            } else if (canon != groupCanon) {
                overwritesMatch = false;
            }
        }
        if (!hasGroupOverwrite) {
            for (qsizetype k = i; k < j; ++k) {
                for (const QString &color : effects[k].colors) {
                    if (!curColors.contains(color)) {
                        curColors.append(color);
                    }
                }
            }
        } else if (!overwritesMatch) {
            curKnown = false;
        } else {
            bool addsSubset = true;
            for (qsizetype k = i; k < j && addsSubset; ++k) {
                if (effects[k].overwrite) {
                    continue;
                }
                for (const QString &color : effects[k].colors) {
                    if (!groupCanon.contains(color)) {
                        addsSubset = false;
                        break;
                    }
                }
            }
            if (addsSubset) {
                curColors = *groupOverwriteColors;
                curKnown = true;
                lastResolvedOverwriteTs = ts;
            } else {
                curKnown = false;
            }
        }
        i = j;
    }

    if (hasUnknown &&
        (unknownMissingStamp || maxUnknownTs >= lastResolvedOverwriteTs || lastResolvedOverwriteTs == 0)) {
        curKnown = false;
    }
    facts.colorsKnown = curKnown;
    if (curKnown) {
        facts.colors = std::move(curColors);
    }
}

/// SET-COLOR-STATIC: CR 604.3 characteristic-defining `SetColor$` ability applying in off-battlefield zones.
void applySelfColorCdas(const rules::CardScriptLibrary &library,
                        const Server_Card *card,
                        QStringList &colors,
                        bool &colorsKnown)
{
    const Server_CardZone *zone = card->getZone();
    if (grantingTypes || card->getFaceDown() || (zone && zone->getName() == ZoneNames::TABLE)) {
        return;
    }
    const rules::CardFace *face = printedFaceOf(library, card);
    if (!face) {
        return;
    }
    grantingTypes = true;
    for (const rules::ScriptAbility &ability : face->statics) {
        if (ability.api != QLatin1String("Continuous") || !ability.has(QStringLiteral("SetColor"))) {
            continue;
        }
        const rules::ColorStatic color = rules::cachedColorStatic(*face, ability);
        if (!color.supported() || !color.defining || color.cdaBattlefieldOnly) {
            continue;
        }
        if (color.condition.conditional) {
            Server_Player *player = zone ? qobject_cast<Server_Player *>(zone->getPlayer()) : nullptr;
            Server_Game *game = player ? player->getGame() : nullptr;
            if (!game) {
                continue;
            }
            const QList<Server_Player *> players = livePlayers(game);
            const rules::BoardView board =
                buildBoard(players, library, player, card, anyTypeChangingStatic(players, library));
            if (color.condition.evaluate(color.condition.measure(board, face->svars)) != rules::Match::Yes) {
                continue;
            }
        }
        if (resolveStaticColors(color, card, colors)) {
            colorsKnown = true;
        }
    }
    grantingTypes = false;
}
} // namespace

/// COMBAT-SELECTOR-PROPS: fills `blockingSource`, `blockedBySource` and `blockingTriggeredAttacker` on @p facts, the
/// facts of battlefield card @p card. Each stays unknown unless the reference it reads is a permanent on a battlefield
/// (a source that died or left combat has no entry to read) and the blocks are settled. @p triggerAttacker is the
/// attacker of an offered attack or block trigger, null for any other resolve.
void fillCombatRelations(rules::CardFacts &facts,
                         const Server_Card *card,
                         const Server_Card *source,
                         const Server_Card *triggerAttacker,
                         const CombatState &combat,
                         const Server_Player *you,
                         const QList<Server_Card *> *remembered)
{
    auto onBattlefield = [](const Server_Card *c) {
        return c && c->getZone() && c->getZone()->getPlayer() &&
               c->getZone()->getName() == QLatin1String(ZoneNames::TABLE);
    };
    auto keyOf = [](const Server_Card *c) { return qMakePair(c->getZone()->getPlayer()->getPlayerId(), c->getId()); };
    if (!onBattlefield(card)) {
        return;
    }
    // `attackingYou`: the attack is aimed at "you" or at a planeswalker/battle you control (the defender player of an
    // attack on a permanent is its controller). Attackers are declared before blockers, so this is readable early.
    const Server_AbstractPlayer *youPlayer =
        you ? static_cast<const Server_AbstractPlayer *>(you)
            : (source && source->getZone() ? source->getZone()->getPlayer() : nullptr); // the resolving controller
    if (youPlayer) {
        const CombatAttack *attack = combat.findAttack(keyOf(card).first, keyOf(card).second);
        facts.attackingYouKnown = true;
        facts.attackingYou = attack && attack->defenderPlayerId == youPlayer->getPlayerId();
    }
    if (!combat.getBlockersConfirmed() && !combat.getAttacks().isEmpty()) {
        return; // blockers are still being chosen
    }
    if (onBattlefield(source)) {
        const CombatAttack *sourceAttack = combat.findAttack(keyOf(source).first, keyOf(source).second);
        facts.blockingSourceKnown = true;
        facts.blockingSource = sourceAttack && sourceAttack->blockers.contains(keyOf(card));
        const CombatAttack *cardAttack = combat.findAttack(keyOf(card).first, keyOf(card).second);
        facts.blockedBySourceKnown = true;
        facts.blockedBySource = cardAttack && cardAttack->blockers.contains(keyOf(source));
    }
    // Q1c: `blockedThisTurn` reads the current combat's blockers; the server keeps no block record past the combat, so
    // outside one it stays unknown.
    const bool inCombat = !combat.getAttacks().isEmpty();
    if (inCombat) {
        facts.blockedThisTurnKnown = true;
        for (const CombatAttack &attack : combat.getAttacks()) {
            facts.blockedThisTurn = facts.blockedThisTurn || attack.blockers.contains(keyOf(card));
        }
    }
    // Q1c: the combat forms that name the cards an Effect remembered. A match is settled at once; a "no" needs every
    // remembered card to be on a battlefield so its combat entry can be read.
    if (remembered && !remembered->isEmpty()) {
        bool allReadable = true;
        bool blockingR = false;
        bool blockedByR = false;
        const CombatAttack *cardAttack = combat.findAttack(keyOf(card).first, keyOf(card).second);
        for (const Server_Card *r : *remembered) {
            if (!onBattlefield(r)) {
                allReadable = false;
                continue;
            }
            const CombatAttack *rAttack = combat.findAttack(keyOf(r).first, keyOf(r).second);
            blockingR = blockingR || (rAttack && rAttack->blockers.contains(keyOf(card)));
            blockedByR = blockedByR || (cardAttack && cardAttack->blockers.contains(keyOf(r)));
        }
        facts.blockingRememberedKnown = blockingR || allReadable;
        facts.blockingRemembered = blockingR;
        facts.blockedRememberedKnown = inCombat && (blockingR || allReadable);
        facts.blockedRemembered = blockingR;
        facts.blockedByRememberedKnown = inCombat && (blockedByR || allReadable);
        facts.blockedByRemembered = blockedByR;
    }
    if (onBattlefield(triggerAttacker)) {
        // An attacker that has left combat has no entry: unknown rather than "nothing blocks it".
        if (const CombatAttack *attack =
                combat.findAttack(keyOf(triggerAttacker).first, keyOf(triggerAttacker).second)) {
            facts.blockingTriggeredAttackerKnown = true;
            facts.blockingTriggeredAttacker = attack->blockers.contains(keyOf(card));
        }
    }
}

namespace
{
/// FACTS-PUMPED-PT: a battlefield card that has no computed P/T string yet has its printed P/T in @p power and
/// @p toughness. This adds what the server's recompute (recomputePtStatics) would on top of that, in its order:
/// an until-end-of-turn set P/T (layer 7b), +1/+1 and -1/-1 counters, until-end-of-turn pumps (7c) and a switch (7d).
/// Static P/T changes aren't added: the recompute alone knows when they apply. Off the battlefield, or while a
/// type/colour/keyword walk judges a selector (it sees printed values), nothing is added.
void applyCurrentPtChanges(const Server_Card *card, int &power, int &toughness)
{
    const Server_CardZone *zone = card->getZone();
    if (grantingTypes || keywordWalkActive() || card->getFaceDown() || !zone || zone->getName() != ZoneNames::TABLE ||
        !zone->getPlayer() || !zone->getPlayer()->getGame()) {
        return;
    }
    const Server_Game *game = zone->getPlayer()->getGame();
    const int playerId = zone->getPlayer()->getPlayerId();
    game->eotSetPtOf(playerId, card->getId(), power, toughness);
    int delta = 0;
    for (auto it = card->getCounters().cbegin(); it != card->getCounters().cend(); ++it) {
        const QString type = card->getCounterType(it.key());
        if (type == QLatin1String("+1/+1")) {
            delta += it.value();
        } else if (type == QLatin1String("-1/-1")) {
            delta -= it.value();
        }
    }
    int eotPower = 0;
    int eotToughness = 0;
    game->eotDeltaOf(playerId, card->getId(), eotPower, eotToughness);
    power += delta + eotPower;
    toughness += delta + eotToughness;
    if (game->eotPtSwitchesOf(playerId, card->getId()) % 2 == 1) {
        qSwap(power, toughness);
    }
}

/// Adds @p c's name(s) to @p out; leaves @p allKnown false if a face-up card's name cannot be read.
void appendCardName(const rules::CardScriptLibrary &library,
                    const Server_Card *c,
                    rules::CardFacts::NameRef &out,
                    bool &allKnown)
{
    if (!c || c->getFaceDown()) {
        return; // CR 708.2: face-down cards have no name and share no name (CR 201.2)
    }
    if (!c->getCopyOf().isEmpty() || c->getName().isEmpty()) {
        allKnown = false;
        return;
    }
    const QString full = c->getName();
    if (!out.names.contains(full)) {
        out.names.append(full);
    }
    if (splitAwayFromStack(library, c) && full.contains(QLatin1String(" // "))) {
        for (const QString &half : full.split(QStringLiteral(" // "))) {
            const QString t = half.trimmed();
            if (!t.isEmpty() && !out.names.contains(t)) {
                out.names.append(t);
            }
        }
    }
}

bool isRoomPermanent(const rules::CardScriptLibrary &library, const Server_Card *perm)
{
    if (!perm || perm->getFaceDown() || perm->isOfferedTrigger()) {
        return false;
    }
    if (!perm->getManualTypes().isEmpty() && perm->getTokenScript().isEmpty() && perm->getCopyOf().isEmpty()) {
        return perm->getManualTypes().contains(QStringLiteral("Room"));
    }
    if (const rules::CardFace *face = printedFaceOf(library, perm)) {
        return face->types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(QStringLiteral("Room"));
    }
    const QString lookupName = perm->getCopyOf().isEmpty() ? perm->getName() : perm->getCopyOf();
    if (const auto lookup = library.find(lookupName); lookup && lookup.script) {
        for (const rules::CardFace &face : lookup.script->faces) {
            if (face.types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(QStringLiteral("Room"))) {
                return true;
            }
        }
    }
    return false;
}

bool isNonTokenPermanent(const rules::CardScriptLibrary &library, const Server_Card *perm, bool &tokenKnown)
{
    if (!perm || perm->getFaceDown()) {
        tokenKnown = true; // face-down permanent is nameless anyway (CR 708.2)
        return false;
    }
    if (!perm->getTokenScript().isEmpty() || perm->getDestroyOnZoneChange()) {
        tokenKnown = true;
        return false;
    }
    if (printedFaceOf(library, perm) || splitAwayFromStack(library, perm)) {
        tokenKnown = true;
        return true;
    }
    tokenKnown = false;
    return false;
}

void fillNameRefFromFacts(const rules::CardFacts &src, rules::CardFacts::NameRef &out)
{
    out.known = src.nameless || src.nameKnown;
    if (!src.nameKnown) {
        return;
    }
    if (!out.names.contains(src.name)) {
        out.names.append(src.name);
    }
    if (src.nameBothHalves && src.name.contains(QLatin1String(" // "))) {
        for (const QString &half : src.name.split(QStringLiteral(" // "))) {
            const QString t = half.trimmed();
            if (!t.isEmpty() && !out.names.contains(t)) {
                out.names.append(t);
            }
        }
    }
}

void fillTypeRefFromFacts(const rules::CardFacts &src, bool cardMutable, rules::CardFacts::CreatureTypeRef &out)
{
    out.known = src.typesKnown;
    out.typesMutable = src.typesMutable || cardMutable;
    out.changeling = src.changeling;
    out.types = src.types;
}

/// Q7a: the reference's colours for `SharesColorWith <ref>`; a card whose colours can't be read leaves it unknown.
void fillColorRefFromFacts(const rules::CardFacts &src, rules::CardFacts::ColorRef &out)
{
    out.known = src.colorsKnown;
    if (!src.colorsKnown) {
        return;
    }
    for (const QString &color : src.colors) {
        if (!out.colors.contains(color)) {
            out.colors.append(color);
        }
    }
}

bool anyKeywordGrantOnBoard(Server_Game *game, const rules::CardScriptLibrary &library)
{
    BoardEvalCache *cache = activeEvalCache(game, library);
    if (cache && cache->hasKeywordGrant) {
        return *cache->hasKeywordGrant;
    }
    auto finish = [cache](bool found) {
        if (cache) {
            cache->hasKeywordGrant = found;
        }
        return found;
    };
    for (const EndOfTurnBuff &buff : game->getEotBuffs()) {
        if (!buff.addKeywords.isEmpty() || !buff.removeKeywords.isEmpty()) {
            return finish(true);
        }
    }
    if (!effectStaticSources(game, library).isEmpty()) {
        return finish(true);
    }
    for (const Server_Player *player : livePlayers(game)) {
        for (const char *name : {ZoneNames::TABLE, ZoneNames::GRAVE, ZoneNames::EXILE, ZoneNames::COMMAND}) {
            const Server_CardZone *zone = player->getZones().value(name);
            for (const Server_Card *source : zone ? zone->getCards() : QList<Server_Card *>()) {
                const rules::CardFace *face =
                    (source->getFaceDown() || !exists(source)) ? nullptr : printedFaceOf(library, source);
                if (!face) {
                    continue;
                }
                for (const rules::ScriptAbility &line : face->statics) {
                    if (line.has(QStringLiteral("AddKeyword")) || line.has(QStringLiteral("AddStaticAbility"))) {
                        return finish(true);
                    }
                }
            }
        }
    }
    return finish(false);
}

bool cardMayHaveCounterKeywords(const Server_Card *card)
{
    static const QSet<QString> names = {
        QStringLiteral("flying"),     QStringLiteral("first strike"), QStringLiteral("double strike"),
        QStringLiteral("deathtouch"), QStringLiteral("decayed"),      QStringLiteral("exalted"),
        QStringLiteral("haste"),      QStringLiteral("hexproof"),     QStringLiteral("indestructible"),
        QStringLiteral("lifelink"),   QStringLiteral("menace"),       QStringLiteral("reach"),
        QStringLiteral("shadow"),     QStringLiteral("trample"),      QStringLiteral("vigilance"),
    };
    for (const QString &type : card->getCounterTypes()) {
        if (names.contains(type.trimmed().toLower())) {
            return true;
        }
    }
    return false;
}

/// Q1b: `TriggeredCard` / `TriggeredAttacker` / `TriggeredNewCard` / `TriggeredTarget` say whether @p card IS the
/// offered trigger's object. Overlaid after the caches (which know nothing of the resolving trigger), on every
/// facts a selector can read, the BoardView's included.
void overlayTriggeredObjects(rules::CardFacts &facts, const Server_Card *card)
{
    const TriggeredObjectsScope *objects = TriggeredObjectsScope::current();
    if (!objects) {
        return;
    }
    if (objects->triggeredCard) {
        facts.triggeredCardObject.known = true;
        facts.triggeredCardObject.isObject = objects->triggeredCard == card;
    }
    if (objects->triggeredAttacker) {
        facts.triggeredAttackerObject.known = true;
        facts.triggeredAttackerObject.isObject = objects->triggeredAttacker == card;
    }
    if (objects->triggeredNewCard) {
        facts.triggeredNewCardObject.known = true;
        facts.triggeredNewCardObject.isObject = objects->triggeredNewCard == card;
    }
    if (objects->triggeredTargetKnown) {
        facts.triggeredTargetObject.known = true;
        facts.triggeredTargetObject.isObject = objects->triggeredTarget && objects->triggeredTarget == card;
    }
    if (objects->xValue) {
        facts.xValue = objects->xValue; // the trigger's count value, for `cmcEQX`-style tests
    }
    // `TriggeredCards`: the card is one of the ChangesZoneAll trigger's batch cards.
    if (objects->triggeredCardsKnown) {
        facts.triggeredCardsKnown = true;
        for (const Server_Card *batchCard : objects->triggeredCards) {
            if (batchCard == card) {
                facts.isTriggeredCardsMember = true;
                break;
            }
        }
    }
}

/// readHost is false when the facts are those of an attachment's host: a host's own host is never read, so a pair of
/// permanents attached to each other can't loop.
rules::CardFacts buildFacts(const rules::CardScriptLibrary &library,
                            const Server_Card *card,
                            bool youControl,
                            bool isSource,
                            bool sourceAttachedTo,
                            const Server_Card *source,
                            bool readHost,
                            const bool *knownTypesMutable = nullptr,
                            bool needKeywords = true)
{
    rules::CardFacts facts;
    BoardEvalCache *noHostCache =
        (!readHost && !source && !youControl && !sourceAttachedTo && !grantingTypes && !keywordWalkActive() &&
         !abilityLossWalkActive() && !RefCardsScope::current() && !TriggeredObjectsScope::current())
            ? activeEvalCache(library, card)
            : nullptr;
    if (noHostCache) {
        if (const auto it = noHostCache->sourceFactsNoHost.constFind(card);
            it != noHostCache->sourceFactsNoHost.cend()) {
            rules::CardFacts copy = *it;
            copy.isSource = isSource;
            return copy;
        }
    }
    const bool usePrintedKw = !needKeywords || keywordWalkActive();
    BoardEvalCache *baseCache = (readHost && !abilityLossWalkActive()) ? activeEvalCache(library, card) : nullptr;
    QHash<const Server_Card *, rules::CardFacts> *baseMap = nullptr;
    if (baseCache) {
        if (grantingTypes) {
            baseMap =
                usePrintedKw ? &baseCache->baseFactsNoTypeGrantsPrintedKw : &baseCache->baseFactsNoTypeGrantsFullKw;
        } else {
            baseMap = usePrintedKw ? &baseCache->baseFactsPrintedKw : &baseCache->baseFactsFullKw;
        }
    }
    bool baseHit = false;
    if (baseMap) {
        if (const auto it = baseMap->constFind(card); it != baseMap->cend()) {
            facts = *it;
            baseHit = true;
        }
    }
    if (!baseHit) {
        facts.tapped = card->getTapped();
        facts.onStackZone = card->getZone() && card->getZone()->getName() == QLatin1String(ZoneNames::STACK); // I-009
        facts.abilityOnStack = facts.onStackZone && card->isOfferedTrigger(); // J5e: an ability token, not a spell
        for (const Server_Card *attached : card->getAttachedCards()) {
            facts.attachedBy.append(reinterpret_cast<quintptr>(attached)); // identity only, safe after the card is gone
        }
        facts.attacking = card->getAttacking();
        if (card->getAttacking() && card->getZone() && card->getZone()->getPlayer() &&
            card->getZone()->getPlayer()->getGame()) {
            // KW-NINJUTSU: `unblocked` reads the combat state; blocked stays set when blockers leave (rule 509.1h).
            const CombatState &combatState = card->getZone()->getPlayer()->getGame()->getCombat();
            if (const CombatAttack *attack =
                    combatState.findAttack(card->getZone()->getPlayer()->getPlayerId(), card->getId())) {
                facts.unblockedKnown = true;
                facts.unblocked = !attack->blocked && attack->blockers.isEmpty() && combatState.getBlockersConfirmed();
            }
        }
        if (card->getZone() && card->getZone()->getPlayer() && card->getZone()->getPlayer()->getGame()) {
            // W10-SELECTOR-BLOCKING: a blocker is listed on the attack it blocks; outside combat nothing blocks. A
            // creature becomes a blocking creature once the block declaration is made (CR 509.1), not while blocks are
            // being chosen.
            const int controllerId = card->getZone()->getPlayer()->getPlayerId();
            const CombatState &combat = card->getZone()->getPlayer()->getGame()->getCombat();
            facts.blockingKnown = true;
            for (const CombatAttack &attack :
                 combat.getBlockersConfirmed() ? combat.getAttacks() : QList<CombatAttack>()) {
                if (attack.blockers.contains(qMakePair(controllerId, card->getId()))) {
                    facts.blocking = true;
                    break;
                }
            }
        }
        if (card->getZone() && card->getZone()->getPlayer() && card->getZone()->getPlayer()->getGame()) {
            // COMBAT-SELECTOR-PROPS: `blocked` is an attacker blockers were declared for; it stays true when they
            // leave. Before the blocks are confirmed an attacker's state isn't settled, so it stays unknown then.
            const CombatState &combat = card->getZone()->getPlayer()->getGame()->getCombat();
            const CombatAttack *own =
                card->getAttacking() ? combat.findAttack(card->getZone()->getPlayer()->getPlayerId(), card->getId())
                                     : nullptr;
            if (!own) {
                facts.blockedKnown = true;
            } else if (combat.getBlockersConfirmed()) {
                facts.blockedKnown = true;
                facts.blocked = own->blocked;
            }
        }
        if (card->getZone()) {
            facts.zoneName = card->getZone()->getName(); // Q1c: `inZoneHand` / `inZoneGraveyard` / `inZoneExile`
            // `suspended`: face up in exile with a time counter (how the server keeps suspend; a card that left exile
            // is not suspended any more).
            facts.suspendedKnown = true;
            facts.suspended = facts.zoneName == QLatin1String(ZoneNames::EXILE) && !card->getFaceDown() &&
                              card->getCounter(card->counterIdForType(QStringLiteral("time"))) > 0;
        }
        // CARDFACTS-NAME-MANACOST: a face-down card has no name, and a copy's name isn't tracked here.
        facts.nameless = card->getFaceDown(); // CR 708.2: a face-down card has no name, so it is named nothing
        if (!card->getFaceDown() && card->getCopyOf().isEmpty() && !card->getName().isEmpty()) {
            facts.nameKnown = true;
            facts.name = card->getName();
            facts.nameBothHalves = splitAwayFromStack(library, card) != nullptr;
            // `AdventureCard`: the card has an Adventure half. The library indexes the whole script, so its alternate
            // mode answers it; a card with no script stays Unknown.
            const rules::CardScriptLibrary::Lookup lookup = library.find(card->getName());
            if (lookup.script) {
                facts.adventureCardKnown = true;
                facts.adventureCard = lookup.script->alternateMode == QLatin1String("Adventure");
            }
        }
        facts.kickedKnown = card->getTimesKicked() >= 0; // recorded by CostPayer when the kicker was paid or declined
        facts.kicked = card->getTimesKicked() > 0;
        facts.evokedKnown = true; // set by CostPayer when the evoke cost was paid; unpaid means not evoked
        facts.evoked = card->isEvoked();
        facts.castFromKnown = !card->getCastFromZone().isEmpty();
        facts.castFromZone = card->getCastFromZone();
        facts.manaSpent = card->getManaSpent();
        facts.commanderKnown = true;
        facts.isCommander = card->isCommander();
        // VALID-SELECTOR-EXT: `wasDealtDamageThisTurn` reads the marked damage; `equipped` / `Attached` read the
        // attachments.
        facts.dealtDamageKnown = true;
        facts.dealtDamage = card->getDamage() > 0;
        facts.ringbearerKnown = true;
        facts.isRingbearer = card->isRingBearer();
        facts.attachedKnown = true;
        facts.attached = card->getParentCard() != nullptr;
        // `AttachedTo <card type>`: the host's current types (animated, type-changed or face-down), read from its own
        // facts.
        if (readHost && card->getParentCard()) {
            const rules::CardFacts host =
                buildFacts(library, card->getParentCard(), false, false, false, nullptr, false);
            facts.attachedToTypesKnown = host.typesKnown;
            facts.attachedToTypes = host.types;
            facts.attachedToChangeling = host.changeling;
        }
        facts.monstrousKnown = true;
        facts.monstrous = card->isMonstrous();
        facts.faceDownKnown = true; // FACEDOWN-SELECTOR
        facts.faceDown = card->getFaceDown();
        // `firstTurnControlled`: a permanent is summoning sick until its controller's turn begins (CR 302.6), so one
        // that is not has been controlled since that turn began. Read only for a battlefield card.
        if (card->getZone() && card->getZone()->getName() == ZoneNames::TABLE) {
            facts.controlledSinceTurnKnown = true;
            facts.controlledSinceTurnStart = !card->getSummoningSick();
        }
        // THIS-TURN-ENTERED: read the turn history's record of the card; unknown outside a game or with automation off.
        if (card->getZone() && card->getZone()->getPlayer() && card->getZone()->getPlayer()->getGame() &&
            card->getZone()->getPlayer()->getGame()->getAutomateCardEffects()) {
            const auto history = card->getZone()->getPlayer()->getGame()->getTurnHistory();
            facts.enteredKnown = true;
            facts.drawnKnown = true; // J5d
            facts.drawnThisTurn = history && history->drawnCards.contains(reinterpret_cast<quintptr>(card));
            if (history && history->entered.contains(reinterpret_cast<quintptr>(card))) {
                facts.enteredThisTurn = true;
                facts.enteredFromZone = history->entered.value(reinterpret_cast<quintptr>(card));
            }
            // ATTACKED-THIS-TURN: it has a declared attack on record this turn (undeclared attacks leave an empty set).
            facts.attackedKnown = true;
            if (history) {
                facts.attackedThisTurn =
                    !history->attackedPlayersBySource.value(qMakePair(quintptr(card), card->getZoneChanges()))
                         .isEmpty();
            }
        }
        bool attachmentsKnown = true;
        for (const Server_Card *attachment : card->getAttachedCards()) {
            const rules::CardFace *attachedFace = printedFaceOf(library, attachment);
            if (!attachedFace) {
                attachmentsKnown = false;
            } else if (attachedFace->types.split(QLatin1Char(' '), Qt::SkipEmptyParts)
                           .contains(QStringLiteral("Equipment"))) {
                facts.equipped = true;
            }
            if (attachedFace &&
                attachedFace->types.split(QLatin1Char(' '), Qt::SkipEmptyParts).contains(QStringLiteral("Aura"))) {
                facts.enchanted = true;
            }
        }
        facts.enchantedKnown = facts.enchanted || attachmentsKnown;
        facts.equippedKnown =
            facts.equipped ||
            attachmentsKnown; // a found Equipment is certain; otherwise every attachment must be known
        // `modified`: a counter (named or not), or an Equipment or Aura the card's controller controls attached to it.
        {
            bool anyCounter = false;
            for (auto it = card->getCounters().cbegin(); it != card->getCounters().cend(); ++it) {
                anyCounter = anyCounter || it.value() > 0;
            }
            bool ownAttachment = false;
            bool attachmentsOk = true;
            const Server_CardZone *zone = card->getZone();
            const Server_AbstractPlayer *controller = zone ? zone->getPlayer() : nullptr;
            for (const Server_Card *attachment : card->getAttachedCards()) {
                const rules::CardFace *attachedFace = printedFaceOf(library, attachment);
                const Server_CardZone *attachedZone = attachment->getZone();
                if (!attachedFace || !controller || !attachedZone) {
                    attachmentsOk = false;
                    continue;
                }
                const QStringList attachedTypes = attachedFace->types.split(QLatin1Char(' '), Qt::SkipEmptyParts);
                if ((attachedTypes.contains(QStringLiteral("Equipment")) ||
                     attachedTypes.contains(QStringLiteral("Aura"))) &&
                    attachedZone->getPlayer() == controller) {
                    ownAttachment = true;
                }
            }
            facts.modified = anyCounter || ownAttachment;
            facts.modifiedKnown = facts.modified || attachmentsOk;
        }
        facts.countersKnown = true;
        for (auto it = card->getCounters().cbegin(); it != card->getCounters().cend(); ++it) {
            const QString type = card->getCounterType(it.key()); // only counters registered by name
            if (it.value() > 0 && type.isEmpty()) {
                facts.countersKnown = false; // an unnamed counter may be of any kind
            }
            if (type.isEmpty() || it.value() <= 0) {
                continue;
            }
            const QString forge = type == QLatin1String("+1/+1")   ? QStringLiteral("P1P1")
                                  : type == QLatin1String("-1/-1") ? QStringLiteral("M1M1")
                                                                   : type.toUpper();
            facts.counters[forge] += it.value();
        }
        if (int p = 0, t = 0; rules::parsePT(card->getPT(), p, t)) {
            facts.powerKnown = true;
            facts.power = p;
            facts.toughness = t;
        }
        if (!card->getTokenScript().isEmpty()) {
            facts.tokenKnown = true;
            facts.isToken = true;
            facts.cmcKnown = true; // a token has no mana cost
            facts.manaCostKnown = true;
        } else if (card->getDestroyOnZoneChange()) {
            facts.tokenKnown = true;
            facts.isToken = true; // a token copy or manual token; copies keep their copied mana cost
        }
        if (card->getFaceDown()) {
            facts.typesKnown = true; // a face-down permanent is a 2/2 creature with no other types
            facts.types = {QStringLiteral("Creature")};
            facts.cmcKnown = true;      // a face-down permanent has mana value 0
            facts.manaCostKnown = true; // and no mana cost
            facts.colorsKnown = true;   // and is colourless
        } else if (!card->getManualTypes().isEmpty() && card->getTokenScript().isEmpty() &&
                   card->getCopyOf().isEmpty()) {
            facts.typesKnown = true;
            facts.types = card->getManualTypes();
            if (card->getDestroyOnZoneChange()) {
                facts.cmcKnown = true; // a manual token has no mana cost (mana value 0)
                facts.manaCostKnown = true;
            }
            const QString c = card->getColor().trimmed().toLower();
            if (c.isEmpty() || c == QLatin1String("c")) {
                facts.colorsKnown = true;
            } else if (c == QLatin1String("w")) {
                facts.colorsKnown = true;
                facts.colors = {QStringLiteral("White")};
            } else if (c == QLatin1String("u")) {
                facts.colorsKnown = true;
                facts.colors = {QStringLiteral("Blue")};
            } else if (c == QLatin1String("b")) {
                facts.colorsKnown = true;
                facts.colors = {QStringLiteral("Black")};
            } else if (c == QLatin1String("r")) {
                facts.colorsKnown = true;
                facts.colors = {QStringLiteral("Red")};
            } else if (c == QLatin1String("g")) {
                facts.colorsKnown = true;
                facts.colors = {QStringLiteral("Green")};
            }
        } else if (const rules::CardFace *face = printedFaceOf(library, card)) {
            facts.typesKnown = true;
            // CHOSEN-STATE: printed colours, for `ChosenColor`.
            facts.colorsKnown = rules::faceColors(face->colors, face->manaCost, facts.colors);
            if (card->getCopyMods().setsColor) { // a copy's "except it's red" (CR 707.9b)
                facts.colorsKnown = true;
                facts.colors = card->getCopyMods().colors;
            }
            if (rules::keywordsHaveDevoid(face->keywords)) {
                facts.colorsKnown = true; // KW-DEVOID: a characteristic-defining ability, colourless in every zone
                facts.colors.clear();
            }
            facts.cmcKnown = true;
            facts.cmc = rules::ManaCost::parse(face->manaCost).manaValue();
            facts.manaCostKnown = true;
            facts.manaCost = face->manaCost;
            facts.keywordsKnown = true;
            facts.keywords = face->keywords;
            if (int bp = 0, bt = 0; basePtOf(library, card, bp, bt)) {
                facts.basePowerKnown = true; // Q1a: the printed P/T, for `basePowerEQ1`
                facts.basePower = bp;
                facts.baseToughness = bt;
            }
            for (const QString &keyword : card->getCopyMods().addKeywords) { // ETB-CLONE-MODS
                if (!facts.keywords.contains(keyword)) {
                    facts.keywords.append(keyword);
                }
            }
            // KEYWORD-FACTS: a face-up permanent has its current keywords: grants, losses, counters, statics. Not while
            // a keyword or type walk is judging a selector (that would loop): those see the printed ones.
            if (const Server_CardZone *zone = card->getZone();
                readHost && needKeywords && !card->getFaceDown() && !grantingTypes && !keywordWalkActive() &&
                !abilityLossWalkActive() && zone && zone->getPlayer() && zone->getName() == ZoneNames::TABLE &&
                zone->getPlayer()->getGame()) {
                const bool anyOwnPotential = !facts.keywords.isEmpty() || card->isSuspected() ||
                                             card->getSuspendCastBy() >= 0 || cardMayHaveCounterKeywords(card);
                if (anyOwnPotential || anyKeywordGrantOnBoard(zone->getPlayer()->getGame(), library)) {
                    bool unknown = false;
                    facts.keywords = combatKeywordsOf(library, card, &unknown);
                    facts.keywordsIncomplete = unknown;
                }
            }
            if (readHost && !facts.powerKnown && card->getPT().isEmpty()) {
                int p = 0;
                int t = 0;
                if (basePtOf(library, card, p, t)) {
                    applyCurrentPtChanges(card, p, t);
                    facts.powerKnown = true;
                    facts.power = p;
                    facts.toughness = t;
                }
            }
            if (card->getTokenScript().isEmpty() && !facts.tokenKnown) {
                facts.tokenKnown = true; // a scripted card that isn't from a token script is a real card
            }
            facts.types = face->types.split(QLatin1Char(' '), Qt::SkipEmptyParts);
            card->getCopyMods().applyToTypes(
                facts.types); // ETB-CLONE-MODS: "except it's also an X", SetCreatureTypes$ ...
            const bool creature = facts.types.contains(QStringLiteral("Creature")) ||
                                  facts.types.contains(QStringLiteral("Kindred")) ||
                                  facts.types.contains(QStringLiteral("Tribal"));
            for (const QString &keyword : face->keywords) {
                facts.changeling = facts.changeling || (creature && keyword.trimmed() == QLatin1String("Changeling"));
            }
        } else if (const auto split = splitAwayFromStack(library, card)) {
            // 709.4: away from the stack (library, hand, graveyard, exile) a split card has both halves'
            // characteristics combined, and its mana value is the sum of the halves'.
            facts.typesKnown = true;
            facts.cmcKnown = true;
            facts.cmc = 0;
            facts.keywordsKnown = true;
            for (const rules::CardFace &half : split->faces) {
                facts.cmc += rules::ManaCost::parse(half.manaCost).manaValue();
                for (const QString &type : half.types.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
                    if (!facts.types.contains(type)) {
                        facts.types.append(type);
                    }
                }
                facts.keywords.append(half.keywords);
            }
            if (!facts.tokenKnown) {
                facts.tokenKnown = true;
            }
        } else if (int p = 0, t = 0; !card->getPT().isEmpty() || rules::parsePT(card->getBasePT(), p, t)) {
            facts.types = {QStringLiteral("Creature")}; // a token with P/T; its other types are unknown
        }
        // MANA-S7: types a plain AddType$ static gives (a land type, "snow"), for the permanents it affects.
        if (facts.typesKnown && !card->getFaceDown()) {
            // CONT-GRANTS: each grant in order; a `RemoveLandTypes$ True` one (Blood Moon) drops the land subtypes
            // first.
            applyTypeGrantsTo(facts, typeGrantsOf(library, card));
        }
        // ANIM-S1b / ANIM-POLISH: types an Animate changed on the permanent (layer 4) before layer 5 colours.
        if (const Server_CardZone *zone = card->getZone();
            zone && zone->getPlayer() && zone->getName() == ZoneNames::TABLE) {
            if (const Server_Game *game = zone->getPlayer()->getGame()) {
                const int playerId = zone->getPlayer()->getPlayerId();
                if (game->eotApplyTypes(playerId, card->getId(), facts.types)) {
                    facts.typesKnown = facts.typesKnown || !card->getFaceDown();
                }
                const bool creatureNow = facts.types.contains(QStringLiteral("Creature")) ||
                                         facts.types.contains(QStringLiteral("Kindred")) ||
                                         facts.types.contains(QStringLiteral("Tribal"));
                if (!card->getFaceDown() && creatureNow && game->eotAllCreatureTypesOf(playerId, card->getId())) {
                    facts.changeling = true; // CONT-GRANTS-4: AddAllCreatureTypes$ (is every creature type)
                }
            }
        }
        // SET-COLOR-STATIC: layer 5 (CDAs first, then non-CDA statics and Animate color changes ordered by timestamp),
        // in the zones each line names.
        if (readHost && !card->getFaceDown()) {
            applyColorStatics(library, card, facts);
        }
        facts.isEmblem = !card->getFaceDown() && facts.typesKnown && facts.types.contains(QStringLiteral("Emblem"));
        // TRIGGER-VALID-SADDLE: card history the `IsSaddled` / `wasCastByYou` trigger terms read
        // (rules::TriggerSelfState). The enters event captures its facts while the spell is still on the stack, so a
        // stack spell reads its cast origin.
        if (const Server_CardZone *zone = card->getZone(); zone && zone->getPlayer()) {
            if (zone->getName() == ZoneNames::TABLE) {
                if (const Server_Game *game = zone->getPlayer()->getGame();
                    game && card->isSaddled(game->getTurnEpoch())) {
                    facts.keywords.append(rules::TriggerSelfState::saddledMarker());
                }
                if (const Server_Game *game = zone->getPlayer()->getGame()) {
                    // KW-CREW: crewed in the current turn (the epoch ends it without a cleanup step).
                    facts.crewedThisTurnKnown = true;
                    facts.crewedThisTurn = card->isCrewed(game->getTurnEpoch());
                }
                if (!card->getEnteredCastFrom().isEmpty()) {
                    facts.keywords.append(rules::TriggerSelfState::castMarker());
                }
            } else if (zone->getName() == ZoneNames::STACK && !card->getCastFromZone().isEmpty()) {
                facts.keywords.append(rules::TriggerSelfState::castMarker());
            }
        }
    } // end if (!baseHit)
    if (source) {
        facts.sourceChosenKnown = true;
        facts.sourceChosenType = source->getChosenType();
        facts.sourceChosenColor = source->getChosenColor();
        facts.sourceChosenName = source->getChosenName();
        facts.sourceChosenModeKnown = true;
        facts.sourceChosenMode = source->getChosenMode();
        facts.chosenCardKnown = true;
        const QList<Server_Card *> chosenCards = source->getChosenCards();
        facts.isChosenCard =
            std::any_of(chosenCards.cbegin(), chosenCards.cend(), [card](const Server_Card *c) { return c == card; });
        facts.imprintedKnown = true;
        const QList<Server_Card *> imprinted = source->getImprintedCards();
        facts.isImprinted =
            std::any_of(imprinted.cbegin(), imprinted.cend(), [card](const Server_Card *c) { return c == card; });
    }
    facts.youControl = youControl;
    facts.isSource = isSource;
    facts.sourceAttachedTo = sourceAttachedTo;
    // E3: only a recorded pair is read; a pair made by hand is invisible, so the selectors answer Unknown, not No.
    if (const Server_Card *partner = card->getPairedWith() ? livePartnerOf(library, card) : nullptr) {
        facts.paired = true;
        facts.pairedWithSource = source && partner == source;
    }
    if (readHost) {
        auto *cardPlayer = card->getZone() ? qobject_cast<Server_Player *>(card->getZone()->getPlayer()) : nullptr;
        auto *sourcePlayer =
            (source && source->getZone()) ? qobject_cast<Server_Player *>(source->getZone()->getPlayer()) : nullptr;
        Server_Game *game = cardPlayer ? cardPlayer->getGame() : (sourcePlayer ? sourcePlayer->getGame() : nullptr);
        BoardEvalCache *cache = game ? activeEvalCache(game, library) : nullptr;
        if (!baseHit && game) {
            if (cache) {
                if (!cache->globalNamesBuilt) {
                    cache->globalNamesBuilt = true;
                    bool allGyKnown = true;
                    bool bfKnown = true;
                    bool nonTokenKnown = true;
                    for (const Server_Player *p : livePlayers(game)) {
                        if (const Server_CardZone *grave = p->getZones().value(ZoneNames::GRAVE, nullptr)) {
                            for (const Server_Card *c : grave->getCards()) {
                                appendCardName(library, c, cache->graveyardNames, allGyKnown);
                            }
                        }
                        for (const Server_Card *perm : permanentsOf(p)) {
                            if (perm->isOfferedTrigger()) {
                                continue;
                            }
                            appendCardName(library, perm, cache->battlefieldNames, bfKnown);
                            bool tokenKnown = false;
                            if (isNonTokenPermanent(library, perm, tokenKnown)) {
                                appendCardName(library, perm, cache->nonTokenNames, nonTokenKnown);
                            } else if (!tokenKnown) {
                                nonTokenKnown = false;
                            }
                        }
                    }
                    cache->graveyardNames.known = allGyKnown;
                    cache->battlefieldNames.known = bfKnown;
                    cache->nonTokenNames.known = nonTokenKnown;
                }
                facts.graveyardNames = cache->graveyardNames;
                facts.battlefieldNames = cache->battlefieldNames;
                facts.nonTokenNames = cache->nonTokenNames;
            } else {
                bool allGyKnown = true;
                bool bfKnown = true;
                bool nonTokenKnown = true;
                for (const Server_Player *p : livePlayers(game)) {
                    if (const Server_CardZone *grave = p->getZones().value(ZoneNames::GRAVE, nullptr)) {
                        for (const Server_Card *c : grave->getCards()) {
                            appendCardName(library, c, facts.graveyardNames, allGyKnown);
                        }
                    }
                    for (const Server_Card *perm : permanentsOf(p)) {
                        if (perm->isOfferedTrigger()) {
                            continue;
                        }
                        appendCardName(library, perm, facts.battlefieldNames, bfKnown);
                        bool tokenKnown = false;
                        if (isNonTokenPermanent(library, perm, tokenKnown)) {
                            appendCardName(library, perm, facts.nonTokenNames, nonTokenKnown);
                        } else if (!tokenKnown) {
                            nonTokenKnown = false;
                        }
                    }
                }
                facts.graveyardNames.known = allGyKnown;
                facts.battlefieldNames.known = bfKnown;
                facts.nonTokenNames.known = nonTokenKnown;
            }
        }
        if (baseMap && !baseHit) {
            rules::CardFacts cachedBase = facts;
            cachedBase.youControl = false;
            cachedBase.isSource = false;
            cachedBase.sourceAttachedTo = false;
            cachedBase.sourceChosenKnown = false;
            cachedBase.sourceChosenType.clear();
            cachedBase.sourceChosenColor.clear();
            cachedBase.sourceChosenName.clear();
            cachedBase.sourceChosenModeKnown = false;
            cachedBase.sourceChosenMode.clear();
            cachedBase.pairedWithSource = false;
            cachedBase.chosenCardKnown = false;
            cachedBase.isChosenCard = false;
            cachedBase.imprintedKnown = false;
            cachedBase.isImprinted = false;
            baseMap->insert(card, std::move(cachedBase));
        }
        const bool cardOffTable = !card->getZone() || card->getZone()->getName() != QLatin1String(ZoneNames::TABLE);
        std::optional<bool> tableMutable;
        auto isTableMutable = [&]() {
            if (knownTypesMutable) {
                return *knownTypesMutable;
            }
            if (!tableMutable) {
                tableMutable = (game && !grantingTypes && cardOffTable)
                                   ? anyTypeChangingStatic(livePlayers(game), library)
                                   : false;
            }
            return *tableMutable;
        };
        auto onTable = [](const Server_Card *c) {
            return c && c->getZone() && c->getZone()->getName() == QLatin1String(ZoneNames::TABLE);
        };
        // E3: `sharesNameWith ChosenCard|Imprinted` and `sharesCreatureTypeWith ChosenCard|Imprinted`.
        auto fillCardSetRefs = [&](const QList<Server_Card *> &cards, rules::CardFacts::NameRef &names,
                                   rules::CardFacts::CreatureTypeRef &typeRef, rules::CardFacts::ColorRef &colorRef) {
            bool namesKnown = true;
            typeRef.known = true;
            colorRef.known = true;
            for (const Server_Card *c : cards) {
                if (!c || !exists(c)) {
                    continue;
                }
                appendCardName(library, c, names, namesKnown);
                const rules::CardFacts cf =
                    (c == card) ? facts : buildFacts(library, c, false, false, false, nullptr, false);
                typeRef.known = typeRef.known && cf.typesKnown;
                typeRef.typesMutable = typeRef.typesMutable || cf.typesMutable || (onTable(c) && isTableMutable());
                typeRef.changeling = typeRef.changeling || cf.changeling;
                for (const QString &t : cf.types) {
                    if (!typeRef.types.contains(t)) {
                        typeRef.types.append(t);
                    }
                }
                colorRef.known = colorRef.known && cf.colorsKnown;
                for (const QString &color : cf.colors) {
                    if (!colorRef.colors.contains(color)) {
                        colorRef.colors.append(color);
                    }
                }
            }
            names.known = namesKnown;
        };
        if (source) {
            if (source == card) {
                fillNameRefFromFacts(facts, facts.sourceNameRef);
                fillTypeRefFromFacts(facts, onTable(source) && isTableMutable(), facts.sourceTypeRef);
                fillColorRefFromFacts(facts, facts.sourceColorRef);
            } else {
                const rules::CardFacts src = buildFacts(library, source, false, true, false, nullptr, false);
                fillNameRefFromFacts(src, facts.sourceNameRef);
                fillTypeRefFromFacts(src, onTable(source) && isTableMutable(), facts.sourceTypeRef);
                fillColorRefFromFacts(src, facts.sourceColorRef);
            }
            fillCardSetRefs(source->getChosenCards(), facts.chosenCardNames, facts.chosenCardTypeRef,
                            facts.chosenCardColorRef);
            fillCardSetRefs(source->getImprintedCards(), facts.imprintedNames, facts.imprintedTypeRef,
                            facts.imprintedColorRef);
            if (const Server_Card *hostCard = source->getParentCard(); hostCard && exists(hostCard)) {
                if (hostCard == card) {
                    fillNameRefFromFacts(facts, facts.attachedHostNameRef);
                    fillTypeRefFromFacts(facts, onTable(hostCard) && isTableMutable(), facts.attachedHostTypeRef);
                    fillColorRefFromFacts(facts, facts.attachedHostColorRef);
                } else {
                    const rules::CardFacts host = buildFacts(library, hostCard, false, false, false, nullptr, false);
                    fillNameRefFromFacts(host, facts.attachedHostNameRef);
                    fillTypeRefFromFacts(host, onTable(hostCard) && isTableMutable(), facts.attachedHostTypeRef);
                    fillColorRefFromFacts(host, facts.attachedHostColorRef);
                }
            }
        }
        // E3: `sharesNameWith|sharesCreatureTypeWith|sharesCardTypeWith Targeted|TriggeredCard`, only when the
        // resolving caller opened a RefCardsScope; otherwise the references stay unknown and the ability stays manual.
        // The nested buildFacts calls of the fill below must not fill again (targeted <-> triggered would recurse
        // without end), so only the outermost call does.
        static thread_local bool fillingScopedRefs = false;
        bool triggeredCardFilled = false;
        if (const RefCardsScope *refs = fillingScopedRefs ? nullptr : RefCardsScope::current()) {
            fillingScopedRefs = true;
            struct Reset
            {
                ~Reset()
                {
                    fillingScopedRefs = false;
                }
            } reset;
            if (refs->targetedSet) {
                fillCardSetRefs(refs->targeted ? QList<Server_Card *>{const_cast<Server_Card *>(refs->targeted)}
                                               : QList<Server_Card *>{},
                                facts.targetedNames, facts.targetedTypeRef, facts.targetedColorRef);
            }
            if (refs->triggeredSet) {
                fillCardSetRefs(refs->triggered ? QList<Server_Card *>{const_cast<Server_Card *>(refs->triggered)}
                                                : QList<Server_Card *>{},
                                facts.triggeredCardNames, facts.triggeredCardTypeRef, facts.triggeredCardColorRef);
                triggeredCardFilled = true;
            }
            // Q1b: the resolve's memory, as live lists the resolver keeps while it plans. The memory lists have no
            // shares-<colour> reference, so their colours are filled into a scratch ref that nobody reads.
            rules::CardFacts::ColorRef unusedColorRef;
            if (refs->rememberedCards) {
                fillCardSetRefs(*refs->rememberedCards, facts.rememberedRef.names, facts.rememberedRef.types,
                                unusedColorRef);
            }
            if (refs->exiledCards) {
                fillCardSetRefs(*refs->exiledCards, facts.exiledRef.names, facts.exiledRef.types, unusedColorRef);
            }
            const auto fillFactsSetRef = [](const QList<rules::CardFacts> &list, rules::CardFacts::CardSetRef &out) {
                bool namesKnown = true;
                out.types.known = true;
                for (const rules::CardFacts &cf : list) {
                    if (cf.nameKnown) {
                        if (!out.names.names.contains(cf.name)) {
                            out.names.names.append(cf.name);
                        }
                    } else if (!cf.nameless) {
                        namesKnown = false;
                    }
                    out.types.known = out.types.known && cf.typesKnown;
                    out.types.typesMutable = out.types.typesMutable || cf.typesMutable;
                    out.types.changeling = out.types.changeling || cf.changeling;
                    for (const QString &t : cf.types) {
                        if (!out.types.types.contains(t)) {
                            out.types.types.append(t);
                        }
                    }
                }
                out.names.known = namesKnown;
            };
            if (refs->sacrificedFacts) {
                fillFactsSetRef(*refs->sacrificedFacts, facts.sacrificedRef);
            }
            if (refs->discardedFacts) {
                fillFactsSetRef(*refs->discardedFacts, facts.discardedRef);
            }
        }
        // Q1b: the offered trigger's objects, built once per resolve (the same for every judged card) so
        // `shares...With TriggeredCards|TriggeredAttacker` and the card-type/name forms read them in a real trigger.
        if (const TriggeredObjectsScope *objects = TriggeredObjectsScope::current()) {
            auto &mutableObjects = const_cast<TriggeredObjectsScope &>(*objects);
            if (!mutableObjects.refsBuilt) {
                mutableObjects.refsBuilt = true;
                const auto buildSetRef = [&](const QList<Server_Card *> &cards, rules::CardFacts::CardSetRef &out) {
                    bool namesKnown = true;
                    out.types.known = true;
                    for (const Server_Card *c : cards) {
                        if (!c || !exists(c)) {
                            continue;
                        }
                        appendCardName(library, c, out.names, namesKnown);
                        const rules::CardFacts cf = buildFacts(library, c, false, false, false, nullptr, false);
                        out.types.known = out.types.known && cf.typesKnown;
                        out.types.typesMutable = out.types.typesMutable || cf.typesMutable;
                        out.types.changeling = out.types.changeling || cf.changeling;
                        for (const QString &t : cf.types) {
                            if (!out.types.types.contains(t)) {
                                out.types.types.append(t);
                            }
                        }
                    }
                    out.names.known = namesKnown;
                };
                buildSetRef({const_cast<Server_Card *>(objects->triggeredCard)}, mutableObjects.triggeredCardRefCache);
                buildSetRef({const_cast<Server_Card *>(objects->triggeredAttacker)},
                            mutableObjects.triggeredAttackerRefCache);
                QList<Server_Card *> triggerCards;
                for (const Server_Card *c : objects->triggeredCards) {
                    triggerCards.append(const_cast<Server_Card *>(c));
                }
                for (const Server_Card *c : {objects->triggeredCard, objects->triggeredAttacker,
                                             objects->triggeredNewCard, objects->triggeredTarget}) {
                    if (c && !triggerCards.contains(const_cast<Server_Card *>(c))) {
                        triggerCards.append(const_cast<Server_Card *>(c));
                    }
                }
                buildSetRef(triggerCards, mutableObjects.triggeredCardsRefCache);
            }
            if (!triggeredCardFilled) {
                facts.triggeredCardNames = mutableObjects.triggeredCardRefCache.names;
                facts.triggeredCardTypeRef = mutableObjects.triggeredCardRefCache.types;
            }
            facts.triggeredAttackerRef = mutableObjects.triggeredAttackerRefCache;
            facts.triggeredCardsRef = mutableObjects.triggeredCardsRefCache;
        }
        BoardEvalCache *cache_unused = cache;
        Q_UNUSED(cache_unused);
        const Server_Player *youPlayer = sourcePlayer ? sourcePlayer : (youControl ? cardPlayer : nullptr);
        if (youPlayer) {
            if (cache) {
                BoardEvalCache::PlayerNameCache &pCache = cache->playerNames[youPlayer];
                if (!pCache.built) {
                    pCache.built = true;
                    bool gyKnown = true;
                    if (const Server_CardZone *grave = youPlayer->getZones().value(ZoneNames::GRAVE, nullptr)) {
                        for (const Server_Card *c : grave->getCards()) {
                            appendCardName(library, c, pCache.yourGraveyardNames, gyKnown);
                        }
                    }
                    pCache.yourGraveyardNames.known = gyKnown;

                    bool roomKnown = true;
                    for (const Server_Card *perm : permanentsOf(youPlayer)) {
                        if (perm->isOfferedTrigger()) {
                            continue;
                        }
                        rules::CardFacts::NameRef single;
                        bool permKnown = true;
                        appendCardName(library, perm, single, permKnown);
                        if (!permKnown) {
                            ++pCache.unknownNameCards;
                        }
                        for (const QString &n : single.names) {
                            if (++pCache.nameCounts[n] == 1) {
                                pCache.allBattlefieldNames.append(n);
                            }
                        }
                        pCache.byCard.insert(perm, {perm, permKnown, std::move(single.names)});

                        if (isRoomPermanent(library, perm)) {
                            if (!perm->getCopyOf().isEmpty()) {
                                roomKnown = false;
                            } else {
                                for (const QString &door : perm->getUnlockedDoors()) {
                                    if (!pCache.roomYouCtrlNames.names.contains(door)) {
                                        pCache.roomYouCtrlNames.names.append(door);
                                    }
                                }
                            }
                        }
                    }
                    pCache.roomYouCtrlNames.known = roomKnown;
                }
                facts.yourGraveyardNames = pCache.yourGraveyardNames;
                facts.roomYouCtrlNames = pCache.roomYouCtrlNames;
                const auto selfIt = pCache.byCard.constFind(card);
                if (selfIt == pCache.byCard.cend()) {
                    facts.otherYourBattlefieldNames.known = (pCache.unknownNameCards == 0);
                    facts.otherYourBattlefieldNames.names = pCache.allBattlefieldNames;
                } else {
                    const int selfUnknown = selfIt->known ? 0 : 1;
                    facts.otherYourBattlefieldNames.known = (pCache.unknownNameCards - selfUnknown == 0);
                    bool anyUnique = false;
                    for (const QString &n : selfIt->names) {
                        if (pCache.nameCounts.value(n) <= 1) {
                            anyUnique = true;
                            break;
                        }
                    }
                    if (!anyUnique) {
                        facts.otherYourBattlefieldNames.names = pCache.allBattlefieldNames;
                    } else {
                        facts.otherYourBattlefieldNames.names = pCache.allBattlefieldNames;
                        for (const QString &n : selfIt->names) {
                            if (pCache.nameCounts.value(n) <= 1) {
                                facts.otherYourBattlefieldNames.names.removeOne(n);
                            }
                        }
                    }
                }
            } else {
                bool gyKnown = true;
                if (const Server_CardZone *grave = youPlayer->getZones().value(ZoneNames::GRAVE, nullptr)) {
                    for (const Server_Card *c : grave->getCards()) {
                        appendCardName(library, c, facts.yourGraveyardNames, gyKnown);
                    }
                }
                facts.yourGraveyardNames.known = gyKnown;

                bool otherKnown = true;
                bool roomKnown = true;
                for (const Server_Card *perm : permanentsOf(youPlayer)) {
                    if (perm->isOfferedTrigger()) {
                        continue;
                    }
                    if (perm != card) {
                        appendCardName(library, perm, facts.otherYourBattlefieldNames, otherKnown);
                    }
                    if (isRoomPermanent(library, perm)) {
                        if (!perm->getCopyOf().isEmpty()) {
                            roomKnown = false;
                        } else {
                            for (const QString &door : perm->getUnlockedDoors()) {
                                if (!facts.roomYouCtrlNames.names.contains(door)) {
                                    facts.roomYouCtrlNames.names.append(door);
                                }
                            }
                        }
                    }
                }
                facts.otherYourBattlefieldNames.known = otherKnown;
                facts.roomYouCtrlNames.known = roomKnown;
            }
            // ThisTurnEnteredYourHand: the card is in your hand now and entered its zone this turn. Anywhere else the
            // history does not record whose hand it entered, so it stays unknown there.
            if (const Server_CardZone *zone = card->getZone();
                zone && zone->getName() == QLatin1String(ZoneNames::HAND) &&
                qobject_cast<Server_Player *>(zone->getPlayer()) == youPlayer) {
                facts.enteredYourHandKnown = facts.enteredKnown;
                facts.enteredYourHand = facts.enteredKnown && facts.enteredThisTurn;
            }
        }
    }
    if (noHostCache) {
        noHostCache->sourceFactsNoHost.insert(card, facts);
    }
    overlayTriggeredObjects(facts, card);
    return facts;
}
} // namespace

namespace
{
thread_local const RefCardsScope *activeRefCards = nullptr;
}

RefCardsScope::RefCardsScope(const Server_Card *targetedCard,
                             bool hasTargeted,
                             const Server_Card *triggeredCard,
                             bool hasTriggered,
                             const QList<Server_Card *> *remembered,
                             const QList<rules::CardFacts> *sacrificed,
                             const QList<rules::CardFacts> *discarded,
                             const QList<Server_Card *> *exiled)
    : targeted(targetedCard), triggered(triggeredCard), targetedSet(hasTargeted), triggeredSet(hasTriggered),
      rememberedCards(remembered), sacrificedFacts(sacrificed), discardedFacts(discarded), exiledCards(exiled),
      previous(activeRefCards)
{
    activeRefCards = this;
}

RefCardsScope::~RefCardsScope()
{
    activeRefCards = previous;
}

const RefCardsScope *RefCardsScope::current()
{
    return activeRefCards;
}

namespace
{
thread_local const TriggeredObjectsScope *activeTriggeredObjects = nullptr;
}

TriggeredObjectsScope::TriggeredObjectsScope(const Server_Card *triggeredCard,
                                             const Server_Card *triggeredAttacker,
                                             const Server_Card *triggeredNewCard,
                                             const Server_Card *triggeredTarget,
                                             bool triggeredTargetKnown,
                                             const QList<Server_Card *> &triggeredCards,
                                             bool triggeredCardsKnown,
                                             std::optional<int> xValue)
    : triggeredCard(triggeredCard), triggeredAttacker(triggeredAttacker), triggeredNewCard(triggeredNewCard),
      triggeredTarget(triggeredTarget), triggeredTargetKnown(triggeredTargetKnown),
      triggeredCardsKnown(triggeredCardsKnown), xValue(xValue), previous(activeTriggeredObjects)
{
    for (const Server_Card *batchCard : triggeredCards) {
        this->triggeredCards.append(batchCard);
    }
    activeTriggeredObjects = this;
}

TriggeredObjectsScope::~TriggeredObjectsScope()
{
    activeTriggeredObjects = previous;
}

const TriggeredObjectsScope *TriggeredObjectsScope::current()
{
    return activeTriggeredObjects;
}

std::shared_ptr<const rules::TurnHistory> turnHistoryFor(Server_Game *game)
{
    const std::shared_ptr<const rules::TurnHistory> history =
        game ? game->getTurnHistory() : std::shared_ptr<const rules::TurnHistory>();
    const TriggeredObjectsScope *objects = TriggeredObjectsScope::current();
    if (!history || !objects) {
        return history;
    }
    // Shallow copy: the lists and hashes share their storage until something edits them. The identities are plain
    // numbers, so the copy stays safe after the cards are gone.
    auto scoped = std::make_shared<rules::TurnHistory>(*history);
    scoped->triggeredObjects.card = reinterpret_cast<quintptr>(objects->triggeredCard);
    scoped->triggeredObjects.attacker = reinterpret_cast<quintptr>(objects->triggeredAttacker);
    scoped->triggeredObjects.newCard = reinterpret_cast<quintptr>(objects->triggeredNewCard);
    scoped->triggeredObjects.target = reinterpret_cast<quintptr>(objects->triggeredTarget);
    scoped->triggeredObjects.targetKnown = objects->triggeredTargetKnown;
    return scoped;
}

Server_Card *livePartnerOf(const rules::CardScriptLibrary &library, const Server_Card *card)
{
    Server_Card *partner = card ? card->getPairedWith() : nullptr;
    if (!partner || partner->getPairedWith() != card || !card->getZone() || !partner->getZone() ||
        card->getZone() != partner->getZone() || card->getZone()->getName() != QLatin1String(ZoneNames::TABLE)) {
        return nullptr; // the pair is recorded on both sides, on one battlefield (a move or control change ends it)
    }
    // The partner's own facts read the pair too; the guard stops that from asking this again.
    thread_local bool checking = false;
    if (checking) {
        return partner;
    }
    checking = true;
    bool bothCreatures = true;
    for (const Server_Card *c : {card, static_cast<const Server_Card *>(partner)}) {
        const rules::CardFacts facts = factsOf(library, c, true, false, false, nullptr, false);
        if (facts.typesKnown && !facts.types.contains(QStringLiteral("Creature"))) {
            bothCreatures = false; // stopped being a creature: the pair ends
        }
    }
    checking = false;
    return bothCreatures ? partner : nullptr;
}

rules::CardFacts factsOf(const rules::CardScriptLibrary &library,
                         const Server_Card *card,
                         bool youControl,
                         bool isSource,
                         bool sourceAttachedTo,
                         const Server_Card *source,
                         bool needKeywords)
{
    // buildFacts overlays the resolving trigger's objects (TriggeredCard and kin) on every facts it returns.
    return buildFacts(library, card, youControl, isSource, sourceAttachedTo, source, true, nullptr, needKeywords);
}

namespace
{

QString colorName(QChar letter)
{
    switch (letter.toLatin1()) {
        case 'W':
            return QStringLiteral("White");
        case 'U':
            return QStringLiteral("Blue");
        case 'B':
            return QStringLiteral("Black");
        case 'R':
            return QStringLiteral("Red");
        case 'G':
            return QStringLiteral("Green");
        default:
            return QString(); // C is colourless, not a colour
    }
}

} // namespace

rules::SpellFacts spellFactsOf(const rules::CardScriptLibrary &library, const Server_Card *card, bool youControl)
{
    rules::SpellFacts spell;
    spell.card = factsOf(library, card, youControl);
    const rules::CardFace *face = card->getFaceDown() ? nullptr : printedFaceOf(library, card);
    if (!face) {
        return spell;
    }
    spell.singleKnown = true;
    spell.takesOneTarget = rules::spellTakesOneTarget(*face);
    const rules::ManaCost printedCost = rules::ManaCost::parse(face->manaCost);
    spell.xKnown = printedCost.valid;
    spell.hasXInCost = printedCost.valid && printedCost.xCount() > 0;
    spell.colorsKnown = true;
    static const QString order = QStringLiteral("WUBRG");
    QSet<QString> found;
    if (!face->colors.trimmed().isEmpty()) {
        static const QHash<QString, QString> words = {
            {"white", "White"}, {"blue", "Blue"}, {"black", "Black"}, {"red", "Red"}, {"green", "Green"}};
        for (const QString &word : face->colors.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            if (const QString name = words.value(word.trimmed().toLower()); !name.isEmpty()) {
                found.insert(name);
            }
        }
    } else {
        const rules::ManaCost cost = rules::ManaCost::parse(face->manaCost);
        if (!cost.valid) {
            spell.colorsKnown = false;
            return spell;
        }
        for (const rules::ManaShard &shard : cost.shards) {
            for (const QChar letter : shard.colors) {
                if (shard.kind != rules::ManaShard::Colorless && !colorName(letter).isEmpty()) {
                    found.insert(colorName(letter));
                }
            }
        }
    }
    if (rules::keywordsHaveDevoid(face->keywords)) {
        found.clear(); // KW-DEVOID
        spell.colorsKnown = true;
    }
    for (const QChar letter : order) {
        if (found.contains(colorName(letter))) {
            spell.colors.append(colorName(letter));
        }
    }
    applySelfColorCdas(library, card, spell.colors, spell.colorsKnown);
    return spell;
}

void applyCopyPt(const Server_Card *card, int &power, int &toughness)
{
    const auto &mods = card->getCopyMods();
    if (mods.setsPower) {
        power = mods.power;
    }
    if (mods.setsToughness) {
        toughness = mods.toughness;
    }
}

bool basePtOf(const rules::CardScriptLibrary &library, const Server_Card *card, int &power, int &toughness)
{
    if (const rules::CardFace *printed = printedFaceOf(library, card)) {
        if (!printed->basePowerToughness(power, toughness)) {
            if (!hasReadableStrippedCda(*printed) || !rules::parseStrippedCdaPt(printed->pt, power, toughness)) {
                return false;
            }
            const rules::CardFace *effective = faceOf(library, card);
            // CR 208.5: a layer 7a `*/*` CDA stripped in layer 6 falls back to 0 per `*`.
            if (effective == printed) {
                return false;
            }
        }
        applyCopyPt(card, power, toughness);
        return true;
    }
    return rules::parsePT(card->getBasePT(), power, toughness);
}

void fillPlayerNumbers(rules::BoardView &board, const QList<Server_Player *> &players, const Server_Player *controller)
{
    if (!controller) {
        return;
    }
    if (controller->getGame() && controller->getGame()->getAutomateCardEffects()) {
        board.youAreMonarch =
            controller->getGame()->getDesignationHolder(Command_SetDesignation::MONARCH) == controller->getPlayerId();
        board.youHaveCitysBlessing = controller->getGame()->hasCitysBlessing(controller->getPlayerId());
        board.completedDungeons = controller->getCompletedDungeons();
        board.yourSpeed = controller->getSpeed();
    }
    for (const Server_Player *player : players) {
        if (player->getConceded()) {
            continue; // out of the game (CR 800.4a)
        }
        rules::PlayerStats stats;
        stats.you = player == controller;
        const auto size = [player](const char *name) {
            const Server_CardZone *zone = player->getZones().value(name);
            return zone ? static_cast<int>(zone->getCards().size()) : 0;
        };
        stats.hand = size(ZoneNames::HAND);
        stats.graveyard = size(ZoneNames::GRAVE);
        stats.library = size(ZoneNames::DECK);
        if (const Server_Counter *life = player->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
            stats.life = life->getCount();
        }
        for (const Server_Counter *counter : player->getCounters()) {
            stats.counters.insert(counter->getName().toLower(), counter->getCount());
        }
        board.playerStats.append(stats);
    }
}

std::optional<int> commanderCastCount(const Server_Player *player)
{
    int casts = 0;
    for (const Server_Card *commander : player->getCommanders()) {
        const Server_Counter *tax = player->getCounters().value(player->getCommanderTaxCounterId(commander), nullptr);
        if (!tax) {
            return std::nullopt;
        }
        casts += tax->getCount() / Server_Player::COMMANDER_TAX_PER_CAST;
    }
    return casts;
}

namespace
{
bool isPureDevotionExpr(const QString &name, const QMap<QString, QString> &svars)
{
    const QString expr = svars.value(name, name).trimmed();
    if (expr.contains(QLatin1String("Chosen"), Qt::CaseInsensitive)) {
        return false;
    }
    return expr.startsWith(QLatin1String("Count$Devotion.")) || expr.startsWith(QLatin1String("Count$DevotionDual."));
}

bool selectorDependsOnSource(const QString &sourceText)
{
    if (sourceText.isEmpty()) {
        return true;
    }
    static const QStringList sourceTokens = {
        QStringLiteral("Self"),      QStringLiteral("Other"),    QStringLiteral("Enchanted"),
        QStringLiteral("Equipped"),  QStringLiteral("Attached"), QStringLiteral("Remembered"),
        QStringLiteral("Parent"),    QStringLiteral("Source"),   QStringLiteral("Same"),
        QStringLiteral("Attacking"), QStringLiteral("Blocked"),  QStringLiteral("Blocking"),
        QStringLiteral("Triggered"), QStringLiteral("Chosen"),   QStringLiteral("Targeted"),
        QStringLiteral("Paired")};
    for (const QString &token : sourceTokens) {
        if (sourceText.contains(token, Qt::CaseInsensitive)) {
            return true;
        }
    }
    return false;
}
} // namespace

bool conditionNeedsSource(const rules::StaticCondition &condition, const QMap<QString, QString> &svars)
{
    if (!condition.isSupported()) {
        return true;
    }
    if (condition.hasSVarCheck) {
        if (!isPureDevotionExpr(condition.svarName, svars)) {
            return true;
        }
        if (!condition.svarCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.svarCompare.operandSVar, svars)) {
            return true;
        }
    }
    if (condition.hasSecondSVarCheck) {
        if (!isPureDevotionExpr(condition.secondSvarName, svars)) {
            return true;
        }
        if (!condition.secondSvarCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.secondSvarCompare.operandSVar, svars)) {
            return true;
        }
    }
    if (condition.hasPresence) {
        if (condition.presentSelfOnly) {
            return true;
        }
        if (!condition.presentCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.presentCompare.operandSVar, svars)) {
            return true;
        }
        if (condition.presentZone != QLatin1String("Hand") &&
            selectorDependsOnSource(condition.presentSelector.source)) {
            return true;
        }
    }
    if (condition.secondPresence && conditionNeedsSource(*condition.secondPresence, svars)) {
        return true;
    }
    return false;
}

bool conditionReadsKeywords(const rules::StaticCondition &condition, const QMap<QString, QString> &svars)
{
    if (!condition.isSupported()) {
        return true;
    }
    if (condition.hasSVarCheck) {
        if (!isPureDevotionExpr(condition.svarName, svars)) {
            return true;
        }
        if (!condition.svarCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.svarCompare.operandSVar, svars)) {
            return true;
        }
    }
    if (condition.hasSecondSVarCheck) {
        if (!isPureDevotionExpr(condition.secondSvarName, svars)) {
            return true;
        }
        if (!condition.secondSvarCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.secondSvarCompare.operandSVar, svars)) {
            return true;
        }
    }
    if (condition.hasPresence) {
        if (!condition.presentSelector.keywordsRead().isEmpty()) {
            return true;
        }
        if (!condition.presentCompare.operandSVar.isEmpty() &&
            !isPureDevotionExpr(condition.presentCompare.operandSVar, svars)) {
            return true;
        }
    }
    if (condition.secondPresence && conditionReadsKeywords(*condition.secondPresence, svars)) {
        return true;
    }
    return false;
}

QList<rules::CardFacts>
imprintedFacts(const rules::CardScriptLibrary &library, const Server_Card *source, const Server_Player *viewer)
{
    QList<rules::CardFacts> imprinted;
    if (!source) {
        return imprinted;
    }
    for (const Server_Card *card : source->getImprintedCards()) {
        // Read against the source: `IsImprinted` and the source's chosen type/colour are then right, and a
        // face-down card keeps its hidden values unknown, like the remembered list.
        rules::CardFacts facts = factsOf(library, card, false, false, false, source);
        if (card->getFaceDown()) {
            facts.typesKnown = false;
            facts.powerKnown = false;
            facts.cmcKnown = false;
        }
        facts.ownerKnown = true;
        facts.youOwn = viewer && card->getZone() && card->getZone()->getPlayer() == viewer;
        imprinted.append(facts);
    }
    return imprinted;
}

/// What counts can see from @p source's side of the table. Face-down permanents carry no types.
std::shared_ptr<const rules::BoardView> buildBoardShared(const QList<Server_Player *> &players,
                                                         const rules::CardScriptLibrary &library,
                                                         const Server_Player *controller,
                                                         const Server_Card *source,
                                                         bool typesMutable,
                                                         bool includeKeywords)
{
    Server_Game *game =
        controller ? controller->getGame() : (!players.isEmpty() ? players.first()->getGame() : nullptr);
    BoardEvalCache *cache = game ? activeEvalCache(game, library) : nullptr;
    BoardEvalCache::BoardViewKey cacheKey;
    // A resolving trigger overlays its objects on the facts, so that board must not be shared through the cache.
    const bool canCache = cache && players.size() == livePlayers(game).size() && !TriggeredObjectsScope::current();
    if (canCache) {
        const int walkFlags = (abilityLossWalkActive() ? 1 : 0) | (keywordWalkActive() ? 2 : 0) |
                              (grantingTypes ? 4 : 0) | (includeKeywords ? 0 : 8);
        cacheKey = {controller, source, typesMutable, walkFlags};
        if (const auto it = cache->boardViews.constFind(cacheKey); it != cache->boardViews.cend()) {
            return *it;
        }
    }
    auto boardPtr = std::make_shared<rules::BoardView>();
    rules::BoardView &board = *boardPtr;
    if (source) {
        // The cards imprinted on the source (`Count$ImprintedSize`, `Imprinted$CardManaCost`), read as facts.
        board.imprinted = imprintedFacts(library, source, controller);
    }
    if (controller && controller->getGame()) {
        board.yourTurn = controller->getGame()->getActivePlayer() == controller->getPlayerId();
        board.commanderCasts = commanderCastCount(controller);
        // Only an automated game keeps this-turn history; otherwise those counts stay unknown (manual).
        if (controller->getGame()->getAutomateCardEffects()) {
            board.turnHistory = turnHistoryFor(controller->getGame());
            board.viewerId = controller->getPlayerId();
            for (const Server_Player *player : players) {
                if (player != controller) {
                    board.opponentIds.append(player->getPlayerId());
                }
            }
        }
    }
    for (const Server_Player *player : players) {
        const bool mine = player == controller;
        if (controller && !mine) {
            board.allOpponentIds.append(player->getPlayerId());
        }
        if (const Server_CardZone *table = player->getZones().value(ZoneNames::TABLE)) {
            for (const Server_Card *card : table->getCards()) {
                if (!serverrules::exists(card)) {
                    continue; // PHASING: a phased-out permanent is not counted or matched
                }
                rules::CardFacts facts =
                    buildFacts(library, card, mine, card == source, source && source->getParentCard() == card, source,
                               true, &typesMutable, includeKeywords);
                if (card->getFaceDown()) {
                    facts.typesKnown = false;
                    facts.types.clear();
                }
                facts.typesMutable = typesMutable;
                if (typesMutable) {
                    facts.sourceTypeRef.typesMutable = true;
                    facts.attachedHostTypeRef.typesMutable = true;
                }
                if (source && source->getZone() && source->getZone()->getPlayer() &&
                    source->getZone()->getPlayer()->getGame()) {
                    fillCombatRelations(facts, card, source, nullptr,
                                        source->getZone()->getPlayer()->getGame()->getCombat(), controller);
                }
                board.battlefield.append(facts);
                board.battlefieldControllers.append(player->getPlayerId());
            }
        }
        if (const Server_CardZone *grave = player->getZones().value(ZoneNames::GRAVE)) {
            for (const Server_Card *card : grave->getCards()) {
                rules::CardFacts facts =
                    buildFacts(library, card, mine, card == source, false, source, true, &typesMutable);
                facts.ownerKnown = true; // a graveyard belongs to its owner
                facts.youOwn = mine;
                (mine ? board.yourGraveyard : board.oppGraveyards).append(facts);
            }
        }
        if (const Server_CardZone *exile = player->getZones().value(ZoneNames::EXILE)) {
            for (const Server_Card *card : exile->getCards()) {
                rules::CardFacts facts =
                    buildFacts(library, card, mine, card == source, false, source, true, &typesMutable);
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
        const Server_CardZone *hand = player->getZones().value(ZoneNames::HAND);
        const int handSize = hand ? hand->getCards().size() : 0;
        if (mine) {
            board.yourHandSize = handSize;
        } else {
            board.oppHandSizes.append(handSize);
        }
    }
    fillPlayerNumbers(board, players, controller);
    if (canCache) {
        cache->boardViews.insert(cacheKey, boardPtr);
    }
    return boardPtr;
}

rules::BoardView buildBoard(const QList<Server_Player *> &players,
                            const rules::CardScriptLibrary &library,
                            const Server_Player *controller,
                            const Server_Card *source,
                            bool typesMutable)
{
    return *buildBoardShared(players, library, controller, source, typesMutable);
}

rules::Match phaseGateHolds(Server_Game *game,
                            const rules::CardScriptLibrary &library,
                            const rules::TriggerSpec &spec,
                            const rules::CardFace &face,
                            const Server_Player *controller,
                            const Server_Card *source)
{
    if (!spec.gate.conditional) {
        return rules::Match::Yes;
    }
    if (!controller) {
        return rules::Match::Unknown;
    }
    if (!spec.selfZone.isEmpty() && source && source->getZone() && source->getZone()->getName() != spec.selfZone) {
        return rules::Match::No;
    }
    if (spec.designation != rules::TriggerSpec::DesignationCondition::None) {
        const bool initiative = spec.designation == rules::TriggerSpec::DesignationCondition::YouHaveInitiative;
        const int holder = game->getDesignationHolder(initiative ? Command_SetDesignation::INITIATIVE
                                                                 : Command_SetDesignation::MONARCH);
        const bool opponents = spec.designation == rules::TriggerSpec::DesignationCondition::OpponentIsMonarch;
        if (holder < 0 || (holder == controller->getPlayerId()) == opponents) {
            return rules::Match::No;
        }
    }
    const QList<Server_Player *> players = livePlayers(game);
    rules::BoardView board = buildBoard(players, library, controller, source, anyTypeChangingStatic(players, library));
    if (const Server_Counter *life = controller->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
        board.yourLife = life->getCount();
    }
    if (source && source->getZone() && source->getZone()->getName() == QLatin1String(ZoneNames::TABLE)) {
        board.sourceKey = qMakePair(quintptr(source), source->getZoneChanges());
    }
    if (source) {
        board.sourceIdentity = reinterpret_cast<quintptr>(source); // Q1b: `CastSaSource` in cast-history counts
    }
    if (source && !source->getFaceDown()) {
        const rules::CardFacts own = factsOf(library, source, true, true);
        if (own.powerKnown) {
            board.sourcePower = own.power;
            board.sourceToughness = own.toughness;
        }
        if (own.countersKnown) {
            board.sourceCounters = own.counters;
        }
    }
    // The mana spent to cast the source (`CastSA>Count$Adamant_N`): known only when CostPayer recorded it. A card
    // moved onto the battlefield with nothing recorded may be an uncast put-in or a cast made by hand, and the server
    // cannot tell the two apart, so the mana stays unknown (and the trigger is still offered).
    if (source && source->getZone() && source->getZone()->getName() == QLatin1String(ZoneNames::TABLE) &&
        !source->getManaSpent().isEmpty()) {
        board.manaSpent = source->getManaSpent();
    }
    // TriggeredPlayer$ in a Phase gate is the player whose phase began: the turn player.
    for (const Server_Player *turnPlayer : players) {
        if (turnPlayer->getPlayerId() != game->getActivePlayer()) {
            continue;
        }
        board.triggeredPlayerId = turnPlayer->getPlayerId();
        if (const Server_CardZone *hand = turnPlayer->getZones().value(ZoneNames::HAND)) {
            board.triggeredPlayerHand = static_cast<int>(hand->getCards().size());
        }
        if (const Server_Counter *life = turnPlayer->getCounters().value(Server_Player::LIFE_COUNTER_ID, nullptr)) {
            board.triggeredPlayerLife = life->getCount();
        }
    }
    board.playerCount = static_cast<int>(players.size());
    board.opponentCount =
        static_cast<int>(players.size()) - (players.contains(const_cast<Server_Player *>(controller)) ? 1 : 0);
    return spec.gate.evaluate(spec.gate.measure(board, face.svars));
}

/// True when any face-up permanent has a that adds, removes or sets types. Then no type test
/// on a battlefield card can be trusted, and what relies on one is left manual.
bool isGrantingTypes()
{
    return grantingTypes;
}

bool anyTypeChangingStatic(const QList<Server_Player *> &players, const rules::CardScriptLibrary &library)
{
    BoardEvalCache *cache = !players.isEmpty() && players.first()->getGame()
                                ? activeEvalCache(players.first()->getGame(), library)
                                : nullptr;
    if (cache && cache->typesMutable) {
        return *cache->typesMutable;
    }
    auto finish = [cache](bool found) {
        if (cache) {
            cache->typesMutable = found;
        }
        return found;
    };
    auto checkAbility = [](const rules::ScriptAbility &ability, const QMap<QString, QString> &svars) {
        {
            // A plain AddType$ of subtypes only (a land type, Angel) is read by grantedTypesOf, which feeds
            // factsOf, so it leaves card-type tests (Creature, Land ...) answerable. A card type, or anything else,
            // does not. A removal never does either: whether it applies now can be unknown (its gate).
            if (rules::changesTypes(ability)) {
                const rules::TypeGrant grant = typeGrantOf(ability, svars);
                static const QStringList cardTypes = {"Artifact", "Battle", "Creature",     "Enchantment", "Instant",
                                                      "Kindred",  "Land",   "Planeswalker", "Sorcery",     "Tribal"};
                bool subtypesOnly = grant.supported() && !grant.removal.any();
                for (const QString &type : grant.types) {
                    subtypesOnly = subtypesOnly && !cardTypes.contains(type);
                }
                if (subtypesOnly) {
                    return false;
                }
                // J2d: typeGrantsOf applies a supported, ungated line whose selector reads no type exactly, in
                // layer order, so factsOf already holds the changed types and the type tests stay answerable.
                if (grant.decidedInLayerOrder(ability)) {
                    return false;
                }
                return true;
            }
        }
        return false;
    };
    auto checkFace = [&](const rules::CardFace *face) {
        for (const rules::ScriptAbility &ability : face->statics) {
            if (checkAbility(ability, face->svars)) {
                return true;
            }
        }
        return false;
    };
    // EFFECT-TYPES: an Effect's `AddType$` line counts the same as a permanent's.
    if (!players.isEmpty() && players.first()->getGame()) {
        const QList<EffectStaticSource> effects = effectStaticSources(players.first()->getGame(), library);
        if (std::any_of(effects.cbegin(), effects.cend(), [&](const EffectStaticSource &e) {
                return e.face && checkAbility(e.ability, e.face->svars);
            })) {
            return finish(true);
        }
    }
    if (cache) {
        ensureStaticIndex(*cache);
        for (const BoardEvalCache::StaticCardRef &ref : cache->cardsWithStatics) {
            if (checkFace(ref.printedFace)) {
                return finish(true);
            }
        }
        return finish(false);
    }
    for (const Server_Player *player : players) {
        const Server_CardZone *table = player->getZones().value(ZoneNames::TABLE);
        if (!table) {
            continue;
        }
        for (const Server_Card *card : table->getCards()) {
            const rules::CardFace *face = (card->getFaceDown() || !serverrules::exists(card))
                                              ? nullptr
                                              : serverrules::printedFaceOf(library, card);
            if (!face) {
                continue;
            }
            if (checkFace(face)) {
                return finish(true);
            }
        }
    }
    return finish(false);
}

int countControlledPermanents(const Server_Player *player)
{
    int count = 0;
    for (const Server_Card *card : permanentsOf(player)) {
        if (!card->isOfferedTrigger()) {
            ++count;
        }
    }
    return count;
}

void checkPermanentAscend(Server_Game *game, const rules::CardScriptLibrary &library, GameEventStorage &ges)
{
    if (!game || !game->getAutomateCardEffects() || !game->getGameStarted()) {
        return;
    }
    QList<int> toBless;
    {
        BoardEvalScope evalScope(game, library);
        for (const Server_Player *player : livePlayers(game)) {
            const int pid = player->getPlayerId();
            if (game->hasCitysBlessing(pid) || countControlledPermanents(player) < 10) {
                continue;
            }
            for (const Server_Card *card : permanentsOf(player)) {
                if (card->getFaceDown() || card->isOfferedTrigger()) {
                    continue;
                }
                const rules::CardFace *printed = printedFaceOf(library, card);
                if (!printed || !printed->keywords.contains(QStringLiteral("Ascend"))) {
                    continue;
                }
                const rules::CardFace *face = faceOf(library, card);
                if (face && face->keywords.contains(QStringLiteral("Ascend")) &&
                    abilityLossOf(game, library, card).kind == AbilityLossKind::None) {
                    toBless.append(pid);
                    break;
                }
            }
        }
    }
    if (!toBless.isEmpty()) {
        for (int pid : toBless) {
            game->setCitysBlessing(pid, true, ges);
        }
        invalidateActiveEvalCache(game);
    }
}

} // namespace serverrules
