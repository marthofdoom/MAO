# MAO changelog

Newest first. Every version listed here reached the game on the test Deck;
since v0.18.2 each ships as a complete mod zip (`tools/package_deck.sh` →
`~/Games/Projects/` on the Deck; cut releases will use `tools/release.sh`).
Point fixes fold into their feature's entry unless load-bearing on their own.
Version string lives in ONE place: `kPluginVersion` in `native/plugin.cpp`
(build-stamped into the MCM Debug page by `MAO_GenerateESP.py`).

## v1.0.14 — new CommonLib build, MCM settings survive updates (2026-12-21)

- **Updating no longer overwrites your MCM settings.** The download used to
  carry a settings file that replaced yours. It now ships only the defaults, in
  the place MCM Helper reads them from. In a mod manager, choose Merge rather
  than Replace when updating, since Replace deletes the old folder and any
  settings saved in it.
- **MAO is built against a maintained CommonLib fork**, the same one marth
  Follower Overhaul uses. No gameplay change is intended.
- **MAO.log has moved on Skyrim 1.6.1130 and later.** It is now in
  `Documents/My Games/Skyrim Special Edition/SKSE/`, next to the SKSE log.
  Earlier versions wrote it to `My Games/Skyrim.INI/SKSE/`; that old copy can be
  deleted.

## v1.0.13 — controller navigation no longer gets stuck (2026-10-12)

- **The D-pad now moves freely between the kit's lists.** The convert list,
  the variant list and the description box no longer trap the controller
  cursor. It no longer gets stuck after you convert or configure.
- **Focus comes back on its own.** If you click outside the kit with the
  trackpad, the next D-pad or A press hands control back to the kit.
- **MAO now reads the controller only through its own input path.** The
  overlay no longer polls the pad separately, so switching between keyboard
  and gamepad mode on Steam Deck can't silence it.

## v1.0.12 — Legacy of the Dragonborn museum awareness, Field Kit window memory (2026-10-12)

- **Ingredients your LoTD museum still needs are kept, not converted.** When
  Legacy of the Dragonborn (6.x) is installed, picking up an ingredient that an
  unfilled museum display wants keeps one copy in your inventory (one per open
  display, counting copies you already carry or have already shipped to the
  museum); anything beyond that converts to essence as usual. A notification says
  "<ingredient> kept for the museum". Once the display is filled, that
  ingredient converts normally again.
- The alchemy station's **Convert to essence** list never offers (or converts)
  those museum copies either, so "Convert ALL" can't eat them. A fully
  kept ingredient shows as a greyed "(kept for museum)" row instead of
  vanishing. In ingredient mode, flasks don't spend them either.
- Detection reads the museum's own display table (the method MFO uses), so
  displays added by LoTD patches and add-ons are covered. Without LoTD nothing
  changes. MAO.log reports what it found under `[lotd]`.
- A potion a museum display wants (a unique or displayed potion) is kept the
  same way, one copy, and still teaches its recipe when you pick it up.
- Taking an item back out of the museum's drop-off crate never converts it, and
  the museum's count updates right away.
- Pouch Expansion still rolls on a flora harvest that is kept for the museum.
- MAO.log now notes when a kept potion is a variant you already know.
- **The Field Kit remembers where you put it.** Drag the header strip at the top to move the window. The body no longer drags, so sliders and lists are safe. Drag any edge or corner to resize it. The window reopens at the position and size you left it, even after you restart the game. It is saved in `Data/SKSE/Plugins/MAO_UI.ini`. Delete that file to go back to the centred default. If your resolution changes, the window is kept on screen.
- **One cursor, no misclicks.** The Field Kit no longer shows a second cursor, and clicks land where the visible cursor is.


## v1.0.11 — separate auto-convert for ingredients vs. potions (2026-09-23)

- **Auto-convert on pickup is now split by item type — two independent toggles**
  (Field Kit > General), so you can dissolve one and hoard the other:
  - **Auto-convert ingredients on pickup** (default on) — harvested/looted
    ingredients dissolve into essence, or stay as items when off.
  - **Auto-convert potions on pickup** (default on) — looted potions/poisons are
    analyzed into essence + a blueprint, or stay as drink/sell items when off. A
    kept potion is still STUDIED (blueprint learned, no essence), so you keep
    discovering variants either way.
  Previously one "auto-convert on pickup" flag governed both. Existing saves are
  migrated: whatever your old auto-convert setting was, both new toggles inherit
  it, so behavior is unchanged until you split them yourself.
- The station "Convert to essence" list now shows whenever **ingredient**
  auto-convert is off (it converts ingredients), independent of the potion toggle.
- **Quest and unique potions are protected more thoroughly.**
  - With potion auto-convert off, a quest potion (e.g. Vaermina's Torpor) used to
    have its blueprint learned and become a flask variant. It now gets the same
    quest checks the auto-convert path already had.
  - New: a potion that appears in **no leveled list** (loot, merchant stock, NPC
    inventories) is treated as a quest or unique item and is never converted or
    studied, even when nothing flags it as a quest item. Potions brewed at a
    workbench still convert as before. MAO.log lists every such potion once per
    session (`[lootpool]`), so any false positive is easy to spot.

## v1.0.10 — split conversion/ingredient modes + station convert list (2026-09-13)

- **The single "Convert ingredients" toggle is now two independent toggles.**
  - **Auto-convert ingredients on pickup** (default on) — harvested/looted
    ingredients dissolve into essence automatically, or stay as items when off.
  - **Ingredient mode** (default off) — flasks are fueled by real recipe
    ingredients from your bags (the potion-creation flavor) instead of essence.
  Previously one flag did both jobs, so you couldn't have one without the other.
  Existing saves are migrated: if you were in the old "ingredient mode", you stay
  in it (auto-convert off + ingredient mode on) rather than being reset.
- **New "Convert to essence" list at alchemy stations.** With auto-convert off,
  using an alchemy station shows a list of your ingredients — convert one stack
  or all of them to essence on demand. Honors the same quest safety as auto-
  convert, so it never dissolves an ingredient an active quest needs.

## v1.0.9 — flask charge count in name, MCM toggles bind on old saves (2026-08-31)

- **Configured flasks show their live charge count in the inventory name**, e.g.
  "Flask: Potion of Restore Health [2/3]", updating on drink and refill. MCM
  toggle (Field Kit > Interface, default on) to turn it off.
- **New MCM toggles now bind on existing saves.** A toggle added in an update was
  absent from an existing character's settings and read as unset, so it wouldn't
  move; MAO now seeds any missing settings with their defaults on load (your
  existing choices are untouched). Fixes the charge-count, logging, and
  Extended-Synthesis toggles for anyone updating mid-playthrough.
- **Fixed the MCM quest record's subrecord order** so xEdit / Vortex / Synthesis
  no longer reject MAO.esp (it was engine-valid but failed strict validation).
  Gameplay is unchanged.

## v1.0.8 — perk-tree mode detected reliably under Synthesis (2026-07-28)

- The plugin decides whether its perks live in the alchemy tree (buy with perk
  points) or should be granted by skill level. It was detecting this by looking
  for a plugin literally named "MAO - Patch.esp" — the file the standalone
  installer writes. Under the Synthesis PIPELINE the records are merged into a
  plugin named after your group (Synthesis.esp), so that check always failed and
  Synthesis users silently got their perks granted free instead of buying them.
  Detection now checks whether MAO's perks are actually in the winning alchemy
  tree, regardless of what the output plugin is named.

## v1.0.7 — don't dissolve ingredients an active quest wants (2026-07-28)

- Ingredients (and potions) that a quest currently showing in your journal asks
  you to COLLECT are no longer converted to essence. Example: while "Stoking the
  Flames" is active, fire salts stay in your bags so you can turn them in; once
  the quest completes they convert normally again.
- These items aren't quest-flagged (so the existing guard couldn't see them) —
  the requirement lives in the quest's dialogue conditions. The Synthesis patcher
  now reads those offline and emits a quest->item map; the DLL skips conversion
  while any referencing quest shows a journal objective. The MCM conversion
  toggle remains as the manual fallback (e.g. quests that check counts only in
  script, which can't be read statically).
- REQUIRES A SYNTHESIS RE-RUN to populate the new data (older files log the guard
  inactive and behave as before).

## v1.0.6 — description box hugs its text (2026-07-28)

- The field-kit description box is now only as tall as the current description
  needs; the freed space goes to the variant list. Window size is unchanged.

## v1.0.5 — bigger field kit, description box, logging toggle (2026-07-28)

- **The field kit window is larger**, matching MEO's socketing window
  (0.62 x 0.68 of the screen, was 0.40 x 0.62) and now resizable by dragging any
  edge.
- **Selected/hovered variants show a description box** below the list: the
  effect breakdown pulled from each effect's own in-game description (magnitude
  and duration filled from that specific potion), with off-polarity drawbacks
  tagged. Works with mouse hover and gamepad nav; falls back to the selected
  flask's current load when nothing is highlighted.
- **New MCM toggle "Write MAO.log"** (Debug page, default on) — turn logging off
  once everything works. Ported from MEO; flips the log level in one place.

UI/data change, no economy change. No Synthesis re-run needed from 1.0.2+.

## v1.0.4 — Extended Synthesis: visible, and fortify-only by default (2026-07-21)

- **The flask item card now shows the Extended Synthesis bonus.** Before, the
  card mirrored the variant's BASE duration and the perk's +30s was applied
  transiently at drink time, so it was invisible and unverifiable (marth:
  "im very confident it doesnt update the information about the flasks contained
  potion"). RenameFlask and the drink hook now share one eligibility predicate,
  so a held perk shows the extended number on the card AND casts it — if the card
  says 50s and your active-effect timer does not, the cast path is the bug.
- **Extended Synthesis is now stat-FORTIFY only by default.** It was lengthening
  any beneficial timed effect, which on a Requiem list turned a 20s Restore
  Health regen into 50s — ~2.5x its total healing. The discriminator is the
  Recover flag (a temporary modifier that reverts when it ends: Fortify One-
  Handed, Fortify Health, Resist X — all Recover; Restore Health does not),
  verified across the real load order. Instant heals (no duration) were never
  affected either way.
- **New toggle `bExtSynthAllBuffs`** (MCM: Field Kit > Perks; default OFF)
  restores the old "extend every beneficial buff" reach, healing included.
- MCM display name is now **"marth Alchemy Overhaul"** (was "Marth's Alchemy
  Overhaul"); the internal config key stays MAO.

DLL + data change. No economy change; no Synthesis re-run needed from 1.0.2+.

## v1.0.3 — the power is the only opener (2026-07-21)

- **The keyboard opener ships DISABLED** (`iOpenHotkey = 0`). It defaulted to
  K, which is live at all times and silently collides with whatever else a load
  order binds there — marth: "we cant have that hardcoded hotkey K". It was P0
  scaffolding from before the power existed and simply outlived its purpose.
  Still available as an opt-in for anyone who wants it; the gamepad fallback
  already shipped off.
  The kit opens by the **"Open Field Kit" power** (field mode) or by using an
  **alchemy station** (full kit) — so nothing is lost, and neither can be
  clobbered by a keybind conflict. The power re-grants itself every load, so
  there is no way to be locked out of your own essence.

## v1.0.2 — economy rebuild (2026-07-21)

Supersedes v1.0.1, which was withdrawn the day it was cut: it fixed the
reported inversion but replaced it with a worse one (Requiem's Restore Health
priced 6B flat for four straight rungs, then 228B for the fifth). It never
reached Nexus. Everything below is a fix to behaviour 1.0 already claimed;
saves stay compatible and banked essence is never rescaled.

**Pricing.** Cost scaled with a per-effect magnitude "concentration", which is
only coherent WITHIN one effect family — an effect used by exactly one potion
normalised against itself and read as the cheapest possible. On a Requiem list
that made Restore Health (Surpassing) cost less than (Good). Quality is now
derived from gold value, so it is comparable across every effect.

- The reference is the **p15 gold value of the load order's non-food potions**,
  computed by the patcher. Not the median: the median sits ABOVE five of six
  Restore Health rungs (126 vs a 20-100g ladder), which floors the common
  potions and prices them to nearly free. Measured across ten modlists the
  anchor lands 21-50 while the medians run 83-193.
- Quality is **log-scaled** (1.0 = the anchor, +0.5 per doubling of value) and
  capped, because potion pools are heavy-tailed — marth's runs from 1 to 50000
  gold. A linear ratio has no resolution at the bottom and no ceiling at the
  top. ~91% of every list's pool now resolves distinctly.
- Recipe cost accumulates in float and **rounds once per tier**. Rounding per
  ingredient was what flattened the ladders: Restore Health's pair is two
  1-GOLD reagents, so every quality below ~1.0 rounded to the same 1+1.

**Guaranteed tiers** (DESIGN §1/§2) now hold as written. Catalyst on any
above-anchor potion regardless of its reagents; Apex on the top rungs of the
potion's own family. Both grow with the rung. Apex is POSITIONAL because the
design's rule is ("surpassing and the tier below") — no numeric cut expresses
that across families with different value spreads.

**Ladder detection moved into the Synthesis patcher**, which has the whole load
order at patch time. The DLL was string-stripping a trailing "(rank)" from
potion names — a Requiem convention, not a Skyrim one. Vanilla ships "Potion of
Minor/Plentiful/Vigorous/Ultimate Healing", so every rung read as a singleton
and the Apex guarantee silently never fired. The patcher now combines
parenthetical ranks, trailing numerals, vessel-noun swaps, rank-adjective
vocabulary and EditorID digit stems, with a validation gauntlet that rejects
rather than invents (Requiem ships four "Healing Poultice" forms all worth 4
gold — that is one item, not a four-rung ladder). Validated on every modlist
available: ten lists, sixteen profiles.

**Also**: rare essence accrued as fast as common (Catalyst/Apex are now valued
relative to their own category medians, Base unchanged); the power now closes
the field kit, resolved through the control map so rebinds work; ingredient
mode rides the identical curve; refills log essence shortfalls; guarded a
double-dispatch on a variant click.

**Upgrading: re-run Synthesis** — the patcher emits new ladder and anchor data.
Without it the DLL logs a DEGRADED warning and falls back (no positional Apex).
Two MCM keys changed meaning and were renamed, so custom values reset:
`fCatalystLevel`/`fApexLevel` are gone; use `fCatalystQuality` (1.0) and
`iApexTopRungs` (2), with `fApexQuality` (2.5) now only an absolute fallback
for a one-off potion with no family.

## v1.0.0 — first public release (2026-07-20)

First Nexus release. The core loop, both economies, discovery, coatings, the
perk tree, MCM, and the Synthesis install path are complete and soak-tested.

Release hardening (over v0.23.0):
- **Quest safety**: quest-FLAGGED items (vanilla or modded) are never converted
  — a generic inventory quest-object guard on both the ingredient and potion
  conversion paths, plus a name backstop for always-quest-only reagents
  (Vaermina's Torpor, Jarrin Root, Berit's Ashes, White Phial). Note: quests
  that need ORDINARY common ingredients (e.g. The Only Cure) require toggling
  conversion off in the MCM — see the Quest Compatibility note.
- **Fluid Motion deferred**: effect not implemented, so it is never granted and
  never placed in the tree (no more no-op perk).
- Accurate public README + Nexus description + in-zip readme; generated banner
  (3.5:1 + 16:9); release cutter gates the DLL build against HEAD and ships the
  readme.

Known experimental (stated on the mod page): automated-potion-mod compatibility
(not built) and the Fluid Motion perk (deferred).

## v0.23.0 — field-kit variants sorted by type (2026-07-17)

- The field-kit variant list is grouped by effect type with commonly-used
  categories on top — Restoratives > Fortify > Resist/Cure > Other > Coatings —
  with category headers, clustered by effect then name within each group
  (was g_discovered hash order). Pure render-side change, Fable-reviewed clean.

## v0.22.2 — flask item card shows real effect (2026-07-17)

- Soak fix (marth: flask effects read "0 seconds"): the flask item ships a baked
  placeholder effect (Restore Health 5/0) and MAO only renamed it — the drink
  hook casts the configured VARIANT, so the card always showed 0s. RenameFlask
  now mirrors the variant's primary effect (magnitude/area/duration) onto the
  flask form so the card matches.
- Coatings keep the benign placeholder (Fable review): a hostile mirrored effect
  would flip the engine's IsPoison() true, rerouting the flask off the
  DrinkPotion hook to the vanilla apply-poison flow — consuming the permanent
  flask and bypassing the coating system. Only beneficial variants mirror;
  unconfigured-slot reset restores the placeholder too.

## v0.22.1 — rank-chain prerequisites (2026-07-16)

- Chain ranks 2–5 now carry vanilla's second record condition,
  `HasPerk(previous rank)` (byte-dumped from Alchemist20/40) — the skills
  menu orders the rank walk by it, so the node no longer describes an
  already-held rank as the next upgrade. ESP-only; re-run Synthesis.
  (Second latent issue inherited from MEO's perk recipe — both flagged
  upstream.)

## v0.22.0 — coating gate + P2 perk effects (2026-07-16)

- **Coating gate is LIVE** (testing relaxation over): without Vanguard Coating,
  detrimental blueprints can be discovered but not prepared, selected, or
  applied; refills skip unusable coating flasks from pre-gate saves. Vanguard's
  description corrected (nothing implies poisons are drinkable pre-perk).
- **P2 perk effects implemented** (Fable-reviewed, findings fixed): Kit
  Calibration III (T1/T2 refill −15%), Kit Calibration V (T1/T2 sleep refill
  halved), Pouch Expansion (15% flora-harvest proc — bonus Catalyst in essence
  mode, +1 extra ingredient in ingredient mode; one proc per harvest),
  Extended Synthesis (+30s on drinkable BUFFS — never hostile riders).
- **Fluid Motion self-disables** without a drink-animation mod: no auto-grant,
  no effect flag, and the tree patcher omits its node entirely (marth's
  design). Penalty-halving lands when a target mod is identified.
- **Kit Calibration display fix**: chain records now declare numRanks=5
  (vanilla convention, byte-dumped from Alchemist00) — with ranks=1 the skills
  UI advertised an already-held rank ("3/3" at 3/3). Re-run Synthesis after
  installing (ESP changed).

## v0.21.1 — refill trickle + Requiem pricing (2026-07-16)

- **Timer refills trickle**: 1 charge per flask per pass (was fill-to-cap —
  pre-existing in essence mode, made visible by ingredient consumption).
  Sleep keeps the full kit check.
- **Polarity-aware multi-effect pricing**: each secondary effect matching the
  primary's polarity costs its own recipe pair at its own concentration;
  opposite-polarity riders (Requiem's Damage-Regen side effects) are FREE.
  Replaces the flat +Apex-unit for any multi-effect potion, which priced
  ordinary Requiem poultices like endgame combos (42B+165A). Ingredient mode
  mirrors. New installer `potion` dump command (diagnosis tooling).

## v0.21.0 — ingredient mode (2026-07-16)

- **The conversion toggle now flips the WHOLE system** (marth). OFF =
  ingredient mode: a flask charge costs its variant's recipe ingredients (the
  cheapest source pair), consumed from your bags; pairs scale by concentration
  on the essence thresholds (+1 multi-effect) so the two economies mirror.
  Menu shows INGREDIENT MODE + per-variant item costs with affordability
  graying from a task-refreshed snapshot; refills batch per flask (Fable
  finding). The essence pouch persists untouched while OFF.
- **Discovery is mode-independent**: picking up a potion in ingredient mode
  studies its blueprint (+XP) but keeps the item and credits nothing — before
  this, ingredient mode could never learn a variant.
- **Flasks are unsellable** (VendorNoSale keyword — kit hardware, not
  merchandise) and the essence pouch counters are atomics (render-thread
  read race, doc-audit follow-up).
- Field mode grays no-recipe variants in ingredient mode (they could never
  refill); unresolved variants no longer refill for free.

## v0.20.1 — tier-matched analysis essence (2026-07-16)

- Analyzing a found/bought potion credits **exactly one refill charge of that
  potion's own variant** — `VariantCost` in the variant's own tier split,
  replacing the flat Base-tier yield. Same function refills spend, so credit
  and cost are 1:1 by construction and can never drift. DLL-only change.

## v0.20.0 — time-based coatings + MCM fix (2026-07-16)

- **Coatings are time-based** (DESIGN §5.2): 45 seconds baseline, 120 with
  Corrosive Retention. Hits are a 999 budget so time is the limit; expiry
  strips ONLY the poison MAO applied, sweeping every weapon in the inventory
  (unequipping can't bank the budget), and stale coatings are stripped at load
  (the clock is deliberately runtime-only). Fable-reviewed: an expiry-vs-recoat
  race and the unequip leak were found and fixed before cutting.
- **MCM Debug page rebuilt to MEO's shape** (formatting errors): the page opens
  with a header, the version stamp is numeric-only (the full string moved to
  the row's hover help), labels normalized.

## v0.19.0 — the MEO perk vehicle (2026-07-16)

- **MAO flag perks**: MAO.esp ships 13 PERK records — the Alchemy-100-gated
  capstone (0x816) and 12 flag perks (frozen band 0x818–0x823): the Kit
  Calibration 5-rank chain (NNAM), Fluid Motion, Vanguard Coating, Apex
  Stabilization, Field Extraction, Corrosive Retention, Pouch Expansion,
  Extended Synthesis. Effect-less markers with `GetBaseActorValue(Alchemy)`
  skill gates; the DLL reads `HasPerk` and applies all effects (MEO vehicle,
  byte recipe ported verbatim).
- **Vanilla perks untouched**: the interim rename-in-place vehicle is retired.
  Vanilla survivors (Snakeblood, Green Thumb) keep their names and effects —
  marth's rule: a survivor and its §5.2 analog both stay when not duplicative.
- **Two perk modes**: with `MAO - Patch.esp` present → TREE mode (perks bought
  in the rebuilt Alchemy constellation); without → skill-threshold auto-grant
  (0/20/30/40/50/60/70/80/100).
- **AVAlchemy tree patcher** (`write-patch` / Synthesis): overrides the WINNING
  AVAlchemy record; removes craft perks BY BEHAVIOR (entry points:
  ModAlchemyEffectiveness, ModPotionsCreated, ModInitialIngredientEffectsLearned,
  PurifyAlchemyIngredients, ModPoisonDoseCount, + `GetIsObjectType==Ingredient`
  effects — census in Docs/PERK_TREE_RECON.md); keeps and rewires everything
  else (orphans reparent to root, dangling HasPerk prerequisites dropped);
  inserts MAO's 9 nodes on a collision-scanned grid. ESL, pure override.
- **MAO.Synthesis**: the user-facing install path. Shares the installer's
  Commands.* code verbatim; also writes `mao_tiers.json` for the load order
  (self-built order including Skyrim.ccc — Synthesis omits CC plugins). Root
  `MAO.sln` + `assets/MAO.synth` with verbatim-matching SelectedProject, and a
  CI job that builds through the solution exactly as Synthesis does (MEO
  shipped this path broken for three versions; the guard prevents a repeat).

## v0.18.2 — co-save hardening + MCM version stamp (2026-07-16)

- **Persistence invariants adopted from MEO's release**: every co-save read is
  verified against its size (short read = loud bail, never fabricate state);
  the blueprint count is sanity-capped (a corrupt record could previously
  drive ~2^32 loop iterations); flask records bail to baseline on truncation.
- **Loud downgrade warning**: loading a save with records from a NEWER MAO now
  shows an on-screen message box that saving will permanently destroy them
  (SKSE does not round-trip unread co-save records). Was log-only.
- **Build-stamped MCM version**: the generator stamps `kPluginVersion` into the
  MCM Debug page as static text (the live-Papyrus route renders blank — MEO
  lesson). First thing to check after any install: the version line.
- First version delivered as a mod-manager zip to the Deck's Projects folder
  (the Deck now runs marth's own modlist; flat-install deploys retired).

## v0.18.1 — coatings unlocked for testing + field diagnostics (2026-07-13)

- Coatings (detrimental flasks → weapon poison via the drink hook) made
  craftable and applicable WITHOUT the Vanguard perk while P2 is tested —
  reversible `kCoatingsRequireVanguard` flag restores the design gate.
- Field-kit opens log a per-slot charge dump (diagnosed the reported
  "field change empties other flasks" — not reproducible in state; withdrawn).

## v0.18.0 — ingredient→essence conversion toggle (2026-07-13)

- MCM toggle `bConversionEnabled` (Field Kit → General, default on) gates the
  ContainerSink — the SOLE essence-credit point. OFF: harvested/picked-up
  ingredients and potions stay in the inventory as normal items; flasks, field
  kit, power, and perks are unaffected. Applies live on MCM close.
- Deploy now BACKFILLS new MCM keys into an existing Settings ini
  (`tools/merge_mcm_settings.py`): MCM Helper reads an absent key as OFF/zero
  and won't persist it — a control added after first install looked dead.
- `bNotify` reset to default each config pass (reset-then-parse consistency).

## v0.17.x — ingredient tier map + field power + XP + coatings (2026-07-13)

- **v0.17.1**: DLL loads `mao_tiers.json` (per-load-order ingredient rarity,
  written by the installer's `write-tiers`) with the name-heuristic fallback.
  Classifier tuned to 0.15 availability / 0.85 gold value with 0-source
  ingredients dropped to Base ("Apex must be obtainable").
- **v0.17.0-era**: "Open Field Kit" lesser power opens a LIMITED field kit
  (view essences; one flask change per trip, starting empty); Alchemy XP for
  essence spent (configure + refills) and new-variant discovery; P2a weapon
  coatings (detrimental flask → ExtraPoison on the equipped weapon).

## v0.15–v0.16 — P1e/P1f: perks + MCM (2026-07-12/13)

- Perk-driven kit capacity ladder 2/2→6/9 (vanilla Alchemist chain read via
  HasPerk — superseded by v0.19.0's own perks), MAO capstone perk, per-perk
  MCM debug override (cached flags only; never touches real perks).
- MCM Helper page (registered via QUST + MCM_ConfigBase pex — config.json
  alone is never read), tuning knobs, Settings seed.
- Alchemy-station takeover fix: eject the player from the furniture (the
  engine re-opened the vanilla CraftingMenu every ~5s, flashing menu chrome).

## earlier (P0–P1d, v0.1–v0.14, 2026-07-11/12)

Flasks (6 dedicated ALCH forms, stable per-slot items, runtime-renamed
contents), potion analysis/discovery, gathering → 3-tier essence pouch,
compound recipe-based economy (cost split per ingredient in its own tier,
2×mean×1.3 ingredient basis), refills (timer + sleep), SKSE co-save
(POCH/BLPT/FLSK), ImGui field-kit menu with station takeover, DrinkPotion
vfunc hook, gamepad/keyboard openers.
