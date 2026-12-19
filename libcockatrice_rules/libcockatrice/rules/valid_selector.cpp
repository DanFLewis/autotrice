#include "valid_selector.h"

#include "animate_spec.h"
#include "cost.h"
#include "count_expr.h"
#include "gap_report.h"

#include <QRegularExpression>
#include <QSet>
#include <algorithm>

namespace rules
{

namespace
{

/// J5a: `Targeted` / `TargetedCard` as a base word names the effect's target card itself.
bool isTargetedBase(const QString &word)
{
    return word == QLatin1String("Targeted") || word == QLatin1String("TargetedCard");
}

/// J5e: `Any` as a card base matches every card (the `Count$Valid Any` of an "any number of targets" bound counts the
/// battlefield). As a `ValidTgts$` word it also names players; TargetSpec reads that side, not this.
bool isAnyBase(const QString &word)
{
    return word == QLatin1String("Any");
}

/// J5e: `Spell` as a base is a card spell on the stack (not an ability token on it): `ConditionPresent$ Spell.Blue`.
bool isSpellBase(const QString &word)
{
    return word == QLatin1String("Spell");
}

bool isTypeWord(const QString &word)
{
    // Card types, supertypes and subtypes are single capitalised words. Words that name players,
    // spells or other non-card things are not types.
    static const QRegularExpression shape(QStringLiteral("^[A-Z][A-Za-z]*$"));
    static const QSet<QString> notTypes = {"Player", "Opponent", "You",     "Any",       "Spell",     "Ability",
                                           "Emblem", "Targeted", "Defined", "Triggered", "Remembered"};
    return shape.match(word).hasMatch() && !notTypes.contains(word);
}

/// Three-valued AND.
Match both(Match a, Match b)
{
    if (a == Match::No || b == Match::No) {
        return Match::No;
    }
    return (a == Match::Unknown || b == Match::Unknown) ? Match::Unknown : Match::Yes;
}

/// Words a changeling is not: card types, supertypes, basic land types and other non-creature subtypes.
const QSet<QString> &nonCreatureWords()
{
    static const QSet<QString> words = {
        "Basic",         "Legendary",   "Snow",       "World",        "Ongoing",   "Artifact",   "Creature",
        "Enchantment",   "Instant",     "Land",       "Planeswalker", "Sorcery",   "Battle",     "Kindred",
        "Tribal",        "Plane",       "Phenomenon", "Scheme",       "Vanguard",  "Conspiracy", "Dungeon",
        "Plains",        "Island",      "Swamp",      "Mountain",     "Forest",    "Equipment",  "Aura",
        "Saga",          "Vehicle",     "Treasure",   "Food",         "Clue",      "Blood",      "Gold",
        "Fortification", "Contraption", "Curse",      "Shrine",       "Arcane",    "Trap",       "Adventure",
        "Lesson",        "Siege",       "Class",      "Case",         "Room",      "Background", "Attraction",
        "Powerstone",    "Incubator",   "Map",        "Junk",         "Shard",     "Role",       "Desert",
        "Gate",          "Lair",        "Locus",      "Mine",         "Tower",     "Cave",       "Sphere",
        "Town",          "Rune",        "Spell",      "Cartouche",    "Spacecraft"};
    return words;
}

/// Words that look like types but whose meaning here is not a creature subtype either way.
bool isUnsureWord(const QString &word)
{
    static const QSet<QString> words = {"Token",    "Historic", "Colorless", "Multicolored", "Monocolored", "Colored",
                                        "Nontoken", "Red",      "Blue",      "Green",        "White",       "Black"};
    return words.contains(word);
}

/// The card type word of `AttachedTo <type>` (plain card types only: a host with further properties, such as
/// `AttachedTo Creature.YouCtrl`, is a different property text and is not matched), or empty.
QString attachedToWord(const QString &prop)
{
    static const QString prefix = QStringLiteral("AttachedTo ");
    static const QSet<QString> words = {"Creature",    "Permanent",    "Land",   "Artifact",
                                        "Enchantment", "Planeswalker", "Battle", "Card"};
    if (!prop.startsWith(prefix)) {
        return QString();
    }
    const QString word = prop.mid(prefix.size());
    return words.contains(word) ? word : QString();
}

Match hasType(const CardFacts &card, const QString &word)
{
    if (card.typesMutable) {
        return Match::Unknown; // a static may have added or removed types
    }
    if (card.types.contains(word)) {
        return Match::Yes;
    }
    if (!card.typesKnown) {
        return Match::Unknown;
    }
    if (card.changeling) {
        if (nonCreatureWords().contains(word)) {
            return Match::No;
        }
        return isUnsureWord(word) ? Match::Unknown : Match::Yes;
    }
    return Match::No;
}

/// Yes when the card has a permanent type (Creature, Artifact, Enchantment, Land, Planeswalker, Battle).
Match hasPermanentType(const CardFacts &card)
{
    Match result = Match::No;
    for (const char *word : {"Creature", "Artifact", "Enchantment", "Land", "Planeswalker", "Battle"}) {
        const Match m = hasType(card, QLatin1String(word));
        if (m == Match::Yes) {
            return Match::Yes;
        }
        if (m == Match::Unknown) {
            result = Match::Unknown;
        }
    }
    return result;
}

/// Outlaw (Assassin, Mercenary, Pirate, Rogue or Warlock) as a property.
Match outlawMatch(const CardFacts &card)
{
    Match m = Match::No;
    for (const char *word : {"Assassin", "Mercenary", "Pirate", "Rogue", "Warlock"}) {
        const Match t = hasType(card, QLatin1String(word));
        if (t == Match::Yes) {
            return Match::Yes;
        }
        if (t == Match::Unknown) {
            m = Match::Unknown;
        }
    }
    return m;
}

/// `Permanent` as a property: like the base word, any card on the battlefield, else one with a permanent type.
Match permanentPropMatch(const CardFacts &card)
{
    return (!card.onStackZone && !card.offBattlefield) ? Match::Yes : hasPermanentType(card);
}

/// Type words that may follow a dot as a property (`Land.Snow`, `Creature.Legendary`). Colours and
/// anything the server doesn't know (Token, Colorless, subtypes) stay unsupported; Historic is a property of its own.
const QSet<QString> &typeProps()
{
    static const QSet<QString> words = {"Basic",       "Legendary", "Snow",  "World",        "Artifact", "Creature",
                                        "Enchantment", "Instant",   "Land",  "Planeswalker", "Sorcery",  "Battle",
                                        "Plains",      "Island",    "Swamp", "Mountain",     "Forest"};
    return words;
}

/// Creature (and a few other) subtypes the server reads from a card's type line: tribal filters such as
/// `Permanent.Sliver`. A closed list, so a Forge property that merely looks like a type word stays unsupported.
const QSet<QString> &subtypeProps()
{
    static const QSet<QString> words = {
        "Sliver", "Zombie", "Human", "Soldier", "Vampire", "Merfolk", "Warrior", "Elf", "Golem", "Goblin", "Dinosaur",
        "Spirit", "Wolf", "Werewolf", "Squirrel", "Saproling", "Minotaur", "Kobold", "Knight", "Elemental", "Bird",
        "Wizard", "Snake", "Dragon", "Angel", "Demon", "Beast", "Cat", "Rogue", "Cleric", "Dwarf", "Skeleton", "Rat",
        "Insect", "Hydra", "Horror", "Giant", "Eldrazi", "Faerie", "Pirate", "Dog", "Fish", "Illusion", "Ogre", "Orc",
        "Phyrexian", "Plant", "Treefolk", "Vedalken", "Coward", "Glimmer", "Ox", "Scion", "Wall", "Equipment", "Aura",
        "Vehicle", "Treasure", "Food", "Clue", "Saga", "Shapeshifter", "Druid", "Shaman", "Warlock", "Monk", "Peasant",
        "Noble", "Scout", "Advisor", "Assassin", "Archer", "Bear", "Boar", "Elephant", "Frog", "Lizard", "Rhino",
        "Turtle", "Hound", "Devil", "Gnome", "Eye", "Inkling", "Kraken", "Leviathan", "Octopus", "Serpent",
        // EXPR-AMOUNTS-3: planeswalker subtypes (the "Triumph" cycle counts `Planeswalker.Chandra+YouCtrl`) and
        // Unicorn.
        "Unicorn", "Ajani", "Chandra", "Garruk", "Gideon", "Jace", "Karn", "Liliana", "Nissa", "Sorin", "Teferi",
        "Ugin", "Vraska", "Elspeth", "Nahiri", "Kaya", "Narset", "Ral", "Saheeli", "Sarkhan", "Tezzeret", "Domri",
        "Kiora", "Huatli", "Koth", "Nixilis", "Tamiyo", "Venser", "Vivien", "Xenagos", "Daretti", "Dovin", "Freyalise",
        "Oko", "Samut", "Tibalt", "Wrenn", "Basri", "Lukka", "Davriel", "Ashiok", "Bolas", "Yanling", "Rowan",
        "Angrath",
        // Tribal filters on creature subtypes (and a few non-creature ones, which a changeling is not).
        "Mercenary", "Rebel", "Ally", "Assembly-Worker", "Hero", "Gate", "Lair", "Zubera", "Chimera", "Samurai",
        "Kithkin", "Ninja", "Myr", "Fungus", "Kavu", "Aurochs", "Barbarian", "Nightmare", "Citizen", "Klingon",
        "Arcane", "Borg", "Gorgon", "Lhurgoyf", "Pegasus", "Kor", "Minion", "Spawn", "Cave", "Survivor", "Elder",
        "Otter", "Rabbit", "Mount", "Satyr", "Mutant", "Gamma", "Ape", "Monkey", "Spacecraft", "Berserker", "Mouse",
        "Wraith", "Centaur", "Detective", "Pest", "Robot", "Employee", "Performer", "Scarecrow", "Nightstalker",
        "Villain", "Thrull", "Town", "Halfling", "God", "Avatar", "Salamander", "Pilot", "Spider", "Fox"};
    return words;
}

/// `counters_GE1_P1P1`: at least / at most / exactly / fewer than / more than / not N counters of one kind on the card.
/// The kind is as Forge writes it
/// (`P1P1`, `LORE`, `Flying`); the card's counters are keyed in upper case, so @p kind is returned upper-cased.
bool parseCounterProp(const QString &prop, QString &op, int &value, QString &kind)
{
    static const QRegularExpression shape(QStringLiteral("^counters_(GE|LE|EQ|LT|GT|NE)([0-9]+)_([A-Za-z0-9]+)$"));
    const QRegularExpressionMatch m = shape.match(prop);
    if (!m.hasMatch()) {
        return false;
    }
    op = m.captured(1);
    value = m.captured(2).toInt();
    kind = m.captured(3).toUpper();
    return true;
}

/// `powerLTtoughness`: the card's power compared with its own toughness.
bool parsePowerVsToughness(const QString &prop, QString &op)
{
    static const QRegularExpression shape(QStringLiteral("^power(GE|LE|EQ|LT|GT)toughness$"));
    const QRegularExpressionMatch m = shape.match(prop);
    if (!m.hasMatch()) {
        return false;
    }
    op = m.captured(1);
    return true;
}

/// `powerGE3`, `toughnessLE2`, `cmcGE4`, or (when @p allowX) `cmcLEX`, `powerGEX`; `powerLTY` also needs @p allowY, and
/// any other SVar name (`cmcLEFoo`) needs @p allowNamed. @p var receives the SVar name of a non-literal value.
bool parseNumeric(const QString &prop,
                  QString &stat,
                  QString &op,
                  int &value,
                  bool &isX,
                  bool allowX,
                  bool allowY = true,
                  bool allowNamed = false,
                  QString *var = nullptr)
{
    static const QRegularExpression shape(QStringLiteral(
        "^(power|toughness|cmc|basePower|baseToughness|numColors)(GE|LE|EQ|LT|GT)([0-9]+|[A-Z][A-Za-z0-9_]*)$"));
    const QRegularExpressionMatch m = shape.match(prop);
    if (!m.hasMatch()) {
        return false;
    }
    const QString rhs = m.captured(3);
    isX = !rhs.at(0).isDigit();
    const bool plainXY = rhs == QLatin1String("X") || rhs == QLatin1String("Y");
    if (isX && (!allowX || (!allowY && rhs == QLatin1String("Y")) || (!plainXY && !allowNamed))) {
        return false;
    }
    if (var) {
        *var = isX ? rhs : QString();
    }
    stat = m.captured(1);
    op = m.captured(2);
    value = isX ? 0 : m.captured(3).toInt();
    return true;
}

/// THIS-TURN-ENTERED: `ThisTurnEntered`, `ThisTurnEnteredFrom_<Zone>` and their `!` forms. @p from is the server zone
/// name the card must have come from (empty: any), @p negated is true for the `!` forms. False for anything else,
/// including a zone word Forge does not use.
bool parseEnteredProp(const QString &prop, QString &from, bool &negated)
{
    static const QHash<QString, QString> zones = {{"Battlefield", "table"}, {"Graveyard", "grave"}, {"Hand", "hand"},
                                                  {"Library", "deck"},      {"Exile", "rfg"},       {"Stack", "stack"},
                                                  {"Command", "command"}};
    negated = prop.startsWith(QLatin1Char('!'));
    const QString body = negated ? prop.mid(1) : prop;
    from.clear();
    if (body == QLatin1String("ThisTurnEntered")) {
        return true;
    }
    if (!body.startsWith(QLatin1String("ThisTurnEnteredFrom_"))) {
        return false;
    }
    const QString zone = body.mid(20);
    if (!zones.contains(zone)) {
        return false;
    }
    from = zones.value(zone);
    return true;
}

/// `withFlying` / `withoutFlying`: the keyword and whether it is negated. Counter and other
/// parameterised forms (`withCounterP1P1`) are not keywords.
bool parseKeywordProp(const QString &prop, QString &keyword, bool &negated)
{
    // `hasKeywordFlash` is the same test as `withFlash`.
    static const QRegularExpression shape(QStringLiteral("^(?:with(out)?|hasKeyword)([A-Z][A-Za-z]*(?: [A-Za-z]+)?)$"));
    const QRegularExpressionMatch m = shape.match(prop);
    // J5d: the name may have a second word (`withFirst Strike`, `withDouble Strike`). Player and card-set tests that
    // share the `with` prefix (`withMostLife`, `withTypeCycling`, `withSharedCardType`) are not keywords.
    static const QStringList notKeywords = {"Counter", "Total", "Lethal", "Most",       "More",
                                            "Lowest",  "Types", "Shared", "TypeCycling"};
    if (!m.hasMatch() || std::any_of(notKeywords.cbegin(), notKeywords.cend(),
                                     [&m](const QString &prefix) { return m.captured(2).startsWith(prefix); })) {
        return false;
    }
    negated = !m.captured(1).isEmpty();
    keyword = m.captured(2);
    return true;
}

Match hasKeywordFact(const CardFacts &card, const QString &keyword)
{
    if (!card.keywordsKnown) {
        return Match::Unknown;
    }
    for (const QString &k : card.keywords) {
        const QString t = k.trimmed();
        if (t == keyword || t.startsWith(keyword + QLatin1Char(':')) || t.startsWith(keyword + QLatin1Char(' '))) {
            return Match::Yes;
        }
    }
    return card.keywordsIncomplete ? Match::Unknown : Match::No;
}

/// Stands for an escaped comma (`\,`) in a card name while a selector is split into alternatives.
constexpr QChar kEscapedComma = QChar(0x1F);

/// `namedFoo`: the card's name is "Foo". Returns false when @p prop is not that form.
bool parseNamedProp(const QString &prop, QString &name)
{
    static const QString prefix = QStringLiteral("named");
    if (!prop.startsWith(prefix) || prop.size() <= prefix.size()) {
        return false;
    }
    const QChar first = prop.at(prefix.size());
    if (!first.isUpper() && !first.isDigit() && first != QLatin1Char('"') && first != QLatin1Char('\'')) {
        return false;
    }
    name = prop.mid(prefix.size()).trimmed().replace(kEscapedComma, QLatin1Char(','));
    return true;
}

/// A face-down card has no name (CR 708.2), so it is named nothing; a name the server can't read is Unknown. A split
/// card away from the stack is named by both halves, which the facts do not tell apart, so a half match is Unknown.
Match namedMatch(const CardFacts &card, const QString &name)
{
    if (card.nameless) {
        return Match::No;
    }
    if (!card.nameKnown) {
        return Match::Unknown;
    }
    if (card.name == name) {
        return Match::Yes;
    }
    for (const QString &half : card.name.split(QStringLiteral(" // "))) {
        if (card.name.contains(QLatin1String(" // ")) && half.trimmed() == name) {
            return Match::Unknown;
        }
    }
    return Match::No;
}

enum class SharesKind
{
    None,
    SharesName,
    DoesNotShareName,
    SharesCreatureType,
    SharesCardType,
    SharesColor,
};

bool parseSharesProp(const QString &prop, SharesKind &kind, QString &ref)
{
    kind = SharesKind::None;
    ref.clear();
    static const QSet<QString> nameRefs = {"Self",
                                           "Enchanted",
                                           "Equipped",
                                           "YourGraveyard",
                                           "Graveyard",
                                           "Battlefield",
                                           "NonToken",
                                           "OtherYourBattlefield",
                                           "Room.YouCtrl",
                                           "ChosenCard",
                                           "Imprinted",
                                           "Targeted",
                                           "TriggeredCard",
                                           "TriggeredCardLKICopy",
                                           "TriggeredAttacker",
                                           "TriggeredAttackerLKICopy",
                                           "TriggeredCards",
                                           "Remembered",
                                           "Sacrificed",
                                           "Exiled",
                                           "Discarded"};
    static const QSet<QString> typeRefs = {"Self",
                                           "Enchanted",
                                           "Equipped",
                                           "ChosenCard",
                                           "Imprinted",
                                           "Targeted",
                                           "TriggeredCard",
                                           "TriggeredCardLKICopy",
                                           "TriggeredAttacker",
                                           "TriggeredAttackerLKICopy",
                                           "TriggeredCards",
                                           "Remembered",
                                           "Sacrificed",
                                           "Exiled",
                                           "Discarded"};
    // `sameName` is the card having the same name as the source: the bare `sharesNameWith` (Self) test.
    if (prop == QLatin1String("sharesNameWith") || prop == QLatin1String("sameName")) {
        kind = SharesKind::SharesName;
        ref = QStringLiteral("Self");
        return true;
    }
    if (prop.startsWith(QLatin1String("sharesNameWith "))) {
        ref = prop.mid(15).trimmed();
        if (!nameRefs.contains(ref)) {
            return false;
        }
        kind = SharesKind::SharesName;
        return true;
    }
    if (prop == QLatin1String("doesNotShareNameWith")) {
        kind = SharesKind::DoesNotShareName;
        ref = QStringLiteral("Self");
        return true;
    }
    if (prop.startsWith(QLatin1String("doesNotShareNameWith "))) {
        ref = prop.mid(21).trimmed();
        if (!nameRefs.contains(ref)) {
            return false;
        }
        kind = SharesKind::DoesNotShareName;
        return true;
    }
    if (prop == QLatin1String("sharesCreatureTypeWith")) {
        kind = SharesKind::SharesCreatureType;
        ref = QStringLiteral("Self");
        return true;
    }
    if (prop.startsWith(QLatin1String("sharesCreatureTypeWith "))) {
        ref = prop.mid(23).trimmed();
        if (!typeRefs.contains(ref)) {
            return false;
        }
        kind = SharesKind::SharesCreatureType;
        return true;
    }
    if (prop == QLatin1String("sharesCardTypeWith")) {
        kind = SharesKind::SharesCardType;
        ref = QStringLiteral("Self");
        return true;
    }
    if (prop.startsWith(QLatin1String("sharesCardTypeWith "))) {
        ref = prop.mid(19).trimmed();
        if (!typeRefs.contains(ref)) {
            return false;
        }
        kind = SharesKind::SharesCardType;
        return true;
    }
    // Forge writes the colour form capitalised (`SharesColorWith`), unlike the other shares tests.
    if (prop.startsWith(QLatin1String("SharesColorWith")) || prop.startsWith(QLatin1String("sharesColorWith"))) {
        const QString refText = prop.mid(15).trimmed();
        ref = refText.isEmpty() ? QStringLiteral("Self") : refText;
        if (!typeRefs.contains(ref)) {
            return false;
        }
        kind = SharesKind::SharesColor;
        return true;
    }
    return false;
}

/// Q1b: `TriggeredCard`, `TriggeredAttacker`, `TriggeredNewCard`, `TriggeredTarget` as selector words: the card is
/// that object of the offered trigger being resolved. Each answers Unknown unless the resolve supplied the object.
enum class TriggerObject
{
    None,
    Card,
    Attacker,
    NewCard,
    Target,
};

TriggerObject triggerObjectOf(const QString &word)
{
    if (word == QLatin1String("TriggeredCard")) {
        return TriggerObject::Card;
    }
    if (word == QLatin1String("TriggeredAttacker")) {
        return TriggerObject::Attacker;
    }
    if (word == QLatin1String("TriggeredNewCard")) {
        return TriggerObject::NewCard;
    }
    if (word == QLatin1String("TriggeredTarget")) {
        return TriggerObject::Target;
    }
    return TriggerObject::None;
}

const CardFacts::TriggerObjectRef &triggerObjectRef(const CardFacts &card, TriggerObject object)
{
    switch (object) {
        case TriggerObject::Attacker:
            return card.triggeredAttackerObject;
        case TriggerObject::NewCard:
            return card.triggeredNewCardObject;
        case TriggerObject::Target:
            return card.triggeredTargetObject;
        case TriggerObject::Card:
        case TriggerObject::None:
            break;
    }
    return card.triggeredCardObject;
}

Match matchTriggerObject(const CardFacts &card, TriggerObject object)
{
    const CardFacts::TriggerObjectRef &ref = triggerObjectRef(card, object);
    return !ref.known ? Match::Unknown : ref.isObject ? Match::Yes : Match::No;
}

/// E3: `ChosenMode<Name>`: the source's chosen mode (a GenericChoice with `SetChosenMode$ True`) is `<Name>`.
bool parseChosenModeProp(const QString &prop, QString &mode)
{
    static const QRegularExpression shape(QStringLiteral("^ChosenMode([A-Za-z0-9_]+)$"));
    const QRegularExpressionMatch m = shape.match(prop);
    if (!m.hasMatch()) {
        return false;
    }
    mode = m.captured(1);
    return true;
}

QStringList splitNameHalves(const QString &name)
{
    QStringList halves;
    if (!name.contains(QLatin1String(" // "))) {
        if (!name.isEmpty()) {
            halves.append(name);
        }
        return halves;
    }
    for (const QString &half : name.split(QStringLiteral(" // "))) {
        const QString t = half.trimmed();
        if (!t.isEmpty()) {
            halves.append(t);
        }
    }
    return halves;
}

const CardFacts::NameRef *nameRefFor(const CardFacts &card, const QString &ref)
{
    if (ref == QLatin1String("Self")) {
        return &card.sourceNameRef;
    }
    if (ref == QLatin1String("Enchanted") || ref == QLatin1String("Equipped")) {
        return &card.attachedHostNameRef;
    }
    if (ref == QLatin1String("YourGraveyard")) {
        return &card.yourGraveyardNames;
    }
    if (ref == QLatin1String("Graveyard")) {
        return &card.graveyardNames;
    }
    if (ref == QLatin1String("Battlefield")) {
        return &card.battlefieldNames;
    }
    if (ref == QLatin1String("NonToken")) {
        return &card.nonTokenNames;
    }
    if (ref == QLatin1String("OtherYourBattlefield")) {
        return &card.otherYourBattlefieldNames;
    }
    if (ref == QLatin1String("Room.YouCtrl")) {
        return &card.roomYouCtrlNames;
    }
    if (ref == QLatin1String("ChosenCard")) {
        return &card.chosenCardNames;
    }
    if (ref == QLatin1String("Imprinted")) {
        return &card.imprintedNames;
    }
    if (ref == QLatin1String("Targeted")) {
        return &card.targetedNames;
    }
    if (ref == QLatin1String("TriggeredCard") || ref == QLatin1String("TriggeredCardLKICopy")) {
        return &card.triggeredCardNames;
    }
    if (ref == QLatin1String("TriggeredAttacker") || ref == QLatin1String("TriggeredAttackerLKICopy")) {
        return &card.triggeredAttackerRef.names;
    }
    if (ref == QLatin1String("TriggeredCards")) {
        return &card.triggeredCardsRef.names;
    }
    if (ref == QLatin1String("Remembered")) {
        return &card.rememberedRef.names;
    }
    if (ref == QLatin1String("Sacrificed")) {
        return &card.sacrificedRef.names;
    }
    if (ref == QLatin1String("Exiled")) {
        return &card.exiledRef.names;
    }
    if (ref == QLatin1String("Discarded")) {
        return &card.discardedRef.names;
    }
    return nullptr;
}

/// CR 201.2 / 708.2: a nameless (face-down) card has no name and shares a name with nothing.
Match matchSharesName(const CardFacts &card, const QString &ref)
{
    if (card.nameless) {
        return Match::No;
    }
    if (!card.nameKnown) {
        return Match::Unknown;
    }
    CardFacts::NameRef effective;
    if (ref == QLatin1String("Self") && card.isSource && !card.sourceNameRef.known) {
        effective.known = true;
        effective.names.append(card.name);
        if (card.nameBothHalves && card.name.contains(QLatin1String(" // "))) {
            effective.names.append(splitNameHalves(card.name));
        }
    } else if (const CardFacts::NameRef *slot = nameRefFor(card, ref)) {
        effective = *slot;
    } else {
        return Match::Unknown;
    }

    QStringList candidateNames{card.name};
    if (card.nameBothHalves && card.name.contains(QLatin1String(" // "))) {
        candidateNames.append(splitNameHalves(card.name));
    }
    for (const QString &candidateName : candidateNames) {
        if (effective.names.contains(candidateName)) {
            return Match::Yes;
        }
    }
    // Away from the stack/battlefield (nameBothHalves) halves are already exact matches above; otherwise a half
    // comparison against a split name is ambiguous like namedMatch.
    if (!card.nameBothHalves && card.name.contains(QLatin1String(" // "))) {
        const QStringList cardHalves = splitNameHalves(card.name);
        for (const QString &refName : effective.names) {
            for (const QString &refHalf : splitNameHalves(refName)) {
                if (cardHalves.contains(refHalf)) {
                    return Match::Unknown;
                }
            }
        }
    } else {
        for (const QString &refName : effective.names) {
            if (refName.contains(QLatin1String(" // ")) && splitNameHalves(refName).contains(card.name)) {
                return Match::Unknown;
            }
        }
    }
    return effective.known ? Match::No : Match::Unknown;
}

/// CR 205.3m: only Creature, Kindred, and Tribal objects have creature subtypes.
QStringList creatureSubtypesOf(const QStringList &types)
{
    if (!types.contains(QLatin1String("Creature")) && !types.contains(QLatin1String("Kindred")) &&
        !types.contains(QLatin1String("Tribal"))) {
        return {};
    }
    static const QSet<QString> otherNonCreature = {"Ongoing", "Elite", "Host"};
    QStringList out;
    for (const QString &word : types) {
        if (!nonCreatureWords().contains(word) && !isCardTypeWord(word) && !otherNonCreature.contains(word) &&
            subtypeOwner(word) == QLatin1String("Creature")) {
            out.append(word);
        }
    }
    return out;
}

const CardFacts::CreatureTypeRef *typeRefFor(const CardFacts &card, const QString &ref)
{
    if (ref == QLatin1String("Targeted")) {
        return &card.targetedTypeRef;
    }
    if (ref == QLatin1String("TriggeredCard") || ref == QLatin1String("TriggeredCardLKICopy")) {
        return &card.triggeredCardTypeRef;
    }
    if (ref == QLatin1String("TriggeredAttacker") || ref == QLatin1String("TriggeredAttackerLKICopy")) {
        return &card.triggeredAttackerRef.types;
    }
    if (ref == QLatin1String("TriggeredCards")) {
        return &card.triggeredCardsRef.types;
    }
    if (ref == QLatin1String("Remembered")) {
        return &card.rememberedRef.types;
    }
    if (ref == QLatin1String("Sacrificed")) {
        return &card.sacrificedRef.types;
    }
    if (ref == QLatin1String("Exiled")) {
        return &card.exiledRef.types;
    }
    if (ref == QLatin1String("Discarded")) {
        return &card.discardedRef.types;
    }
    return nullptr;
}

/// CR 205.2: `sharesCardTypeWith`: the card and the reference share at least one card type (Creature, Land, ...).
Match matchSharesCardType(const CardFacts &card, const QString &ref)
{
    CardFacts::CreatureTypeRef effective;
    if (ref == QLatin1String("Self")) {
        if (card.sourceTypeRef.known || card.sourceTypeRef.typesMutable) {
            effective = card.sourceTypeRef;
        } else if (card.isSource) {
            effective.known = card.typesKnown;
            effective.typesMutable = card.typesMutable;
            effective.types = card.types;
        }
    } else if (ref == QLatin1String("Enchanted") || ref == QLatin1String("Equipped")) {
        effective = card.attachedHostTypeRef;
    } else if (ref == QLatin1String("ChosenCard")) {
        effective = card.chosenCardTypeRef;
    } else if (ref == QLatin1String("Imprinted")) {
        effective = card.imprintedTypeRef;
    } else if (const CardFacts::CreatureTypeRef *slot = typeRefFor(card, ref)) {
        effective = *slot;
    }
    if (card.typesMutable || effective.typesMutable || !card.typesKnown || !effective.known) {
        return Match::Unknown;
    }
    for (const QString &t : card.types) {
        if (isCardTypeWord(t) && effective.types.contains(t)) {
            return Match::Yes;
        }
    }
    return Match::No;
}

Match matchSharesCreatureType(const CardFacts &card, const QString &ref)
{
    CardFacts::CreatureTypeRef effective;
    if (ref == QLatin1String("Self")) {
        if (card.sourceTypeRef.known || card.sourceTypeRef.typesMutable) {
            effective = card.sourceTypeRef;
        } else if (card.isSource) {
            effective.known = card.typesKnown;
            effective.typesMutable = card.typesMutable;
            effective.changeling = card.changeling;
            effective.types = card.types;
        }
    } else if (ref == QLatin1String("Enchanted") || ref == QLatin1String("Equipped")) {
        effective = card.attachedHostTypeRef;
    } else if (ref == QLatin1String("ChosenCard")) {
        effective = card.chosenCardTypeRef;
    } else if (ref == QLatin1String("Imprinted")) {
        effective = card.imprintedTypeRef;
    } else if (const CardFacts::CreatureTypeRef *slot = typeRefFor(card, ref)) {
        effective = *slot;
    }
    if (card.typesMutable || effective.typesMutable) {
        return Match::Unknown;
    }
    if (!card.typesKnown || !effective.known) {
        return Match::Unknown;
    }
    const QStringList cardSubs = creatureSubtypesOf(card.types);
    const QStringList refSubs = creatureSubtypesOf(effective.types);
    const bool cardHasAny = card.changeling || !cardSubs.isEmpty();
    const bool refHasAny = effective.changeling || !refSubs.isEmpty();
    if (!cardHasAny || !refHasAny) {
        return Match::No;
    }
    if (card.changeling || effective.changeling) {
        return Match::Yes;
    }
    for (const QString &sub : cardSubs) {
        if (refSubs.contains(sub)) {
            return Match::Yes;
        }
    }
    return Match::No;
}

const CardFacts::ColorRef *colorRefFor(const CardFacts &card, const QString &ref)
{
    if (ref == QLatin1String("Self")) {
        return &card.sourceColorRef;
    }
    if (ref == QLatin1String("Enchanted") || ref == QLatin1String("Equipped")) {
        return &card.attachedHostColorRef;
    }
    if (ref == QLatin1String("ChosenCard")) {
        return &card.chosenCardColorRef;
    }
    if (ref == QLatin1String("Imprinted")) {
        return &card.imprintedColorRef;
    }
    if (ref == QLatin1String("Targeted")) {
        return &card.targetedColorRef;
    }
    if (ref == QLatin1String("TriggeredCard") || ref == QLatin1String("TriggeredCardLKICopy")) {
        return &card.triggeredCardColorRef;
    }
    return nullptr;
}

/// CR 105.2: `SharesColorWith`: the card and the reference share at least one colour (two colourless cards share none).
Match matchSharesColor(const CardFacts &card, const QString &ref)
{
    if (!card.colorsKnown) {
        return Match::Unknown;
    }
    CardFacts::ColorRef effective;
    if (ref == QLatin1String("Self") && card.isSource && !card.sourceColorRef.known) {
        effective.known = card.colorsKnown;
        effective.colors = card.colors;
    } else if (const CardFacts::ColorRef *slot = colorRefFor(card, ref)) {
        effective = *slot;
    } else {
        return Match::Unknown;
    }
    if (!effective.known) {
        return Match::Unknown;
    }
    for (const QString &color : card.colors) {
        if (effective.colors.contains(color)) {
            return Match::Yes;
        }
    }
    return Match::No;
}

Match notType(Match m)
{
    return m == Match::Yes ? Match::No : m == Match::No ? Match::Yes : Match::Unknown;
}

/// Colour properties: a colour (`White`), its exclusion (`nonBlack`), `Colorless`, `MultiColor`, and `MonoColor`.
bool isColorProp(const QString &prop)
{
    static const QSet<QString> names = {"White", "Blue", "Black", "Red", "Green"};
    static const QSet<QString> words = {"MultiColor", "Colorless", "MonoColor"};
    return words.contains(prop) || names.contains(prop) || prop == QLatin1String("nonColorless") ||
           (prop.startsWith(QLatin1String("non")) && names.contains(prop.mid(3)));
}

Match colorPropMatch(const QString &prop, const CardFacts &card)
{
    if (!card.colorsKnown) {
        return Match::Unknown;
    }
    const int count = card.colors.size();
    if (prop == QLatin1String("MultiColor")) {
        return count >= 2 ? Match::Yes : Match::No;
    }
    if (prop == QLatin1String("MonoColor")) {
        return count == 1 ? Match::Yes : Match::No;
    }
    if (prop == QLatin1String("Colorless")) {
        return count == 0 ? Match::Yes : Match::No;
    }
    if (prop == QLatin1String("nonColorless")) {
        return count > 0 ? Match::Yes : Match::No;
    }
    if (prop.startsWith(QLatin1String("non"))) {
        return card.colors.contains(prop.mid(3), Qt::CaseInsensitive) ? Match::No : Match::Yes;
    }
    return card.colors.contains(prop, Qt::CaseInsensitive) ? Match::Yes : Match::No;
}

} // namespace

bool keywordsHaveDevoid(const QStringList &keywords)
{
    for (const QString &k : keywords) {
        if (k.trimmed() == QLatin1String("Devoid")) {
            return true;
        }
    }
    return false;
}

bool faceColors(const QString &colorsLine, const QString &manaCost, QStringList &out)
{
    static const QList<QPair<QChar, QString>> order = {{QLatin1Char('W'), QStringLiteral("White")},
                                                       {QLatin1Char('U'), QStringLiteral("Blue")},
                                                       {QLatin1Char('B'), QStringLiteral("Black")},
                                                       {QLatin1Char('R'), QStringLiteral("Red")},
                                                       {QLatin1Char('G'), QStringLiteral("Green")}};
    out.clear();
    QSet<QChar> letters;
    if (!colorsLine.trimmed().isEmpty()) {
        for (const QString &word : colorsLine.toLower().split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            for (const auto &[letter, name] : order) {
                if (word.trimmed() == name.toLower()) {
                    letters.insert(letter);
                }
            }
        }
    } else if (!manaCost.trimmed().isEmpty() && manaCost.trimmed() != QLatin1String("no cost")) {
        const ManaCost cost = ManaCost::parse(manaCost);
        if (!cost.valid) {
            return false;
        }
        for (const ManaShard &shard : cost.shards) {
            if (shard.kind != ManaShard::Colorless) {
                for (const QChar letter : shard.colors) {
                    letters.insert(letter);
                }
            }
        }
    }
    for (const auto &[letter, name] : order) {
        if (letters.contains(letter)) {
            out.append(name);
        }
    }
    return true;
}

ValidSelector::PlayerWord ValidSelector::parsePlayerWord(const QString &text)
{
    const QString word = text.trimmed();
    if (word == QLatin1String("You")) {
        return PlayerWord::You;
    }
    if (word == QLatin1String("Player")) {
        return PlayerWord::Player;
    }
    if (word == QLatin1String("Opponent")) {
        return PlayerWord::Opponent;
    }
    return PlayerWord::None;
}

QStringList
ValidSelector::unsupportedWithSVars(const QString &text, const QMap<QString, QString> *svars, bool allowCombatRefs)
{
    const ValidSelector selector = parse(text, true, true, allowCombatRefs, true);
    QStringList out = selector.unsupported;
    if (out.isEmpty() && selector.usesX() &&
        (!svars || !svars->contains(selector.xVar) || !CountExpr::parseAmount(selector.xVar, *svars).isSupported())) {
        out = parse(text, false, false, allowCombatRefs)
                  .unsupported; // name the stat tests themselves (`cmcLEX`), as without X
        if (out.isEmpty()) {
            out.append(text);
        }
    }
    return out;
}

ValidSelector ValidSelector::parse(const QString &text,
                                   bool allowX,
                                   bool allowY,
                                   bool allowCombatRefs,
                                   bool allowNamedVar,
                                   bool allowSpellBase)
{
    static const QSet<QString> props = {"YouCtrl",
                                        "YourTeamCtrl",
                                        "OppCtrl",
                                        "YouDontCtrl",
                                        "Other",
                                        "Self",
                                        "tapped",
                                        "untapped",
                                        "EquippedBy",
                                        "EnchantedBy",
                                        "AttachedBy",
                                        "!EquippedBy",
                                        "!EnchantedBy",
                                        "!AttachedBy",
                                        "YouOwn",
                                        "YouDontOwn",
                                        "OppOwn",
                                        "StrictlySelf",
                                        "attacking",
                                        "attackedThisCombat",
                                        "blockedThisCombat",
                                        "blocking",
                                        "unblocked",
                                        "blocked",
                                        "DefenderCtrl",
                                        "nonToken",
                                        "!token",
                                        "token",
                                        "kicked",
                                        "evoked",
                                        "wasCastFromHand",
                                        "wasCastFromYourHand",
                                        "wasCastFromYourHandByYou",
                                        "!wasCastFromYourHand",
                                        "wasCastFromExile",
                                        "wasCastFromGraveyard",
                                        "wasCast",
                                        "wasCastByYou",
                                        "wasCastFromYourGraveyard",
                                        "wasCastFromYourGraveyardByYou",
                                        "wasCastFromGraveyardByYou",
                                        "wasCastFromTheirHand",
                                        "wasCastFromYourLibrary",
                                        "wasCastFromCommand",
                                        "hasXCost",
                                        "IsCommander",
                                        "IsNotCommander",
                                        "ChosenType",
                                        "IsNotChosenType",
                                        "ChosenColor",
                                        "NamedCard",
                                        "Remembered",
                                        "IsRemembered",
                                        "IsTriggerRemembered",
                                        "TriggeredCards",
                                        "!IsRemembered",
                                        "ChosenCard",
                                        "!ChosenCard",
                                        "nonChosenCard",
                                        "ChosenCtrl",
                                        "DrawnThisTurn",
                                        "ThisTurnEnteredYourHand",
                                        "suspended",
                                        "AdventureCard",
                                        "CrewedThisTurn",
                                        "inZoneBattlefield",
                                        "inZoneHand",
                                        "inZoneGraveyard",
                                        "inZoneExile",
                                        "IsImprinted",
                                        "!IsImprinted",
                                        "ExiledWithSource",
                                        "!ExiledWithSource",
                                        "StrictlyOther",
                                        "inZoneStack",
                                        "TargetedPlayerCtrl",
                                        "ControlledBy Targeted",
                                        "ControlledBy TargetedPlayer",
                                        "hasABasicLandType",
                                        "Historic",
                                        "Outlaw",
                                        "nonOutlaw",
                                        "Permanent",
                                        "nonPermanent",
                                        "ControlledBy TargetedController",
                                        "ControlledBy TargetedOrController",
                                        "NotDefinedTargeted",
                                        "targetedBy",
                                        "TargetedPlayerOwn",
                                        "ControlledBy ChosenPlayer",
                                        "ControlledBy ParentTarget",
                                        "ControlledBy TriggeredTarget",
                                        "ControlledBy TriggeredDefendingPlayer",
                                        "ControlledBy TriggeredPlayer",
                                        "ControlledBy Spawner>TriggeredTarget",
                                        "ControlledBy Spawner>TriggeredDefendingPlayer",
                                        "ControlledBy Spawner>TriggeredPlayer",
                                        "ControlledBy Remembered",
                                        "modified",
                                        "!modified",
                                        "IsMonstrous",
                                        "Paired",
                                        "PairedWith"};
    // VALID-SELECTOR-EXT: card-state properties the server reads from the card's facts.
    static const QSet<QString> stateProps = {"wasDealtDamageThisTurn",
                                             "firstTurnControlled",
                                             "CastSaSource",
                                             "CastSaSource$CardManaCost",
                                             "isDamaged",
                                             "!isDamaged",
                                             "IsRingbearer",
                                             "!IsRingbearer",
                                             "attackedThisTurn",
                                             "!attackedThisTurn",
                                             "attackingYou",
                                             "!attackingYou",
                                             "faceDown",
                                             "!faceDown",
                                             "equipped",
                                             "Attached",
                                             "!equipped",
                                             "!Attached",
                                             "enchanted",
                                             "!enchanted",
                                             "HasCounters",
                                             "!HasCounters"};
    ValidSelector selector;
    selector.source = text.trimmed();
    // `\,` is a comma inside a card name (`namedToothy\, Imaginary Friend`); it is kept as kEscapedComma until the
    // name is read, so it does not split the alternatives.
    const QString unsplit = text.trimmed().replace(QStringLiteral("\\,"), QString(kEscapedComma));
    for (const QString &alternative : unsplit.split(QLatin1Char(','))) {
        const QString part = alternative.trimmed();
        Term term;
        const int dot = part.indexOf(QLatin1Char('.'));
        term.base = dot < 0 ? part : part.left(dot);
        if (dot >= 0) {
            term.props = part.mid(dot + 1).split(QLatin1Char('+'));
        }
        if (term.base != QLatin1String("Emblem") && !isTargetedBase(term.base) && !isAnyBase(term.base) &&
            !(allowSpellBase && isSpellBase(term.base)) && !isTypeWord(term.base)) {
            selector.unsupported.append(term.base.isEmpty() ? QStringLiteral("(empty)") : term.base);
        }
        for (const QString &prop : term.props) {
            QString stat;
            bool isX = false;
            int number = 0;
            QString numOp;
            // A negated test (`!cmcLEX`) reads the same SVar as the plain form, so it binds X the same way.
            const QString numProp = (prop.size() > 1 && prop.startsWith(QLatin1Char('!'))) ? prop.mid(1) : prop;
            QString var;
            const bool numeric = parseNumeric(numProp, stat, numOp, number, isX, allowX, allowY, allowNamedVar, &var);
            if (numeric && isX) {
                selector.hasX = true;
                if (selector.xVar.isEmpty()) {
                    selector.xVar = var; // `powerLTX` reads SVar X, `powerLTY` SVar Y, `cmcLEFoo` SVar Foo
                } else if (selector.xVar != var) {
                    selector.unsupported.append(prop); // X and Y in one selector: only one value is read
                }
            }
            static const QSet<QString> combatRefProps = {
                "blockingSource",  "blockedBySource",    "blockedBySourceLKI", "blockingTriggeredAttacker",
                "blockedThisTurn", "blockingRemembered", "blockedRemembered",  "blockedByRemembered"};
            if (combatRefProps.contains(prop)) {
                if (!allowCombatRefs) {
                    selector.unsupported.append(prop);
                }
                continue;
            }
            // A property the server can answer on its own; @p xOk lets an `X` numeric test count.
            auto known = [&](const QString &p, bool xOk) {
                QString s, k, o, ck, ef;
                bool f = false;
                bool ix = false;
                int n = 0;
                const bool negType = p.startsWith(QLatin1String("non")) &&
                                     (typeProps().contains(p.mid(3)) || subtypeProps().contains(p.mid(3)));
                QString named;
                SharesKind sk = SharesKind::None;
                QString sref;
                QString mode;
                return props.contains(p) || parseChosenModeProp(p, mode) || stateProps.contains(p) ||
                       triggerObjectOf(p) != TriggerObject::None || !attachedToWord(p).isEmpty() || negType ||
                       isColorProp(p) || typeProps().contains(p) || subtypeProps().contains(p) ||
                       parseCounterProp(p, o, n, ck) || parsePowerVsToughness(p, o) ||
                       parseNumeric(p, s, o, n, ix, xOk && allowX, allowY, allowNamedVar) ||
                       parseKeywordProp(p, k, f) || parseEnteredProp(p, ef, f) || parseNamedProp(p, named) ||
                       parseSharesProp(p, sk, sref);
            };
            // The generic `!` prefix negates any such property (an Unknown stays Unknown), `X` tests included (bound
            // above); combat references are not negated, as their bookkeeping is read from the plain form.
            const bool negatedKnown = prop.size() > 1 && prop.startsWith(QLatin1Char('!')) && known(prop.mid(1), true);
            if (!known(prop, true) && !negatedKnown) {
                selector.unsupported.append(prop);
            }
        }
        selector.alternatives.append(term);
    }
    return selector;
}

bool ValidSelector::isPlayerNeutralProp(const QString &prop)
{
    // A player has no card type, subtype or attachment host: `!Dinosaur`, `nonCreature` and `!EnchantedBy` hold for
    // one.
    // (`EnchantedBy` on a player is a Curse; ValidTgts words that read it name the Aura's creature host, as Pain for
    // All does.)
    static const QSet<QString> attachments = {"!EnchantedBy", "!EquippedBy", "!AttachedBy"};
    if (attachments.contains(prop)) {
        return true;
    }
    const QString word = prop.startsWith(QLatin1Char('!'))       ? prop.mid(1)
                         : prop.startsWith(QLatin1String("non")) ? prop.mid(3)
                                                                 : QString();
    return !word.isEmpty() && (typeProps().contains(word) || subtypeProps().contains(word));
}

QStringList ValidSelector::keywordsRead() const
{
    QStringList names;
    for (const Term &term : alternatives) {
        for (const QString &prop : term.props) {
            QString keyword;
            bool negated = false;
            if (parseKeywordProp(prop, keyword, negated) && !names.contains(keyword)) {
                names.append(keyword);
            }
        }
    }
    return names;
}

static Match matchProp(const QString &prop, const CardFacts &card, const std::optional<int> &boundX);

Match ValidSelector::matchTerm(const Term &term, const CardFacts &card, const std::optional<int> &boundX)
{
    // CR 114.5: an emblem is neither a card nor a permanent, so card/permanent/type bases only match cards,
    // while `Emblem` matches emblems only (even when a token's typesKnown is false).
    Match result = Match::No;
    if (term.base == QLatin1String("Emblem")) {
        result = card.isEmblem ? Match::Yes : Match::No;
    } else if (isTargetedBase(term.base)) {
        result = !card.targetedCardKnown ? Match::Unknown : card.isTargetedCard ? Match::Yes : Match::No;
    } else if (isSpellBase(term.base)) {
        result = (!card.isEmblem && card.onStackZone && !card.abilityOnStack) ? Match::Yes : Match::No;
    } else if (isAnyBase(term.base)) {
        result = card.isEmblem ? Match::No : Match::Yes;
    } else if (const TriggerObject object = triggerObjectOf(term.base); object != TriggerObject::None) {
        // Q1b: `TriggeredAttacker.Creature`: the card is the trigger's attacker, then the other props apply.
        result = matchTriggerObject(card, object);
    } else if (term.base == QLatin1String("TriggeredCards")) {
        // Q7a: `TriggeredCards.Artifact`: the card is one of the ChangesZoneAll trigger's batch cards, then the other
        // props apply (isTypeWord would otherwise read it as a type name).
        result = !card.triggeredCardsKnown ? Match::Unknown : card.isTriggeredCardsMember ? Match::Yes : Match::No;
    } else if (term.base == QLatin1String("AdventureCard")) {
        // The card has an Adventure half; isTypeWord reads it as a type name otherwise.
        result = !card.adventureCardKnown ? Match::Unknown : card.adventureCard ? Match::Yes : Match::No;
    } else if (!card.isEmblem) {
        // On the battlefield every card is a permanent, so Card and Permanent match anything.
        // A spell on the stack is a permanent spell only with a permanent type (an instant or sorcery spell is not).
        result = (term.base == QLatin1String("Card") ||
                  (term.base == QLatin1String("Permanent") && !card.onStackZone && !card.offBattlefield))
                     ? Match::Yes
                 : term.base == QLatin1String("Permanent") ? hasPermanentType(card)
                                                           : hasType(card, term.base);
    }
    for (const QString &prop : term.props) {
        result = both(result, matchProp(prop, card, boundX));
    }
    return result;
}

static Match matchProp(const QString &prop, const CardFacts &card, const std::optional<int> &boundX)
{
    {
        Match m = Match::Yes;
        bool enteredNegated = false;
        QString chosenMode;
        // Games here have no teams: your team is you (Forge's `YourTeamCtrl`).
        if (prop == QLatin1String("YouCtrl") || prop == QLatin1String("YourTeamCtrl")) {
            m = card.youControl ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy TriggeredDefendingPlayer")) {
            // Controlled by the player (or planeswalker controller) the trigger's attacker is attacking.
            m = !card.triggeredDefenderKnown         ? Match::Unknown
                : card.controlledByTriggeredDefender ? Match::Yes
                                                     : Match::No;
        } else if (prop == QLatin1String("modified") || prop == QLatin1String("!modified")) {
            m = !card.modifiedKnown                                      ? Match::Unknown
                : (card.modified == (prop == QLatin1String("modified"))) ? Match::Yes
                                                                         : Match::No;
        } else if (prop == QLatin1String("OppCtrl") || prop == QLatin1String("YouDontCtrl")) {
            m = card.youControl ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("YouOwn")) {
            m = !card.ownerKnown ? Match::Unknown : card.youOwn ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("YouDontOwn")) {
            // Owned by someone else; unanswerable where the server doesn't know the owner (a battlefield permanent
            // can have changed hands, and its owner is not tracked there).
            m = !card.ownerKnown ? Match::Unknown : card.youOwn ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("TargetedPlayerCtrl") || prop == QLatin1String("ControlledBy Targeted") ||
                   prop == QLatin1String("ControlledBy TargetedPlayer")) {
            // Controlled by the player the effect targets; unanswerable when the effect has no player target.
            m = !card.targetPlayerKnown ? Match::Unknown : card.controlledByTarget ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy TargetedController")) {
            m = !card.targetedControllerKnown         ? Match::Unknown
                : card.controlledByTargetedController ? Match::Yes
                                                      : Match::No;
        } else if (prop == QLatin1String("ControlledBy TargetedOrController")) {
            m = !card.targetedOrControllerKnown         ? Match::Unknown
                : card.controlledByTargetedOrController ? Match::Yes
                                                        : Match::No;
        } else if (prop == QLatin1String("NotDefinedTargeted")) {
            m = !card.targetedCardKnown ? Match::Unknown : card.isTargetedCard ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("targetedBy")) {
            m = !card.targetedCardKnown ? Match::Unknown : card.isTargetedCard ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("TargetedPlayerOwn")) {
            m = !card.ownedByTargetKnown ? Match::Unknown : card.ownedByTarget ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy ChosenPlayer")) {
            m = !card.chosenPlayerKnown ? Match::Unknown : card.controlledByChosenPlayer ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy ParentTarget")) {
            m = !card.parentTargetKnown ? Match::Unknown : card.controlledByParentTarget ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy TriggeredTarget")) {
            // Controlled by the player a DamageDone trigger's damage went to; unanswerable anywhere else.
            m = !card.triggeredTargetKnown ? Match::Unknown : card.controlledByTriggeredTarget ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy TriggeredPlayer")) {
            // Controlled by an offered trigger's event player; unanswerable outside a trigger's resolve.
            m = !card.triggeredPlayerKnown ? Match::Unknown : card.controlledByTriggeredPlayer ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy Spawner>TriggeredTarget")) {
            // The damaged player of the trigger that spawned this reflexive one; unanswerable anywhere else.
            m = !card.spawnerTargetKnown ? Match::Unknown : card.controlledBySpawnerTarget ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy Spawner>TriggeredDefendingPlayer")) {
            m = !card.spawnerDefenderKnown ? Match::Unknown : card.controlledBySpawnerDefender ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy Spawner>TriggeredPlayer")) {
            m = !card.spawnerPlayerKnown ? Match::Unknown : card.controlledBySpawnerPlayer ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ControlledBy Remembered")) {
            // Controlled by a player an Effect remembered (RememberObjects$ TriggeredPlayer); unanswerable outside
            // that effect's own static being judged.
            m = !card.rememberedPlayerKnown         ? Match::Unknown
                : card.controlledByRememberedPlayer ? Match::Yes
                                                    : Match::No;
        } else if (prop == QLatin1String("OppOwn")) {
            m = !card.ownerKnown ? Match::Unknown : card.youOwn ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("Other") || prop == QLatin1String("StrictlyOther")) {
            m = card.isSource ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("inZoneStack")) {
            m = card.onStackZone ? Match::Yes : Match::No; // I-009
        } else if (prop == QLatin1String("Self") || prop == QLatin1String("StrictlySelf")) {
            m = card.isSource ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("EquippedBy") || prop == QLatin1String("EnchantedBy") ||
                   prop == QLatin1String("AttachedBy")) {
            m = card.sourceAttachedTo ? Match::Yes : Match::No;
        } else if (QString from; parseEnteredProp(prop, from, enteredNegated)) {
            // THIS-TURN-ENTERED: it entered its current zone this turn (from @p from when named).
            const bool held = card.enteredThisTurn && (from.isEmpty() || card.enteredFromZone == from);
            m = !card.enteredKnown ? Match::Unknown : (held != enteredNegated) ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("firstTurnControlled")) {
            // Controlled by its controller continuously since that player's most recent turn began (CR 302.6, the
            // inverse of summoning sickness); unknown where the server does not read the flag.
            m = !card.controlledSinceTurnKnown  ? Match::Unknown
                : card.controlledSinceTurnStart ? Match::Yes
                                                : Match::No;
        } else if (prop == QLatin1String("CastSaSource") || prop == QLatin1String("CastSaSource$CardManaCost")) {
            // Q1b: the card is the resolving source itself, or (the `$CardManaCost` form) costs what it costs. Only
            // a caller that compared the card with the source can answer; elsewhere it is Unknown, never "every".
            const bool byCost = prop.endsWith(QLatin1String("$CardManaCost"));
            const bool known = byCost ? card.castSaSourceManaCostKnown : card.castSaSourceKnown;
            const bool holds = byCost ? card.castSaSourceManaCost : card.castSaSource;
            m = !known ? Match::Unknown : holds ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("attackedThisTurn") || prop == QLatin1String("!attackedThisTurn")) {
            m = !card.attackedKnown                                                      ? Match::Unknown
                : (card.attackedThisTurn == (prop == QLatin1String("attackedThisTurn"))) ? Match::Yes
                                                                                         : Match::No;
        } else if (prop == QLatin1String("faceDown") || prop == QLatin1String("!faceDown")) {
            // FACEDOWN-SELECTOR: the permanent (or last-known card) is face down; unknown where the server didn't read
            // it.
            m = !card.faceDownKnown                                      ? Match::Unknown
                : (card.faceDown == (prop == QLatin1String("faceDown"))) ? Match::Yes
                                                                         : Match::No;
        } else if (prop == QLatin1String("IsRingbearer") || prop == QLatin1String("!IsRingbearer")) {
            m = !card.ringbearerKnown                                            ? Match::Unknown
                : (card.isRingbearer == (prop == QLatin1String("IsRingbearer"))) ? Match::Yes
                                                                                 : Match::No;
        } else if (prop == QLatin1String("isDamaged") || prop == QLatin1String("!isDamaged")) {
            // Damage currently marked on it (the server fills dealtDamage from card->getDamage() > 0, so removed or
            // healed damage no longer counts; the same fact wasDealtDamageThisTurn reads).
            m = !card.dealtDamageKnown                                       ? Match::Unknown
                : (card.dealtDamage == (prop == QLatin1String("isDamaged"))) ? Match::Yes
                                                                             : Match::No;
        } else if (QString cmpOp; parsePowerVsToughness(prop, cmpOp)) {
            if (!card.powerKnown) { // powerKnown covers both power and toughness
                m = Match::Unknown;
            } else {
                const bool holds = cmpOp == QLatin1String("GE")   ? card.power >= card.toughness
                                   : cmpOp == QLatin1String("LE") ? card.power <= card.toughness
                                   : cmpOp == QLatin1String("LT") ? card.power < card.toughness
                                   : cmpOp == QLatin1String("GT") ? card.power > card.toughness
                                                                  : card.power == card.toughness;
                m = holds ? Match::Yes : Match::No;
            }
        } else if (prop == QLatin1String("wasDealtDamageThisTurn")) {
            m = !card.dealtDamageKnown ? Match::Unknown : card.dealtDamage ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("equipped") || prop == QLatin1String("!equipped")) {
            m = !card.equippedKnown                                      ? Match::Unknown
                : (card.equipped == (prop == QLatin1String("equipped"))) ? Match::Yes
                                                                         : Match::No;
        } else if (prop == QLatin1String("enchanted") || prop == QLatin1String("!enchanted")) {
            m = !card.enchantedKnown                                       ? Match::Unknown
                : (card.enchanted == (prop == QLatin1String("enchanted"))) ? Match::Yes
                                                                           : Match::No;
        } else if (prop == QLatin1String("HasCounters") || prop == QLatin1String("!HasCounters")) {
            // Any counter of any kind: one counter the server tracks by name is certain; none is certain only when
            // every counter on the card is named.
            const bool any = !card.counters.isEmpty();
            const bool want = prop == QLatin1String("HasCounters");
            m = any                  ? (want ? Match::Yes : Match::No)
                : card.countersKnown ? (want ? Match::No : Match::Yes)
                                     : Match::Unknown;
        } else if (prop == QLatin1String("Paired")) {
            // E3: Soulbond: the card is paired with another creature. Only a recorded pair is certain.
            m = card.paired ? Match::Yes : Match::Unknown;
        } else if (prop == QLatin1String("PairedWith")) {
            // E3: the card is paired with the selector's source (its partner).
            m = card.pairedWithSource ? Match::Yes : Match::Unknown;
        } else if (parseChosenModeProp(prop, chosenMode)) {
            m = !card.sourceChosenModeKnown           ? Match::Unknown
                : card.sourceChosenMode.isEmpty()     ? Match::No
                : card.sourceChosenMode == chosenMode ? Match::Yes
                                                      : Match::No;
        } else if (prop == QLatin1String("IsMonstrous")) {
            m = !card.monstrousKnown ? Match::Unknown : card.monstrous ? Match::Yes : Match::No;
        } else if (!attachedToWord(prop).isEmpty()) {
            // Not attached (or attached to a player) is a firm No; the host is read from its own facts, never
            // recursively.
            const QString word = attachedToWord(prop);
            if (!card.attachedKnown) {
                m = Match::Unknown;
            } else if (!card.attached) {
                m = Match::No;
            } else if (word == QLatin1String("Permanent") || word == QLatin1String("Card")) {
                m = Match::Yes; // a card attached to a permanent: the host is on the battlefield
            } else if (!card.attachedToTypesKnown) {
                m = Match::Unknown;
            } else {
                CardFacts host;
                host.typesKnown = true;
                host.types = card.attachedToTypes;
                host.changeling = card.attachedToChangeling;
                host.typesMutable = card.typesMutable;
                m = hasType(host, word);
            }
        } else if (prop == QLatin1String("Attached") || prop == QLatin1String("!Attached")) {
            m = !card.attachedKnown                                      ? Match::Unknown
                : (card.attached == (prop == QLatin1String("Attached"))) ? Match::Yes
                                                                         : Match::No;

        } else if (prop == QLatin1String("!EquippedBy") || prop == QLatin1String("!EnchantedBy") ||
                   prop == QLatin1String("!AttachedBy")) {
            m = card.sourceAttachedTo ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("tapped")) {
            m = card.tapped ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("untapped")) {
            m = card.tapped ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("DefenderCtrl")) {
            m = !card.defenderKnown ? Match::Unknown : card.defenderCtrl ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("attacking")) {
            m = card.attacking ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("attackedThisCombat")) {
            // The combat state still lists the attacker through the end of combat step (before it is reset).
            m = card.attacking ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockedThisCombat")) {
            m = !card.blockingKnown ? Match::Unknown : card.blocking ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("unblocked")) {
            m = !card.unblockedKnown ? Match::Unknown : card.unblocked ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blocked")) {
            m = !card.blockedKnown ? Match::Unknown : card.blocked ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockingSource")) {
            m = !card.blockingSourceKnown ? Match::Unknown : card.blockingSource ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockedBySource") || prop == QLatin1String("blockedBySourceLKI")) {
            // The LKI form reads the same combat entry; a source that left the battlefield leaves it unknown.
            m = !card.blockedBySourceKnown ? Match::Unknown : card.blockedBySource ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockedThisTurn")) {
            m = !card.blockedThisTurnKnown ? Match::Unknown : card.blockedThisTurn ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockingRemembered")) {
            m = !card.blockingRememberedKnown ? Match::Unknown : card.blockingRemembered ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockedRemembered")) {
            m = !card.blockedRememberedKnown ? Match::Unknown : card.blockedRemembered ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockedByRemembered")) {
            m = !card.blockedByRememberedKnown ? Match::Unknown : card.blockedByRemembered ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("blockingTriggeredAttacker")) {
            m = !card.blockingTriggeredAttackerKnown ? Match::Unknown
                : card.blockingTriggeredAttacker     ? Match::Yes
                                                     : Match::No;
        } else if (prop == QLatin1String("attackingYou")) {
            m = !card.attackingYouKnown ? Match::Unknown : card.attackingYou ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("!attackingYou")) {
            m = !card.attackingYouKnown ? Match::Unknown : card.attackingYou ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("blocking")) {
            m = !card.blockingKnown ? Match::Unknown : card.blocking ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("IsCommander")) {
            m = !card.commanderKnown ? Match::Unknown : card.isCommander ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("IsNotCommander")) {
            m = !card.commanderKnown ? Match::Unknown : card.isCommander ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("ChosenType")) {
            // The card has the type its source chose; with nothing chosen it matches nothing.
            m = !card.sourceChosenKnown           ? Match::Unknown
                : card.sourceChosenType.isEmpty() ? Match::No
                                                  : hasType(card, card.sourceChosenType);
        } else if (prop == QLatin1String("IsNotChosenType")) {
            // The card lacks the type its source chose. With nothing chosen (or no source to read) it is unknown, not
            // a match: "not the chosen type" must never read as "every creature" when the choice was never made.
            if (!card.sourceChosenKnown || card.sourceChosenType.isEmpty()) {
                m = Match::Unknown;
            } else {
                const Match has = hasType(card, card.sourceChosenType);
                m = has == Match::Unknown ? Match::Unknown : has == Match::Yes ? Match::No : Match::Yes;
            }
        } else if (prop == QLatin1String("ChosenColor")) {
            // CHOSEN-STATE: the card is of the colour its source chose; with nothing chosen it matches nothing.
            m = !card.sourceChosenKnown                                             ? Match::Unknown
                : card.sourceChosenColor.isEmpty()                                  ? Match::No
                : !card.colorsKnown                                                 ? Match::Unknown
                : card.colors.contains(card.sourceChosenColor, Qt::CaseInsensitive) ? Match::Yes
                                                                                    : Match::No;
        } else if (prop == QLatin1String("NamedCard")) {
            // E7: the card bears the name its source stored; with nothing named it matches nothing, and with no source
            // to read it stays Unknown (never "every card").
            m = !card.sourceChosenKnown           ? Match::Unknown
                : card.sourceChosenName.isEmpty() ? Match::No
                                                  : namedMatch(card, card.sourceChosenName);
        } else if (prop == QLatin1String("ChosenCard")) {
            m = !card.chosenCardKnown ? Match::Unknown : card.isChosenCard ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("!ChosenCard") || prop == QLatin1String("nonChosenCard")) {
            m = !card.chosenCardKnown ? Match::Unknown : card.isChosenCard ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("ChosenCtrl")) {
            // J5d: controlled by the player an earlier ChoosePlayer picked (the same fact as `ControlledBy
            // ChosenPlayer`).
            m = !card.chosenPlayerKnown ? Match::Unknown : card.controlledByChosenPlayer ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("DrawnThisTurn")) {
            m = !card.drawnKnown ? Match::Unknown : card.drawnThisTurn ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("suspended")) {
            // Face up in exile with a time counter (the server's representation of suspend).
            m = !card.suspendedKnown ? Match::Unknown : card.suspended ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("AdventureCard")) {
            m = !card.adventureCardKnown ? Match::Unknown : card.adventureCard ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("ThisTurnEnteredYourHand")) {
            m = !card.enteredYourHandKnown ? Match::Unknown : card.enteredYourHand ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("CrewedThisTurn")) {
            m = !card.crewedThisTurnKnown ? Match::Unknown : card.crewedThisTurn ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("inZoneHand") || prop == QLatin1String("inZoneGraveyard") ||
                   prop == QLatin1String("inZoneExile")) {
            // Q1c: the zone the caller read for the card (`hand`, `grave`, `rfg`); unknown where it was not read.
            const QString want = prop == QLatin1String("inZoneHand")        ? QStringLiteral("hand")
                                 : prop == QLatin1String("inZoneGraveyard") ? QStringLiteral("grave")
                                                                            : QStringLiteral("rfg");
            m = card.zoneName.isEmpty() ? Match::Unknown : card.zoneName == want ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("inZoneBattlefield")) {
            // On the battlefield: neither on the stack nor counted from a graveyard / hand (see `Permanent`).
            m = (!card.onStackZone && !card.offBattlefield) ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("IsRemembered") || prop == QLatin1String("Remembered") ||
                   prop == QLatin1String("IsTriggerRemembered")) {
            m = !card.rememberedKnown ? Match::Unknown : card.isRemembered ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("!IsRemembered")) {
            m = !card.rememberedKnown ? Match::Unknown : card.isRemembered ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("TriggeredCards")) {
            // One of the ChangesZoneAll batch cards the trigger matched; unanswerable outside such a trigger.
            m = !card.triggeredCardsKnown ? Match::Unknown : card.isTriggeredCardsMember ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("IsImprinted")) {
            m = !card.imprintedKnown ? Match::Unknown : card.isImprinted ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("!IsImprinted")) {
            m = !card.imprintedKnown ? Match::Unknown : card.isImprinted ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("ExiledWithSource")) {
            m = !card.exiledWithSourceKnown ? Match::Unknown : card.exiledWithSource ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("!ExiledWithSource")) {
            m = !card.exiledWithSourceKnown ? Match::Unknown : card.exiledWithSource ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("nonToken") || prop == QLatin1String("!token")) {
            m = !card.tokenKnown ? Match::Unknown : card.isToken ? Match::No : Match::Yes;
        } else if (prop == QLatin1String("kicked")) {
            m = !card.kickedKnown ? Match::Unknown : card.kicked ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("evoked")) {
            m = !card.evokedKnown ? Match::Unknown : card.evoked ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("wasCastFromHand")) {
            m = !card.castFromKnown                          ? Match::Unknown
                : card.castFromZone == QLatin1String("hand") ? Match::Yes
                                                             : Match::No;
        } else if (prop == QLatin1String("wasCastFromYourHand") || prop == QLatin1String("wasCastFromYourHandByYou")) {
            // A spell comes out of the caster's own hand, so "your hand" and "by you" are the one test: you cast it
            // from hand.
            m = !card.castFromKnown                                             ? Match::Unknown
                : card.castFromZone == QLatin1String("hand") && card.youControl ? Match::Yes
                                                                                : Match::No;
        } else if (prop == QLatin1String("!wasCastFromYourHand")) {
            // Not cast from your hand. A card the server never saw cast (castFromKnown false) is Unknown, not "not cast
            // from hand": the same rule as the positive form.
            m = !card.castFromKnown                                             ? Match::Unknown
                : card.castFromZone == QLatin1String("hand") && card.youControl ? Match::No
                                                                                : Match::Yes;
        } else if (prop == QLatin1String("wasCastFromExile")) {
            m = !card.castFromKnown                         ? Match::Unknown
                : card.castFromZone == QLatin1String("rfg") ? Match::Yes
                                                            : Match::No;
        } else if (prop == QLatin1String("wasCastFromGraveyard")) {
            m = !card.castFromKnown                           ? Match::Unknown
                : card.castFromZone == QLatin1String("grave") ? Match::Yes
                                                              : Match::No;
        } else if (prop == QLatin1String("wasCast")) {
            // WASCAST-SELECTORS: the spell was cast from anywhere. Unknown for a card the server never saw cast: it
            // might be a permanent put onto the battlefield, so "not cast" cannot be said.
            m = card.castFromKnown ? Match::Yes : Match::Unknown;
        } else if (prop == QLatin1String("wasCastByYou")) {
            // The caster is the spell's controller (as for wasCastFromYourHandByYou).
            m = !card.castFromKnown ? Match::Unknown : card.youControl ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("wasCastFromYourGraveyard") ||
                   prop == QLatin1String("wasCastFromYourGraveyardByYou")) {
            m = !card.castFromKnown                                              ? Match::Unknown
                : card.castFromZone == QLatin1String("grave") && card.youControl ? Match::Yes
                                                                                 : Match::No;
        } else if (prop == QLatin1String("wasCastFromGraveyardByYou")) {
            // CS4: from any graveyard, cast by the source's controller (the spell's controller is its caster).
            m = !card.castFromKnown                                              ? Match::Unknown
                : card.castFromZone == QLatin1String("grave") && card.youControl ? Match::Yes
                                                                                 : Match::No;
        } else if (prop == QLatin1String("wasCastFromTheirHand")) {
            // CS4: cast from the caster's own hand. A spell leaves its caster's hand (or another player's, which the
            // cast record does not tell apart), so this is the hand test without the "you" half.
            m = !card.castFromKnown                          ? Match::Unknown
                : card.castFromZone == QLatin1String("hand") ? Match::Yes
                                                             : Match::No;
        } else if (prop == QLatin1String("wasCastFromYourLibrary")) {
            m = !card.castFromKnown                                             ? Match::Unknown
                : card.castFromZone == QLatin1String("deck") && card.youControl ? Match::Yes
                                                                                : Match::No;
        } else if (prop == QLatin1String("wasCastFromCommand")) {
            m = !card.castFromKnown                             ? Match::Unknown
                : card.castFromZone == QLatin1String("command") ? Match::Yes
                                                                : Match::No;
        } else if (prop == QLatin1String("hasXCost")) {
            // An X shard in the printed mana cost; Unknown when the server can't say what the cost is.
            m = !card.manaCostKnown                           ? Match::Unknown
                : ManaCost::parse(card.manaCost).xCount() > 0 ? Match::Yes
                                                              : Match::No;
        } else if (prop == QLatin1String("token")) {
            m = !card.tokenKnown ? Match::Unknown : card.isToken ? Match::Yes : Match::No;
        } else if (prop == QLatin1String("Historic")) {
            // Legendary, an artifact, or a Saga (CR 700.6).
            m = Match::No;
            for (const char *word : {"Legendary", "Artifact", "Saga"}) {
                const Match t = hasType(card, QLatin1String(word));
                if (t == Match::Yes) {
                    m = Match::Yes;
                    break;
                }
                if (t == Match::Unknown) {
                    m = Match::Unknown;
                }
            }
        } else if (prop == QLatin1String("Outlaw")) {
            m = outlawMatch(card);
        } else if (prop == QLatin1String("nonOutlaw")) {
            m = notType(outlawMatch(card));
        } else if (prop == QLatin1String("Permanent")) {
            m = permanentPropMatch(card);
        } else if (prop == QLatin1String("nonPermanent")) {
            m = notType(permanentPropMatch(card));
        } else if (prop == QLatin1String("hasABasicLandType")) {
            // Has at least one basic land type (Plains, Island, Swamp, Mountain or Forest), whatever its card types.
            m = Match::No;
            for (const char *basic : {"Plains", "Island", "Swamp", "Mountain", "Forest"}) {
                const Match t = hasType(card, QLatin1String(basic));
                if (t == Match::Yes) {
                    m = Match::Yes;
                    break;
                }
                if (t == Match::Unknown) {
                    m = Match::Unknown;
                }
            }
        } else if (QString stat, keyword; true) {
            bool flag = false;
            bool isX = false;
            int number = 0;
            QString numOp;
            if (isColorProp(prop)) {
                m = colorPropMatch(prop, card);
            } else if (parseNumeric(prop, stat, numOp, number, isX, true, true, true)) {
                const std::optional<int> xValue = card.xValue ? card.xValue : boundX;
                // Q1a: `basePower` / `baseToughness` are the printed P/T (no counters or pumps); `numColors` counts the
                // card's colours.
                bool statKnown = card.powerKnown;
                int have = card.toughness;
                if (stat == QLatin1String("cmc")) {
                    statKnown = card.cmcKnown;
                    have = card.cmc;
                } else if (stat == QLatin1String("power")) {
                    have = card.power;
                } else if (stat == QLatin1String("basePower") || stat == QLatin1String("baseToughness")) {
                    statKnown = card.basePowerKnown;
                    have = stat == QLatin1String("basePower") ? card.basePower : card.baseToughness;
                } else if (stat == QLatin1String("numColors")) {
                    statKnown = card.colorsKnown;
                    have = static_cast<int>(card.colors.size());
                }
                const bool known = statKnown && (!isX || xValue.has_value());
                if (!known) {
                    m = Match::Unknown;
                } else {
                    const int rhs = isX ? *xValue : number;
                    const bool holds = numOp == QLatin1String("GE")   ? have >= rhs
                                       : numOp == QLatin1String("LE") ? have <= rhs
                                       : numOp == QLatin1String("LT") ? have < rhs
                                       : numOp == QLatin1String("GT") ? have > rhs
                                                                      : have == rhs;
                    m = holds ? Match::Yes : Match::No;
                }
            } else if (parseKeywordProp(prop, keyword, flag)) {
                m = flag ? notType(hasKeywordFact(card, keyword)) : hasKeywordFact(card, keyword);
            } else if (QString op, kind; parseCounterProp(prop, op, number, kind)) {
                const int have = card.counters.value(kind, 0);
                const bool holds = op == QLatin1String("GE")   ? have >= number
                                   : op == QLatin1String("LE") ? have <= number
                                   : op == QLatin1String("LT") ? have < number
                                   : op == QLatin1String("GT") ? have > number
                                   : op == QLatin1String("NE") ? have != number
                                                               : have == number;
                // A counter the server does not track by name may be on the card: without the full picture only a
                // "has at least" that already holds is certain.
                m = (holds && op == QLatin1String("GE")) ? Match::Yes
                    : card.countersKnown                 ? (holds ? Match::Yes : Match::No)
                                                         : Match::Unknown;
            } else if (typeProps().contains(prop) || subtypeProps().contains(prop)) {
                m = hasType(card, prop);
            } else if (prop.startsWith(QLatin1String("non")) &&
                       (typeProps().contains(prop.mid(3)) || subtypeProps().contains(prop.mid(3)))) {
                m = notType(hasType(card, prop.mid(3)));
            } else if (QString name; parseNamedProp(prop, name)) {
                m = namedMatch(card, name);
            } else if (const TriggerObject object = triggerObjectOf(prop); object != TriggerObject::None) {
                // Q1b: the card is that object of the offered trigger; `!` negates it generically below.
                m = matchTriggerObject(card, object);
            } else if (SharesKind sk = SharesKind::None; true) {
                if (QString sref; parseSharesProp(prop, sk, sref)) {
                    m = sk == SharesKind::SharesName         ? matchSharesName(card, sref)
                        : sk == SharesKind::DoesNotShareName ? notType(matchSharesName(card, sref))
                        : sk == SharesKind::SharesCardType   ? matchSharesCardType(card, sref)
                        : sk == SharesKind::SharesColor      ? matchSharesColor(card, sref)
                                                             : matchSharesCreatureType(card, sref);
                } else if (prop.size() > 1 && prop.startsWith(QLatin1Char('!'))) {
                    m = notType(matchProp(prop.mid(1), card, boundX)); // generic negation: Unknown stays Unknown
                } else {
                    m = Match::Unknown; // a property the server does not know can't be answered
                }
            }
        }
        return m;
    }
}

Match ValidSelector::matches(const CardFacts &card) const
{
    Match result = Match::No;
    for (const Term &term : alternatives) {
        const Match m = matchTerm(term, card, boundX);
        if (m == Match::Yes) {
            return Match::Yes;
        }
        if (m == Match::Unknown) {
            result = Match::Unknown;
        }
    }
    if (result == Match::Unknown) {
        reportGap(QStringLiteral("valid:unknown"), source); // GAP-LOG
    }
    return result;
}

} // namespace rules
