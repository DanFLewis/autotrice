// W20-7 sharesNameWith / sharesCreatureTypeWith: valid:sharesNameWith, valid:doesNotShareNameWith,
// valid:sharesCreatureTypeWith Scripts and CardFacts are made-up cards.

#include <gtest/gtest.h>
#include <libcockatrice/rules/card_script.h>
#include <libcockatrice/rules/script_support.h>
#include <libcockatrice/rules/trigger_spellcast.h>
#include <libcockatrice/rules/turn_history.h>
#include <libcockatrice/rules/valid_selector.h>

using namespace rules;

namespace
{
bool supported(const char *ability, const char *extra = "")
{
    const QString text = QStringLiteral("Name:Test\nManaCost:1\nTypes:Sorcery\nA:SP$ ") + QString::fromLatin1(ability) +
                         QLatin1Char('\n') + QString::fromLatin1(extra);
    const FaceSupport s = checkSupport(CardScript::parse(text).faces[0]);
    return s.abilities.size() == 1 && s.abilities[0].supported;
}

CardFacts makeCard(const QString &name, const QStringList &types, bool nameless = false)
{
    CardFacts f;
    f.typesKnown = true;
    f.types = types;
    f.nameless = nameless;
    f.nameKnown = !nameless && !name.isEmpty();
    f.name = nameless ? QString() : name;
    f.tokenKnown = true;
    return f;
}
} // namespace

TEST(ValidSelectorSharesTest, SupportedAndUnsupportedForms)
{
    for (const char *sel : {"Creature.sharesCreatureTypeWith",
                            "Creature.sharesCreatureTypeWith+Other",
                            "Creature.sharesCreatureTypeWith Self",
                            "Creature.sharesCreatureTypeWith Enchanted",
                            "Creature.sharesCreatureTypeWith Equipped",
                            "Creature.!sharesCreatureTypeWith",
                            "Creature.!sharesCreatureTypeWith Equipped",
                            "Card.sharesNameWith",
                            "Card.sharesNameWith Self",
                            "Card.!sharesNameWith Self",
                            "Card.doesNotShareNameWith Self",
                            "Card.sharesNameWith Enchanted",
                            "Card.sharesNameWith Equipped",
                            "Card.sharesNameWith Targeted",
                            "Card.sharesNameWith TriggeredCard",
                            "Card.sharesNameWith TriggeredCardLKICopy",
                            "Creature.sharesCreatureTypeWith TriggeredCardLKICopy",
                            "Card.sharesCardTypeWith TriggeredCardLKICopy",
                            "Card.sharesNameWith ChosenCard",
                            "Card.sharesNameWith Imprinted",
                            "Card.sharesNameWith YourGraveyard",
                            "Card.sharesNameWith Graveyard",
                            "Card.sharesNameWith Battlefield",
                            "Card.sharesNameWith NonToken",
                            "Card.sharesCardTypeWith Remembered",
                            "Card.sharesCardTypeWith TriggeredCards",
                            "Card.sharesCardTypeWith Sacrificed",
                            "Card.sharesCardTypeWith Exiled",
                            "Card.sharesCardTypeWith Discarded",
                            "Card.sharesCardTypeWith TriggeredAttacker",
                            "Card.sharesCardTypeWith TriggeredAttackerLKICopy",
                            "Card.sharesCardTypeWith",
                            "Creature.sharesCreatureTypeWith Remembered",
                            "Enchantment.YouCtrl+doesNotShareNameWith OtherYourBattlefield",
                            "Room.doesNotShareNameWith Room.YouCtrl"}) {
        const ValidSelector parsed = ValidSelector::parse(QString::fromLatin1(sel));
        EXPECT_TRUE(parsed.isSupported()) << sel << " -> " << parsed.unsupported.join(", ").toStdString();
    }

    for (const char *sel : {"Card.sharesNameWith MostProminentColor", "Creature.sharesCreatureTypeWithAll Tapped",
                            "Card.sharesNameWith Bogus"}) {
        EXPECT_FALSE(ValidSelector::parse(QString::fromLatin1(sel)).isSupported()) << sel;
    }

    EXPECT_TRUE(supported("PeekAndReveal | RevealValid$ Card.sharesCreatureTypeWith"));
    EXPECT_TRUE(supported("DestroyAll | ValidCards$ Permanent.sharesNameWith Self"));
    EXPECT_TRUE(supported("CopyPermanent | ValidTgts$ Enchantment.YouCtrl+doesNotShareNameWith OtherYourBattlefield"));
    EXPECT_TRUE(supported("DestroyAll | ValidCards$ Creature.sharesNameWith Targeted"));
}

TEST(ValidSelectorSharesTest, SharesNameWithNamelessAndUnknownRules)
{
    const ValidSelector sharesSelf = ValidSelector::parse(QStringLiteral("Card.sharesNameWith Self"));
    const ValidSelector notSelf = ValidSelector::parse(QStringLiteral("Card.doesNotShareNameWith Self"));
    const ValidSelector sharesGy = ValidSelector::parse(QStringLiteral("Card.sharesNameWith YourGraveyard"));
    const ValidSelector notGy = ValidSelector::parse(QStringLiteral("Card.doesNotShareNameWith YourGraveyard"));

    // CR 201.2 / 708.2: a face-down (nameless) candidate shares a name with nothing, even when the ref is unknown.
    const CardFacts faceDown = makeCard(QStringLiteral("Test Bear"), {"Creature"}, true);
    EXPECT_EQ(sharesSelf.matches(faceDown), Match::No);
    EXPECT_EQ(notSelf.matches(faceDown), Match::Yes);
    EXPECT_EQ(sharesGy.matches(faceDown), Match::No);
    EXPECT_EQ(notGy.matches(faceDown), Match::Yes);

    // Unreadable candidate name (not nameless) stays Unknown.
    CardFacts unreadable = makeCard(QString(), {"Creature"}, false);
    unreadable.yourGraveyardNames.known = true;
    EXPECT_EQ(sharesSelf.matches(unreadable), Match::Unknown);
    EXPECT_EQ(notGy.matches(unreadable), Match::Unknown);

    // Known candidate, unknown reference -> Unknown unless candidate name is already in partial ref set.
    CardFacts bear = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
    EXPECT_EQ(sharesSelf.matches(bear), Match::Unknown);
    EXPECT_EQ(notSelf.matches(bear), Match::Unknown);
    bear.yourGraveyardNames.known = false;
    bear.yourGraveyardNames.names = {QStringLiteral("Test Bear")};
    EXPECT_EQ(sharesGy.matches(bear), Match::Yes);
    EXPECT_EQ(notGy.matches(bear), Match::No);
    bear.yourGraveyardNames.names = {QStringLiteral("Test Wolf")};
    EXPECT_EQ(sharesGy.matches(bear), Match::Unknown);
    EXPECT_EQ(notGy.matches(bear), Match::Unknown);

    // Empty known reference set (e.g. empty graveyard or nameless Self): definite No / Yes.
    bear.yourGraveyardNames.known = true;
    bear.yourGraveyardNames.names.clear();
    EXPECT_EQ(sharesGy.matches(bear), Match::No);
    EXPECT_EQ(notGy.matches(bear), Match::Yes);
    bear.sourceNameRef.known = true;
    EXPECT_EQ(sharesSelf.matches(bear), Match::No);
    EXPECT_EQ(notSelf.matches(bear), Match::Yes);

    // Match against Self.
    bear.sourceNameRef.names = {QStringLiteral("Test Bear")};
    EXPECT_EQ(sharesSelf.matches(bear), Match::Yes);
    EXPECT_EQ(notSelf.matches(bear), Match::No);
}

TEST(ValidSelectorSharesTest, SplitAndRoomNames)
{
    const ValidSelector notRoom = ValidSelector::parse(QStringLiteral("Room.doesNotShareNameWith Room.YouCtrl"));
    CardFacts roomInLib = makeCard(QStringLiteral("Left Door // Right Door"), {"Enchantment", "Room"});
    roomInLib.nameBothHalves = true;
    roomInLib.roomYouCtrlNames.known = true;
    roomInLib.roomYouCtrlNames.names = {QStringLiteral("Left Door")};
    EXPECT_EQ(notRoom.matches(roomInLib), Match::No);

    roomInLib.roomYouCtrlNames.names = {QStringLiteral("Other Door")};
    EXPECT_EQ(notRoom.matches(roomInLib), Match::Yes);

    // Ambiguous split card (not marked nameBothHalves) vs one half is Unknown.
    CardFacts split = makeCard(QStringLiteral("Fire // Ice"), {"Instant"});
    split.battlefieldNames.known = true;
    split.battlefieldNames.names = {QStringLiteral("Fire")};
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.sharesNameWith Battlefield")).matches(split), Match::Unknown);
}

TEST(ValidSelectorSharesTest, SharesCreatureTypeWithSubtypesChangelingAndMutable)
{
    const ValidSelector sharesBare = ValidSelector::parse(QStringLiteral("Card.sharesCreatureTypeWith"));
    const ValidSelector sharesEquipped =
        ValidSelector::parse(QStringLiteral("Creature.sharesCreatureTypeWith Equipped"));
    const ValidSelector notEquipped = ValidSelector::parse(QStringLiteral("Creature.!sharesCreatureTypeWith Equipped"));

    CardFacts bear = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
    EXPECT_EQ(sharesBare.matches(bear), Match::Unknown);

    bear.sourceTypeRef.known = true;
    bear.sourceTypeRef.types = {"Creature", "Bear"};
    EXPECT_EQ(sharesBare.matches(bear), Match::Yes);

    // Non-creature subtypes (Equipment) and card types (Artifact, Creature) do NOT share a creature type.
    CardFacts eqBeast = makeCard(QStringLiteral("Eq Beast"), {"Artifact", "Creature", "Equipment", "Beast"});
    eqBeast.attachedHostTypeRef.known = true;
    eqBeast.attachedHostTypeRef.types = {"Artifact", "Creature", "Equipment", "Construct"};
    EXPECT_EQ(sharesEquipped.matches(eqBeast), Match::No);
    EXPECT_EQ(notEquipped.matches(eqBeast), Match::Yes);

    // Kindred / Tribal has creature subtypes (CR 205.3m).
    CardFacts kindred = makeCard(QStringLiteral("Kindred Bear"), {"Kindred", "Sorcery", "Bear"});
    kindred.sourceTypeRef.known = true;
    kindred.sourceTypeRef.types = {"Creature", "Bear"};
    EXPECT_EQ(sharesBare.matches(kindred), Match::Yes);

    // Changeling shares a creature type with any card having at least one creature subtype, but NOT a nameless 2/2.
    CardFacts shifter = makeCard(QStringLiteral("Test Shifter"), {"Creature", "Shapeshifter"});
    shifter.changeling = true;
    shifter.sourceTypeRef.known = true;
    shifter.sourceTypeRef.types = {"Creature", "Elf"};
    EXPECT_EQ(sharesBare.matches(shifter), Match::Yes);
    shifter.sourceTypeRef.types = {"Creature"}; // no creature subtypes (e.g. face-down 2/2)
    EXPECT_EQ(sharesBare.matches(shifter), Match::No);

    // typesMutable on either side -> Unknown.
    shifter.sourceTypeRef.types = {"Creature", "Elf"};
    shifter.sourceTypeRef.typesMutable = true;
    EXPECT_EQ(sharesBare.matches(shifter), Match::Unknown);
    shifter.sourceTypeRef.typesMutable = false;
    shifter.typesMutable = true;
    EXPECT_EQ(sharesBare.matches(shifter), Match::Unknown);
}

TEST(ValidSelectorSharesTest, TriggeredCardLKICopyReadsTheTriggeredCardSlot)
{
    CardFacts card = makeCard("Test Bear", {"Creature", "Bear"});
    card.triggeredCardNames.known = true;
    card.triggeredCardNames.names = {"Test Bear"};
    card.triggeredCardTypeRef.known = true;
    card.triggeredCardTypeRef.types = {"Creature", "Bear"};
    EXPECT_EQ(ValidSelector::parse("Card.sharesNameWith TriggeredCardLKICopy").matches(card), Match::Yes);
    EXPECT_EQ(ValidSelector::parse("Card.sharesCardTypeWith TriggeredCardLKICopy").matches(card), Match::Yes);
    // Without the reference filled by a resolve it stays Unknown, never Yes for everything.
    const CardFacts bare = makeCard("Test Bear", {"Creature", "Bear"});
    EXPECT_EQ(ValidSelector::parse("Card.sharesNameWith TriggeredCardLKICopy").matches(bare), Match::Unknown);
}

TEST(ValidSelectorSharesTest, FirstTurnControlled)
{
    EXPECT_TRUE(ValidSelector::parse("Creature.YouCtrl+firstTurnControlled").isSupported());
    EXPECT_TRUE(ValidSelector::parse("Creature.!firstTurnControlled").isSupported());
    CardFacts f = makeCard("Test Bear", {"Creature"});
    const ValidSelector plain = ValidSelector::parse("Creature.firstTurnControlled");
    const ValidSelector neg = ValidSelector::parse("Creature.!firstTurnControlled");
    EXPECT_EQ(plain.matches(f), Match::Unknown);
    EXPECT_EQ(neg.matches(f), Match::Unknown);
    f.controlledSinceTurnKnown = true;
    f.controlledSinceTurnStart = true;
    EXPECT_EQ(plain.matches(f), Match::Yes);
    EXPECT_EQ(neg.matches(f), Match::No);
    f.controlledSinceTurnStart = false;
    EXPECT_EQ(plain.matches(f), Match::No);
    EXPECT_EQ(neg.matches(f), Match::Yes);
}

TEST(ValidSelectorSharesTest, TriggerObjectProperties)
{
    // `TriggeredCard|Attacker|NewCard|Target` are properties (bare, after a base, or as the base) and the generic `!`
    // negates them.
    for (const char *sel :
         {"Card.TriggeredCard", "Card.!TriggeredCard", "TriggeredCard", "TriggeredAttacker", "TriggeredNewCard",
          "TriggeredTarget", "TriggeredAttacker.Creature", "Creature.!TriggeredTarget"}) {
        const ValidSelector parsed = ValidSelector::parse(QString::fromLatin1(sel));
        EXPECT_TRUE(parsed.isSupported()) << sel << " -> " << parsed.unsupported.join(", ").toStdString();
    }

    CardFacts card = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
    const ValidSelector triggeredCard = ValidSelector::parse(QStringLiteral("Card.TriggeredCard"));
    // Outside an offered trigger's resolve nothing supplied the object: Unknown, never a match.
    EXPECT_EQ(triggeredCard.matches(card), Match::Unknown);
    card.triggeredCardObject.known = true;
    EXPECT_EQ(triggeredCard.matches(card), Match::No);
    card.triggeredCardObject.isObject = true;
    EXPECT_EQ(triggeredCard.matches(card), Match::Yes);
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.!TriggeredCard")).matches(card), Match::No);

    // As a base it still takes other properties: the attacker must also be a creature.
    const ValidSelector attackerCreature = ValidSelector::parse(QStringLiteral("TriggeredAttacker.Creature"));
    card.triggeredAttackerObject.known = true;
    EXPECT_EQ(attackerCreature.matches(card), Match::No) << "a Bear is a creature but not the attacker";
    card.triggeredAttackerObject.isObject = true;
    EXPECT_EQ(attackerCreature.matches(card), Match::Yes);
    card.types = {"Artifact"};
    EXPECT_EQ(attackerCreature.matches(card), Match::No) << "the attacker is not a creature";
    card.types = {"Creature", "Bear"};

    // A target the event had (damage to a player) is known and matches no card: `!TriggeredTarget` is Yes, not Unknown.
    card.triggeredTargetObject.known = true;
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.TriggeredTarget")).matches(card), Match::No);
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.!TriggeredTarget")).matches(card), Match::Yes);
    card.triggeredTargetObject.isObject = true;
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.!TriggeredTarget")).matches(card), Match::No);
}

TEST(ValidSelectorSharesTest, ResolveMemoryRefsReadTheirOwnSets)
{
    // Every reference has its own set: none falls back to another ref, and an unsupplied one is Unknown.
    const QList<QPair<QString, CardFacts::CardSetRef CardFacts::*>> refs = {
        {QStringLiteral("Remembered"), &CardFacts::rememberedRef},
        {QStringLiteral("Sacrificed"), &CardFacts::sacrificedRef},
        {QStringLiteral("Exiled"), &CardFacts::exiledRef},
        {QStringLiteral("Discarded"), &CardFacts::discardedRef},
        {QStringLiteral("TriggeredCards"), &CardFacts::triggeredCardsRef},
        {QStringLiteral("TriggeredAttacker"), &CardFacts::triggeredAttackerRef},
        {QStringLiteral("TriggeredAttackerLKICopy"), &CardFacts::triggeredAttackerRef},
    };
    for (const auto &[word, field] : refs) {
        CardFacts f = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
        const ValidSelector cardType = ValidSelector::parse(QStringLiteral("Card.sharesCardTypeWith ") + word);
        ASSERT_TRUE(cardType.isSupported()) << word.toStdString();
        EXPECT_EQ(cardType.matches(f), Match::Unknown) << word.toStdString();
        (f.*field).types.known = true;
        (f.*field).types.types = {"Artifact"};
        EXPECT_EQ(cardType.matches(f), Match::No) << word.toStdString();
        (f.*field).types.types = {"Creature"};
        EXPECT_EQ(cardType.matches(f), Match::Yes) << word.toStdString();
    }

    // The name and creature-type forms read the same sets; the generic `!` follows.
    CardFacts bear = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
    const ValidSelector name = ValidSelector::parse(QStringLiteral("Card.sharesNameWith Remembered"));
    const ValidSelector creature = ValidSelector::parse(QStringLiteral("Card.sharesCreatureTypeWith Remembered"));
    const ValidSelector negated = ValidSelector::parse(QStringLiteral("Card.!sharesCardTypeWith Remembered"));
    ASSERT_TRUE(name.isSupported());
    ASSERT_TRUE(creature.isSupported());
    ASSERT_TRUE(negated.isSupported());
    EXPECT_EQ(negated.matches(bear), Match::Unknown);
    bear.rememberedRef.names.known = true;
    bear.rememberedRef.names.names = {QStringLiteral("Other")};
    bear.rememberedRef.types.known = true;
    bear.rememberedRef.types.types = {"Enchantment", "Bear"};
    EXPECT_EQ(name.matches(bear), Match::No);
    // An Enchantment's Bear is not a creature subtype: only Creature/Kindred cards have them.
    EXPECT_EQ(creature.matches(bear), Match::No);
    EXPECT_EQ(negated.matches(bear), Match::Yes);
    bear.rememberedRef.types.types = {"Creature", "Bear"};
    EXPECT_EQ(creature.matches(bear), Match::Yes);
    bear.rememberedRef.names.names = {QStringLiteral("Test Bear")};
    EXPECT_EQ(name.matches(bear), Match::Yes);

    // A bare `sharesCardTypeWith` is Self, like the other shares forms.
    CardFacts self = makeCard(QStringLiteral("Test Bear"), {"Creature", "Bear"});
    self.sourceTypeRef.known = true;
    self.sourceTypeRef.types = {"Creature"};
    EXPECT_EQ(ValidSelector::parse(QStringLiteral("Card.sharesCardTypeWith")).matches(self), Match::Yes);
}

TEST(ValidSelectorSharesTest, CastSaSource)
{
    for (const char *sel : {"Card.CastSaSource", "Card.!CastSaSource", "Card.CastSaSource$CardManaCost",
                            "Card.!CastSaSource$CardManaCost"}) {
        const ValidSelector parsed = ValidSelector::parse(QString::fromLatin1(sel));
        EXPECT_TRUE(parsed.isSupported()) << sel << " -> " << parsed.unsupported.join(", ").toStdString();
    }

    CardFacts f = makeCard(QStringLiteral("Test Bear"), {"Creature"});
    const ValidSelector plain = ValidSelector::parse(QStringLiteral("Card.CastSaSource"));
    const ValidSelector negated = ValidSelector::parse(QStringLiteral("Card.!CastSaSource"));
    // No source to compare with: Unknown, never a match.
    EXPECT_EQ(plain.matches(f), Match::Unknown);
    EXPECT_EQ(negated.matches(f), Match::Unknown);
    f.castSaSourceKnown = true;
    f.castSaSource = true;
    EXPECT_EQ(plain.matches(f), Match::Yes);
    EXPECT_EQ(negated.matches(f), Match::No);
    f.castSaSource = false;
    EXPECT_EQ(plain.matches(f), Match::No);
    EXPECT_EQ(negated.matches(f), Match::Yes);

    const ValidSelector byCost = ValidSelector::parse(QStringLiteral("Card.CastSaSource$CardManaCost"));
    EXPECT_EQ(byCost.matches(f), Match::Unknown);
    f.castSaSourceManaCostKnown = true;
    f.castSaSourceManaCost = true;
    EXPECT_EQ(byCost.matches(f), Match::Yes);
    f.castSaSourceManaCost = false;
    EXPECT_EQ(byCost.matches(f), Match::No);
}

TEST(ValidSelectorSharesTest, ThisTurnCastCastSaSourceCountsOtherSpells)
{
    TurnHistory history;
    TurnCast first;
    first.casterId = 7;
    first.card = 100;
    first.spell.card.nameKnown = true;
    first.spell.card.name = QStringLiteral("First");
    first.spell.card.manaCostKnown = true;
    first.spell.card.manaCost = QStringLiteral("1 R");
    history.addCast(first);
    TurnCast second = first;
    second.card = 200;
    second.spell.card.name = QStringLiteral("Second");
    second.spell.card.manaCost = QStringLiteral("2 G");
    history.addCast(second);

    const SpellFilter filter = SpellFilter::parse(QStringLiteral("Card.!CastSaSource"));
    ASSERT_TRUE(filter.isSupported());
    // Source is the second cast: only the first is another spell.
    EXPECT_EQ(history.countCasts(filter, 7, quintptr(200)), std::optional<int>(1));
    // Source is the first cast: only the second counts.
    EXPECT_EQ(history.countCasts(filter, 7, quintptr(100)), std::optional<int>(1));
    // Source unknown: the reference is unanswerable, so the amount is too.
    EXPECT_EQ(history.countCasts(filter, 7), std::nullopt);

    // The `$CardManaCost` form compares costs instead of identity; the source's cost comes from its own cast entry.
    const SpellFilter byCost = SpellFilter::parse(QStringLiteral("Card.!CastSaSource$CardManaCost"));
    ASSERT_TRUE(byCost.isSupported());
    EXPECT_EQ(history.countCasts(byCost, 7, quintptr(200)), std::optional<int>(1));
    // A cast whose card identity was not recorded falls back to the cost comparison: same cost as the source, so the
    // `$CardManaCost` form still answers while the identity form cannot.
    TurnCast anonymous = first;
    anonymous.card = 0;
    anonymous.spell.card.manaCost = QStringLiteral("2 G");
    history.addCast(anonymous);
    EXPECT_EQ(history.countCasts(byCost, 7, quintptr(200)), std::optional<int>(1));
    EXPECT_EQ(history.countCasts(filter, 7, quintptr(200)), std::nullopt);
}
