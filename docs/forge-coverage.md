Generated 2026-12-17 from commander-rules 53a5eb8c8 (FORGE_COVERAGE_SHA) against the Forge cardsfolder. Regenerate with FORGE_CARDSFOLDER, FORGE_COVERAGE_SHA and FORGE_COVERAGE_OUT=docs/forge-coverage.md set, running forge_coverage_test.

## Totals

- Fully automated (no blocking reason; includes faces with nothing to do): 28068 (79.1%)
- Partly automated (something automated, something blocked): 1812 (5.1%)
- Manual (nothing automated, something blocked): 5591 (15.8%)
- Files: 34482, faces: 35471
- Faces with anything automated: 27490 (77.5%)
- Faces with no abilities, statics or replacements: 2384 (6.7%)
- Faces with abilities, all automated: 25684 (72.4%)
- Faces vetoed by a static or replacement: 1276 (3.6%)
- Abilities supported: 29840 / 37214 (80.2%)
- Spell abilities (SP$) supported: 6027 / 7774 (77.5%)

## Top 25 refusal reasons by card face

Every blocking reason counted once per face, whether or not it is the only one. These drive the next slices.

| Faces | Reason |
|---:|---|
| 158 | `trigger:ChaosEnsues` |
| 124 | `duration:Perpetual` |
| 90 | `replacement:remembered` |
| 90 | `static:mode.Continuous` |
| 88 | `makecard:name` |
| 84 | `trigger:SetInMotion` |
| 79 | `static-param:Continuous.EffectZone` |
| 79 | `trigger:remembered` |
| 68 | `valid:Player` |
| 63 | `grants:staticAbilities` |
| 62 | `param:ChangeZone.DefinedPlayer` |
| 58 | `api:Bookkeeping` |
| 58 | `trigger:PlaneswalkedTo` |
| 54 | `targets:none` |
| 52 | `param:ChangeZone.ChangeType` |
| 50 | `zone:ChangeZone.Origin.Command` |
| 47 | `static-param:Continuous.AddTrigger` |
| 45 | `static-param:Continuous.AddKeyword` |
| 45 | `trigger:CrankContraption` |
| 44 | `static-param:Continuous.IsPresent` |
| 43 | `trigger-param:SpellCast.Static` |
| 42 | `trigger:Specializes` |
| 41 | `choose:spell-reader` |
| 41 | `param:MakeCard.DefinedName` |
| 41 | `static-param:Continuous.CheckSVar` |

## Sole blockers

4102 faces have exactly one blocking reason (fixing it automates the face); 3301 have two or more. A reason is counted once per face. Counts only, no card names.

### Top 40: Spells (SP$ abilities)

| Faces | Reason |
|---:|---|
| 23 | `choose:spell-reader` |
| 9 | `static:mode.Continuous` |
| 9 | `targets:many` |
| 8 | `expr:ChangeZone.ChangeNum` |
| 8 | `param:Branch.BranchConditionSVar` |
| 7 | `api:AssembleContraption` |
| 7 | `count:Teamwork` |
| 7 | `grants:Triggers.targeted` |
| 7 | `prompt:after-changezone` |
| 6 | `count:IfCastInOwnMainPhase` |
| 6 | `defined:ThisTargetedCard` |
| 6 | `duration:Perpetual` |
| 6 | `param:ChangeZone.RememberChanged` |
| 6 | `param:TgtZone` |
| 5 | `api:AssignGroup` |
| 5 | `expr:Token.TokenAmount` |
| 5 | `param:Dig.WithMayLook` |
| 5 | `prompt:after-discard` |
| 4 | `api:BecomesBlocked` |
| 4 | `condition:after-changezone` |
| 4 | `count:Exiled` |
| 4 | `count:Revealed` |
| 4 | `defined:Sacrificed` |
| 4 | `dig:optional-confirm` |
| 4 | `param:HiddenKeywords` |
| 4 | `param:Pump.ReplaceDyingDefined` |
| 4 | `repeat:StoreSVar.UnlessPayer` |
| 4 | `static:keyword` |
| 4 | `static:mode.CantBeCast` |
| 4 | `token-param:Condition` |
| 4 | `unless:payer:TargetedController` |
| 4 | `valid:!CastSaSource` |
| 4 | `valid:Teamwork` |
| 4 | `valid:cmcEQX` |
| 3 | `api:Airbend` |
| 3 | `api:Balance` |
| 3 | `api:BidLife` |
| 3 | `api:VillainousChoice` |
| 3 | `condition:after-changezoneall` |
| 3 | `count:Bargained` |

### Top 40: Activated abilities and triggers (A: non-SP, T:)

| Faces | Reason |
|---:|---|
| 82 | `trigger:SetInMotion` |
| 45 | `trigger:CrankContraption` |
| 39 | `trigger:Specializes` |
| 33 | `trigger:ChaosEnsues` |
| 32 | `trigger:Mutates` |
| 25 | `static:mode.Continuous` |
| 22 | `api:Draft` |
| 15 | `trigger-param:Phase.CheckSVar` |
| 14 | `param:SubAbility` |
| 14 | `trigger-param:SpellCast.ValidSA` |
| 14 | `trigger:PlaneswalkedTo` |
| 12 | `api:AssembleContraption` |
| 12 | `param:ImmediateTrigger.RememberObjects` |
| 12 | `trigger-cost:ExileAnyGrave<1/Card.TriggeredNewCard>` |
| 12 | `trigger-param:AbilityCast.ValidSA` |
| 11 | `api:PutSticker` |
| 11 | `trigger-param:ChangesZone.CheckSVar` |
| 10 | `api:OpenAttraction` |
| 9 | `grants:staticAbilities` |
| 9 | `param:ChangeZone.AttachedTo` |
| 9 | `trigger:Attached` |
| 9 | `trigger:remembered` |
| 8 | `api:Airbend` |
| 8 | `count:TriggerCount` |
| 8 | `defined:ChangeZone.TriggeredCard` |
| 8 | `expr:Token.TokenAmount` |
| 8 | `param:CopyPermanent.RememberTokens` |
| 8 | `param:Dig.WithMayLook` |
| 8 | `replacement:prevent:ValidTarget` |
| 8 | `trigger:DamageAll` |
| 8 | `unless:per-counter` |
| 8 | `valid:cmcEQX` |
| 7 | `api:Abandon` |
| 7 | `api:Meld` |
| 7 | `api:VillainousChoice` |
| 7 | `branch:after-putcounter` |
| 7 | `defined:DealDamage.TriggeredDefender.Opponent & Valid Planeswalker.TriggeredDefender` |
| 7 | `param:AtEOT` |
| 7 | `param:Branch.BranchConditionSVar` |
| 7 | `param:ChangeZone.StaticEffect` |

### Top 40: Statics and replacements (whole face vetoed)

| Faces | Reason |
|---:|---|
| 12 | `zone:Continuous.AffectedZone.All` |
| 10 | `affected:AttachedBy Self` |
| 10 | `static-param:Continuous.AddStaticAbility` |
| 10 | `static:Panharmonicon` |
| 9 | `static:IgnoreLegendRule` |
| 9 | `static:ReduceCost:amount:X` |
| 8 | `replacement:Moved.PayBeforeETB` |
| 8 | `static:CantPutCounter` |
| 7 | `replacement:CreateToken.TokenReplace` |
| 7 | `replacement:Moved.DBExile` |
| 7 | `replacement:Moved.Exile` |
| 7 | `static:CantPlayLand` |
| 7 | `static:ReduceCost:cond:OnlyFirstSpell` |
| 6 | `replacement:Untap` |
| 6 | `static-param:Continuous.AddAbility.DealDamage` |
| 5 | `replacement:Counter` |
| 5 | `replacement:DamageDone.Counters` |
| 5 | `replacement:DamageDone.DmgTwice` |
| 5 | `replacement:LifeReduced.ReduceLoss` |
| 5 | `replacement:Moved.DBShuffle` |
| 5 | `static-param:Continuous.AddAbility.Token` |
| 5 | `static-param:Continuous.CharacteristicDefining` |
| 5 | `static-param:Continuous.EffectZone` |
| 5 | `static:AlternativeCost` |
| 5 | `static:AlternativeCost:count:PlayerCountOpponents` |
| 5 | `static:CantAttack` |
| 5 | `static:CantBlockBy` |
| 5 | `static:CantDraw` |
| 5 | `static:MayPlay:mayplay:valid-sa` |
| 4 | `replacement:DamageDone.Prevent` |
| 4 | `replacement:Moved.LandTapped` |
| 4 | `replacement:Moved.Prevent` |
| 4 | `replacement:Moved.SurpriseETB` |
| 4 | `static-param:Continuous.AddHiddenKeyword` |
| 4 | `static-param:Continuous.AddReplacementEffect` |
| 4 | `static:CanBlockIfShadow` |
| 4 | `static:CantBlock` |
| 4 | `static:MayPlay:mayplay:look-at` |
| 4 | `static:ReduceCost:cond:Relative` |
| 3 | `count:AffectedX` |

### Sole blockers grouped by effect API

Spells, abilities, triggers and statics combined; grouped by the API named in the reason.

| Faces | API | Reasons |
|---:|---|---|
| 423 | `(trigger)` | `trigger:SetInMotion` 82, `trigger:CrankContraption` 45, `trigger:Specializes` 39 |
| 333 | `(valid)` | `valid:cmcEQX` 12, `valid:suspended` 7, `valid:blockingSource` 6 |
| 331 | `(static)` | `static:mode.Continuous` 34, `static:Panharmonicon` 10, `static:IgnoreLegendRule` 9 |
| 307 | `(defined)` | `defined:ChangeZone.TriggeredCard` 8, `defined:DealDamage.TriggeredDefender.Opponent & Valid Planeswalker.TriggeredDefender` 7, `defined:DealDamage.TriggeredSourceController` 6 |
| 300 | `(replacement)` | `replacement:Moved.Exile` 12, `replacement:prevent:ValidTarget` 10, `replacement:Moved.DBExile` 8 |
| 209 | `(trigger-param)` | `trigger-param:Phase.CheckSVar` 15, `trigger-param:SpellCast.ValidSA` 14, `trigger-param:AbilityCast.ValidSA` 12 |
| 183 | `(count)` | `count:Exiled` 9, `count:TriggerCount` 8, `count:Teamwork` 7 |
| 154 | `ChangeZone` | `param:ChangeZone.AttachedTo` 11, `param:ChangeZone.RememberChanged` 11, `param:ChangeZone.StaticEffect` 8 |
| 108 | `(trigger-valid)` | `trigger-valid:Card.Self+bargained` 6, `trigger-valid:ValidSource.Spell.Aura` 5, `trigger-valid:Card.Adventure` 3 |
| 87 | `(unless)` | `unless:per-counter` 8, `unless:payer:TriggeredSourceSAController` 6, `unless:cost:Return<1/Land.nonLair/non-Lair land>` 5 |
| 86 | `(expr)` | `expr:Token.TokenAmount` 13, `expr:ChangeZone.ChangeNum` 10, `expr:Dig.DigNum` 5 |
| 86 | `(trigger-cost)` | `trigger-cost:ExileAnyGrave<1/Card.TriggeredNewCard>` 12, `trigger-cost:Draw<X/You>` 7, `trigger-cost:ExiledMoveToGrave<1/Card.OppOwn/card an opponent owns>` 5 |
| 67 | `(static-param)` | `static-param:Continuous.AddStaticAbility` 10, `static-param:Continuous.AddAbility.DealDamage` 6, `static-param:Continuous.AddAbility.Token` 5 |
| 61 | `(repeat)` | `repeat:StoreSVar.UnlessPayer` 5, `repeat:LoseLife.LifeAmount.expr` 4, `repeat:Sacrifice.Amount.after-iteration` 4 |
| 61 | `(zone)` | `zone:Continuous.AffectedZone.All` 12, `zone:ChangeZone.Origin.Exile` 5, `zone:ChangeZone.Origin.(none)` 4 |
| 51 | `(pump-param)` | `pump-param:KW.Persist` 5, `pump-param:KW.Myriad` 4, `pump-param:KW.HIDDEN CARDNAME can't attack.` 3 |
| 46 | `Effect` | `param:Effect.ForgetOnCast` 8, `param:Effect.Boon` 6, `param:Effect.ExileOnMoved.nothing-remembered` 4 |
| 44 | `Dig` | `param:Dig.WithMayLook` 13, `param:Dig.RememberRevealed` 4, `param:Dig.Choser` 3 |
| 40 | `(token-param)` | `token-param:CheckSVar` 6, `token-param:IsPresent` 5, `token-param:Condition` 4 |
| 39 | `(condition)` | `condition:after-changezone` 7, `condition:after-putcounter` 5, `condition:Optional` 4 |
| 37 | `(grants)` | `grants:staticAbilities` 10, `grants:Triggers.targeted` 9, `grants:Replacements` 7 |
| 37 | `Pump` | `param:Pump.CanBlockAmount` 5, `param:Pump.ReplaceDyingDefined` 4, `param:Pump.CanBlockAny` 2 |
| 35 | `(mana-cost)` | `mana-cost:Discard<1/Card>` 3, `mana-cost:ExileFromGrave<1/Card>` 3, `mana-cost:Discard<0/Hand>` 2 |
| 35 | `DealDamage` | `param:DealDamage.ExcessDamage` 4, `param:DealDamage.DamageSource` 3, `param:DealDamage.Radiance` 3 |
| 33 | `(prompt)` | `prompt:after-changezone` 10, `prompt:after-sacrifice` 7, `prompt:after-discard` 5 |
| 32 | `Draw` | `param:Draw.RememberDrawn` 9, `param:Draw.OptionalDecider` 6, `param:Draw.Forecast` 2 |
| 32 | `Play` | `param:Play.Valid` 7, `param:Play.ValidSA` 5, `param:Play.PlayCost` 4 |
| 29 | `CopyPermanent` | `param:CopyPermanent.RememberTokens` 9, `param:CopyPermanent.Controller` 5, `param:CopyPermanent.AtEOTTrig` 4 |
| 23 | `(choose)` | `choose:spell-reader` 23 |
| 23 | `(targets)` | `targets:many` 12, `targets:ChangeZoneAll` 4, `targets:none` 3 |
| 23 | `Draft` | `api:Draft` 23 |
| 21 | `ChangeZoneAll` | `param:ChangeZoneAll.Duration` 6, `param:ChangeZoneAll.ExileFaceDown` 6, `param:ChangeZoneAll.Shuffle` 3 |
| 21 | `Destroy` | `param:Destroy.RememberLKI` 4, `param:Destroy.TargetingPlayer` 4, `param:Destroy.CheckSVar` 3 |
| 20 | `CopySpellAbility` | `param:CopySpellAbility.NonLegendary` 5, `param:CopySpellAbility.Controller` 2, `param:CopySpellAbility.CopyForEachCanTarget` 2 |
| 19 | `(duration)` | `duration:Perpetual` 9, `duration:UntilTheEndOfYourNextTurn` 4, `duration:UntilYourNextUpkeep` 2 |
| 19 | `AssembleContraption` | `api:AssembleContraption` 19 |
| 19 | `Branch` | `param:Branch.BranchConditionSVar` 15, `param:Branch.ActivationLimit` 1, `param:Branch.Defined` 1 |
| 18 | `ImmediateTrigger` | `param:ImmediateTrigger.RememberObjects` 13, `param:ImmediateTrigger.RememberSVarAmount` 4, `param:ImmediateTrigger.Secondary` 1 |
| 17 | `(keyword)` | `keyword:Enchant:Creature` 3, `keyword:Debuff.Indestructible` 2, `keyword:Debuff.Prevent all damage that would be dealt to CARDNAME.` 2 |
| 14 | `(delayed)` | `delayed:Condition` 4, `delayed:ability-line` 4, `delayed:ChangesZone.Origin` 1 |

## Keyword lines (`K:`)

18642 `K:` lines on 14633 faces; 5959 have a spec parser, 5773 of those parse completely. Informational: these never veto a face or count toward the automated totals.

| Lines | Parsed | Keyword | Parser reasons |
|---:|---:|---|---|
| 1269 | 1265 | `Enchant` | `keyword:Enchant.selector` 4 |
| 656 | 639 | `Equip` | `keyword:Equip.cost` 9, `keyword:Equip.reducecost` 7, `keyword:Equip.selector` 1 |
| 479 | 458 | `etbCounter` | `keyword:etbCounter.count` 18, `keyword:etbCounter.condition` 2, `keyword:etbCounter.type` 1 |
| 430 | 233 | `ETBReplacement` | `keyword:ETBReplacement.variant` 33, `keyword:ETBReplacement.counter` 9, `keyword:ETBReplacement.etbcopy:param:AddTriggers` 8, `keyword:ETBReplacement.etbcopy:param:Clone.AddTriggers` 8 |
| 306 | 306 | `Cycling` |  |
| 256 | 254 | `Kicker` | `keyword:Kicker.cost:unknown:Forage` 1, `keyword:Kicker.cost:unknown:XMin1` 1 |
| 222 | 218 | `Protection` | `keyword:Protection.selector` 4 |
| 218 | 212 | `Flashback` | `keyword:Flashback.field:extra` 6, `keyword:Flashback.cost:unknown:XMin1` 1 |
| 193 | 193 | `Crew` |  |
| 153 | 141 | `Morph` | `keyword:Morph.morph:cost:Reveal` 5, `keyword:Morph.morph:cost:Discard` 2, `keyword:Morph.morph:cost:Return` 2, `keyword:Morph.morph:cost:Sac` 2 |
| 133 | 133 | `Landwalk` |  |
| 132 | 132 | `Devoid` |  |
| 107 | 107 | `Prowess` |  |
| 106 | 106 | `Convoke` |  |
| 106 | 106 | `TypeCycling` |  |
| 80 | 80 | `Cumulative upkeep` |  |
| 79 | 79 | `Affinity` |  |
| 76 | 56 | `Class` | `keyword:Class.gated` 10, `keyword:Class.replacement` 6, `keyword:Class.svar-missing` 4 |
| 72 | 72 | `Suspend` |  |
| 69 | 69 | `Station` |  |
| 62 | 62 | `Madness` |  |
| 58 | 58 | `Unearth` |  |
| 55 | 55 | `Foretell` |  |
| 52 | 52 | `Partner with` |  |
| 47 | 46 | `Disguise` | `keyword:Disguise.field:extra` 1 |
| 46 | 46 | `Start your engines` |  |
| 45 | 45 | `Ninjutsu` |  |
| 42 | 42 | `Cascade` |  |
| 40 | 40 | `Buyback` |  |
| 37 | 37 | `Storm` |  |
| 36 | 36 | `Evoke` |  |
| 35 | 35 | `Rebound` |  |
| 33 | 32 | `Escape` | `keyword:Escape.escape:exileAmount` 1 |
| 32 | 32 | `Saddle` |  |
| 30 | 30 | `Ascend` |  |
| 28 | 13 | `Overload` | `keyword:Overload.api:Animate` 4, `keyword:Overload.param:PumpAll.RememberPumped` 2, `keyword:Overload.param:PutCounterAll.RememberPut` 2, `keyword:Overload.api:CopyPermanent` 1 |
| 25 | 25 | `Exploit` |  |
| 25 | 25 | `Soulbond` |  |
| 24 | 23 | `Devour` | `keyword:Devour.count` 1 |
| 22 | 22 | `Bargain` |  |
| 21 | 20 | `Reconfigure` | `keyword:Reconfigure.cost` 1 |
| 21 | 21 | `Spree` |  |
| 19 | 19 | `Multikicker` |  |
| 17 | 17 | `Miracle` |  |
| 16 | 16 | `Fabricate` |  |
| 15 | 15 | `Awaken` |  |
| 15 | 14 | `Mobilize` | `keyword:Mobilize.amount` 1 |
| 14 | 14 | `Dredge` |  |
| 10 | 10 | `Prowl` |  |
| 7 | 7 | `Tiered` |  |
| 5 | 5 | `Undaunted` |  |

12566 further `K:` lines (195 keyword names) have no spec parser yet.

### Top 25 keyword names without a spec parser

| Lines | Keyword |
|---:|---|
| 3351 | `Flying` |
| 1056 | `Trample` |
| 770 | `Vigilance` |
| 696 | `Haste` |
| 645 | `Flash` |
| 451 | `Reach` |
| 431 | `Menace` |
| 396 | `First Strike` |
| 393 | `Lifelink` |
| 359 | `Deathtouch` |
| 313 | `Defender` |
| 248 | `Chapter` |
| 225 | `Ward` |
| 133 | `Double Strike` |
| 114 | `Indestructible` |
| 110 | `Hexproof` |
| 79 | `Partner` |
| 63 | `Changeling` |
| 52 | `Echo` |
| 48 | `StickerSheet` |
| 46 | `You may choose not to untap CARDNAME during your untap step.` |
| 45 | `Infect` |
| 44 | `AlternateAdditionalCost` |
| 44 | `Toxic` |
| 43 | `Bestow` |

