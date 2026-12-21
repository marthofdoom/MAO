// MAO native plugin — MAO.dll (CommonLibSSE-NG).
//
// Marth's Alchemy Overhaul: flask-based alchemy. Single-use potions are
// replaced by permanent Flasks charged from abstracted Material Essences the
// player gathers in the field. State lives here and serializes to the SKSE
// co-save — no Papyrus save bloat. See Docs/DESIGN.md and Docs/P0_PLAN.md.
//
// Built in staged, individually CI-green milestones (Docs/BUILD.md), one hook
// class per step so a CTD bisects to one change (MRO doctrine):
//   M0: skeleton — DLL loads, logs version. Zero hooks.
//   M1: THE GATHERING LOOP. TESContainerChanged sink is the sole essence-
//       credit point; TESHarvested tags harvests; pouch persists in 'POCH'.
//   M2: THE FIELD KIT VIEWER. An ImGui overlay (D3D11 present
//       thunk + input dispatch thunk — the Wheeler pattern, ported verbatim
//       from MEO's proven hook sites) shows the essence stores, read-only.
//       Opened by the "Open Field Kit" lesser POWER (DESIGN §3.3); the ini
//       button openers are optional fallbacks and ship DISABLED. The render
//       hook is a
//       CODE hook — its address-library IDs are proven live on 1.6.1170 in
//       MEO; re-verify with tools/verify_hook_site_live.py before trusting a
//       new runtime.
//
// ── SAVE-SAFETY RULES (inherited from MEO; apply from the first co-save) ──
//   1. The co-save 'POCH' schema is VERSIONED. Readers for every shipped
//      version stay forever; writers write only the newest. Never reorder or
//      remove fields — extend via a version bump + migration in LoadCallback.
//   2. MAO.esp FormIDs (once the ESP exists in P1) are frozen generator
//      constants. Forms are only ever ADDED, never renumbered or deleted.

#include <spdlog/sinks/basic_file_sink.h>

// Render hook pulls in d3d11.h -> windows.h; NG never includes it, so guard
// the min/max macros and drop wingdi's GetObject (it hijacks
// RE::BGSDefaultObjectManager::GetObject<T>).
#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi.h>
#ifdef GetObject
#    undef GetObject
#endif

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_internal.h>  // ImGuiContext (NavWindow/NavId) for the controller-focus recovery
#include "imgui_impl_win32.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <random>
#include <unordered_map>
#include <unordered_set>

#include <nlohmann/json.hpp>
#include <vector>

namespace {

constexpr auto kPluginVersion = "1.0.14";

constexpr std::uint32_t kSerID         = 'MAO1';
constexpr std::uint32_t kRecPouch      = 'POCH';
constexpr std::uint32_t kRecBlueprints = 'BLPT';
constexpr std::uint32_t kRecFlasks     = 'FLSK';
constexpr std::uint32_t kSerVersion    = 3;  // v3: BLPT stores discovered potion FORMS (variants)
constexpr RE::FormID    kPlayerID      = 0x14;

// MAO.esp forms (P1a). FROZEN — must match MAO_GenerateESP.py. ESL-flagged
// plugin, so LookupForm takes the low local ID + the plugin name.
constexpr const char* kPluginName      = "MAO.esp";
constexpr RE::FormID  kFieldKitSpellID = 0x801;  // Open Field Kit lesser power (dormant)
constexpr RE::FormID  kFlaskBaseID     = 0x810;  // MAO.esp flasks 0x810..0x815
RE::SpellItem*        g_fieldKitSpell  = nullptr;
// The 6 dedicated flask AlchemyItem forms (slot i ↔ g_flaskForms[i]). Their
// NAME is renamed at runtime to the configured variant (the drink hook casts
// the variant for the actual effect); the item IDENTITY is stable across
// reconfigure so Favorites/Wheeler bindings survive. (The item card still shows
// the ESP placeholder effect — correct-tooltip/auto-mod effect mutation is a
// later, clone-based refinement.)
std::array<RE::AlchemyItem*, 6> g_flaskForms{};
// The flask's BAKED placeholder effect (Restore Health 5/0 from the ESP),
// snapshotted at kDataLoaded before any variant mirror. Restored when a slot is
// reset OR configured with a COATING — a hostile mirrored effect would flip the
// engine's IsPoison() true and reroute the flask off the DrinkPotion hook,
// destroying the permanent item (Fable v0.22.2 review).
// Primitive fields (not RE::EffectItem by value — it's an incomplete type this
// early in the TU). magnitude/area/duration are what the item card reads.
struct FlaskPlaceholder {
    RE::EffectSetting* eff = nullptr;
    float              mag = 0.0f;
    std::uint32_t      area = 0, dur = 0;
    bool               ok = false;
};
std::array<FlaskPlaceholder, 6> g_flaskPlaceholder{};

// ── Essence pouch: the abstracted store. Three tier counters, nothing more.
// This is the entire P0 persisted state; it lives here and serializes to the
// co-save, never as an inventory item.
enum class Tier : std::uint8_t { Base = 0, Catalyst = 1, Apex = 2 };

// Atomic counters: written on the task thread (credits/spends/load), read
// every frame by the render thread (the field-kit essence line) — the last
// non-atomic shared globals from the 5525ab5 pass (doc-audit follow-up).
struct Pouch {
    std::atomic<std::uint32_t> base{ 0 };
    std::atomic<std::uint32_t> catalyst{ 0 };
    std::atomic<std::uint32_t> apex{ 0 };

    void Reset() {
        base.store(0);
        catalyst.store(0);
        apex.store(0);
    }
};
Pouch g_pouch;

// ── Discovered potions (P1d): the SPECIFIC potion forms the player has
// analyzed (found or bought). Each is a usable variant — a Superior potion is
// only available once you've actually found/bought one, not derived. A flask
// is configured with one discovered variant, which becomes its permanent item
// and what it casts on drink. Beneficial variants are drinkable flasks;
// detrimental ones are coatings (P2). Persisted in 'BLPT'. Mutex-guarded.
std::unordered_set<RE::FormID> g_discovered;  // AlchemyItem FormIDs
std::mutex                     g_discoveredLock;

// ── Flasks (P1c). Permanent kit slots, each holding a blueprint payload +
// charges. Native slots for now (physical drinkable item forms + drinking
// arrive in P1d). Slot/charge counts are the unperked baseline here; P1e
// scales them via the perk ladder. Guarded — render reads, task writes.
constexpr std::size_t kMaxFlaskSlots = 6;  // design ceiling (6 flasks / 9 charges)
static_assert(kMaxFlaskSlots == 6, "g_flaskForms[6] and MAO_GenerateESP NUM_FLASKS assume 6");

struct Flask {
    RE::FormID    blueprint = 0;  // primary-effect MGEF (for cost/coating/refill); 0 = empty
    RE::FormID    repPotion = 0;  // the physical flask item (rep potion form); 0 = none
    std::uint32_t charges   = 0;
};
std::array<Flask, kMaxFlaskSlots> g_flasks{};
std::uint32_t                     g_flaskCount     = 2;  // unlocked slots (P1e: perk-scaled)
std::uint32_t                     g_chargesPerFlask = 2;  // max charges (P1e: perk-scaled)
std::mutex                        g_flasksLock;

// ── P1e: perk-driven capacity + efficiency (DESIGN §5). The vanilla Skyrim.esm
// alchemy perks are resolved at kDataLoaded; capacity is RECOMPUTED from them
// (perks are authoritative over the co-saved counts). Vanilla "Alchemist" is 5
// chained perk records, so the ladder reads purely off HasPerk — the highest
// chained rank owned is the effective rank; no rank-field reading needed. Under
// a perk overhaul (Requiem) these FormIDs may not resolve; capacity then holds
// at the unperked baseline until the FOMOD retargets them (P2).
// The alchemy perks MAO reads, table-driven so the debug menu can enumerate and
// toggle each individually. Indices are fixed (capacity logic references them);
// PK_ALCH1..5 are the Kit Calibration chain (MAO's own NNAM-chained ranks 1..5,
// the vanilla-Alchemist analog — enum names kept for the stable MCM debug keys).
enum PerkIdx : int {
    PK_ALCH1, PK_ALCH2, PK_ALCH3, PK_ALCH4, PK_ALCH5,
    PK_CAPSTONE, PK_BENEFACTOR, PK_EXPERIMENTER,
    PK_PHYSICIAN, PK_POISONER, PK_GREENTHUMB, PK_SNAKEBLOOD, PK_CONCPOISON,
    PK_COUNT
};
// MEO perk vehicle (verbatim port): ALL perks are MAO's OWN flag records in
// MAO.esp (frozen band: capstone 0x816, flags 0x818..0x823 — MAO_GenerateESP
// MAO_PERKS order). Vanilla alchemy perks are no longer touched (no renames):
// the installer-written "MAO - Patch.esp" removes the vanilla craft nodes from
// the tree and inserts these; without the patch the DLL AUTO-GRANTS them at
// their skill thresholds (req = the record's CTDA GetBaseActorValue gate,
// mirrored here). Vanilla survivors (Snakeblood, Green Thumb) keep their own
// vanilla effects and are none of our business.
struct PerkDef { const char* label; RE::FormID id; const char* iniKey; float req; };
constexpr PerkDef kPerkDefs[PK_COUNT] = {
    { "Kit Calibration I  (+1 charge)",        0x818, "bPerkAlch1",        0.0f },
    { "Kit Calibration II  (+1 flask)",        0x819, "bPerkAlch2",        20.0f },
    { "Kit Calibration III  (refill -15%)", 0x81A, "bPerkAlch3",        40.0f },
    { "Field Deployment  (+1 flask +2 chg)",   0x81B, "bPerkAlch4",        60.0f },
    { "Kit Calibration V  (rest refill -50%)",  0x81C, "bPerkAlch5",        80.0f },
    { "Master's Crucible  (+2 flask +4 chg)",  0x816, "bPerkCapstone",     100.0f },
    { "Apex Stabilization  (Apex -35%)",       0x81F, "bPerkBenefactor",   30.0f },
    { "Field Extraction  (+10% gather)",       0x820, "bPerkExperimenter", 50.0f },
    { "Fluid Motion  (P2)",                    0x81D, "bPerkPhysician",    20.0f },
    { "Vanguard Coating  (coatings)",          0x81E, "bPerkPoisoner",     30.0f },
    { "Pouch Expansion  (15% Catalyst proc)",                 0x822, "bPerkGreenThumb",   70.0f },
    { "Extended Synthesis  (+30s buffs)",              0x823, "bPerkSnakeblood",   80.0f },
    { "Corrosive Retention  (120s coatings)",             0x821, "bPerkConcPoison",   60.0f },
};
RE::BGSPerk*               g_perkForm[PK_COUNT] = {};
// TREE mode = "MAO - Patch.esp" present (perks live in the AVAlchemy
// constellation, bought with perk points). Otherwise the DLL auto-grants them
// at their skill thresholds (MEO's interim vehicle for patch-less installs).
std::atomic<bool>          g_treeMode{ false };
std::atomic<std::uint32_t> g_perkMask{ 0 };  // bit i = kPerkDefs[i] is effectively active
// MCM debug (MEO-style override): when g_perkDebug, capacity/efficiency are
// driven by g_perkWantMask (the MCM toggles) INSTEAD of the real perks — no
// AddPerk/RemovePerk, so real progression is never disturbed and it reverts
// cleanly when the toggle is turned off.
std::atomic<bool>          g_perkDebug{ false };
std::atomic<std::uint32_t> g_perkWantMask{ 0 };
bool              g_capacityPerksResolved = false;  // MAO.esp Kit Calibration chain resolved?
std::atomic<int>  g_alchemistRank{ 0 };
std::atomic<bool> g_hasCapstone{ false };
std::atomic<bool> g_hasBenefactor{ false };   // read in VariantCost (render + task)
std::atomic<bool> g_hasExperimenter{ false };  // read in the gather credit (task)
std::atomic<bool> g_hasVanguard{ false };   // Vanguard Coating -> coatings unlocked
std::atomic<bool> g_hasCorrosive{ false };  // Corrosive Retention -> 120s coating window
std::atomic<bool> g_hasCal3{ false };       // Kit Calibration III -> T1/T2 refill cost -15%
std::atomic<bool> g_hasCal5{ false };       // Kit Calibration V -> T1/T2 sleep-refill cost halved
std::atomic<bool> g_hasPouchExp{ false };   // Pouch Expansion -> 15% bonus Catalyst per harvest
std::atomic<bool> g_hasExtSynth{ false };   // Extended Synthesis -> +30s drinkable buff durations
// bExtSynthAllBuffs — widen Extended Synthesis to EVERY beneficial timed effect.
// DEFAULT OFF (marth): by default the perk touches only stat-FORTIFY buffs, so
// it can't silently 2.5x a Requiem heal-over-time (Restore Health mag/sec x dur).
// The discriminator is the Recover flag — a temporary modifier that reverts when
// the effect ends (Fortify X, Resist X). Restore/heal effects do NOT Recover
// (their change is permanent), so they are excluded unless this is turned on.
std::atomic<bool>     g_extSynthAllBuffs{ false };
constexpr std::int32_t kExtSynthBonus = 30;  // seconds added per eligible effect

// Would Extended Synthesis extend this effect if the perk were held? Shared by
// the drink hook (which applies it) and RenameFlask (which must SHOW it), so the
// flask card and the actual cast can never disagree about the number.
bool ExtSynthEligible(const RE::Effect* a_eff) {
    if (!a_eff || a_eff->effectItem.duration <= 0 || !a_eff->baseEffect) {
        return false;  // instant effect (dur 0) has nothing to extend
    }
    const auto* mgef = a_eff->baseEffect;
    if (mgef->IsHostile() || mgef->IsDetrimental()) {
        return false;  // never lengthen a drawback / poison rider
    }
    if (g_extSynthAllBuffs.load()) {
        return true;   // widened: any beneficial timed effect (pre-1.0.4 reach)
    }
    return mgef->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kRecover);
}

// Fluid Motion only means something when a drink-animation mod imposes a
// movement penalty — MAO's own drinks are instant (§Why Native). The perk
// CHECKS FOR ANIMATION MODS AND DISABLES ITSELF IF NONE IS FOUND (marth
// 2026-07-16): no auto-grant, no cached flag, and the tree patcher skips its
// node. Known mods, by plugin and by SKSE dll (extend as they surface):
constexpr std::array<const char*, 4> kDrinkAnimPlugins{
    "Animated Potions.esp", "Animated Poisons.esp",
    "zxlice ultimate potion animation.esp", "ZUPA.esp"
};
constexpr std::array<const char*, 2> kDrinkAnimDlls{
    "Data/SKSE/Plugins/AnimatedPotions.dll", "Data/SKSE/Plugins/AnimatedPoisons.dll"
};
std::atomic<bool> g_drinkAnimMod{ false };  // set at kDataLoaded
std::atomic<bool> g_hasFluidMotion{ false };  // perk held AND an anim mod present

// DESIGN: coatings unlock with the Vanguard Coating perk. The v0.18.1 testing
// relaxation is over (marth 2026-07-16: "coatings are active without the perk
// — wrong"): the gate is LIVE. Without the perk, detrimental blueprints can be
// discovered but not prepared or applied.
constexpr bool kCoatingsRequireVanguard = true;

int RankFromMask(std::uint32_t a_mask) {
    int r = 0;
    for (int i = PK_ALCH1; i <= PK_ALCH5; ++i) {
        if (a_mask & (1u << i)) {
            r = i - PK_ALCH1 + 1;  // highest chained rank present
        }
    }
    return r;
}
void RefreshFlaskName(std::size_t a_slot);  // fwd: RecomputeCapacity refreshes names on cap change
// BFS the perk-tree node graph for a specific perk (ported verbatim from MEO
// m51b). Used to detect TREE mode by PRESENCE of MAO's perks in the winning
// AVAlchemy tree — never by a plugin name (see the g_treeMode assignment).
bool TreeContainsPerk(const RE::BGSSkillPerkTreeNode* a_root, const RE::BGSPerk* a_perk) {
    if (!a_root || !a_perk) {
        return false;
    }
    std::vector<const RE::BGSSkillPerkTreeNode*>        queue{ a_root };
    std::unordered_set<const RE::BGSSkillPerkTreeNode*> seen{ a_root };
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const auto* node = queue[i];
        if (node->perk == a_perk) {
            return true;
        }
        for (const auto* kid : node->children) {
            if (kid && seen.insert(kid).second) {
                queue.push_back(kid);
            }
        }
    }
    return false;
}
// Recompute flask/charge capacity + efficiency flags from the player's perks —
// or, when the MCM debug override is on, from its toggle bits instead. Safe to
// call whenever the perk set may have changed (load, menu open, MCM close).
void RecomputeCapacity(const char* a_why) {
    auto* pc = RE::PlayerCharacter::GetSingleton();
    if (!pc) {
        return;
    }
    // AUTO-GRANT (MEO's patch-less vehicle): without the installer-written
    // tree patch the player has no node to buy these from, so grant each flag
    // perk once its skill threshold is met. Runs on the task thread (all
    // callers AddTask this). Real perks only — the MCM debug override below
    // never touches them.
    auto* avo = pc->AsActorValueOwner();
    if (!g_treeMode.load() && g_capacityPerksResolved && avo) {
        const float skill = avo->GetBaseActorValue(RE::ActorValue::kAlchemy);
        for (int i = 0; i < PK_COUNT; ++i) {
            if (i == PK_PHYSICIAN) {
                continue;  // Fluid Motion: effect not implemented yet — never
                           // auto-grant a no-op perk (Fable v0.23.0 SF1). The
                           // drink-anim detection stays for when the effect lands.
            }
            if (g_perkForm[i] && skill >= kPerkDefs[i].req && !pc->HasPerk(g_perkForm[i])) {
                pc->AddPerk(g_perkForm[i], 1);
                spdlog::info("[perks] auto-grant '{}' (Alchemy {} >= {})", kPerkDefs[i].label,
                             skill, kPerkDefs[i].req);
            }
        }
    }
    std::uint32_t realMask = 0;
    for (int i = 0; i < PK_COUNT; ++i) {
        if (g_perkForm[i] && pc->HasPerk(g_perkForm[i])) {
            realMask |= (1u << i);
        }
    }
    const bool          debug = g_perkDebug.load();
    const std::uint32_t eff   = debug ? g_perkWantMask.load() : realMask;
    g_perkMask.store(eff);
    g_hasBenefactor.store((eff & (1u << PK_BENEFACTOR)) != 0);
    g_hasExperimenter.store((eff & (1u << PK_EXPERIMENTER)) != 0);
    g_hasVanguard.store((eff & (1u << PK_POISONER)) != 0);
    g_hasCorrosive.store((eff & (1u << PK_CONCPOISON)) != 0);
    g_hasCal3.store((eff & (1u << PK_ALCH3)) != 0);
    g_hasCal5.store((eff & (1u << PK_ALCH5)) != 0);
    g_hasPouchExp.store((eff & (1u << PK_GREENTHUMB)) != 0);
    g_hasExtSynth.store((eff & (1u << PK_SNAKEBLOOD)) != 0);
    // Fluid Motion self-disables without a drink-animation mod to modify.
    g_hasFluidMotion.store(((eff & (1u << PK_PHYSICIAN)) != 0) && g_drinkAnimMod.load());
    // If MAO.esp's Kit Calibration chain didn't resolve (stale/missing ESP),
    // hold the co-saved counts rather than force the baseline and clamp away
    // charges the player legitimately earned. This applies EVEN in debug: the
    // override would otherwise write debug capacity into g_flaskCount here and,
    // once debug is turned back off, this same hold-path would "hold" those
    // debug values (and SaveCallback would persist them). Debug capacity only
    // takes effect where we can cleanly revert to real perks.
    if (!g_capacityPerksResolved) {
        spdlog::info("[perks] {}: no capacity perks resolved (MAO.esp stale/missing?) — "
                     "holding co-saved {} flasks / {} charges",
                     a_why, g_flaskCount, g_chargesPerFlask);
        return;
    }
    const int  rank     = RankFromMask(eff);
    const bool capstone = (eff & (1u << PK_CAPSTONE)) != 0;
    std::uint32_t flasks = 2, charges = 2;  // unperked baseline
    if (rank >= 1) charges += 1;                     // Kit Calibration I   -> 2/3
    if (rank >= 2) flasks += 1;                      // Kit Calibration II  -> 3/3
    if (rank >= 4) { flasks += 1; charges += 2; }    // Field Deployment    -> 4/5
    if (capstone)  { flasks += 2; charges += 4; }    // Master's Crucible   -> 6/9
    flasks  = std::min<std::uint32_t>(flasks, kMaxFlaskSlots);
    charges = std::min<std::uint32_t>(charges, 9u);
    g_alchemistRank.store(rank);
    g_hasCapstone.store(capstone);
    {
        std::scoped_lock lk(g_flasksLock);
        g_flaskCount      = flasks;
        g_chargesPerFlask = charges;
        for (auto& f : g_flasks) {  // never leave a flask above its new cap
            f.charges = std::min(f.charges, charges);
        }
    }
    // The cap (and a clamp of charges) just changed, so a "[x/cap]" flask name is
    // now stale (review #1). Refresh all slots — cheap (<=6), lock-free read,
    // idempotent; covers the "open" path that has no following SyncFlaskItems.
    for (std::size_t i = 0; i < g_flaskForms.size(); ++i) {
        RefreshFlaskName(i);
    }
    spdlog::info("[perks] {}{}: Calibration rank {}, Crucible {}, ApexStab {}, FieldExtract {} "
                 "-> {} flasks / {} charges",
                 a_why, debug ? " [DEBUG override]" : "", rank, capstone, g_hasBenefactor.load(),
                 g_hasExperimenter.load(), flasks, charges);
}

// ── Essence economy: per-effect flask cost, computed from the load order's
// own ingredients (native, DYNAMIC_OR_DROP-correct — no data file). For each
// effect, cost-per-charge = round(2 * mean(source ingredient gold value) *
// TAX): a potion is ~2 ingredients, so 2*mean is the vanilla recipe cost, and
// TAX is the convenience tax over it. Denominating cost in ingredient value
// (the same currency the player earns) keeps the tax an honest %, unlike
// potion record values which run ~5-7x their ingredients (see
// essence-economy-tax memory). Built at kDataLoaded; guarded for the render
// read.
// Per-effect cheapest 2-ingredient recipe, kept as its TWO ingredients so the
// base cost splits per ingredient IN ITS OWN TIER (a Base flower + a Catalyst
// plant → part Base + part Catalyst). Base cost = each ingredient's value ×
// quality x tax, added to that ingredient's tier pool.
struct RecipeIng { std::uint32_t value = 5; Tier tier = Tier::Base; RE::FormID form = 0; };
struct Recipe { RecipeIng a, b; };
std::unordered_map<RE::FormID, Recipe> g_effectRecipe;
std::mutex    g_effectCostLock;
// Tuning globals are atomic: ReadConfig() now re-runs mid-session (on MCM/menu
// close) on the task thread while these are read from the render / refill /
// input / event-sink threads. Aligned scalars don't tear on x86-64, but atomic
// makes the concurrent read/write well-defined (matches g_perkDebug's pattern).
std::atomic<float>                            g_essenceTax = 1.3f;   // fEssenceTax
// Flask cost scales linearly with the variant's QUALITY (VariantQuality:
// cross-effect, anchor potion = 1.0), and the flask's ESSENCE TIER
// REQUIREMENT steps up at the two quality thresholds below — above
// fCatalystQuality it also needs Catalyst, at/above fApexQuality it also needs
// Apex, independent of what the recipe's ingredients are (DESIGN §1/§2).
// RENAMED from fCatalystLevel/fApexLevel because the SEMANTICS changed
// (concentration-x -> quality-x, a different scale): MCM Helper persists values
// per key name forever, so a stale 3.0/6.0 would silently mis-apply on the new
// scale (INVARIANTS: rename any key whose meaning changes).
std::atomic<float> g_costRate = 1.0f;  // fCostRate
std::atomic<float> g_catalystQuality = 1.0f;  // fCatalystQuality — ABOVE this, Catalyst is required
// fApexQuality — ABSOLUTE Apex line, for a potion with no ladder to be the top
// of (a one-off legendary). Positional guarantee below handles the normal case.
std::atomic<float>         g_apexQuality{ 2.5f };
// iApexTopRungs — how many TOP rungs of a ladder are Apex-guaranteed.
// Replaces the old fApexQuality threshold: the design's rule ("surpassing and
// the tier below") is positional, and no numeric quality cut expresses it across
// ladders with different value spreads. See g_ladderPos / IsApexRungLocked.
std::atomic<std::uint32_t> g_apexTopRungs{ 2 };

// Effect -> the strongest load-order potion/poison carrying it as its primary
// effect. This is what physically embodies a blueprint (the flask item + what
// the drink hook casts). Deriving it from the load order — instead of only the
// exact potion you found — means every discovered blueprint is usable, incl.
// blueprints from pre-P1d saves that never stored a representative.
std::unordered_map<RE::FormID, std::pair<RE::FormID, std::uint32_t>> g_effectPotion;
std::unordered_map<RE::FormID, float> g_effectMinMag;  // MGEF -> weakest (standard) primary-effect magnitude
std::mutex                            g_effectPotionLock;
// QUALITY ANCHOR — the gold value at which quality reads 1.0. Deliberately
// NOT the potion median: MAO ignores food everywhere, but the honest no-food
// median (126 on marth's Requiem list) sits ABOVE five of the six Restore
// Health rungs and collapses the everyday ladders onto the quality floor.
// What the validated tuning was actually anchored to (measured) is a LOW
// PERCENTILE of the no-food pool — the anchor is p15: "a real potion, the
// cheapest you'd actually brew". Runtime fallback computed by
// BuildEffectPotionTable at kDataLoaded (p15 of its own no-food, non-flask
// pool); OVERRIDDEN by the installer's emitted potionStats.anchor right
// after (LoadLadders) — the number the sim's validated tables price with
// must be the number the game prices with. 1.0 until then.
std::atomic<float>                    g_qualityAnchor{ 1.0f };

// INSTALLER-DERIVED LADDER INDEX (v1.0.2). A "ladder" is one potion family's
// quality progression: Requiem's "Potion of Restore Health (Diluted ..
// Surpassing)", vanilla's "Potion of Minor .. Ultimate Healing". The DLL used
// to string-strip a trailing "(rank)" at runtime — but that convention is
// Requiem's alone: vanilla ranks by ADJECTIVE, so on a vanilla-ish list every
// rung read as a singleton and the Apex guarantee silently never fired. And
// grouping by MGEF cannot work either — Requiem's top rung uses its own effect
// (REQ_Alch_RestoreHealthComplete) that nothing else shares. Ladder detection
// therefore lives in the PATCHER (Commands.Ladders.cs: multi-signal name/
// EditorID grouping, validated by effect-archetype coherence, rungs ranked by
// gold value — the same metric quality prices from) and is EMITTED into
// mao_tiers.json ("ladders"). This DLL only CONSUMES it (LoadLadders):
//   g_ladderPos     — potion form -> (rung, height). The top iApexTopRungs
//                     rungs are Apex-guaranteed (DESIGN §2: "surpassing and the
//                     tier below") — POSITIONAL, because no single quality
//                     threshold can express it: ladders have different value
//                     spreads, and a fixed cut catches the top two of one
//                     ladder and only the top one of the next. Evaluated live
//                     (IsApexRungLocked) so the MCM knob needs no data rebuild.
//   g_ladderRecipe  — the family's real reagent pair, for rungs whose own
//                     effect has NO ingredient source. Those used to fall back
//                     to a phantom {5 gold, Base} pair which quality then
//                     multiplied — that phantom was the whole 228B Surpassing
//                     flask.
// DEGRADED MODE (no/stale mao_tiers.json): both maps stay empty — the
// positional guarantee never fires (the absolute fApexQuality line still
// does), sourceless rungs price off the phantom pair again, and LoadLadders
// warns LOUDLY. No runtime name parsing remains; re-running the installer /
// Synthesis patcher is the fix. Guarded by g_effectCostLock (read together
// with g_effectRecipe in VariantCost / IngrCostPerCharge).
struct LadderPos { std::uint16_t rung = 0, height = 0; };
std::unordered_map<RE::FormID, LadderPos> g_ladderPos;
std::unordered_map<RE::FormID, Recipe>    g_ladderRecipe;

// True when a_form sits in the top iApexTopRungs rungs of its ladder — the
// positional Apex guarantee. Caller holds g_effectCostLock (the maps' guard);
// the knob is read live so an MCM change applies immediately.
bool IsApexRungLocked(RE::FormID a_form) {
    const auto it = g_ladderPos.find(a_form);
    if (it == g_ladderPos.end()) {
        return false;
    }
    const auto&         p = it->second;
    const std::uint32_t n = std::min<std::uint32_t>(g_apexTopRungs.load(),
                                                    p.height > 0u ? p.height - 1u : 0u);
    return p.rung + n >= p.height;  // rung >= height - n, underflow-safe
}

// Flask helpers — defined below near the container sink; forward-declared for
// ConfigureFlask / the drink hook above them.
int  FindFlaskSlot(RE::FormID a_form);
bool IsFlaskForm(RE::FormID a_form);
void RenameFlask(std::size_t a_slot, RE::AlchemyItem* a_variant);
void RefreshFlaskName(std::size_t a_slot);  // charge-count name update (no effect re-mirror)
void RestoreFlaskPlaceholder(std::size_t a_slot);

// ── Field Kit viewer state (M2). open/close is driven by the input hook and
// read by the present hook — both run off the game's render/input threads, so
// these are atomics.
struct MenuState {
    std::atomic<bool> open{ false };
    std::atomic<bool> cursorInit{ false };  // push cursor to center on next open
    std::atomic<bool> station{ false };     // opened from an alchemy station (takeover)
};
MenuState g_menu;

// Field mode (power opener) is a LIMITED kit: view essences + change up to
// kFieldChangeLimit flask(s) per trip, and a field change starts the flask EMPTY
// (0 charges, no upfront essence) — it fills from the refill loop over time. A
// station is the full kit (full charges, full cost, unlimited changes).
constexpr int    kFieldChangeLimit = 1;
std::atomic<int> g_fieldChanges{ 0 };  // reconfigurations used this field session

// THREE ORTHOGONAL MODE FLAGS. They are INDEPENDENT — each does exactly one job.
//   g_autoConvertIngredients: picked-up / harvested INGREDIENTS auto-dissolve into
//     essence (ON) vs. stay as normal items (OFF). When OFF you keep them but can
//     still bank essence on demand via the station Convert list.
//   g_autoConvertPotions: looted POTIONS/poisons are analyzed into essence + a
//     blueprint (ON) vs. kept as items (OFF) — kept potions are still STUDIED
//     (blueprint learned, no essence), so discovery never depends on the toggle.
//   g_ingredientMode: flasks are fueled by real recipe INGREDIENTS from your bags
//     (ON, the potion-creation flavor) vs. abstract ESSENCE (OFF).
// v1.0.10 split the old single bConversionEnabled into auto-convert + ingredient
// mode; v1.0.11 split auto-convert itself into the ingredient and potion halves,
// so a player can dissolve potions while hoarding ingredients (or the reverse).
// Note the footgun (documented, not enforced): auto-convert-ingredients ON +
// ingredient mode ON dissolves the very ingredients the flasks want.
std::atomic<bool> g_autoConvertIngredients{ true };
std::atomic<bool> g_autoConvertPotions{ true };
std::atomic<bool> g_ingredientMode{ false };
// Per-ReadConfig-pass: was an explicit new mode key parsed? A retired key's mapping
// (bConversionEnabled → all three; bAutoConvertPickup → both auto-convert halves)
// applies only to a flag NOT set by its own key this pass, so an older key can never
// clobber a newer one regardless of file line order (Fable review #4). Reset at the
// top of ReadConfig; single-threaded there.
bool g_sawAutoConvertIngrKey = false;
bool g_sawAutoConvertPotKey  = false;
bool g_sawIngredientKey      = false;

// Defined with the ingredient-mode machinery below; the kit opener refreshes
// the menu's ingredient-count snapshot.
void RefreshHeldIngredients();
void RefreshConvertList();  // station Convert-to-essence list snapshot

// Open/close the Field Kit. When opened from a station, closing forces the
// player up out of the furniture (the vanilla crafting menu was hidden).
// Left-stick -> D-pad edge state for the input hook. Namespace scope so
// OpenFieldKit can clear it (a direction held while the kit was closed must not
// stay "held" and swallow the next edge).
bool g_stickHeld[4] = { false, false, false, false };

void OpenFieldKit(bool a_station) {
    if (!a_station) {
        g_fieldChanges.store(0);  // fresh field trip
    }
    g_menu.station.store(a_station);
    g_menu.cursorInit.store(true);
    for (auto& h : g_stickHeld) {
        h = false;
    }
    g_menu.open.store(true);
    // Diagnostic (Bug B — "field change empties other flasks"): dump every slot's
    // charge state at open so a repro shows exactly which slots held what.
    {
        std::scoped_lock lk(g_flasksLock);
        std::string dump;
        for (std::uint32_t i = 0; i < g_flaskCount; ++i) {
            dump += std::format("[{}]bp={:X} {}/{}  ", i, g_flasks[i].blueprint, g_flasks[i].charges,
                                g_chargesPerFlask);
        }
        spdlog::info("[field] open ({}): {}", a_station ? "station" : "field", dump);
    }
    // Refresh perk-scaled capacity in case a perk was taken since the last load,
    // and the ingredient-count snapshot the menu's affordability reads.
    SKSE::GetTaskInterface()->AddTask([a_station]() {
        RecomputeCapacity("open");
        RefreshHeldIngredients();
        if (a_station) {
            RefreshConvertList();  // the station Convert list is fresh on open
        }
    });
}
void CloseFieldKit() {
    const bool wasStation = g_menu.station.exchange(false);
    g_menu.open.store(false);
    if (wasStation) {
        SKSE::GetTaskInterface()->AddTask([]() {
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (player && player->GetOccupiedFurniture()) {
                player->NotifyAnimationGraph("IdleForceDefaultState");
            }
        });
    }
}

// ── Config (Data/SKSE/Plugins/MAO.ini). The full MCM option set arrives with
// P1; P0 seeds the surface with the keys it needs.
std::atomic<bool> g_notify   = true;  // bNotify — per-pickup essence notifications
// bEnableLogging — write MAO.log (default on). ReadConfig flips the spdlog level
// in ONE place rather than guarding every call site (ported from MEO m38d). MCM
// re-reads on menu close, so toggling takes effect immediately.
std::atomic<bool> g_enableLogging = true;
// bChargeInName — append the live charge count to a configured flask's inventory
// name, e.g. "Flask: Potion of Restore Health [2/3]" (marth). Default ON. The
// count only changes at discrete events (drink/refill/configure), so the name is
// refreshed there; an already-open inventory/favorites menu shows the new count
// on its next rebuild, not mid-frame.
std::atomic<bool> g_chargeInName = true;
// iOpenHotkey — OPTIONAL keyboard opener, DirectInput scancode; 0 = disabled.
// DEFAULT IS OFF (marth, v1.0.3): the power is the only opener. A baked-in K
// silently collides with whatever else a load order binds there, and the user
// never asked for it — it was P0 scaffolding from before the power existed.
std::atomic<std::uint32_t> g_openHotkey = 0x0;
// iOpenButtonGamepad — RE::BSWin32GamepadDevice::Key bitflag, or 0 = disabled.
// DEFAULT 0: the power is the opener. On the Steam Deck the View button (0x20)
// doubles as Select, so binding an opener there collides — leave it off.
std::atomic<std::uint32_t> g_openButtonGamepad = 0x0;
std::atomic<int> g_menuStyle = 0;  // iMenuStyle — Field Kit skin 0..3
std::atomic<std::uint32_t> g_refillSeconds = 300;  // iRefillSeconds — real-time refill cadence

const char* TierName(Tier a_t) {
    switch (a_t) {
    case Tier::Catalyst: return "Catalyst";
    case Tier::Apex:     return "Apex";
    default:             return "Base";
    }
}

// ── P0 tier map: a hardcoded name-substring stand-in that exercises all three
// buckets. Everything is Base unless it matches an override. P1 replaces this
// with an identity (FormID) map generated from the game masters
// (DYNAMIC_OR_DROP applies). Name-based is a deliberate prototype shortcut —
// transparent and easy to extend — not the shipping mechanism.
struct TierOverride { std::string_view needle; Tier tier; };
// Ingredient TIER by rarity/role (DESIGN §1), NOT gold value — value only sets
// the amount of essence. Catalyst = rare plants + specialized creature drops;
// Apex = boss/Daedra/vampire drops. Name-substring match (interim; a generated
// FormID map is the eventual replacement). Everything unlisted is Base.
constexpr std::array<TierOverride, 18> kTierOverrides{ {
    // Apex
    { "Daedra Heart",     Tier::Apex },
    { "Vampire Dust",     Tier::Apex },
    { "Void Salts",       Tier::Apex },
    { "Briar Heart",      Tier::Apex },
    // Catalyst — rare plants
    { "Nightshade",       Tier::Catalyst },
    { "Deathbell",        Tier::Catalyst },
    { "Nirnroot",         Tier::Catalyst },
    { "Gleamblossom",     Tier::Catalyst },
    { "Spriggan Sap",     Tier::Catalyst },
    // Catalyst — specialized creature drops
    { "Falmer Ear",       Tier::Catalyst },
    { "Sabre Cat Tooth",  Tier::Catalyst },
    { "Hagraven Claw",    Tier::Catalyst },
    { "Hagraven Feathers", Tier::Catalyst },
    { "Chaurus Eggs",     Tier::Catalyst },
    { "Ectoplasm",        Tier::Catalyst },
    { "Human Heart",      Tier::Catalyst },
    { "Human Flesh",      Tier::Catalyst },
    { "Netch Jelly",      Tier::Catalyst },
} };

// Quest-reagent exclusion — these must NEVER dissolve into essence or be
// analyzed. The PRIMARY guard is the runtime quest-object flag (IsQuestItem
// below), which catches ANY quest-flagged item (vanilla or modded) without
// touching normal gathering of the same ingredient. This NAME list is a
// deterministic backstop for always-quest-only items that have no ordinary
// alchemy use, in case the flag isn't set at the pickup event. Do NOT add
// common ingredients here (Deathbell/Nightshade/Nirnroot etc. are legitimate
// gather targets — the quest-flag guard protects their quest instances).
// (Release blocker fix, Fable v0.23.0 review: default mode destroyed
// quest-required items and soft-locked vanilla quests incl. two Daedric.)
constexpr std::array<std::string_view, 5> kExclusions{ {
    "Crimson Nirnroot",   // A Return To Your Roots
    "Vaermina's Torpor",  // Waking Nightmare (Daedric) — must be DRUNK
    "Jarrin Root",        // Death Incarnate (Dark Brotherhood)
    "Berit's Ashes",      // Wisdom of the Ages
    "White Phial",        // Repairing the Phial
} };

// Is the player's inventory entry for this object a QUEST item? Generic guard
// against converting any quest-flagged item — checks the live inventory entry's
// quest-object flag (set from a quest alias). Runs on the task thread.
bool IsQuestItem(RE::PlayerCharacter* a_player, RE::TESBoundObject* a_obj) {
    if (!a_player || !a_obj) {
        return false;
    }
    auto* changes = a_player->GetInventoryChanges();
    if (!changes || !changes->entryList) {
        return false;
    }
    for (auto* entry : *changes->entryList) {
        if (entry && entry->object == a_obj) {
            return entry->IsQuestObject();
        }
    }
    return false;
}

// ── TIER-RELATIVE VALUATION (v1.0.1 pricing redo, marth).
//
// Essence used to be the ingredient's raw gold value at rate 1.0 for EVERY
// tier. Because rarer ingredients are individually worth far more (on marth's
// list the medians are Base 2g / Catalyst 20g / Apex 62g), a single Apex
// pickup paid 31x a Base pickup — which exactly cancelled its rarity, so all
// three pools filled at the same pace ("they stack up at an equal pace").
//
// Now each tier is valued RELATIVE TO ITS OWN CATEGORY: an ingredient is worth
// its tier's unit scaled by how it compares to that tier's MEDIAN value, so a
// typical Apex drop is worth kApexUnit no matter how many gold pieces it is.
// BASE IS UNCHANGED (absolute gold value) — marth: "leave base costs as is".
// The medians are per-load-order and come from mao_tiers.json (the installer
// emits them); the defaults below are only a fallback.
constexpr float kCatalystUnit = 3.0f;  // a MEDIAN Catalyst ingredient yields this
constexpr float kApexUnit     = 1.0f;  // a MEDIAN Apex ingredient yields this
// Surcharge cost in those same units — this sets "drops per charge":
// Catalyst 6/3 = ~2 drops, Apex 3/1 = ~3 drops (marth: "several Apex drops
// per charge").
constexpr std::uint32_t kCatalystSurcharge = 6;
constexpr std::uint32_t kApexSurcharge     = 3;
// Base reagents in Requiem are worth 1-2 gold, so an unscaled Base cost lands in
// the 2-5 essence range where integer rounding erases a whole quality ladder.
// x2 buys the rungs distinct values (audit over marth's 54 named ladders: 27%
// of steps flat at x1, 6% at x2, only 3 points better at x3) and lands Base
// costs where v1.0.0 had them, so essence banked under 1.0.0 keeps its
// purchasing power — balances are never rescaled (marth: "they have what they
// have").
constexpr double       kBaseScale         = 2.0;
// Per-tier median ingredient gold value (index by Tier). Overwritten from
// mao_tiers.json at kDataLoaded when the installer supplied stats.
std::atomic<float> g_tierMedian[3]{ { 5.0f }, { 20.0f }, { 60.0f } };

// An ingredient's worth in ITS OWN tier's essence units.
float IngredientUnits(std::uint32_t a_value, Tier a_tier) {
    const int i = static_cast<int>(a_tier);
    if (a_tier == Tier::Base) {
        return static_cast<float>(a_value);  // unchanged: absolute gold value
    }
    const float unit   = (a_tier == Tier::Apex) ? kApexUnit : kCatalystUnit;
    const float median = std::max(1.0f, g_tierMedian[i].load());
    return unit * (static_cast<float>(a_value) / median);
}

bool ContainsCI(std::string_view a_hay, std::string_view a_needle) {
    if (a_needle.empty() || a_needle.size() > a_hay.size()) {
        return false;
    }
    auto it = std::search(a_hay.begin(), a_hay.end(), a_needle.begin(), a_needle.end(),
                          [](char a, char b) {
                              return std::tolower(static_cast<unsigned char>(a)) ==
                                     std::tolower(static_cast<unsigned char>(b));
                          });
    return it != a_hay.end();
}

Tier TierOf(std::string_view a_name) {
    for (const auto& ov : kTierOverrides) {
        if (ContainsCI(a_name, ov.needle)) {
            return ov.tier;
        }
    }
    return Tier::Base;
}

// Availability-based tier map produced by the installer (mao_tiers.json). It
// reads the real load order — Base=common, Catalyst=uncommon, Apex=scarce — so
// it supersedes the name-substring heuristic (which stays as the fallback when
// the file is absent). Populated read-only at kDataLoaded, before any gather.
std::unordered_map<RE::FormID, Tier> g_ingredientTier;

Tier TierFromString(std::string_view a_s) {
    if (a_s == "Apex") return Tier::Apex;
    if (a_s == "Catalyst") return Tier::Catalyst;
    return Tier::Base;
}

void LoadTierMap() {
    g_ingredientTier.clear();
    std::ifstream f("Data/SKSE/Plugins/MAO/mao_tiers.json");
    auto*         dh = RE::TESDataHandler::GetSingleton();
    if (!f || !dh) {
        spdlog::info("[tiers] no mao_tiers.json — using the name-substring fallback");
        return;
    }
    try {
        nlohmann::json j;
        f >> j;
        int n = 0, miss = 0;
        for (const auto& e : j.value("tiers", nlohmann::json::array())) {
            const std::string plugin = e.value("plugin", std::string{});
            const std::string fidStr = e.value("fid", std::string{});
            if (plugin.empty() || fidStr.empty()) {
                continue;
            }
            const RE::FormID raw =
                static_cast<RE::FormID>(std::strtoul(fidStr.c_str(), nullptr, 0)) & 0xFFFFFF;
            if (auto* ingr = dh->LookupForm<RE::IngredientItem>(raw, plugin)) {
                g_ingredientTier[ingr->GetFormID()] = TierFromString(e.value("tier", "Base"));
                ++n;
            } else {
                ++miss;
            }
        }
        // Per-tier median ingredient value — the reference the tier-relative
        // valuation divides by (IngredientUnits). Load-order specific, so the
        // installer emits it; older tier files without it keep the defaults.
        if (const auto st = j.find("tierStats"); st != j.end() && st->is_object()) {
            const char* names[3] = { "base", "catalyst", "apex" };
            for (int i = 0; i < 3; ++i) {
                if (const auto t = st->find(names[i]); t != st->end() && t->is_object()) {
                    const float m = t->value("median", 0.0f);
                    if (m > 0.0f) {
                        g_tierMedian[i].store(m);
                    }
                }
            }
        }
        spdlog::info("[tiers] loaded {} ingredient tiers ({} unresolved); medians B={} C={} A={}",
                     n, miss, g_tierMedian[0].load(), g_tierMedian[1].load(),
                     g_tierMedian[2].load());
    } catch (const std::exception& ex) {
        spdlog::error("[tiers] parse failed ({}) — using the name fallback", ex.what());
        g_ingredientTier.clear();
    }
}

// Tier for a specific ingredient FORM: the installer map wins; else name-heuristic.
Tier TierOfForm(RE::IngredientItem* a_ingr) {
    if (!a_ingr) {
        return Tier::Base;
    }
    if (auto it = g_ingredientTier.find(a_ingr->GetFormID()); it != g_ingredientTier.end()) {
        return it->second;
    }
    const char* nm = a_ingr->GetName();
    return TierOf(nm ? nm : "");
}

bool IsExcluded(std::string_view a_name) {
    for (const auto& ex : kExclusions) {
        if (ContainsCI(a_name, ex)) {
            return true;
        }
    }
    return false;
}

std::uint32_t YieldFor(int a_value, Tier a_tier) {
    const float raw = IngredientUnits(static_cast<std::uint32_t>(std::max(0, a_value)), a_tier);
    return static_cast<std::uint32_t>(std::max(1.0f, std::ceil(raw)));
}

void CreditPouch(Tier a_tier, std::uint32_t a_amount) {
    switch (a_tier) {
    case Tier::Catalyst: g_pouch.catalyst += a_amount; break;
    case Tier::Apex:     g_pouch.apex += a_amount;     break;
    default:             g_pouch.base += a_amount;     break;
    }
}

// Build the per-effect cost table from the actual load order's ingredients.
// Called once at kDataLoaded. Logs the real distribution so the balance can be
// eyeballed against MAO.log.
void BuildRecipeTable() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) {
        return;
    }
    // Per effect, the (value, tier, form) of every ingredient carrying it; plus
    // the pool of Catalyst / Apex ingredient values for the surcharge units.
    struct Src { std::uint32_t value; Tier tier; RE::FormID form; };
    std::unordered_map<RE::FormID, std::vector<Src>> byEffect;
    std::vector<std::uint32_t> catVals, apexVals;
    std::uint32_t              ingredients = 0;
    for (auto* ingr : dh->GetFormArray<RE::IngredientItem>()) {
        if (!ingr || ingr->value <= 0) {
            continue;
        }
        ++ingredients;
        const Tier          it = TierOfForm(ingr);
        const std::uint32_t v  = static_cast<std::uint32_t>(ingr->value);
        if (it == Tier::Catalyst) {
            catVals.push_back(v);
        } else if (it == Tier::Apex) {
            apexVals.push_back(v);
        }
        for (auto* eff : ingr->effects) {
            if (eff && eff->baseEffect) {
                byEffect[eff->baseEffect->GetFormID()].push_back({ v, it, ingr->GetFormID() });
            }
        }
    }
    auto median = [](std::vector<std::uint32_t>& v, std::uint32_t dflt) -> std::uint32_t {
        if (v.empty()) return dflt;
        std::sort(v.begin(), v.end());
        return std::max(1u, v[v.size() / 2]);
    };
    std::scoped_lock lk(g_effectCostLock);
    g_effectRecipe.clear();
    for (auto& [id, vec] : byEffect) {
        std::sort(vec.begin(), vec.end(),
                  [](const auto& a, const auto& b) { return a.value < b.value; });
        // Cheapest 2 ingredients sharing the effect = the vanilla recipe. Keep
        // both so the base cost can split across their (possibly different)
        // tiers — and their FORMS, so ingredient mode can consume the real items.
        const auto& i0 = vec[0];
        const auto& i1 = vec.size() > 1 ? vec[1] : vec[0];
        g_effectRecipe[id] = { { std::max(1u, i0.value), i0.tier, i0.form },
                               { std::max(1u, i1.value), i1.tier, i1.form } };
    }
    spdlog::info("[econ] recipe table: {} effects from {} ingredients; tier medians C={} A={}",
                 g_effectRecipe.size(), ingredients, g_tierMedian[1].load(), g_tierMedian[2].load());
}

// ── INSTALLER LADDER DATA (mao_tiers.json "ladders" + "potionStats").
// Consumes what the patcher detected (Commands.Ladders.cs) — the DLL does NO
// name parsing of its own (marth: ladders are programmatically understood in
// the patcher, not a string convention here). Must run AFTER BuildRecipeTable
// (the family recipe is looked up in g_effectRecipe) and after
// BuildEffectPotionTable (the emitted quality anchor overrides its runtime
// fallback). Logs LOUDLY which path is active: ACTIVE (installer data) or
// DEGRADED (absent/stale/corrupt file — positional Apex guarantees off, only
// the absolute fApexQuality line applies).
void LoadLadders() {
    std::scoped_lock lk(g_effectCostLock);
    g_ladderPos.clear();
    g_ladderRecipe.clear();
    auto*         dh = RE::TESDataHandler::GetSingleton();
    std::ifstream f("Data/SKSE/Plugins/MAO/mao_tiers.json");
    if (!f || !dh) {
        spdlog::warn("[ladders] no mao_tiers.json — DEGRADED pricing: no positional Apex "
                     "guarantee and no family-recipe fallback (only the absolute fApexQuality "
                     "line applies). Run the MAO installer / Synthesis patcher to fix.");
        return;
    }
    try {
        nlohmann::json j;
        f >> j;
        // Emitted quality ANCHOR — p15 of the patcher's no-food potion pool,
        // the number every validated cost table prices against (see
        // g_qualityAnchor). The runtime-computed value stays only as the
        // degraded fallback; it is the SAME percentile over the same kind of
        // pool, so ACTIVE and DEGRADED stay within a few gold of each other.
        if (const auto ps = j.find("potionStats"); ps != j.end() && ps->is_object()) {
            const float m = ps->value("anchor", 0.0f);
            if (m > 0.0f) {
                spdlog::info("[ladders] quality anchor: emitted {} (runtime fallback was {})", m,
                             g_qualityAnchor.load());
                g_qualityAnchor.store(std::max(1.0f, m));
            }
        }
        const auto la = j.find("ladders");
        if (la == j.end() || !la->is_array()) {
            spdlog::warn("[ladders] mao_tiers.json has NO ladder data (pre-1.0.2 file) — "
                         "DEGRADED pricing: no positional Apex guarantee and no family-recipe "
                         "fallback. Re-run the MAO installer / Synthesis patcher.");
            return;
        }
        std::size_t ladders = 0, rungs = 0, withRecipe = 0, miss = 0;
        for (const auto& L : *la) {
            const int rawHeight = L.value("height", 0);
            if (rawHeight < 2 || rawHeight > 0xFFFF) {
                continue;  // not a ladder / corrupt count — clamp at ingestion
            }
            const auto height = static_cast<std::uint16_t>(rawHeight);
            // The family's reagent pair: the ladder's representative MGEF looked
            // up in OUR recipe table (the same computation the patcher mirrors).
            const Recipe* fam = nullptr;
            if (const auto eff = L.find("effect"); eff != L.end() && eff->is_object()) {
                const std::string ep = eff->value("plugin", std::string{});
                const std::string ef = eff->value("fid", std::string{});
                if (!ep.empty() && !ef.empty()) {
                    const RE::FormID raw =
                        static_cast<RE::FormID>(std::strtoul(ef.c_str(), nullptr, 0)) & 0xFFFFFF;
                    if (auto* mg = dh->LookupForm<RE::EffectSetting>(raw, ep)) {
                        if (const auto rit = g_effectRecipe.find(mg->GetFormID());
                            rit != g_effectRecipe.end()) {
                            fam = &rit->second;
                        }
                    }
                }
            }
            bool any = false;
            for (const auto& r : L.value("rungs", nlohmann::json::array())) {
                const std::string plugin = r.value("plugin", std::string{});
                const std::string fidStr = r.value("fid", std::string{});
                if (plugin.empty() || fidStr.empty()) {
                    continue;
                }
                const RE::FormID raw =
                    static_cast<RE::FormID>(std::strtoul(fidStr.c_str(), nullptr, 0)) & 0xFFFFFF;
                auto* alch = dh->LookupForm<RE::AlchemyItem>(raw, plugin);
                if (!alch) {
                    ++miss;  // unresolved (plugin removed): drop, never guess
                    continue;
                }
                const auto rung = static_cast<std::uint16_t>(
                    std::clamp(r.value("rung", 0), 0, rawHeight - 1));
                g_ladderPos[alch->GetFormID()] = { rung, height };
                if (fam) {
                    g_ladderRecipe[alch->GetFormID()] = *fam;
                    ++withRecipe;
                }
                ++rungs;
                any = true;
            }
            if (any) {
                ++ladders;
            }
        }
        spdlog::info("[ladders] installer ladder data ACTIVE: {} ladder(s), {} rung(s) "
                     "({} with a family recipe, {} unresolved); top {} rung(s) per ladder "
                     "Apex-guaranteed",
                     ladders, rungs, withRecipe, miss, g_apexTopRungs.load());
    } catch (const std::exception& ex) {
        g_ladderPos.clear();
        g_ladderRecipe.clear();
        spdlog::error("[ladders] parse failed ({}) — DEGRADED pricing (no positional Apex "
                      "guarantee); re-run the MAO installer / Synthesis patcher",
                      ex.what());
    }
}

// ── INSTALLER QUEST-REFERENCE DATA (mao_tiers.json "questRefs").
// "Collect N of ordinary ingredient X" quests (FreeformRiften10: 10 fire
// salts for Balimund) do NOT quest-flag the item — IsQuestObject() stays
// false, so the sink's quest-item guard can't see them. The quest watches the
// player's count through GetItemCount CONDITIONS instead, and converting the
// item on pickup soft-locks the quest. The patcher reads those conditions
// offline (dialogue INFOs attributed to their owning quest, quest aliases,
// quest DialogConditions — Commands.QuestRefs.cs) and emits
// { quest -> [convertible items] }; this is the REVERSE index: item form ->
// every quest referencing it. UNFILTERED at patch time by design:
// always-running dialogue frameworks (follower/vendor mods) reference the
// same items in barter lines, but they never DISPLAY a journal objective —
// the runtime predicate (QuestShowsInJournal) is the discriminator.
// Absent/stale/corrupt file: the map stays empty and the guard is inert —
// kExclusions, the IsQuestItem flag check and the MCM conversion toggle
// remain the manual fallbacks. Built once at kDataLoaded (the g_ingredientTier
// pattern), read-only afterwards on the task thread.
std::unordered_map<RE::FormID, std::vector<RE::TESQuest*>> g_questGuards;

void LoadQuestGuards() {
    g_questGuards.clear();
    auto*         dh = RE::TESDataHandler::GetSingleton();
    std::ifstream f("Data/SKSE/Plugins/MAO/mao_tiers.json");
    if (!f || !dh) {
        spdlog::info("[quest] no mao_tiers.json — journal quest guard inactive");
        return;
    }
    try {
        nlohmann::json j;
        f >> j;
        const auto qr = j.find("questRefs");
        if (qr == j.end() || !qr->is_array()) {
            spdlog::info("[quest] mao_tiers.json has no questRefs (older file) — journal quest "
                         "guard INACTIVE; re-run the MAO installer / Synthesis patcher");
            return;
        }
        std::size_t quests = 0, refs = 0, missQ = 0, missI = 0;
        for (const auto& Q : *qr) {
            const std::string qp = Q.value("plugin", std::string{});
            const std::string qf = Q.value("fid", std::string{});
            if (qp.empty() || qf.empty()) {
                continue;
            }
            const RE::FormID qraw =
                static_cast<RE::FormID>(std::strtoul(qf.c_str(), nullptr, 0)) & 0xFFFFFF;
            auto* quest = dh->LookupForm<RE::TESQuest>(qraw, qp);
            if (!quest) {
                ++missQ;  // quest's plugin removed since patch: drop, never guess
                continue;
            }
            bool any = false;
            for (const auto& it : Q.value("items", nlohmann::json::array())) {
                const std::string ip   = it.value("plugin", std::string{});
                const std::string ifid = it.value("fid", std::string{});
                if (ip.empty() || ifid.empty()) {
                    continue;
                }
                const RE::FormID iraw =
                    static_cast<RE::FormID>(std::strtoul(ifid.c_str(), nullptr, 0)) & 0xFFFFFF;
                // The convertible set is ingredients + potions; resolve as either
                // (the same two lookups the sink's branches key on).
                RE::TESForm* form = dh->LookupForm<RE::IngredientItem>(iraw, ip);
                if (!form) {
                    form = dh->LookupForm<RE::AlchemyItem>(iraw, ip);
                }
                if (!form) {
                    ++missI;  // unresolved (plugin removed): drop, never guess
                    continue;
                }
                g_questGuards[form->GetFormID()].push_back(quest);
                ++refs;
                any = true;
            }
            if (any) {
                ++quests;
            }
        }
        spdlog::info("[quest] journal quest guard ACTIVE: {} item form(s) guarded by {} "
                     "quest(s), {} reference(s) ({} quest(s) / {} item(s) unresolved)",
                     g_questGuards.size(), quests, refs, missQ, missI);
    } catch (const std::exception& ex) {
        g_questGuards.clear();
        spdlog::error("[quest] parse failed ({}) — journal quest guard inactive", ex.what());
    }
}

// Does this quest currently SHOW in the player's journal? True exactly when it
// is enabled (running) AND at least one objective is in the DISPLAYED state —
// the state SetObjectiveDisplayed sets and the journal renders as an active
// entry. Running alone is NOT the signal: FreeformRiften10 is
// START_GAME_ENABLED (it runs from the first frame so Balimund's dialogue
// works) and only displays "Collect 10 fire salts" at stage 10, while the
// always-running frameworks whose barter lines reference the same items
// (InigofollowerDialogue: zero objectives, ever) can never satisfy this.
// Completing an objective flips it to kCompletedDisplayed (crossed out) and
// turn-in stops the quest — either makes this false again, so the item
// resumes converting the moment the journal no longer asks for it.
// Called on the task thread (main) — where the engine mutates quest state.
bool QuestShowsInJournal(RE::TESQuest* a_quest) {
    if (!a_quest || !a_quest->IsEnabled()) {
        return false;
    }
    for (auto* obj : a_quest->objectives) {
        if (obj && obj->state == RE::QUEST_OBJECTIVE_STATE::kDisplayed) {
            return true;
        }
    }
    return false;
}

// The quest that currently blocks converting this form, if any.
RE::TESQuest* JournalGuardFor(RE::FormID a_form) {
    const auto it = g_questGuards.find(a_form);
    if (it == g_questGuards.end()) {
        return nullptr;
    }
    for (auto* q : it->second) {
        if (QuestShowsInJournal(q)) {
            return q;
        }
    }
    return nullptr;
}

// ── Loot-pool guard (potions) ── marth 2026-09-23: "If it's not in the loot pool at
// all, it likely should be excluded." A potion no leveled list (loot, merchant
// stock, NPC/death items) can ever produce is a quest or unique item — Vaermina's
// Torpor, the White Phial, a mod's reward elixir — and must be neither analyzed nor
// studied, even when no quest flag or journal entry marks it. Both potion paths in
// ContainerSink call this. The failure mode is benign: a false positive just stays an
// ordinary item.
// Built lazily on first use (game thread), so LVLI entries other plugins inject at
// kDataLoaded are seen. Walks each list's DIRECT entries; every list is visited, so
// nesting needs no recursion (and a self-referencing mod list can't loop us).
// Runtime-created (0xFF) forms — potions brewed elsewhere — are never in a list and
// are exempt: they still convert to essence as before.
std::unordered_set<RE::FormID> g_lootPool;
std::once_flag                 g_lootPoolOnce;
bool InLootPool(RE::FormID a_form) {
    if ((a_form & 0xFF000000) == 0xFF000000) {
        return true;
    }
    std::call_once(g_lootPoolOnce, []() {
        auto* dh = RE::TESDataHandler::GetSingleton();
        if (!dh) {
            return;
        }
        for (auto* lvli : dh->GetFormArray<RE::TESLevItem>()) {
            if (!lvli) {
                continue;
            }
            for (const auto& entry : lvli->entries) {
                if (entry.form && entry.form->Is(RE::FormType::AlchemyItem)) {
                    g_lootPool.insert(entry.form->GetFormID());
                }
            }
        }
        // One-time audit line per unlisted potion, so a test pass can eyeball the
        // list for false positives (a real loot potion that only reaches the world
        // some other way).
        std::size_t unlisted = 0;
        for (auto* alch : dh->GetFormArray<RE::AlchemyItem>()) {
            if (alch && !alch->IsFood() && !IsFlaskForm(alch->GetFormID()) &&
                !g_lootPool.contains(alch->GetFormID())) {
                const char* n = alch->GetName();
                spdlog::info("[lootpool] not in any leveled list: '{}' ({:08X})",
                             n ? n : "?", alch->GetFormID());
                ++unlisted;
            }
        }
        spdlog::info("[lootpool] {} potion(s) in leveled lists; {} unlisted (quest/unique "
                     "— never analyzed or studied)",
                     g_lootPool.size(), unlisted);
    });
    return g_lootPool.contains(a_form);
}

// ── The MAIN-THREAD PUMP ── PORTED FROM MFO (native/MainThread.cpp, ENGINE_NOTES §0.37).
// In this runtime SKSE::GetTaskInterface()->AddTask does NOT run on the main thread: its
// queue drains inside Job_Post_process on a BSJobs::JobThread (MFO proved it from crash
// stacks). AddTask means "run soon on a WORKER". Inventory transfers are worker-safe, but
// anything that must read live engine state a worker can't safely touch — here, the
// Papyrus VM read of LOTD's DBM_MuseumAPI and LOTD's museum containers — goes through
// this queue, drained from inside the PLAYER's per-frame Update vfunc (main thread, once
// per frame, in post order). Not installed on VR (unverified index): Post becomes a no-op.
namespace mainthread {
std::mutex                         g_mx;
std::vector<std::function<void()>> g_queue;  // guarded by g_mx
std::atomic<bool>                  g_live{ false };

struct PlayerUpdateHook {
    static void thunk(RE::PlayerCharacter* a_this, float a_delta) {
        func(a_this, a_delta);  // the engine's own frame FIRST, always
        // SWAP-THEN-RUN: a drained fn may Post() again without deadlocking; the
        // repost runs next frame.
        std::vector<std::function<void()>> batch;
        {
            std::scoped_lock lk(g_mx);
            if (g_queue.empty()) {
                return;  // the every-frame path: one lock, no work
            }
            batch.swap(g_queue);
        }
        static bool s_first = true;  // main-thread only
        if (s_first) {
            s_first = false;
            spdlog::info("[mainthread] first drain: {} fn(s) ran inside player Update — pump "
                         "is live on the main thread",
                         batch.size());
        }
        for (auto& fn : batch) {
            if (fn) {
                fn();
            }
        }
    }
    static inline REL::Relocation<decltype(thunk)> func;
    // Actor::Update(float) — pinned CommonLibSSE-NG 3.7.0 include/RE/A/Actor.h:367 "// 0AD".
    // NOT DrinkPotion's 0x10F. Written in the player's primary vtable: player only.
    static constexpr std::size_t idx = 0x0AD;
};

bool IsLive() { return g_live.load(); }
void Post(std::function<void()> a_fn) {
    if (!a_fn || !g_live.load()) {
        return;  // VR / not installed: dropped, never queued forever
    }
    std::scoped_lock lk(g_mx);
    g_queue.push_back(std::move(a_fn));
}
// Revert: a fn posted before a load must not run against the next session.
void Clear() {
    std::scoped_lock lk(g_mx);
    g_queue.clear();
}
void Install() {
    if (REL::Module::IsVR()) {
        spdlog::warn("[mainthread] VR runtime — Update vtable index unverified; pump NOT installed");
        return;
    }
    if (g_live.load()) {
        return;
    }
    REL::Relocation<std::uintptr_t> vtbl{ RE::PlayerCharacter::VTABLE[0] };
    PlayerUpdateHook::func = vtbl.write_vfunc(PlayerUpdateHook::idx, PlayerUpdateHook::thunk);
    g_live.store(true);
    spdlog::info("[mainthread] player Update vfunc hook installed (PlayerCharacter idx 0x{:X})",
                 PlayerUpdateHook::idx);
}
}  // namespace mainthread

// ── LoTD museum awareness ── marth 2026-09-28: "museum wanted ingredients (at least
// one) stay in inventory and don't convert." PORTED FROM MFO (native/logistics/
// Lotd.cpp, its L1 detection + snapshot, verified there against LOTD 6.9.0 Tuxborn and
// 6.10.0 Authoria — identical local IDs). LOTD has no DLL; its interface is data +
// Papyrus. We read the museum's slot table ONCE per rebuild from the DBM_MuseumAPI
// script object on the MAIN thread (post-load / new game / LOTD's own ModEvents) into
// an immutable snapshot. A slot is OPEN (still wanted) while every one of its display
// refs is disabled — LOTD enables a display when it fills it.
// MuseumReserve(base) = how many of a base the PLAYER should hold for the museum:
// open slots accepting it, minus copies already waiting museum-side (DropoffCrate,
// the display drop-off). The pickup sink keeps up to that many; the station Convert
// list never offers them. Inert without LOTD 6.x. Nothing is saved.
namespace museum {
constexpr std::string_view kLotdPlugin    = "LegacyoftheDragonborn.esm";
constexpr RE::FormID       kQuestApi      = 0x138793;  // QUST DBM_MuseumUtility (script DBM_MuseumAPI)
constexpr RE::FormID       kGlobMajor     = 0x0B3A1F;  // GLOB DBM_VersionMajor
constexpr RE::FormID       kRefDropoff    = 0x1772AA;  // REFR DropoffCrate (persistent, Hall of Heroes)
constexpr RE::FormID       kRefAutoSort   = 0x07EF00;  // REFR display drop-off (persistent)
constexpr RE::FormID       kFlstExclude   = 0x2940ED;  // FLST DBM_ExcludeList ("never display")
constexpr RE::FormID       kFlstProtected = 0x161D0B;  // FLST DBM_ProtectedItems (quest items)
constexpr const char*      kApiScript     = "DBM_MuseumAPI";

struct Slot {
    std::vector<RE::FormID> displays;  // a single display ref, or a group's alternatives
    std::vector<RE::FormID> accepted;  // inventory bases that fill it (any one)
};
struct Snapshot {
    std::vector<Slot>                                   slots;
    std::unordered_map<RE::FormID, std::vector<std::uint32_t>> slotsFor;  // base -> slot indices
    // Copies already waiting museum-side (DropoffCrate + the display drop-off), counted on
    // the MAIN thread at rebuild — never read those containers from a worker (MFO review
    // round 1 carve-out). Stale between rebuilds only until LOTD sorts (its sort fires
    // DBM DisplaySortComplete -> rebuild) or the next load. Stale-low (a copy deposited
    // since) keeps an extra copy — harmless. Stale-high (a copy taken BACK out of those
    // containers) is closed by ContainerSink: an item leaving the DropoffCrate or the
    // display drop-off requests a rebuild (OnTakenFromMuseum).
    std::unordered_map<RE::FormID, std::int32_t> museumSide;
};
std::atomic<bool>               g_detected{ false };
RE::FormID                      g_quest = 0, g_dropoff = 0, g_autosort = 0, g_exclude = 0,
                                g_protected = 0;  // written once at kDataLoaded
std::mutex                      g_snapMx;
std::shared_ptr<const Snapshot> g_snap;  // guarded by g_snapMx
std::atomic<bool>               g_rebuildQueued{ false };

std::shared_ptr<const Snapshot> Current() {
    std::scoped_lock lk(g_snapMx);
    return g_snap;
}
// A FormList's entries IN INDEX ORDER, nulls KEPT (display and item lists pair by
// position; ForEachForm skips nulls and would shift the pairing), script-added last.
std::vector<RE::TESForm*> Entries(const RE::BGSListForm* a_list) {
    std::vector<RE::TESForm*> out;
    if (!a_list) {
        return out;
    }
    for (auto* f : a_list->forms) {
        out.push_back(f);
    }
    if (a_list->scriptAddedTempForms) {
        for (const auto id : *a_list->scriptAddedTempForms) {
            out.push_back(RE::TESForm::LookupByID(id));
        }
    }
    return out;
}
// MAO only converts ingredients and potions, so only those bases are recorded.
void AddAccepted(RE::TESForm* a_item, std::vector<RE::FormID>& a_out,
                 const RE::BGSListForm* a_exclude, const RE::BGSListForm* a_protected) {
    auto add = [&](RE::TESForm* f) {
        if (!f || !(f->Is(RE::FormType::Ingredient) || f->Is(RE::FormType::AlchemyItem))) {
            return;
        }
        if ((a_exclude && a_exclude->HasForm(f)) || (a_protected && a_protected->HasForm(f))) {
            return;
        }
        if (std::find(a_out.begin(), a_out.end(), f->GetFormID()) == a_out.end()) {
            a_out.push_back(f->GetFormID());
        }
    };
    if (!a_item) {
        return;
    }
    if (auto* fl = a_item->As<RE::BGSListForm>()) {  // "any one of these"
        for (auto* f : Entries(fl)) {
            add(f);
        }
    } else {
        add(a_item);
    }
}
bool SlotOpen(const Slot& a_slot) {
    for (auto id : a_slot.displays) {
        auto* r = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
        if (!r || !r->IsDisabled()) {
            return false;
        }
    }
    return true;
}

// MAIN THREAD: the Papyrus VM read.
void Rebuild(const char* a_reason) {
    g_rebuildQueued.store(false);
    if (!g_detected.load()) {
        return;
    }
    auto* quest  = RE::TESForm::LookupByID<RE::TESQuest>(g_quest);
    auto* vm     = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    auto* policy = vm ? vm->GetObjectHandlePolicy1() : nullptr;  // 3.7.0 name (MFO's newer lib: GetObjectHandlePolicy)
    if (!quest || !policy) {
        spdlog::warn("[lotd] snapshot ({}): no VM / museum quest — not built", a_reason);
        return;
    }
    const RE::VMHandle h =
        policy->GetHandleForObject(static_cast<RE::VMTypeID>(quest->GetFormType()), quest);
    RE::BSTSmartPointer<RE::BSScript::Object> obj;
    if (h == policy->EmptyHandle() || !vm->FindBoundObject(h, kApiScript, obj) || !obj) {
        // New game before the script binds: LOTD's MCMRefresh triggers the real read.
        spdlog::info("[lotd] snapshot ({}): {} not bound yet — waiting for LOTD's MCMRefresh",
                     a_reason, kApiScript);
        return;
    }
    auto* exclude  = RE::TESForm::LookupByID<RE::BGSListForm>(g_exclude);
    auto* protectd = RE::TESForm::LookupByID<RE::BGSListForm>(g_protected);
    auto  listArray = [&](const char* a_prop) -> RE::BSTSmartPointer<RE::BSScript::Array> {
        const auto* v = obj->GetProperty(a_prop);
        if (!v || !(v->IsArray() || v->IsNoneArray())) {
            return nullptr;
        }
        return v->GetArray();
    };
    auto listAt = [](const RE::BSTSmartPointer<RE::BSScript::Array>& a_arr,
                     std::uint32_t a_i) -> RE::BGSListForm* {
        if (!a_arr || a_i >= a_arr->size()) {
            return nullptr;
        }
        const auto& v = (*a_arr)[a_i];
        if (!(v.IsObject() || v.IsNoneObject())) {
            return nullptr;
        }
        return v.Unpack<RE::BGSListForm*>();
    };
    static constexpr const char* kDisplayProps[4] = { "SectionDisplayLists", "SectionDisplayLists2",
                                                      "SectionDisplayLists3", "SectionDisplayLists4" };
    static constexpr const char* kItemProps[4]    = { "SectionDisplayItems", "SectionDisplayItems2",
                                                      "SectionDisplayItems3", "SectionDisplayItems4" };
    auto snap = std::make_shared<Snapshot>();
    for (int set = 0; set < 4; ++set) {
        const auto dispArr = listArray(kDisplayProps[set]);
        const auto itemArr = listArray(kItemProps[set]);
        if (!dispArr || !itemArr) {
            continue;
        }
        for (std::uint32_t s = 0; s < dispArr->size(); ++s) {
            auto* dispList = listAt(dispArr, s);
            auto* itemList = listAt(itemArr, s);
            if (!dispList || !itemList) {
                continue;
            }
            const auto disps = Entries(dispList);
            const auto items = Entries(itemList);
            for (std::size_t i = 0; i < disps.size(); ++i) {
                RE::TESForm* d    = disps[i];
                RE::TESForm* item = i < items.size() ? items[i] : nullptr;
                Slot         slot;
                if (auto* group = d ? d->As<RE::BGSListForm>() : nullptr) {
                    // A group: sub-display k pairs with entry k of the item FLST (or
                    // the one item for all of them) — DBMDisplayAutoSorter's rule.
                    const auto sub       = Entries(group);
                    auto*      itemGroup = item ? item->As<RE::BGSListForm>() : nullptr;
                    const auto subItems  = itemGroup ? Entries(itemGroup) : std::vector<RE::TESForm*>{};
                    for (std::size_t k = 0; k < sub.size(); ++k) {
                        auto* ref = sub[k] ? sub[k]->As<RE::TESObjectREFR>() : nullptr;
                        if (!ref) {
                            continue;
                        }
                        slot.displays.push_back(ref->GetFormID());
                        AddAccepted(itemGroup ? (k < subItems.size() ? subItems[k] : nullptr) : item,
                                    slot.accepted, exclude, protectd);
                    }
                } else if (auto* ref = d ? d->As<RE::TESObjectREFR>() : nullptr) {
                    slot.displays.push_back(ref->GetFormID());
                    AddAccepted(item, slot.accepted, exclude, protectd);
                }
                if (slot.displays.empty() || slot.accepted.empty()) {
                    continue;  // not an ingredient/potion slot
                }
                const auto idx = static_cast<std::uint32_t>(snap->slots.size());
                for (auto b : slot.accepted) {
                    snap->slotsFor[b].push_back(idx);
                }
                snap->slots.push_back(std::move(slot));
            }
        }
    }
    for (RE::FormID refId : { g_dropoff, g_autosort }) {
        auto* r = refId ? RE::TESForm::LookupByID<RE::TESObjectREFR>(refId) : nullptr;
        if (!r) {
            continue;
        }
        // noInit: never initialize an unloaded container's inventory just to read it.
        for (const auto& [bobj, n] : r->GetInventoryCounts(
                 [&snap](RE::TESBoundObject& o) { return snap->slotsFor.contains(o.GetFormID()); },
                 true)) {
            if (bobj && n > 0) {
                snap->museumSide[bobj->GetFormID()] += n;
            }
        }
    }
    std::uint32_t open = 0;
    std::string   sample;
    for (const auto& sl : snap->slots) {
        if (SlotOpen(sl)) {
            if (open < 12) {
                auto* b = RE::TESForm::LookupByID(sl.accepted.front());
                const char* n = b ? b->GetName() : nullptr;
                sample += std::format("{}'{}'", open ? ", " : "", (n && *n) ? n : "?");
            }
            ++open;
        }
    }
    const auto slotsN = snap->slots.size();
    const auto basesN = snap->slotsFor.size();
    {
        std::scoped_lock lk(g_snapMx);
        g_snap = std::move(snap);
    }
    spdlog::info("[lotd] snapshot ({}): {} ingredient/potion display slot(s), {} distinct base(s); "
                 "{} still WANTED by the museum{}{}",
                 a_reason, slotsN, basesN, open, open ? ": " : "", sample);
}
void RequestRebuild(const char* a_reason) {
    if (!g_detected.load() || g_rebuildQueued.exchange(true)) {
        return;  // one queued rebuild at a time
    }
    if (!mainthread::IsLive()) {
        g_rebuildQueued.store(false);  // VR: no pump -> no VM read off the main thread
        return;
    }
    std::string why = a_reason;
    mainthread::Post([why]() { Rebuild(why.c_str()); });
}
// True when a_container is the DropoffCrate or the display drop-off. Plain FormID compare.
bool IsMuseumSide(RE::FormID a_container) {
    return g_detected.load() && a_container &&
           (a_container == g_dropoff || a_container == g_autosort);
}
// An item left a museum-side container (container-changed event): the cached museumSide
// count is now stale-high, so re-read the snapshot. Logged once per session.
void OnTakenFromMuseum(RE::FormID a_container) {
    static std::atomic<bool> logged{ false };
    if (!logged.exchange(true)) {
        spdlog::info("[lotd] item taken out of museum container {:08X} — requesting snapshot rebuild",
                     a_container);
    }
    RequestRebuild("taken from museum container");
}
// Revert (main thread): the museum's state belongs to the save being left.
void Reset() {
    {
        std::scoped_lock lk(g_snapMx);
        g_snap.reset();
    }
    // mainthread::Clear() just dropped any queued rebuild; without this the flag would
    // stay set and block every later rebuild.
    g_rebuildQueued.store(false);
}
// LOTD's SKSE ModEvents: MCMRefresh = every patch has registered its displays;
// DisplayListUpdate / DisplaySortComplete = displays were added or filled.
class ModEventSink final : public RE::BSTEventSink<SKSE::ModCallbackEvent> {
public:
    static ModEventSink* GetSingleton() {
        static ModEventSink s;
        return &s;
    }
    RE::BSEventNotifyControl ProcessEvent(const SKSE::ModCallbackEvent* a_ev,
                                          RE::BSTEventSource<SKSE::ModCallbackEvent>*) override {
        if (a_ev && g_detected.load()) {
            const std::string_view name = a_ev->eventName.c_str() ? a_ev->eventName.c_str() : "";
            if (name == "MCMRefresh" || name == "DBM DisplayListUpdate" ||
                name == "DBM DisplaySortComplete") {
                RequestRebuild(a_ev->eventName.c_str());
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

// kDataLoaded, main thread.
void Detect() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh || !dh->LookupLoadedModByName(kLotdPlugin)) {
        spdlog::info("[lotd] Legacy of the Dragonborn absent — museum awareness off");
        return;
    }
    auto*     quest = dh->LookupForm<RE::TESQuest>(kQuestApi, kLotdPlugin);
    auto*     major = dh->LookupForm<RE::TESGlobal>(kGlobMajor, kLotdPlugin);
    const int maj   = major ? static_cast<int>(major->value) : -1;
    if (!quest || maj < 6) {
        spdlog::warn("[lotd] LegacyoftheDragonborn.esm loaded but layout UNSUPPORTED (museum quest {}, "
                     "major version {}) — museum awareness stays OFF (needs LOTD 6.x)",
                     quest ? "ok" : "MISSING", maj);
        return;
    }
    auto id     = [](RE::TESForm* f) { return f ? f->GetFormID() : 0u; };
    g_quest     = quest->GetFormID();
    g_dropoff   = id(dh->LookupForm(kRefDropoff, kLotdPlugin));
    g_autosort  = id(dh->LookupForm(kRefAutoSort, kLotdPlugin));
    g_exclude   = id(dh->LookupForm<RE::BGSListForm>(kFlstExclude, kLotdPlugin));
    g_protected = id(dh->LookupForm<RE::BGSListForm>(kFlstProtected, kLotdPlugin));
    if (!mainthread::IsLive()) {
        spdlog::warn("[lotd] Legacy of the Dragonborn v{} found, but the main-thread pump is not "
                     "installed (VR?) — museum awareness stays OFF (its reads need the main thread)",
                     maj);
        return;
    }
    g_detected.store(true);
    if (auto* src = SKSE::GetModCallbackEventSource()) {
        src->AddEventSink(ModEventSink::GetSingleton());
    }
    spdlog::info("[lotd] detected Legacy of the Dragonborn v{} — museum-wanted ingredients and potions are "
                 "kept (one per open display)",
                 maj);
}

// How many of a_base the player should hold for the museum: open slots that accept it,
// minus copies already waiting museum-side (cached at rebuild). Worker-safe: reads only
// the immutable snapshot and each display ref's disabled flag. 0 without LOTD / snapshot.
std::uint32_t Reserve(RE::FormID a_base) {
    if (!g_detected.load()) {
        return 0;
    }
    const auto snap = Current();
    if (!snap) {
        return 0;
    }
    const auto it = snap->slotsFor.find(a_base);
    if (it == snap->slotsFor.end()) {
        return 0;
    }
    std::int32_t need = 0;
    for (auto idx : it->second) {
        if (SlotOpen(snap->slots[idx])) {
            ++need;
        }
    }
    if (need == 0) {
        return 0;
    }
    if (const auto ms = snap->museumSide.find(a_base); ms != snap->museumSide.end()) {
        need -= ms->second;
    }
    return need > 0 ? static_cast<std::uint32_t>(need) : 0;
}
}  // namespace museum

struct FlaskCost { std::uint32_t base = 0, catalyst = 0, apex = 0; };

void AddTier(FlaskCost& c, Tier t, std::uint32_t amt) {
    if (t == Tier::Apex) {
        c.apex += amt;
    } else if (t == Tier::Catalyst) {
        c.catalyst += amt;
    } else {
        c.base += amt;
    }
}

// ── QUALITY: how good this specific potion is, on a scale where the load
// order's ANCHOR potion (g_qualityAnchor — p15 of the no-food pool, "the
// cheapest potion you'd actually brew") is 1.0 (v1.0.1 pricing redo).
//
// Replaces the old per-effect magnitude "concentration" (magnitude divided by
// that effect's own weakest instance), which was only coherent WITHIN one
// effect family and produced real inversions across families: an effect used by
// exactly ONE potion normalized against itself and always read 1.0 — the
// cheapest possible — so Requiem's Restore Health (Surpassing) (its own
// full-heal MGEF, 500 gold) priced BELOW (Good) (80 gold). Magnitude is also
// unusable across effects: it is 0 for duration-only effects (Invisibility),
// 9999 for full-heals, 2-5 for Fortify Smithing and 40-120 for Damage Health,
// and it cannot see duration at all (lingering poisons are entirely duration).
//
// Gold value is the load order's OWN cross-effect quality metric: it is
// monotonic along every quality ladder (Diluted->Surpassing), authored by the
// same people who balanced the potions, and prices duration in implicitly.
// The cost BASIS stays ingredient-denominated (DESIGN §2) — only this
// multiplier changed.
//
// Fallback: potions with no gold value (some mod-added flasks) keep the old
// magnitude concentration. Floored so nothing is ever free, capped so a single
// absurdly-priced modded potion can't demand the whole pouch.
// LOG-ratio, not linear. A load order's potion pool is heavy-tailed (marth's
// Requiem list: anchor ~35 gold, p90 311, max 50000), and a linear value ratio
// on that distribution has no useful resolution at the bottom and no ceiling at
// the top — v1.0.1 shipped it and every low rung of a ladder collapsed onto the
// floor while the top rung blew out ~38x. log2 keeps the ordering (a pricier
// potion can never read as lower quality) while compressing the tail: a 25x
// outlier prices ~3x, not ~20x. Quality is 1.0 exactly at the anchor, which is
// what the Catalyst guarantee threshold is expressed against.
constexpr float kQualityFloor = 0.4f;
constexpr float kQualityCap   = 4.0f;
constexpr float kQualityLogDiv = 2.0f;

float VariantQuality(RE::AlchemyItem* a_alch) {
    if (!a_alch) {
        return 1.0f;
    }
    if (const auto gv = a_alch->GetGoldValue(); gv > 0) {
        const float ratio = static_cast<float>(gv) / std::max(1.0f, g_qualityAnchor.load());
        return std::clamp(1.0f + std::log2(ratio) / kQualityLogDiv, kQualityFloor, kQualityCap);
    }
    // No gold value — fall back to the legacy per-effect magnitude ratio.
    if (a_alch->effects.empty() || !a_alch->effects[0] || !a_alch->effects[0]->baseEffect) {
        return 1.0f;
    }
    const float mag =
        a_alch->effects[0]->effectItem.magnitude > 0.0f ? a_alch->effects[0]->effectItem.magnitude : 1.0f;
    float minMag = 0.0f;
    {
        std::scoped_lock lk(g_effectPotionLock);
        auto             it = g_effectMinMag.find(a_alch->effects[0]->baseEffect->GetFormID());
        if (it != g_effectMinMag.end()) {
            minMag = it->second;
        }
    }
    // NOTE: this ratio is a CONCENTRATION, a different scale from the
    // value-derived quality the thresholds are now calibrated against
    // (Fable v1.0.1 S4). Compress it toward 1.0 so a value-0 potion isn't
    // handed Catalyst+Apex surcharges it never used to pay: a 2x-concentration
    // legacy potion reads ~1.0, not 2.0.
    const float conc = (minMag > 0.01f) ? std::max(1.0f, mag / minMag) : 1.0f;
    return std::clamp(1.0f + std::log2(conc) / kQualityLogDiv, kQualityFloor, kQualityCap);
}

// Compound per-charge cost for a specific variant (Marth's model):
//   BASE = each recipe ingredient's value x quality x tax, added to THAT
//          ingredient's own tier pool (so a Base+Catalyst recipe splits into
//          part Base + part Catalyst by design).
//   +CAT = high quality (>= fCatalystQuality) needs a tier-up surcharge;
//          doubles at >= fApexQuality.
//   +APEX = any multi-effect potion needs an Apex ingredient's worth.
// Concentration = magnitude / the effect's weakest magnitude (magnitude-ranked).
FlaskCost VariantCost(RE::AlchemyItem* a_alch) {
    FlaskCost fc{};
    if (!a_alch || a_alch->effects.empty() || !a_alch->effects[0] ||
        !a_alch->effects[0]->baseEffect) {
        return fc;
    }
    auto*  eff = a_alch->effects[0]->baseEffect;
    const RE::FormID selfId = a_alch->GetFormID();
    Recipe rec{};
    bool   apexRung = false;
    {
        std::scoped_lock lk(g_effectCostLock);
        auto             it = g_effectRecipe.find(eff->GetFormID());
        if (it != g_effectRecipe.end()) {
            rec = it->second;
        } else if (auto lit = g_ladderRecipe.find(selfId); lit != g_ladderRecipe.end()) {
            // No ingredient carries this effect (Requiem's top rungs use
            // potion-only MGEFs). Borrow the family's reagent pair from the
            // installer's ladder index rather than the phantom {5 gold, Base}
            // default: a stronger rung of a family is brewed from that family's
            // reagents, and quality does the rest. The phantom was the entire
            // base cost of the 228B Surpassing flask (marth, v1.0.1).
            rec = lit->second;
        }
        apexRung = IsApexRungLocked(selfId);
    }
    // Cross-effect quality (see VariantQuality) replaces the old per-effect
    // magnitude concentration.
    const float quality = VariantQuality(a_alch);
    const float basis   = quality * g_costRate * g_essenceTax;
    // Accumulate in FLOAT and round ONCE per tier at the end. v1.0.1 rounded
    // max(1, ...) per INGREDIENT, which is what flattened the ladders: Requiem's
    // Restore Health pair is two 1-GOLD reagents, so every quality below ~1.0
    // rounded to the same 1+1 and Diluted..Good all cost exactly the same
    // (marth: "thats def not correct").
    double fb = 0.0, fcat = 0.0, fap = 0.0;
    auto   addF = [&](Tier t, double n) {
        if (t == Tier::Base) fb += n;
        else if (t == Tier::Catalyst) fcat += n;
        else fap += n;
    };
    auto pricePair = [&](const Recipe& r) {
        for (const RecipeIng& ing : { r.a, r.b }) {
            // kBaseScale gives the Base ladder integer headroom (see its note).
            const double sc = (ing.tier == Tier::Base) ? kBaseScale : 1.0;
            addF(ing.tier, IngredientUnits(ing.value, ing.tier) * basis * sc);
        }
    };
    pricePair(rec);
    // Secondary effects that match the primary's polarity price like the
    // primary: their own recipe pair at the SAME potion quality, in their own
    // tiers. A drawback (opposite polarity — Requiem's Damage-Regen side
    // effects on every standard potion) adds NOTHING: it is a cost the drinker
    // pays, not the brewer.
    const bool primaryHostile = eff->IsHostile() || eff->IsDetrimental();
    for (std::size_t i = 1; i < a_alch->effects.size(); ++i) {
        auto* e2 = a_alch->effects[i];
        if (!e2 || !e2->baseEffect) {
            continue;
        }
        auto*      m2       = e2->baseEffect;
        const bool hostile2 = m2->IsHostile() || m2->IsDetrimental();
        if (hostile2 != primaryHostile) {
            continue;  // drawback / off-polarity rider: free
        }
        Recipe r2{};
        bool   have2 = false;
        {
            std::scoped_lock lk(g_effectCostLock);
            auto             it = g_effectRecipe.find(m2->GetFormID());
            if (it != g_effectRecipe.end()) {
                r2    = it->second;
                have2 = true;
            }
        }
        if (!have2) {
            fcat += kCatalystSurcharge;  // no recipe known — mild fallback
            continue;
        }
        pricePair(r2);
    }
    // GUARANTEED TIERS (DESIGN §1/§2, marth: "anything over 1.0 quality has
    // Catalyst added even if the ingredients dont show it, and surpassing and the
    // tier below have apex guaranteed the same way"). Independent and additive —
    // a top rung needs Catalyst *and* Apex. Amounts are FLAT: quality already
    // scales the recipe portion, and scaling the surcharges by quality too made
    // cost quadratic (v1.0.1's 38x cliff).
    //   Catalyst — any ABOVE-ANCHOR potion. Quality is 1.0 at the p15 anchor by
    //              construction, so g_catalystQuality is a true "better than the
    //              cheapest real potion" line.
    //   Apex     — the top iApexTopRungs rungs of the potion's OWN ladder, from
    //              the installer's emitted index (see g_ladderPos/LoadLadders).
    //              Positional, per the design's own words; a numeric threshold
    //              cannot express "and the tier below" across ladders of
    //              different value spreads.
    // Both surcharges GROW with the rung (marth). Safe in a way v1.0.1's were
    // not: quality there was a LINEAR value/median running to 8, so scaling the
    // surcharge on top of a base that also scaled made cost quadratic (the 38x
    // cliff). Quality is now log-scaled and capped at 4.0, so the surcharge span
    // is a bounded ~6..24 Catalyst / 3..12 Apex.
    const bool aboveAnchor = quality > g_catalystQuality;
    if (aboveAnchor) {
        fcat += kCatalystSurcharge * quality;
    }
    // Positional guarantee, but only for an ABOVE-ANCHOR rung — the top of a junk
    // ladder is still junk. The absolute line covers a one-off with no ladder.
    if ((aboveAnchor && apexRung) || quality >= g_apexQuality) {
        fap += kApexSurcharge * quality;
    }
    auto settle = [](double v) -> std::uint32_t {
        return v <= 0.0 ? 0u : std::max(1u, static_cast<std::uint32_t>(std::lround(v)));
    };
    fc.base     = settle(fb);
    fc.catalyst = settle(fcat);
    fc.apex     = settle(fap);
    if (g_hasBenefactor.load() && fc.apex > 0) {  // Apex Stabilization: Tier III cost -35%
        fc.apex = std::max(1u, static_cast<std::uint32_t>(std::lround(fc.apex * 0.65)));
    }
    return fc;
}

FlaskCost operator*(const FlaskCost& c, std::uint32_t m) {
    return { c.base * m, c.catalyst * m, c.apex * m };
}
bool CanAfford(const FlaskCost& c) {
    return g_pouch.base >= c.base && g_pouch.catalyst >= c.catalyst && g_pouch.apex >= c.apex;
}
// Train the vanilla Alchemy skill for MAO's alchemy work. MAO replaces potion-
// crafting, so preparing/refilling flasks should advance Alchemy just as brewing
// did — including the automatic (timer/sleep) refills, each of which is one
// charge's worth of potion-making. Must run on the game thread (SpendCost and
// the discovery sink both do).
constexpr float kAlchemyXpPerEssence = 0.1f;  // XP per essence spent (tune in-game)
constexpr float kDiscoverXp          = 3.0f;  // XP for analyzing a new variant
void AwardAlchemyXP(float a_xp) {
    if (a_xp <= 0.0f) {
        return;
    }
    if (auto* player = RE::PlayerCharacter::GetSingleton()) {
        player->AddSkillExperience(RE::ActorValue::kAlchemy, a_xp);
    }
}

bool SpendCost(const FlaskCost& c) {
    if (!CanAfford(c)) {
        return false;
    }
    g_pouch.base -= c.base;
    g_pouch.catalyst -= c.catalyst;
    g_pouch.apex -= c.apex;
    // Spending essence = making potion(s): train Alchemy (configure + refills).
    AwardAlchemyXP(static_cast<float>(c.base + c.catalyst + c.apex) * kAlchemyXpPerEssence);
    return true;
}
std::string CostString(const FlaskCost& c) {
    std::string s;
    if (c.base) s += std::format("{}B ", c.base);
    if (c.catalyst) s += std::format("{}C ", c.catalyst);
    if (c.apex) s += std::format("{}A ", c.apex);
    return s.empty() ? std::string("free") : s;
}

// ── Ingredient mode (marth 2026-07-16: "the toggle should change the WHOLE
// system"). Conversion OFF flips the kit's currency: a flask charge costs its
// variant's RECIPE INGREDIENTS — the same cheapest-pair the essence economy
// prices from — consumed from the player's bags. Pairs per charge scale by
// concentration on the SAME thresholds the essence surcharges use, +1 for
// multi-effect, so the two economies stay mirror images. The essence pouch
// persists untouched while OFF and resumes when toggled back on.
bool IngredientMode() { return g_ingredientMode.load(); }

struct IngrCharge { RE::FormID a = 0, b = 0; std::uint32_t pairs = 0; };

IngrCharge IngrCostPerCharge(RE::AlchemyItem* a_alch) {
    IngrCharge ic{};
    if (!a_alch || a_alch->effects.empty() || !a_alch->effects[0] ||
        !a_alch->effects[0]->baseEffect) {
        return ic;
    }
    auto*  eff = a_alch->effects[0]->baseEffect;
    Recipe rec{};
    bool   apexLadder = false;
    {
        std::scoped_lock lk(g_effectCostLock);
        auto             it = g_effectRecipe.find(eff->GetFormID());
        if (it != g_effectRecipe.end()) {
            rec = it->second;
        }
        // Same ladder fallback as the essence economy: a rung whose own effect
        // has no ingredient source (Requiem's potion-only top MGEFs) borrows its
        // family's reagents from the installer's ladder index. Without this
        // those rungs were simply UNPRICEABLE in ingredient mode — the two
        // economies must stay mirror images (marth).
        if (!rec.a.form || !rec.b.form) {
            if (auto lit = g_ladderRecipe.find(a_alch->GetFormID());
                lit != g_ladderRecipe.end()) {
                rec = lit->second;
            }
        }
        apexLadder = IsApexRungLocked(a_alch->GetFormID());
    }
    if (!rec.a.form || !rec.b.form) {
        return ic;  // genuinely unpriceable in ingredient mode
    }
    // SAME curve as the essence economy (marth): ingredient mode scales off the
    // same cross-effect quality, not the retired per-effect concentration — the
    // two economies must stay mirror images.
    const float quality = VariantQuality(a_alch);
    // Mirror of VariantCost's multi-effect rule: only secondaries matching the
    // primary's polarity add a pair — drawbacks (Requiem side effects) are free.
    const bool    primaryHostile = eff->IsHostile() || eff->IsDetrimental();
    std::uint32_t extra          = 0;
    for (std::size_t i = 1; i < a_alch->effects.size(); ++i) {
        auto* e2 = a_alch->effects[i];
        if (e2 && e2->baseEffect &&
            ((e2->baseEffect->IsHostile() || e2->baseEffect->IsDetrimental()) ==
             primaryHostile)) {
            ++extra;
        }
    }
    ic.a     = rec.a.form;
    ic.b     = rec.b.form;
    // Mirrors VariantCost's guarantees exactly: above-anchor adds a pair, and
    // being a top rung of its ladder adds another (positional, from the
    // installer's index — see g_ladderPos).
    const bool aboveAnchor = quality > g_catalystQuality;
    const bool apexRung    = (aboveAnchor && apexLadder) || quality >= g_apexQuality;
    ic.pairs = 1u + (aboveAnchor ? 1u : 0u) + (apexRung ? 1u : 0u) + extra;
    return ic;
}

// Per-form needs for a_charges charges. A single-source recipe (a == b) needs
// DOUBLE of the one form — a pair is still two ingredients.
void IngrNeeds(const IngrCharge& ic, std::uint32_t a_charges, RE::FormID& a_formA,
               std::uint32_t& a_needA, RE::FormID& a_formB, std::uint32_t& a_needB) {
    a_formA               = ic.a;
    a_formB               = ic.b;
    const std::uint32_t n = ic.pairs * a_charges;
    if (ic.a == ic.b) {
        a_needA = 2 * n;
        a_formB = 0;
        a_needB = 0;
    } else {
        a_needA = n;
        a_needB = n;
    }
}

std::uint32_t HeldCount(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_obj) {
    if (!a_ref || !a_obj) {
        return 0;
    }
    std::uint32_t total = 0;
    for (const auto& [obj, cnt] : a_ref->GetInventoryCounts(
             [&](RE::TESBoundObject& o) { return &o == a_obj; })) {
        if (cnt > 0) {
            total += static_cast<std::uint32_t>(cnt);
        }
    }
    // Ingredient-mode flasks never spend the copies the LoTD museum still wants.
    if (a_ref->IsPlayerRef() && a_obj->Is(RE::FormType::Ingredient)) {
        total -= std::min(total, museum::Reserve(a_obj->GetFormID()));
    }
    return total;
}

// Render-readable snapshot of the player's ingredient counts — the menu must
// not walk the inventory from the render thread. Refreshed on the task thread:
// field-kit open, after every ingredient spend, and on ingredient pickups
// while conversion is OFF.
std::mutex                                    g_heldLock;
std::unordered_map<RE::FormID, std::uint32_t> g_heldIngr;

void RefreshHeldIngredients() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    std::unordered_map<RE::FormID, std::uint32_t> fresh;
    for (const auto& [obj, cnt] : player->GetInventoryCounts(
             [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Ingredient); })) {
        if (obj && cnt > 0) {
            // Spendable = held minus the LoTD museum's reserve (matches HeldCount).
            const auto have = static_cast<std::uint32_t>(cnt);
            const auto res  = museum::Reserve(obj->GetFormID());
            if (have > res) {
                fresh[obj->GetFormID()] = have - res;
            }
        }
    }
    std::scoped_lock lk(g_heldLock);
    g_heldIngr.swap(fresh);
}

std::uint32_t HeldSnapshot(RE::FormID a_form) {
    std::scoped_lock lk(g_heldLock);
    auto             it = g_heldIngr.find(a_form);
    return it == g_heldIngr.end() ? 0u : it->second;
}

// ── Station "Convert to essence" list (v1.0.10) ─────────────────────────────
// The manual conversion path shown in the field kit AT A STATION when auto-
// convert-on-pickup is OFF: you kept your ingredients, deposit them here to bank
// essence on demand. Reuses the ContainerSink ingredient→essence math verbatim
// and the SAME quest/exclusion guards, so it can never dissolve a quest reagent.
// Render-safe snapshot pattern (like g_heldIngr): the task thread walks the
// inventory + applies guards; DrawFieldKit only displays the result.
struct ConvertEntry {
    RE::FormID    form;
    std::uint32_t count;
    std::uint32_t yield;  // total essence for the whole stack
    Tier          tier;
    std::string   name;
    bool          kept = false;  // fully reserved for the LoTD museum: shown, never convertible
};
std::mutex                g_convertLock;
std::vector<ConvertEntry> g_convertList;

// Essence a whole stack yields, INCLUDING the Field Extraction (Experimenter)
// +10% — the exact formula the pickup sink uses (:3002), so the station convert
// pays the same as auto-converting the same ingredient. One helper feeds both the
// display snapshot and the destructive action, so they can never disagree.
std::uint32_t IngredientEssenceYield(int a_value, Tier a_tier, std::uint32_t a_count) {
    std::uint32_t total = YieldFor(a_value, a_tier) * a_count;
    if (g_hasExperimenter.load()) {
        total = std::max(1u, static_cast<std::uint32_t>(std::lround(total * 1.10)));
    }
    return total;
}

void RefreshConvertList() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    std::vector<ConvertEntry> fresh;
    for (const auto& [obj, cnt] : player->GetInventoryCounts(
             [](RE::TESBoundObject& o) { return o.Is(RE::FormType::Ingredient); })) {
        if (!obj || cnt <= 0) {
            continue;
        }
        auto* ingr = obj->As<RE::IngredientItem>();
        if (!ingr) {
            continue;
        }
        const char* cname = ingr->GetName();
        std::string name  = (cname && *cname) ? cname : "?";
        // Same safety as auto-convert: never OFFER a quest/excluded item.
        if (IsExcluded(name) || IsQuestItem(player, ingr) || JournalGuardFor(ingr->GetFormID())) {
            continue;
        }
        // LoTD museum: the copies an open display still wants are never offered.
        // A fully reserved stack stays listed as a "(kept for museum)" row.
        const std::uint32_t reserve = museum::Reserve(ingr->GetFormID());
        if (static_cast<std::uint32_t>(cnt) <= reserve) {
            fresh.push_back({ ingr->GetFormID(), 0, 0, TierOfForm(ingr), std::move(name), true });
            continue;
        }
        const std::uint32_t avail = static_cast<std::uint32_t>(cnt) - reserve;
        const Tier          tier  = TierOfForm(ingr);
        const std::uint32_t yield = IngredientEssenceYield(ingr->value, tier, avail);
        fresh.push_back({ ingr->GetFormID(), avail, yield, tier, std::move(name) });
    }
    std::sort(fresh.begin(), fresh.end(),
              [](const ConvertEntry& a, const ConvertEntry& b) { return a.name < b.name; });
    std::scoped_lock lk(g_convertLock);
    g_convertList.swap(fresh);
}

// Convert one ingredient stack to essence (task thread). Re-checks the guards AND
// re-reads the live count on the task thread — never trust the render-time
// snapshot for a destructive op (Fable review #1: crediting the stale snapshot
// count while RemoveItem clamps to what's held overcredits essence). Returns the
// essence actually credited (0 if nothing converted); a_notify=false suppresses
// the per-stack HUD toast so the Convert-ALL path can show one summary instead.
std::uint32_t ConvertIngredientStack(RE::FormID a_form, std::uint32_t a_count, bool a_notify) {
    if (a_count == 0) {
        return 0;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return 0;
    }
    auto* base = RE::TESForm::LookupByID(a_form);
    auto* ingr = base ? base->As<RE::IngredientItem>() : nullptr;
    if (!ingr) {
        return 0;
    }
    const char*       cname = ingr->GetName();
    const std::string name  = (cname && *cname) ? cname : "?";
    if (IsExcluded(name) || IsQuestItem(player, ingr) || JournalGuardFor(a_form)) {
        spdlog::info("[convert] '{}' is quest/excluded — skipped", name);
        return 0;
    }
    // Clamp to the LIVE count (a flask-configure or a double-click can have spent
    // some since the snapshot was taken).
    std::uint32_t live = 0;
    for (const auto& [obj, cnt] : player->GetInventoryCounts(
             [a_form](RE::TESBoundObject& o) { return o.GetFormID() == a_form; })) {
        if (cnt > 0) {
            live = static_cast<std::uint32_t>(cnt);
            break;
        }
    }
    // Never convert the copies the LoTD museum still wants (at least one).
    const std::uint32_t reserve = museum::Reserve(a_form);
    live = live > reserve ? live - reserve : 0;
    const std::uint32_t n = std::min(a_count, live);
    if (n == 0) {
        return 0;
    }
    const Tier          tier  = TierOfForm(ingr);
    const std::uint32_t total = IngredientEssenceYield(ingr->value, tier, n);
    player->RemoveItem(ingr, static_cast<std::int32_t>(n), RE::ITEM_REMOVE_REASON::kRemove, nullptr,
                       nullptr);
    CreditPouch(tier, total);
    spdlog::info("[convert] +{} {} essence <- {}x '{}'; pouch B={} C={} A={}", total, TierName(tier),
                 n, name, g_pouch.base.load(), g_pouch.catalyst.load(), g_pouch.apex.load());
    if (a_notify && g_notify) {
        RE::DebugNotification(
            std::format("+{} {} Essence ({})", total, TierName(tier), name).c_str());
    }
    return total;
}

// Render-side affordability from the snapshot (never touches the inventory).
bool CanAffordIngrSnapshot(const IngrCharge& ic, std::uint32_t a_charges) {
    if (!ic.pairs) {
        return false;
    }
    RE::FormID    fa, fb;
    std::uint32_t na, nb;
    IngrNeeds(ic, a_charges, fa, na, fb, nb);
    if (HeldSnapshot(fa) < na) {
        return false;
    }
    return !fb || HeldSnapshot(fb) >= nb;
}

// Menu cost text: "3x Wheat, 3x Blue Mountain Flower" for a_charges charges.
std::string IngrCostString(const IngrCharge& ic, std::uint32_t a_charges) {
    if (!ic.pairs) {
        return "(no recipe known)";
    }
    RE::FormID    fa, fb;
    std::uint32_t na, nb;
    IngrNeeds(ic, a_charges, fa, na, fb, nb);
    auto name = [](RE::FormID f) -> std::string {
        auto*       i = RE::TESForm::LookupByID<RE::IngredientItem>(f);
        const char* n = i ? i->GetName() : nullptr;
        return (n && *n) ? n : "?";
    };
    std::string s = std::format("{}x {}", na, name(fa));
    if (fb && nb) {
        s += std::format(", {}x {}", nb, name(fb));
    }
    return s;
}

// Task-thread spend against the REAL inventory. Consumes the recipe items and
// awards the essence-equivalent XP (parity with SpendCost's brewing XP).
bool SpendIngredients(RE::AlchemyItem* a_variant, std::uint32_t a_charges) {
    auto*            player = RE::PlayerCharacter::GetSingleton();
    const IngrCharge ic     = IngrCostPerCharge(a_variant);
    if (!player || !ic.pairs) {
        return false;
    }
    RE::FormID    fa, fb;
    std::uint32_t na, nb;
    IngrNeeds(ic, a_charges, fa, na, fb, nb);
    auto* ia = RE::TESForm::LookupByID<RE::IngredientItem>(fa);
    auto* ib = fb ? RE::TESForm::LookupByID<RE::IngredientItem>(fb) : nullptr;
    if (!ia || (fb && !ib)) {
        return false;
    }
    if (HeldCount(player, ia) < na || (ib && HeldCount(player, ib) < nb)) {
        return false;
    }
    player->RemoveItem(ia, static_cast<std::int32_t>(na), RE::ITEM_REMOVE_REASON::kRemove,
                       nullptr, nullptr);
    if (ib && nb) {
        player->RemoveItem(ib, static_cast<std::int32_t>(nb), RE::ITEM_REMOVE_REASON::kRemove,
                           nullptr, nullptr);
    }
    const FlaskCost eq = VariantCost(a_variant) * a_charges;
    AwardAlchemyXP(static_cast<float>(eq.base + eq.catalyst + eq.apex) * kAlchemyXpPerEssence);
    RefreshHeldIngredients();
    if (g_menu.station.load()) {
        RefreshConvertList();  // the station Convert list must reflect the ingredients just spent
    }
    return true;
}

RE::FormID RepPotionFor(RE::FormID a_effect) {
    std::scoped_lock lk(g_effectPotionLock);
    auto it = g_effectPotion.find(a_effect);
    return it != g_effectPotion.end() ? it->second.first : 0;
}

// Build the effect -> strongest-potion table from the load order (potions AND
// poisons; poisons back the coating blueprints). Called at kDataLoaded.
void BuildEffectPotionTable() {
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) {
        return;
    }
    // Prefer the CLEANEST embodiment: fewest total effects (so a Fortify Carry
    // Weight flask is a plain carry-weight potion, not a multi-effect modded
    // elixir that happens to lead with that effect), then strongest by value.
    struct Best { RE::FormID form = 0; std::size_t effects = 0; std::uint32_t value = 0; };
    std::unordered_map<RE::FormID, Best>  best;
    std::unordered_map<RE::FormID, float> minMag;  // weakest primary-effect magnitude = "standard"
    std::vector<std::uint32_t>            potionValues;  // for the global quality reference
    for (auto* alch : dh->GetFormArray<RE::AlchemyItem>()) {
        if (!alch || alch->IsFood() || alch->effects.empty() || !alch->effects[0] ||
            !alch->effects[0]->baseEffect) {
            continue;
        }
        // Our own flask forms are placeholders, not load-order potions — keep
        // them out of the anchor pool AND the rep table (the patcher's pool
        // excludes MAO plugins the same way).
        if (IsFlaskForm(alch->GetFormID())) {
            continue;
        }
        if (const auto gv = alch->GetGoldValue(); gv > 0) {
            potionValues.push_back(static_cast<std::uint32_t>(gv));
        }
        const RE::FormID    e = alch->effects[0]->baseEffect->GetFormID();
        const std::size_t   n = alch->effects.size();
        const std::uint32_t v = static_cast<std::uint32_t>(std::max(0, alch->GetGoldValue()));
        auto&               b = best[e];
        if (b.form == 0 || n < b.effects || (n == b.effects && v > b.value)) {
            b = { alch->GetFormID(), n, v };
        }
        const float mg = alch->effects[0]->effectItem.magnitude;
        if (mg > 0.01f) {
            auto it = minMag.find(e);
            if (it == minMag.end() || mg < it->second) {
                minMag[e] = mg;
            }
        }
    }
    // Runtime-fallback quality ANCHOR = p15 of the no-food potion pool — the
    // SAME percentile the installer emits (see g_qualityAnchor: the honest
    // median sits above the everyday ladders; p15 is where quality 1.0 means
    // "the cheapest potion you'd actually brew"). LoadLadders overrides this
    // with the emitted potionStats.anchor when the tiers file carries one, so
    // ACTIVE vs DEGRADED differ by pool details only, never by definition.
    if (!potionValues.empty()) {
        std::sort(potionValues.begin(), potionValues.end());
        g_qualityAnchor = std::max(
            1.0f, static_cast<float>(potionValues[potionValues.size() * 15 / 100]));
    }
    std::scoped_lock lk(g_effectPotionLock);
    g_effectPotion.clear();
    g_effectMinMag = std::move(minMag);
    for (const auto& [e, b] : best) {
        g_effectPotion[e] = { b.form, b.value };
    }
    spdlog::info("[potions] rep table: {} effect(s); quality anchor {} (runtime p15 fallback)",
                 g_effectPotion.size(), g_qualityAnchor.load());
}

// Play a potion's drink sound at the player (the vanilla DrinkPotion we bypass
// would have done this).
void PlayDrinkSound(RE::Actor* a_player, RE::AlchemyItem* a_potion) {
    auto* audio = RE::BSAudioManager::GetSingleton();
    if (!a_player || !a_potion || !audio) {
        return;
    }
    RE::BSSoundHandle handle;
    bool              built = false;
    if (a_potion->data.consumptionSound) {
        built = audio->BuildSoundDataFromDescriptor(handle, a_potion->data.consumptionSound);
    }
    if (!built) {  // many vanilla potions leave it null — use the default drink sound
        audio->BuildSoundDataFromEditorID(handle, "ITMPotionUse", 0x1A);
    }
    if (auto* root = a_player->Get3D()) {
        handle.SetObjectToFollow(root);
    }
    handle.Play();
}

// Configure a flask slot with a blueprint (P1c). Runs on the task thread so it
// serializes with gathering/discovery. Deducts the essence cost up front and
// fills the flask to max charges; reassigning a flask that still holds charges
// purges them with no refund (the §3.1 overwrite penalty).
bool PlayerHasItem(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_obj) {
    if (!a_ref || !a_obj) {
        return false;
    }
    // Require a real positive count — GetInventoryCounts can retain a stale
    // 0-count entry for extra-data-bearing forms.
    for (const auto& [obj, cnt] : a_ref->GetInventoryCounts(
             [&](RE::TESBoundObject& o) { return &o == a_obj; })) {
        if (cnt > 0) {
            return true;
        }
    }
    return false;
}

// Configure a flask slot with a specific DISCOVERED potion variant (a_potion).
// a_field = opened from the power (limited kit): capped changes per trip, and
// the flask starts EMPTY with no upfront essence (refills over time).
void ConfigureFlask(std::size_t a_slot, RE::FormID a_potion, bool a_field = false) {
    if (a_slot >= g_flaskCount || !a_potion) {
        return;
    }
    {
        std::scoped_lock lk(g_discoveredLock);
        if (!g_discovered.contains(a_potion)) {
            return;  // must be a variant the player has actually found/bought
        }
    }
    // Resolve the variant's primary effect (drives cost, coating, refill).
    auto* alch = RE::TESForm::LookupByID<RE::AlchemyItem>(a_potion);
    if (!alch || alch->effects.empty() || !alch->effects[0] || !alch->effects[0]->baseEffect) {
        return;
    }
    const RE::FormID a_blueprint = alch->effects[0]->baseEffect->GetFormID();
    const RE::FormID rep         = a_potion;  // the flask IS this exact variant

    // Coatings (detrimental variants) are weapon treatments (P2), unlocked by
    // the Vanguard Coating perk. Without it, they can't be prepared.
    const bool isCoating = alch->effects[0]->baseEffect->IsHostile() ||
                           alch->effects[0]->baseEffect->IsDetrimental();
    if (kCoatingsRequireVanguard && isCoating && !g_hasVanguard.load()) {
        spdlog::info("[flask] slot {} DENIED — coating needs the Vanguard Coating perk", a_slot);
        if (g_notify.load()) {
            RE::DebugNotification("Coatings need the Vanguard Coating perk.");
        }
        return;
    }
    if (!g_flaskForms[a_slot]) {  // stale/missing MAO.esp — don't spend into nothing
        spdlog::error("[flask] slot {} has no flask form (MAO.esp stale or missing?) — aborted",
                      a_slot);
        if (g_notify) {
            RE::DebugNotification("Flask item missing — MAO.esp may be out of date.");
        }
        return;
    }
    const FlaskCost cost = VariantCost(alch) * g_chargesPerFlask;
    if (a_field) {  // limited kit: cap changes per trip; no upfront cost either mode
        if (g_fieldChanges.load() >= kFieldChangeLimit) {
            spdlog::info("[flask] slot {} field-configure DENIED — {} change(s)/trip used", a_slot,
                         kFieldChangeLimit);
            if (g_notify.load()) {
                RE::DebugNotification("Field kit: only one flask change per trip.");
            }
            return;
        }
    } else if (IngredientMode()) {  // conversion OFF: the fill costs recipe ingredients
        if (!SpendIngredients(alch, g_chargesPerFlask)) {
            const std::string need = IngrCostString(IngrCostPerCharge(alch), g_chargesPerFlask);
            spdlog::info("[flask] slot {} configure DENIED — need {}", a_slot, need);
            if (g_notify.load()) {
                RE::DebugNotification(
                    std::format("Not enough ingredients — need {}.", need).c_str());
            }
            return;
        }
    } else if (!SpendCost(cost)) {
        spdlog::info("[flask] slot {} configure DENIED — need {} (have B={} C={} A={})", a_slot,
                     CostString(cost), g_pouch.base.load(), g_pouch.catalyst.load(), g_pouch.apex.load());
        if (g_notify.load()) {
            RE::DebugNotification(std::format("Not enough essence — need {}.", CostString(cost)).c_str());
        }
        return;
    }
    const std::uint32_t startCharges = a_field ? 0u : g_chargesPerFlask;
    std::uint32_t       hadCharges   = 0;
    {
        std::scoped_lock lk(g_flasksLock);
        hadCharges       = g_flasks[a_slot].charges;
        g_flasks[a_slot] = { a_blueprint, rep, startCharges };  // rep = variant source
    }
    if (a_field) {
        g_fieldChanges.fetch_add(1);
    }

    // The physical item is the SLOT'S dedicated flask form — stable across
    // reconfigure, so its Favorites/Wheeler binding never breaks. We only
    // rename it to the new variant and make sure the player has it.
    RenameFlask(a_slot, alch);
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (player && g_flaskForms[a_slot] && !PlayerHasItem(player, g_flaskForms[a_slot])) {
        player->AddObjectToContainer(g_flaskForms[a_slot], nullptr, 1, nullptr);
    }

    const char* vName = alch->GetName();
    spdlog::info("[flask] slot {} <- '{}' (variant {:08X}, {} charges); {}; (was {} charges); "
                 "pouch B={} C={} A={}",
                 a_slot, vName ? vName : "?", rep, startCharges,
                 a_field ? std::string("field (empty, no cost)")
                         : ("spent " + (IngredientMode()
                                            ? IngrCostString(IngrCostPerCharge(alch),
                                                             g_chargesPerFlask)
                                            : CostString(cost))),
                 hadCharges, g_pouch.base.load(), g_pouch.catalyst.load(), g_pouch.apex.load());
    if (g_notify.load()) {
        RE::DebugNotification(
            std::format("Flask {} set: {}{}", a_slot + 1, vName ? vName : "potion",
                        a_field ? " (filling)" : "")
                .c_str());
    }
}

// On load, make sure each configured slot's flask item is actually in the
// player's inventory (the item persists in the save, but re-grant defensively —
// e.g. a mod removed it, or a pre-P1d save).
void SyncFlaskItems() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    // Form state is GLOBAL for the session (not reset per load), so re-apply
    // each configured slot's name AND reset unconfigured ones, and make sure
    // each configured slot's dedicated flask item is in the player's bags.
    // Snapshot (slot, variant) UNDER the lock, then act OUTSIDE it — grants fire
    // TESContainerChangedEvent whose sink re-locks g_flasksLock (non-recursive).
    struct Sync { std::size_t slot; RE::FormID variant; };
    std::vector<Sync> todo;
    {
        std::scoped_lock lk(g_flasksLock);
        for (std::uint32_t i = 0; i < g_flaskCount; ++i) {
            // Heal pre-P1d slots (blueprint set, no variant) from the load order.
            if (g_flasks[i].blueprint && g_flasks[i].repPotion == 0) {
                g_flasks[i].repPotion = RepPotionFor(g_flasks[i].blueprint);
            }
            if (g_flasks[i].repPotion) {
                todo.push_back({ i, g_flasks[i].repPotion });
            }
        }
    }
    std::array<bool, 6> synced{};
    for (const auto& t : todo) {
        synced[t.slot] = true;
        auto* vAlch    = RE::TESForm::LookupByID<RE::AlchemyItem>(t.variant);
        if (vAlch) {
            RenameFlask(t.slot, vAlch);
        }
        auto* item = g_flaskForms[t.slot];
        if (item && !PlayerHasItem(player, item)) {
            player->AddObjectToContainer(item, nullptr, 1, nullptr);
        }
    }
    // Reset the name AND displayed effect of any flask form NOT configured this
    // save (global form state could carry a stale "Flask: X" name + a mirrored
    // variant effect from another save this session — Fable v0.22.2: a stale
    // COATING effect would even leave an unconfigured flask reading as a poison).
    for (std::size_t i = 0; i < g_flaskForms.size(); ++i) {
        if (!synced[i] && g_flaskForms[i]) {
            g_flaskForms[i]->fullName = RE::BSFixedString("Field Flask");
            RestoreFlaskPlaceholder(i);
        }
    }
}

// ── Refill (P1d-3): dry/partial flasks top back up from essence, on sleep and
// on a real-time timer. Refilling costs essence per charge (a maintenance cost;
// perks cut it in P1e). Charges are native, so refill never touches the
// inventory item. Runs on the task thread.
// a_maxPerFlask: cap on charges restored per flask this pass (0 = fill to the
// brim). The TIMER trickles 1 charge/flask per tick (marth: "field restores
// are only supposed to be 1 every 300 seconds" — the old fill-to-cap predated
// ingredient mode making it visible); SLEEP stays the §3.2 full kit check.
void RefillFlasks(const char* a_trigger, std::uint32_t a_maxPerFlask = 0) {
    if (!RE::PlayerCharacter::GetSingleton()) {
        return;  // no game loaded (timer fires at the main menu too)
    }
    std::uint32_t refilled = 0, slots = 0, starved = 0;
    {
        std::scoped_lock lk(g_flasksLock);
        for (std::uint32_t i = 0; i < g_flaskCount; ++i) {
            auto& f = g_flasks[i];
            if (!f.blueprint || f.repPotion == 0 || f.charges >= g_chargesPerFlask) {
                continue;
            }
            auto*         valch = RE::TESForm::LookupByID<RE::AlchemyItem>(f.repPotion);
            FlaskCost     fc    = valch ? VariantCost(valch) : FlaskCost{};
            std::uint32_t added = 0;
            if (!valch) {
                continue;  // unresolved variant — inert flask, nothing to refill
            }
            // A coating flask the player can't use (gate armed, no Vanguard —
            // e.g. configured during the v0.18.1-0.21.1 relaxation) must not
            // drain essence/ingredients into charges the drink hook refuses
            // (Fable v0.22.0 finding 2).
            if (kCoatingsRequireVanguard && !g_hasVanguard.load()) {
                if (auto* bpEff = RE::TESForm::LookupByID<RE::EffectSetting>(f.blueprint);
                    bpEff && (bpEff->IsHostile() || bpEff->IsDetrimental())) {
                    continue;
                }
            }
            // Kit Calibration III: T1/T2 essences 15% more efficient in automated
            // refills. Kit Calibration V: T1/T2 maintenance halved during resting
            // checkouts (sleep). Multiplicative when both; Apex untouched (the
            // perks are explicitly Tier I/II). Essence mode only — the perk text
            // prices essences, and ingredient pairs are integral.
            if (!IngredientMode()) {
                float mult = 1.0f;
                if (g_hasCal3.load()) {
                    mult *= 0.85f;
                }
                if (g_hasCal5.load() && std::strcmp(a_trigger, "sleep") == 0) {
                    mult *= 0.5f;
                }
                if (mult < 1.0f) {
                    if (fc.base) {
                        fc.base = std::max(
                            1u, static_cast<std::uint32_t>(std::lround(fc.base * mult)));
                    }
                    if (fc.catalyst) {
                        fc.catalyst = std::max(
                            1u, static_cast<std::uint32_t>(std::lround(fc.catalyst * mult)));
                    }
                }
            }
            if (IngredientMode()) {
                // BATCH the whole flask (Fable 3f73d4b finding 2): compute how
                // many charges the held ingredients afford, spend them in ONE
                // SpendIngredients call — one RemoveItem per form and one
                // snapshot refresh per flask instead of ~4 inventory walks and
                // 2 event dispatches per charge, all under g_flasksLock.
                const IngrCharge ic = IngrCostPerCharge(valch);
                if (!ic.pairs) {
                    spdlog::info("[refill] {}: slot unpriceable in ingredient mode "
                                 "(no recipe for its effect) — skipped",
                                 a_trigger);
                    continue;
                }
                RE::FormID    fa, fb;
                std::uint32_t na, nb;
                IngrNeeds(ic, 1, fa, na, fb, nb);  // per-charge needs
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto* ia     = RE::TESForm::LookupByID<RE::IngredientItem>(fa);
                auto* ib     = fb ? RE::TESForm::LookupByID<RE::IngredientItem>(fb) : nullptr;
                if (!player || !ia || (fb && !ib)) {
                    continue;
                }
                std::uint32_t can = na ? HeldCount(player, ia) / na : 0u;
                if (ib && nb) {
                    can = std::min(can, HeldCount(player, ib) / nb);
                }
                can = std::min(can, g_chargesPerFlask - f.charges);
                if (a_maxPerFlask) {
                    can = std::min(can, a_maxPerFlask);
                }
                if (can && SpendIngredients(valch, can)) {
                    f.charges += can;
                    added = can;
                }
            } else {
                // one charge's worth of essence per iteration
                while (f.charges < g_chargesPerFlask &&
                       (!a_maxPerFlask || added < a_maxPerFlask) && SpendCost(fc)) {
                    ++f.charges;
                    ++added;
                }
            }
            if (added) {
                RefreshFlaskName(i);  // reflect the new charge count in the flask's name
                refilled += added;
                ++slots;
            } else if (f.charges < g_chargesPerFlask) {
                // STARVED: the flask is below cap and the pouch can't afford a
                // single charge. Say so — silently never refilling looks like a
                // bug, and at the top of the quality curve it is the intended
                // Scarcity Guardrail rather than a fault (Fable v1.0.1 S6).
                // Ingredient mode needs no such line: the kit already lists the
                // exact items and greys what you can't afford.
                ++starved;
                if (!IngredientMode()) {
                    const char* vn = valch->GetName();
                    spdlog::info("[refill] {}: '{}' short of {} — {}/{} charges, "
                                 "pouch B={} C={} A={}",
                                 a_trigger, vn ? vn : "?", CostString(fc), f.charges,
                                 g_chargesPerFlask, g_pouch.base.load(),
                                 g_pouch.catalyst.load(), g_pouch.apex.load());
                }
            }
        }
    }
    if (refilled) {
        spdlog::info("[refill] {}: +{} charge(s) across {} flask(s){}; pouch B={}", a_trigger,
                     refilled, slots,
                     starved ? std::format(", {} flask(s) short", starved) : std::string{},
                     g_pouch.base.load());
        if (g_notify) {
            RE::DebugNotification(std::format("Field Kit replenished (+{} charges).", refilled).c_str());
        }
    } else if (starved) {
        spdlog::info("[refill] {}: nothing refilled — {} flask(s) short of essence", a_trigger,
                     starved);
    }
}

class SleepSink : public RE::BSTEventSink<RE::TESSleepStopEvent> {
public:
    static SleepSink* GetSingleton() {
        static SleepSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESSleepStopEvent*,
                                          RE::BSTEventSource<RE::TESSleepStopEvent>*) override {
        SKSE::GetTaskInterface()->AddTask([]() { RefillFlasks("sleep"); });
        return RE::BSEventNotifyControl::kContinue;
    }
};

// ── Coating duration (P2, DESIGN §5.2). A coating is TIME-based: 45s baseline
// (Vanguard Coating), 120s with Corrosive Retention. The hit count on the
// ExtraPoison is a big budget so time, not hits, is the limit; the 1s timer
// tick below strips OUR poison when the window closes. State is runtime-only:
// stale coatings surviving a save/load are stripped at kPostLoadGame instead.
constexpr std::uint32_t kCoatingSeconds          = 45;   // Vanguard baseline
constexpr std::uint32_t kCoatingSecondsCorrosive = 120;  // Corrosive Retention
constexpr std::int32_t  kCoatingHitBudget        = 999;  // never the limiting factor
// Coating clock. GUARDED BY g_coatingLock, not lock-free: the tick thread's
// check-then-clear vs a same-instant re-coat is a genuine check-then-act race
// (Fable review of 8a548d7, finding 1 — the tick could wipe a fresh coating's
// clock or schedule a strip against the NEW variant). These paths are cold
// (1 Hz tick + explicit player actions); a mutex is airtight where the atomics
// were not.
std::mutex    g_coatingLock;
std::uint64_t g_coatingExpiryMs = 0;  // steady-clock ms; 0 = no live coating
RE::FormID    g_coatingPoison   = 0;  // the variant WE applied (never strip others)

std::uint64_t NowMs() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Harvest source-tag: TESHarvestedEvent fires around the container add for the
// same base form; the gather credit checks the tag to know the ingredient came
// from FLORA, not loot — Pouch Expansion procs on harvests only (DESIGN §5.2
// "harvesting wild flora"). This is exactly what the tag-only HarvestSink was
// built to prove out.
std::atomic<RE::FormID>    g_lastHarvestForm{ 0 };
std::atomic<std::uint64_t> g_lastHarvestMs{ 0 };

bool RollPercent(std::uint32_t a_pct) {
    static thread_local std::mt19937 rng{ std::random_device{}() };
    return std::uniform_int_distribution<std::uint32_t>(0, 99)(rng) < a_pct;
}

// Strip an ExtraPoison from every WEAPON in the player's inventory whose
// poison satisfies a_shouldStrip. The whole inventory, not just equipped
// hands: unequipping a coated weapon must not bank the hit budget past the
// window (Fable review of 8a548d7, finding 2 — a stowed 999-hit coating was a
// permanent free poison). Equipped weapons are inventory entries too, so one
// sweep covers both. Task thread.
template <class F>
int StripCoatings(RE::PlayerCharacter* a_player, F&& a_shouldStrip) {
    int stripped = 0;
    for (auto& [obj, data] : a_player->GetInventory()) {
        if (!obj || !obj->Is(RE::FormType::Weapon)) {
            continue;
        }
        auto& entry = data.second;
        if (!entry || !entry->extraLists) {
            continue;
        }
        for (auto* xList : *entry->extraLists) {
            if (!xList) {
                continue;
            }
            auto* xp = xList->GetByType<RE::ExtraPoison>();
            if (xp && xp->poison && a_shouldStrip(xp->poison)) {
                xList->RemoveByType(RE::ExtraDataType::kPoison);
                ++stripped;
            }
        }
    }
    return stripped;
}

// Strip MAO's coating once the window closes. Task thread. a_form is the
// variant captured UNDER THE LOCK when the expiry was consumed — only that
// exact poison form is removed; a manually-applied poison is not ours to touch.
void ExpireCoating(RE::FormID a_form) {
    if (!a_form) {
        return;
    }
    {
        // A re-coat between the tick and this task re-arms the clock; if it
        // re-armed for the SAME variant, this strip would eat the fresh
        // coating — the live clock owns it now, stand down.
        std::scoped_lock lk(g_coatingLock);
        if (g_coatingExpiryMs != 0 && g_coatingPoison == a_form) {
            return;
        }
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    const int stripped =
        StripCoatings(player, [&](RE::AlchemyItem* p) { return p->GetFormID() == a_form; });
    spdlog::info("[coat] coating window closed — stripped {} weapon(s)", stripped);
    if (stripped && g_notify.load()) {
        RE::DebugNotification("Weapon coating has worn off.");
    }
}

// A save can carry a coating whose window died with the process (the expiry is
// deliberately runtime-only, not co-saved). At load, strip any equipped
// ExtraPoison whose poison is a DISCOVERED detrimental variant — only MAO's
// coating path puts those on a weapon (loose poisons convert on pickup), so a
// reload can never hand back a time-based coating with the clock erased.
void StripStaleCoatings() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }
    // Whole-inventory sweep (not just hands): a coated weapon stowed before
    // its window closed still carries the hit budget. Known soft spot: a
    // pre-install stock poison the player applies manually shares its base
    // FormID with a later-discovered variant and gets eaten here — accepted
    // (conversion makes loose poisons rare; see Fable 8a548d7 finding 3).
    const int stripped = StripCoatings(player, [](RE::AlchemyItem* p) {
        {
            std::scoped_lock lk(g_discoveredLock);
            if (!g_discovered.contains(p->GetFormID())) {
                return false;  // a manual vanilla poison — not ours to touch
            }
        }
        const auto* eff = !p->effects.empty() && p->effects[0] ? p->effects[0]->baseEffect
                                                               : nullptr;
        return eff && (eff->IsHostile() || eff->IsDetrimental());
    });
    if (stripped) {
        spdlog::info("[coat] load: stripped {} stale coating(s) — expiry is runtime-only",
                     stripped);
    }
}

void StartRefillTimer() {
    static std::atomic<bool> started{ false };
    if (started.exchange(true)) {
        return;  // once
    }
    // 1-second tick: coating expiry needs fine granularity; refills keep their
    // g_refillSeconds cadence by accumulating ticks (behavior unchanged).
    std::thread([]() {
        std::uint32_t acc = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            // Consume the expiry and capture WHICH variant it belonged to in
            // one critical section — a same-instant re-coat either finishes
            // before (new clock survives untouched) or after (it re-arms the
            // clock; this strip targets only the old form).
            RE::FormID expired = 0;
            {
                std::scoped_lock lk(g_coatingLock);
                if (g_coatingExpiryMs && NowMs() >= g_coatingExpiryMs) {
                    expired           = g_coatingPoison;
                    g_coatingExpiryMs = 0;
                    g_coatingPoison   = 0;
                }
            }
            if (expired) {
                SKSE::GetTaskInterface()->AddTask([expired]() { ExpireCoating(expired); });
            }
            const std::uint32_t secs = g_refillSeconds.load() ? g_refillSeconds.load() : 300u;
            if (++acc >= secs) {
                acc = 0;
                SKSE::GetTaskInterface()->AddTask([]() { RefillFlasks("timer", 1); });
            }
        }
    }).detach();
}

// ── Coating application (P2). A coating flask (detrimental variant) isn't drunk
// — it's applied to the equipped weapon(s) as a poison, exactly like vanilla
// poison. Sets an ExtraPoison on each equipped weapon's worn extra list,
// replacing any existing poison. Returns how many weapons were coated. Count is
// a per-application hit budget for now; the time-based 45s/120s durations (per
// the Vanguard/Corrosive perks) land in the next slice.
int ApplyCoating(RE::Actor* a_actor, RE::AlchemyItem* a_poison, std::int32_t a_count) {
    if (!a_actor || !a_poison) {
        return 0;
    }
    int coated = 0;
    for (bool left : { false, true }) {
        auto* entry = a_actor->GetEquippedEntryData(left);
        if (!entry || !entry->object || !entry->object->Is(RE::FormType::Weapon)) {
            continue;
        }
        if (!entry->extraLists || entry->extraLists->empty()) {
            continue;  // no worn instance to hold the poison (rare for equipped)
        }
        auto* xList = entry->extraLists->front();
        if (!xList) {
            continue;
        }
        xList->RemoveByType(RE::ExtraDataType::kPoison);  // one coating at a time
        xList->Add(new RE::ExtraPoison(a_poison, a_count));
        ++coated;
    }
    return coated;
}

// ── Consume intercept (P1d): the flask is a PERMANENT item — it must never be
// removed (so it stays favorited / on Wheeler). Hooking Actor::DrinkPotion
// (the funnel all drink paths reach, incl. potion mods) lets us apply the
// payload and decrement a native charge WITHOUT the vanilla removal. Player-
// only: we hook the PlayerCharacter vtable.
struct DrinkPotionHook {
    static bool thunk(RE::Actor* a_this, RE::AlchemyItem* a_potion, RE::ExtraDataList* a_extra) {
        if (a_this && a_this->IsPlayerRef() && a_potion) {
            const RE::FormID form = a_potion->GetFormID();
            const int        slot = FindFlaskSlot(form);
            if (slot >= 0) {
                RE::FormID bpMgef  = 0;
                RE::FormID variant = 0;
                {
                    std::scoped_lock lk(g_flasksLock);
                    // Re-verify configured under lock (could have been cleared).
                    if (g_flasks[slot].repPotion != 0) {
                        variant = g_flasks[slot].repPotion;
                        bpMgef  = g_flasks[slot].blueprint;
                    }
                }
                if (!variant) {
                    return true;  // reconfigured mid-call; leave the item intact
                }
                // A coating (detrimental effect) isn't drunk — it applies to the
                // equipped weapon(s) as a poison (P2), gated behind Vanguard.
                bool coating = false;
                if (auto* eff = RE::TESForm::LookupByID<RE::EffectSetting>(bpMgef)) {
                    coating = eff->IsHostile() || eff->IsDetrimental();
                }
                // Resolve the VARIANT (the flask form carries only a placeholder
                // effect) BEFORE spending a charge — if it can't resolve, the
                // flask is inert; don't burn a charge and don't consume it.
                auto* vAlch = RE::TESForm::LookupByID<RE::AlchemyItem>(variant);
                if (!vAlch) {
                    spdlog::warn("[drink] flask slot {} variant {:08X} unresolved — inert", slot,
                                 variant);
                    return true;
                }
                if (kCoatingsRequireVanguard && coating && !g_hasVanguard.load()) {
                    spdlog::info("[drink] flask slot {} is a coating — Vanguard perk not held", slot);
                    if (g_notify.load()) {
                        RE::DebugNotification("Coatings need the Vanguard Coating perk.");
                    }
                    return true;
                }
                int remaining = -1;
                {
                    std::scoped_lock lk(g_flasksLock);
                    if (g_flasks[slot].repPotion == variant && g_flasks[slot].charges > 0) {
                        g_flasks[slot].charges--;
                        remaining = static_cast<int>(g_flasks[slot].charges);
                    }
                }
                if (remaining >= 0) {
                    RefreshFlaskName(slot);  // reflect the spent charge in the name
                }
                if (remaining >= 0 && coating) {
                    // Coating: apply to the equipped weapon(s) instead of drinking.
                    // TIME-based (DESIGN §5.2): 45s baseline, 120s with Corrosive
                    // Retention; the hit count is a budget so time is the limit.
                    const int coated = ApplyCoating(a_this, vAlch, kCoatingHitBudget);
                    if (coated == 0) {  // nothing to coat — refund the charge
                        std::scoped_lock lk(g_flasksLock);
                        if (g_flasks[slot].repPotion == variant) {
                            g_flasks[slot].charges++;
                        }
                        RefreshFlaskName(slot);  // charge refunded — restore the count in the name
                        spdlog::info("[coat] flask slot {} — no weapon equipped; charge refunded",
                                     slot);
                        if (g_notify.load()) {
                            RE::DebugNotification("Equip a weapon to coat it.");
                        }
                        return true;
                    }
                    PlayDrinkSound(a_this, vAlch);
                    const std::uint32_t dur =
                        g_hasCorrosive.load() ? kCoatingSecondsCorrosive : kCoatingSeconds;
                    {
                        std::scoped_lock lk(g_coatingLock);
                        g_coatingPoison   = variant;
                        g_coatingExpiryMs = NowMs() + dur * 1000ull;
                    }
                    spdlog::info("[coat] flask slot {} -> {} weapon(s) for {}s{}; {} charge(s) left",
                                 slot, coated, dur, g_hasCorrosive.load() ? " (Corrosive)" : "",
                                 remaining);
                    if (g_notify.load()) {
                        RE::DebugNotification(
                            std::format("Weapon coated ({} seconds).", dur).c_str());
                    }
                } else if (remaining >= 0) {
                    // Extended Synthesis: +30s on drinkable buff durations. The
                    // variant form is SHARED (looted copies drink the same
                    // record), so bump-cast-restore within this hook: the
                    // ActiveEffect captures the extended duration at apply time
                    // and the form never stays mutated.
                    std::vector<std::pair<RE::Effect*, std::uint32_t>> bumped;
                    if (g_hasExtSynth.load()) {
                        // Eligibility (fortify-only by default; polarity guard so a
                        // Requiem Damage-Regen drawback never runs longer too) is
                        // ExtSynthEligible — the SAME predicate RenameFlask shows on
                        // the card, so the number the player sees is the number cast.
                        for (auto* e : vAlch->effects) {
                            if (ExtSynthEligible(e)) {
                                bumped.emplace_back(
                                    e, static_cast<std::uint32_t>(e->effectItem.duration));
                                e->effectItem.duration += kExtSynthBonus;
                            }
                        }
                    }
                    if (auto* caster =
                            a_this->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant)) {
                        caster->CastSpellImmediate(vAlch, false, a_this, 1.0f, false, 0.0f, a_this);
                    }
                    for (auto& [e, d] : bumped) {
                        e->effectItem.duration = static_cast<std::int32_t>(d);
                    }
                    PlayDrinkSound(a_this, vAlch);
                    spdlog::info("[drink] flask slot {} drunk{}; {} charge(s) left", slot,
                                 bumped.empty() ? "" : " (+30s Extended Synthesis)", remaining);
                } else {
                    spdlog::info("[drink] flask slot {} is dry", slot);
                    if (g_notify) {
                        RE::DebugNotification("That flask is dry.");
                    }
                }
                return true;  // handled — item is never consumed (permanent flask)
            }
            // A flask item whose slot isn't live (unconfigured, or its variant's
            // plugin was removed) must STILL never be vanilla-consumed, or the
            // permanent item (+ its Favorites/Wheeler binding) is destroyed.
            if (IsFlaskForm(form)) {
                spdlog::info("[drink] inert flask ({:08X}) — not prepared; not consumed", form);
                if (g_notify) {
                    RE::DebugNotification("This flask isn't prepared.");
                }
                return true;
            }
        }
        return func(a_this, a_potion, a_extra);
    }
    static inline REL::Relocation<decltype(thunk)> func;
};

void InstallDrinkHook() {
    // 0x10F is the SSE/AE Actor::DrinkPotion vtable index; VR shifts the Actor
    // vtable, so bail there rather than patch the wrong vfunc.
    if (REL::Module::IsVR()) {
        spdlog::warn("[drink] VR runtime — DrinkPotion vtable index differs; hook skipped");
        return;
    }
    REL::Relocation<std::uintptr_t> vtbl{ RE::PlayerCharacter::VTABLE[0] };
    DrinkPotionHook::func = vtbl.write_vfunc(0x10F, DrinkPotionHook::thunk);
    spdlog::info("[drink] DrinkPotion vfunc hook installed (PlayerCharacter idx 0x10F)");
}

void SetupLog() {
    auto logDir = SKSE::log::log_directory();
    if (!logDir) {
        SKSE::stl::report_and_fail("MAO: unable to resolve the SKSE log directory");
    }
    auto logPath = *logDir / "MAO.log";
    auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true);
    auto logger = std::make_shared<spdlog::logger>("global", std::move(sink));
    spdlog::set_default_logger(std::move(logger));
    spdlog::set_level(spdlog::level::info);
    spdlog::flush_on(spdlog::level::info);
}

void ApplyIniLine(std::string a_line) {
    // MCM-Helper INI format: strip a UTF-8 BOM, ignore [Section] headers and
    // comments, parse "key = value". The surface is here so P1's MCM has
    // somewhere to write.
    if (a_line.size() >= 3 && static_cast<unsigned char>(a_line[0]) == 0xEF) {
        a_line.erase(0, 3);
    }
    auto eq = a_line.find('=');
    if (eq == std::string::npos) {
        return;
    }
    auto trim = [](std::string s) {
        s.erase(0, s.find_first_not_of(" \t\r\n"));
        auto e = s.find_last_not_of(" \t\r\n");
        if (e != std::string::npos) {
            s.erase(e + 1);
        }
        return s;
    };
    const std::string key = trim(a_line.substr(0, eq));
    const std::string val = trim(a_line.substr(eq + 1));
    if (key == "bConversionEnabled") {
        // LEGACY (pre-1.0.10): one flag drove every job. Map it onto all three new
        // flags so an old settings file still works — ON = essence mode (auto-convert
        // both, essence flasks); OFF = old ingredient mode (keep everything,
        // ingredient flasks). Any newer key, parsed if present, overrides (saw-flags).
        const bool on = !(val == "0" || val == "false");
        if (!g_sawAutoConvertIngrKey) {
            g_autoConvertIngredients = on;
        }
        if (!g_sawAutoConvertPotKey) {
            g_autoConvertPotions = on;
        }
        if (!g_sawIngredientKey) {
            g_ingredientMode = !on;
        }
    } else if (key == "bAutoConvertPickup") {
        // LEGACY (1.0.10): one flag drove BOTH auto-convert halves. Map it onto the
        // two split keys; the split keys, if present, override (saw-flags).
        const bool on = !(val == "0" || val == "false");
        if (!g_sawAutoConvertIngrKey) {
            g_autoConvertIngredients = on;
        }
        if (!g_sawAutoConvertPotKey) {
            g_autoConvertPotions = on;
        }
    } else if (key == "bAutoConvertIngredients") {
        g_autoConvertIngredients = !(val == "0" || val == "false");
        g_sawAutoConvertIngrKey  = true;
    } else if (key == "bAutoConvertPotions") {
        g_autoConvertPotions     = !(val == "0" || val == "false");
        g_sawAutoConvertPotKey   = true;
    } else if (key == "bIngredientMode") {
        g_ingredientMode     = (val == "1" || val == "true");
        g_sawIngredientKey   = true;
    } else if (key == "bNotify") {
        g_notify = !(val == "0" || val == "false");
    } else if (key == "bExtSynthAllBuffs") {
        g_extSynthAllBuffs = (val == "1" || val == "true");
    } else if (key == "bEnableLogging") {
        g_enableLogging = !(val == "0" || val == "false");
    } else if (key == "bChargeInName") {
        g_chargeInName = !(val == "0" || val == "false");
    } else if (key == "iOpenHotkey") {
        g_openHotkey = static_cast<std::uint32_t>(std::strtoul(val.c_str(), nullptr, 0));
    } else if (key == "iOpenButtonGamepad") {
        g_openButtonGamepad = static_cast<std::uint32_t>(std::strtoul(val.c_str(), nullptr, 0));
    } else if (key == "iMenuStyle") {
        g_menuStyle = std::clamp(static_cast<int>(std::strtol(val.c_str(), nullptr, 0)), 0, 3);
    } else if (key == "fEssenceTax") {
        g_essenceTax = std::clamp(static_cast<float>(std::strtod(val.c_str(), nullptr)), 1.0f, 5.0f);
    } else if (key == "iRefillSeconds") {
        g_refillSeconds = static_cast<std::uint32_t>(
            std::clamp<long>(std::strtol(val.c_str(), nullptr, 0), 15, 86400));
    } else if (key == "fCostRate") {
        g_costRate = std::clamp(static_cast<float>(std::strtod(val.c_str(), nullptr)), 0.05f, 20.0f);
    } else if (key == "fCatalystLevel" || key == "fApexLevel") {
        // Retired in v1.1 (concentration -> quality rescale); the value is on a
        // different scale so it is deliberately ignored rather than applied.
        static bool warned = false;
        if (!warned) {
            warned = true;
            spdlog::warn("[config] '{}' is retired — v1.0.2 prices on a log quality scale "
                         "(1.0 = the load order's quality anchor) and guarantees Apex by LADDER "
                         "POSITION, not by threshold. Use fCatalystQuality / iApexTopRungs.",
                         key);
        }
    } else if (key == "fCatalystQuality") {
        g_catalystQuality = std::clamp(static_cast<float>(std::strtod(val.c_str(), nullptr)), 0.4f, 4.0f);
    } else if (key == "fApexQuality") {
        g_apexQuality = std::clamp(static_cast<float>(std::strtod(val.c_str(), nullptr)), 1.0f, 4.0f);
    } else if (key == "iApexTopRungs") {
        g_apexTopRungs.store(static_cast<std::uint32_t>(
            std::clamp(std::strtol(val.c_str(), nullptr, 10), 0L, 5L)));
    } else if (key == "bDebugPerks") {
        g_perkDebug.store(!(val == "0" || val == "false"));
    } else {
        // Per-perk debug override toggles (bPerk*). Set/clear the want-bit.
        const bool on = !(val == "0" || val == "false");
        for (int i = 0; i < PK_COUNT; ++i) {
            if (key == kPerkDefs[i].iniKey) {
                std::uint32_t m = g_perkWantMask.load();
                m = on ? (m | (1u << i)) : (m & ~(1u << i));
                g_perkWantMask.store(m);
                break;
            }
        }
    }
}

// Seed missing MCM toggles into the player's settings store with their defaults,
// so a toggle ADDED in an update binds on an EXISTING save. MCM Helper's live
// store is the MO2 overwrite copy of Data/MCM/Settings/MAO.ini; an old save's
// copy lacks any key added since, and MCM Helper reads an absent key as unset —
// the control won't move and a downloaded update can't be hand-seeded. This
// writes the missing keys with their defaults so the toggle reads as chosen
// (marth: "set the toggle's position as if the player had chosen it").
//
// Append-only: never rewrites or reorders existing lines. Grouped by section
// because MAO's settings span [Economy]/[Interface]/[Debug]/[General] and MCM
// Helper reads each key from its DECLARED section (a re-emitted [Section] header
// merges under SimpleIni). Fresh installs have no store yet — MCM Helper writes
// it complete, so this no-ops. KEEP kD IN SYNC with data/MCM/Settings/MAO.ini.
void EnsureMcmDefaults() {
    constexpr const char* kPath = "Data/MCM/Settings/MAO.ini";
    struct Def {
        std::string_view sec, key, val;
    };
    static constexpr Def kD[] = {
        { "Economy", "fEssenceTax", "1.300000" },   { "Economy", "fCostRate", "1.000000" },
        { "Economy", "fCatalystQuality", "1.000000" }, { "Economy", "fApexQuality", "2.500000" },
        { "Economy", "iApexTopRungs", "2" },         { "Economy", "iRefillSeconds", "300" },
        { "Interface", "iMenuStyle", "0" },          { "Interface", "bNotify", "1" },
        { "Interface", "bChargeInName", "1" },
        { "Debug", "bEnableLogging", "1" },          { "Debug", "bDebugPerks", "0" },
        { "Debug", "bPerkAlch1", "0" },  { "Debug", "bPerkAlch2", "0" },
        { "Debug", "bPerkAlch3", "0" },  { "Debug", "bPerkAlch4", "0" },
        { "Debug", "bPerkAlch5", "0" },  { "Debug", "bPerkCapstone", "0" },
        { "Debug", "bPerkBenefactor", "0" }, { "Debug", "bPerkExperimenter", "0" },
        { "Debug", "bPerkPhysician", "0" },  { "Debug", "bPerkPoisoner", "0" },
        { "Debug", "bPerkGreenThumb", "0" }, { "Debug", "bPerkSnakeblood", "0" },
        { "Debug", "bPerkConcPoison", "0" },
        { "General", "bAutoConvertIngredients", "1" }, { "General", "bAutoConvertPotions", "1" },
        { "General", "bIngredientMode", "0" },
        { "General", "bExtSynthAllBuffs", "0" },
    };
    std::ifstream in(kPath, std::ios::binary);
    if (!in) {
        return;  // no store yet -> MCM Helper creates it complete
    }
    std::vector<std::string> lines;
    std::string              line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(line);
    }
    in.close();
    // PRESENT = a line (after leading ws) begins with the exact key then ws/'='.
    auto present = [&lines](std::string_view a_key) {
        for (const auto& l : lines) {
            const std::size_t b = l.find_first_not_of(" \t");
            if (b == std::string::npos) {
                continue;
            }
            std::string_view sv(l);
            sv.remove_prefix(b);
            if (sv.size() >= a_key.size() && sv.compare(0, a_key.size(), a_key) == 0) {
                std::size_t a = a_key.size();
                while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t')) {
                    ++a;
                }
                if (a < sv.size() && sv[a] == '=') {
                    return true;
                }
            }
        }
        return false;
    };
    // MIGRATION: seed the split keys DERIVED from a retired key instead of raw
    // defaults, so a deliberate choice survives an update.
    //   • bAutoConvertIngredients/bAutoConvertPotions (v1.0.11 split): if a store has
    //     the retired bAutoConvertPickup (1.0.10) but neither split key, both inherit
    //     its value; else if the even older bConversionEnabled is present, both
    //     inherit that (=0 kept everything). Fresh stores get the defaults (both ON).
    //   • bIngredientMode (v1.0.10 split): derived from bConversionEnabled when that
    //     retired key is present and the 1.0.10 key was never written (=0 = old
    //     ingredient mode → ingredient ON). Essence-mode/fresh users get the default.
    auto valueOf = [&lines](std::string_view a_key) -> std::string {
        for (const auto& l : lines) {
            const std::size_t b = l.find_first_not_of(" \t");
            if (b == std::string::npos) {
                continue;
            }
            std::string_view sv(l);
            sv.remove_prefix(b);
            if (sv.size() >= a_key.size() && sv.compare(0, a_key.size(), a_key) == 0) {
                std::size_t a = a_key.size();
                while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t')) {
                    ++a;
                }
                if (a < sv.size() && sv[a] == '=') {
                    ++a;
                    while (a < sv.size() && (sv[a] == ' ' || sv[a] == '\t')) {
                        ++a;
                    }
                    std::string_view v = sv.substr(a);
                    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r')) {
                        v.remove_suffix(1);  // trim trailing ws (Fable #6: "0 " must read as OFF)
                    }
                    return std::string(v);
                }
            }
        }
        return {};
    };
    std::string migAuto = "1", migIngr = "0";  // defaults if no legacy key
    if (present("bAutoConvertPickup")) {
        // 1.0.10 store: the two split keys inherit the single auto-convert flag.
        const std::string v = valueOf("bAutoConvertPickup");
        migAuto = (v == "0" || v == "false") ? "0" : "1";
    } else if (present("bConversionEnabled")) {
        // pre-1.0.10 store (never saw 1.0.10): the one flag drove everything, so the
        // split auto-convert keys AND ingredient mode all derive from it.
        const std::string v  = valueOf("bConversionEnabled");
        const bool        on = !(v == "0" || v == "false");
        migAuto = on ? "1" : "0";
        migIngr = on ? "0" : "1";
    }
    constexpr std::string_view kSecs[] = { "Economy", "Interface", "Debug", "General" };
    std::string                add;
    int                        n = 0;
    for (std::string_view sec : kSecs) {
        std::string block;
        for (const auto& d : kD) {
            if (d.sec == sec && !present(d.key)) {
                std::string_view v = d.val;
                if (d.key == "bAutoConvertIngredients" || d.key == "bAutoConvertPotions") {
                    v = migAuto;
                } else if (d.key == "bIngredientMode") {
                    v = migIngr;
                }
                block.append(d.key);
                block.append(" = ");
                block.append(v);
                block.push_back('\n');
                ++n;
            }
        }
        if (!block.empty()) {
            add.push_back('[');
            add.append(sec);
            add.append("]\n");
            add.append(block);
        }
    }
    if (n == 0) {
        return;
    }
    std::ofstream out(kPath, std::ios::binary | std::ios::app);
    if (!out) {
        return;
    }
    out << "\n" << add;  // leading blank line: never glue onto the store's last line
    out.close();
    spdlog::info("[config] MCM self-heal: seeded {} missing MCM setting(s) into the store", n);
}

void ReadConfig() {
    // Reset the debug override each read so an MCM key that's absent (default)
    // reverts to off rather than sticking from a previous pass.
    g_perkDebug.store(false);
    g_perkWantMask.store(0);
    g_autoConvertIngredients.store(true);  // absent key = ingredients auto-convert (default)
    g_autoConvertPotions.store(true);      // absent key = potions auto-convert (default)
    g_ingredientMode.store(false);         // absent key = flasks fueled by essence (default)
    g_sawAutoConvertIngrKey = false;       // reset legacy-mapping order guards (Fable #4)
    g_sawAutoConvertPotKey  = false;
    g_sawIngredientKey      = false;
    g_notify.store(true);             // absent key = notifications on (default)
    g_extSynthAllBuffs.store(false);  // absent key = fortify-only (default OFF)
    g_enableLogging.store(true);      // absent key = logging on (default)
    g_chargeInName.store(true);       // absent key = charge count in name (default ON)
    for (const char* path : { "Data/SKSE/Plugins/MAO.ini", "Data/MCM/Settings/MAO.ini" }) {
        std::ifstream f(path);
        std::string   line;
        while (std::getline(f, line)) {
            ApplyIniLine(line);
        }
    }
    // bEnableLogging gates ALL file logging in one place (ported from MEO m38d) —
    // flip the spdlog level rather than guard every call site. This last [config]
    // line still prints (it's above the level flip) so the log always records why
    // it went quiet.
    spdlog::info("[config] autoConvertIngr={} autoConvertPot={} ingredientMode={} bNotify={} "
                 "extSynthAllBuffs={} logging={} iOpenHotkey=0x{:X} debugPerks={} wantMask=0x{:X}",
                 g_autoConvertIngredients.load(), g_autoConvertPotions.load(),
                 g_ingredientMode.load(), g_notify.load(), g_extSynthAllBuffs.load(),
                 g_enableLogging.load(), g_openHotkey.load(), g_perkDebug.load(),
                 g_perkWantMask.load());
    spdlog::set_level(g_enableLogging.load() ? spdlog::level::info : spdlog::level::off);
}

// Which flask slot (if any) uses this form as its physical item. -1 = none.
// Is this form one of our dedicated flask items (configured or not)? Used to
// keep the discovery sink from analysing a flask that's being (re)granted.
bool IsFlaskForm(RE::FormID a_form) {
    if (!a_form) {
        return false;
    }
    for (auto* f : g_flaskForms) {
        if (f && f->GetFormID() == a_form) {
            return true;
        }
    }
    return false;
}

// Which CONFIGURED slot's flask item is this form? (drink hook.)
int FindFlaskSlot(RE::FormID a_form) {
    if (!a_form) {
        return -1;
    }
    std::scoped_lock lk(g_flasksLock);
    for (std::uint32_t i = 0; i < g_flaskCount; ++i) {
        if (g_flasks[i].repPotion != 0 && g_flaskForms[i] &&
            g_flaskForms[i]->GetFormID() == a_form) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// Rename a slot's flask item to its configured variant so the player can tell
// flasks apart in the inventory / on Wheeler. Runs on the main (task) thread.
// Restore a flask form's displayed effect to its baked benign placeholder
// (Restore Health 5/0). Keeps the flask NON-hostile so the engine never
// classifies it as a poison (which would reroute it off the DrinkPotion hook).
void RestoreFlaskPlaceholder(std::size_t a_slot) {
    if (a_slot >= g_flaskForms.size() || !g_flaskForms[a_slot] || !g_flaskPlaceholder[a_slot].ok) {
        return;
    }
    auto* flask = g_flaskForms[a_slot];
    if (!flask->effects.empty() && flask->effects[0]) {
        auto& ei         = flask->effects[0]->effectItem;
        flask->effects[0]->baseEffect = g_flaskPlaceholder[a_slot].eff;
        ei.magnitude     = g_flaskPlaceholder[a_slot].mag;
        ei.area          = g_flaskPlaceholder[a_slot].area;
        ei.duration      = g_flaskPlaceholder[a_slot].dur;
    }
}

// Compose a flask's inventory name, optionally with its live charge count
// (bChargeInName). Charges/cap are read WITHOUT g_flasksLock: they are aligned
// 32-bit values, so a read is never torn — worst case the name lags one event,
// which is cosmetic. This also means it is safe to call from RefillFlasks (which
// holds the lock) with no re-entrancy. The count is composed as an ARGUMENT to
// std::format, never the format string, so a variant name with braces/percent is
// literal text — nothing to escape (marth's question).
std::string FlaskDisplayName(std::size_t a_slot, const char* a_variantName) {
    const char* nm = (a_variantName && *a_variantName) ? a_variantName : "Alchemy";
    if (!g_chargeInName.load()) {
        return std::format("Flask: {}", nm);
    }
    const std::uint32_t ch  = (a_slot < g_flasks.size()) ? g_flasks[a_slot].charges : 0;
    const std::uint32_t cap = g_chargesPerFlask;
    return std::format("Flask: {} [{}/{}]", nm, ch, cap);
}

// Name-only refresh (no effect re-mirror) for the discrete events that change a
// flask's charge count: drink, refill. Idempotent and cheap.
void RefreshFlaskName(std::size_t a_slot) {
    if (a_slot >= g_flaskForms.size() || !g_flaskForms[a_slot]) {
        return;
    }
    const RE::FormID rep = (a_slot < g_flasks.size()) ? g_flasks[a_slot].repPotion : 0;
    const char*      vn  = nullptr;
    if (rep) {
        if (auto* a = RE::TESForm::LookupByID<RE::AlchemyItem>(rep)) {
            vn = a->GetName();
        }
    }
    g_flaskForms[a_slot]->fullName = RE::BSFixedString(FlaskDisplayName(a_slot, vn).c_str());
}

void RenameFlask(std::size_t a_slot, RE::AlchemyItem* a_variant) {
    if (a_slot >= g_flaskForms.size() || !g_flaskForms[a_slot] || !a_variant) {
        return;
    }
    auto*       flask = g_flaskForms[a_slot];
    const char* vn    = a_variant->GetName();
    flask->fullName   = RE::BSFixedString(FlaskDisplayName(a_slot, vn).c_str());

    // Mirror the variant's PRIMARY effect onto the flask's displayed effect so
    // the item card reads the real magnitude/duration instead of the baked
    // placeholder (marth soak: "effects read as zero seconds"). The drink hook
    // casts the VARIANT, so the flask's own effect is never applied on the drink
    // path — BUT a HOSTILE mirrored effect makes the engine classify the flask
    // as a poison (IsPoison keys off the primary MGEF's Hostile+Detrimental
    // flags), which reroutes activation to the vanilla apply-poison flow,
    // bypassing the hook and consuming the permanent item (Fable v0.22.2). So
    // coatings KEEP the benign placeholder; only beneficial variants mirror.
    const bool hostile = !a_variant->effects.empty() && a_variant->effects[0] &&
                         a_variant->effects[0]->baseEffect &&
                         (a_variant->effects[0]->baseEffect->IsHostile() ||
                          a_variant->effects[0]->baseEffect->IsDetrimental());
    if (hostile) {
        RestoreFlaskPlaceholder(a_slot);  // coating: never let the flask read as a poison
    } else if (!flask->effects.empty() && flask->effects[0] && !a_variant->effects.empty() &&
               a_variant->effects[0] && a_variant->effects[0]->baseEffect) {
        flask->effects[0]->baseEffect = a_variant->effects[0]->baseEffect;
        flask->effects[0]->effectItem = a_variant->effects[0]->effectItem;
        // If Extended Synthesis will lengthen this drink, SHOW it on the card.
        // Before 1.0.4 the card always read the base duration, so the +30s was
        // invisible and unverifiable (marth). Mirroring it here means the card
        // and the cast agree: if the card says 50s and the active-effect timer
        // does not, the cast path is broken — the card is now the diagnostic.
        // Display-only: the drink hook casts the VARIANT, so this never changes
        // what is applied; recomputed on every configure and re-run for all
        // slots by SyncFlaskItems (load + MCM close), so a perk/toggle change
        // reflows the cards.
        if (g_hasExtSynth.load() && ExtSynthEligible(a_variant->effects[0])) {
            flask->effects[0]->effectItem.duration += kExtSynthBonus;
        }
    }
}

// Human-readable effect breakdown for the field-kit description box (marth: "a
// description box for selected potions"). Prefer each effect's own templated
// game description (DNAM), with <mag>/<dur>/<area> filled from THIS variant's
// values — per-list truth, the same source MEO reads. Falls back to composing
// from the effect name when a MGEF has no description. Off-polarity riders
// (Requiem's Damage-Regen drawbacks) are tagged so the box doesn't read them as
// benefits.
std::string VariantDescription(RE::AlchemyItem* a_alch) {
    if (!a_alch || a_alch->effects.empty() || !a_alch->effects[0] ||
        !a_alch->effects[0]->baseEffect) {
        return {};
    }
    const bool primaryHostile = a_alch->effects[0]->baseEffect->IsHostile() ||
                                a_alch->effects[0]->baseEffect->IsDetrimental();
    std::string out;
    for (auto* e : a_alch->effects) {
        if (!e || !e->baseEffect) {
            continue;
        }
        auto*     m    = e->baseEffect;
        const int mag  = static_cast<int>(e->effectItem.magnitude);
        const int dur  = static_cast<int>(e->effectItem.duration);
        const int area = static_cast<int>(e->effectItem.area);
        std::string line;
        if (const char* d = m->magicItemDescription.c_str(); d && *d) {
            line = d;
            auto sub = [&](std::string_view tok, int v) {
                const std::string rep = std::to_string(v);
                for (auto p = line.find(tok); p != std::string::npos; p = line.find(tok)) {
                    line.replace(p, tok.size(), rep);
                }
            };
            sub("<mag>", mag);
            sub("<dur>", dur);
            sub("<area>", area);
            std::erase(line, '<');  // strip any tokens we don't fill (e.g. <Global=...>)
            std::erase(line, '>');
        } else {
            const char* en = m->GetName();
            line           = (en && *en) ? en : "Effect";
            if (mag > 0) {
                line += std::format("  {}", mag);
            }
            if (dur > 0) {
                line += std::format(" for {}s", dur);
            }
        }
        if (!out.empty()) {
            out += '\n';
        }
        if ((m->IsHostile() || m->IsDetrimental()) != primaryHostile) {
            out += "(drawback) ";
        }
        out += line;
    }
    return out;
}

// ── The gathering sink: the SOLE essence-credit point. Anything an ingredient
// enters the player's inventory through funnels here.
class ContainerSink : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    static ContainerSink* GetSingleton() {
        static ContainerSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        // Only ITEMS entering the player matter. Removals (our own RemoveItem
        // included) have newContainer != player and are ignored, so the conversions
        // below can't re-trigger us (no loop). Each item type checks its OWN
        // auto-convert toggle (v1.0.11): ingredients and potions convert independently.
        if (!a_event || !a_event->baseObj || a_event->newContainer != kPlayerID ||
            a_event->itemCount <= 0) {
            return RE::BSEventNotifyControl::kContinue;
        }
        auto* form = RE::TESForm::LookupByID(a_event->baseObj);
        if (!form) {
            return RE::BSEventNotifyControl::kContinue;
        }
        const int count = a_event->itemCount;

        // Taken back out of the museum's DropoffCrate / display drop-off: the player did
        // that deliberately, so do NOT auto-convert it; just refresh the museum count.
        if (museum::IsMuseumSide(a_event->oldContainer)) {
            museum::OnTakenFromMuseum(a_event->oldContainer);
            return RE::BSEventNotifyControl::kContinue;
        }

        // ── Ingredients ── (M1 gathering). Auto-convert gated by its OWN toggle.
        if (auto* ingr = form->As<RE::IngredientItem>()) {
            if (!g_autoConvertIngredients.load()) {
                // KEEP: the ingredient stays in your bags (convert on demand via the
                // station Convert list). Two side effects remain — freshen the menu's
                // affordability snapshot, and honor the Pouch Expansion ingredient-mode
                // analog (Fable v0.22.0 finding 3): items are the currency, so a flora
                // harvest sifts out +1 EXTRA of the harvested ingredient (15%). The tag
                // is consumed on match, so the granted copy's own event finds no tag.
                RE::FormID keepTag = a_event->baseObj;
                const bool keepFlora =
                    NowMs() - g_lastHarvestMs.load() < 2000 &&
                    g_lastHarvestForm.compare_exchange_strong(keepTag, 0);
                if (keepFlora && g_hasPouchExp.load() && RollPercent(15)) {
                    SKSE::GetTaskInterface()->AddTask([ingr]() {
                        auto* player = RE::PlayerCharacter::GetSingleton();
                        if (!player || !ingr) {
                            return;
                        }
                        player->AddObjectToContainer(ingr, nullptr, 1, nullptr);
                        const char* n = ingr->GetName();
                        spdlog::info("[gather] Pouch Expansion (keep ingredients): +1 '{}'",
                                     n ? n : "?");
                        if (g_notify.load()) {
                            RE::DebugNotification(
                                std::format("+1 {} (Pouch Expansion)", n ? n : "ingredient")
                                    .c_str());
                        }
                        RefreshHeldIngredients();
                    });
                } else {
                    SKSE::GetTaskInterface()->AddTask([]() { RefreshHeldIngredients(); });
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            // CONVERT → essence.
            const char*      cname = ingr->GetName();
            std::string_view name  = cname ? cname : "";
            if (IsExcluded(name)) {
                spdlog::info("[gather] EXCLUDED '{}' ({:08X}) — kept as item, no conversion",
                             name, a_event->baseObj);
                return RE::BSEventNotifyControl::kContinue;
            }
            const Tier tier  = TierOfForm(ingr);
            const int  value = ingr->value;
            std::uint32_t total = YieldFor(value, tier) * static_cast<std::uint32_t>(count);
            if (g_hasExperimenter.load()) {  // Field Extraction: +10% gather yield
                total = std::max(1u, static_cast<std::uint32_t>(std::lround(total * 1.10)));
            }
            // Pouch Expansion procs on FLORA harvests only — the harvest tag
            // must match this form, be fresh (same-frame in practice; 2s is
            // generous), and is CONSUMED on match so one harvest pays out once
            // (Fable v0.22.0 finding 4: an unconsumed tag let a same-form loot
            // or vendor stack within 2s roll too).
            RE::FormID expectTag  = a_event->baseObj;
            const bool fromFlora = NowMs() - g_lastHarvestMs.load() < 2000 &&
                                   g_lastHarvestForm.compare_exchange_strong(expectTag, 0);
            const std::string nameStr(name);
            SKSE::GetTaskInterface()->AddTask([ingr, count, tier, total, value, nameStr,
                                               fromFlora]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!player) {
                    return;
                }
                // Never dissolve a quest-flagged item (checked live now that the
                // pickup is complete and the alias/flag is attached).
                if (IsQuestItem(player, ingr)) {
                    spdlog::info("[gather] QUEST ITEM '{}' — kept as item, no conversion", nameStr);
                    return;
                }
                // Journal-quest guard: an ORDINARY ingredient a currently-shown
                // quest asks for (GetItemCount conditions — never quest-flagged,
                // so the check above can't see it) must not dissolve either.
                if (auto* gq = JournalGuardFor(ingr->GetFormID())) {
                    const char* qn = gq->GetName();
                    const char* qe = gq->GetFormEditorID();
                    spdlog::info("[gather] JOURNAL QUEST '{}' wants '{}' — kept as item, "
                                 "no conversion",
                                 (qn && qn[0]) ? qn : ((qe && qe[0]) ? qe : "?"), nameStr);
                    return;
                }
                // Pouch Expansion (DESIGN §5.2): 15% chance a flora harvest also
                // yields a matching Tier II Catalyst essence.
                // Rolled BEFORE the museum reserve below: a harvest kept whole for the
                // museum returns early and must still get its proc.
                if (fromFlora && g_hasPouchExp.load() && RollPercent(15)) {
                    const std::uint32_t bonus = YieldFor(value, Tier::Catalyst);
                    CreditPouch(Tier::Catalyst, bonus);
                    spdlog::info("[gather] Pouch Expansion proc: +{} Catalyst ({})", bonus,
                                 nameStr);
                    if (g_notify.load()) {
                        RE::DebugNotification(
                            std::format("+{} Catalyst Essence (Pouch Expansion)", bonus).c_str());
                    }
                }
                // LoTD museum: keep what an open display still wants (at least one),
                // counting copies the player already held before this pickup. The rest
                // converts as usual.
                std::uint32_t conv   = static_cast<std::uint32_t>(count);
                std::uint32_t credit = total;
                if (const std::uint32_t reserve = museum::Reserve(ingr->GetFormID())) {
                    std::int32_t held = 0;
                    for (const auto& [obj, n] : player->GetInventoryCounts(
                             [ingr](RE::TESBoundObject& o) { return &o == ingr; })) {
                        held = n;
                    }
                    const std::uint32_t before = held > count ? static_cast<std::uint32_t>(held - count) : 0;
                    const std::uint32_t keep =
                        std::min(conv, reserve > before ? reserve - before : 0u);
                    if (keep) {
                        conv -= keep;
                        spdlog::info("[gather] MUSEUM wants '{}' — kept {} (display still open)",
                                     nameStr, keep);
                        if (g_notify) {
                            RE::DebugNotification(
                                std::format("{} kept for the museum", nameStr).c_str());
                        }
                        if (conv == 0) {
                            RefreshHeldIngredients();
                            return;
                        }
                        credit = IngredientEssenceYield(value, tier, conv);
                    }
                }
                player->RemoveItem(ingr, static_cast<std::int32_t>(conv),
                                   RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
                CreditPouch(tier, credit);
                spdlog::info("[gather] +{} {} essence <- {}x '{}' (value {}); pouch B={} C={} A={}",
                             credit, TierName(tier), conv, nameStr, value,
                             g_pouch.base.load(), g_pouch.catalyst.load(), g_pouch.apex.load());
                if (g_notify) {
                    RE::DebugNotification(
                        std::format("+{} {} Essence ({})", credit, TierName(tier), nameStr).c_str());
                }
            });
            return RE::BSEventNotifyControl::kContinue;
        }

        // ── Potion → blueprint discovery (P1b) ──
        // Single-use potions/poisons are stripped and analyzed: the physical
        // item is destroyed, its primary effect becomes a permanent blueprint
        // unlock, and it yields essence. Food is NOT a potion — leave it. (P1c
        // adds a flask-item exclusion here once flasks exist.)
        if (auto* alch = form->As<RE::AlchemyItem>()) {
            if (alch->IsFood()) {
                return RE::BSEventNotifyControl::kContinue;
            }
            // A flask item landing in the player's bags (grant) must NOT be
            // analysed/destroyed.
            if (IsFlaskForm(a_event->baseObj)) {
                return RE::BSEventNotifyControl::kContinue;
            }
            if (!g_autoConvertPotions.load()) {
                // KEEP + LEARN: the potion stays as an item, but studying it still
                // unlocks its blueprint (+discovery XP) — discovery must not depend on
                // the toggle, or a keep-potions player could never learn a variant.
                // Quest potions are never studied (same guard set as the analyze
                // path below): a quest's potion must not become a flask variant.
                if (!alch->effects.empty() && alch->effects[0] && alch->effects[0]->baseEffect) {
                    const RE::FormID potForm   = alch->GetFormID();
                    const bool       ephemeral = (potForm & 0xFF000000) == 0xFF000000;
                    const char*      nm        = alch->GetName();
                    if (nm && IsExcluded(nm)) {
                        spdlog::info("[discover] EXCLUDED '{}' ({:08X}) — kept, not studied", nm,
                                     a_event->baseObj);
                    } else if (!ephemeral) {
                        const std::string potName(nm ? nm : "potion");
                        SKSE::GetTaskInterface()->AddTask([alch, potForm, potName]() {
                            auto* player = RE::PlayerCharacter::GetSingleton();
                            if (!player) {
                                return;
                            }
                            if (IsQuestItem(player, alch)) {
                                spdlog::info("[discover] QUEST ITEM '{}' — kept, not studied",
                                             potName);
                                return;
                            }
                            if (auto* gq = JournalGuardFor(potForm)) {
                                const char* qn = gq->GetName();
                                const char* qe = gq->GetFormEditorID();
                                spdlog::info("[discover] JOURNAL QUEST '{}' wants '{}' — kept, "
                                             "not studied",
                                             (qn && qn[0]) ? qn : ((qe && qe[0]) ? qe : "?"),
                                             potName);
                                return;
                            }
                            if (!InLootPool(potForm)) {
                                spdlog::info("[discover] '{}' is in no leveled list (quest/unique) "
                                             "— kept, not studied",
                                             potName);
                                return;
                            }
                            bool learned = false;
                            {
                                std::scoped_lock lk(g_discoveredLock);
                                learned = g_discovered.insert(potForm).second;
                            }
                            if (learned) {
                                AwardAlchemyXP(kDiscoverXp);
                                spdlog::info("[discover] '{}' studied (item kept, no essence)",
                                             potName);
                                if (g_notify.load()) {
                                    RE::DebugNotification(
                                        std::format("Discovered: {}", potName).c_str());
                                }
                            } else {
                                spdlog::info("[discover] '{}' kept (known variant)", potName);
                            }
                        });
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
            // Quest potions (e.g. Vaermina's Torpor, which the player must DRINK)
            // must never be analysed. Same guard set as ingredients — name
            // backstop here, live quest-flag check in the task below.
            if (const char* pnm = alch->GetName(); pnm && IsExcluded(pnm)) {
                spdlog::info("[discover] EXCLUDED '{}' ({:08X}) — kept as item, no analysis",
                             pnm, a_event->baseObj);
                return RE::BSEventNotifyControl::kContinue;
            }
            // Primary effect → blueprint key. Beneficial effects become
            // drinkable flasks; hostile/detrimental ones become COATINGS (the
            // Poisoner→Vanguard Coating path, DESIGN §5.2) — both are learned
            // as blueprints here; the drink hook and P2 tell them apart.
            RE::FormID  bpKey   = 0;
            const char* bpCName = nullptr;
            if (!alch->effects.empty() && alch->effects[0] && alch->effects[0]->baseEffect) {
                bpKey   = alch->effects[0]->baseEffect->GetFormID();
                bpCName = alch->effects[0]->baseEffect->GetName();
            }
            // Tier-matched 1:1 (marth 2026-07-16, DESIGN §4.1): analyzing a
            // potion credits exactly ONE refill charge's worth of THAT variant
            // — VariantCost is the per-charge cost, in the variant's own tier
            // split. Finding or buying a potion always funds one refill of it.
            const RE::FormID    potForm = alch->GetFormID();
            const FlaskCost     fcOne   = VariantCost(alch);
            const char*         pcName  = alch->GetName();
            const std::string   potName(pcName ? pcName : "potion");
            const std::string   bpName(bpCName ? bpCName : "");
            SKSE::GetTaskInterface()->AddTask([alch, count, bpKey, potForm, fcOne, potName,
                                               bpName]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                if (!player) {
                    return;
                }
                // Never analyse a quest-flagged potion (delivery targets, or
                // potions the quest wants you to drink).
                if (IsQuestItem(player, alch)) {
                    spdlog::info("[discover] QUEST ITEM '{}' — kept as item, no analysis", potName);
                    return;
                }
                // Journal-quest guard: same as the ingredient path — a potion a
                // currently-shown quest asks for by count must not be analysed.
                if (auto* gq = JournalGuardFor(alch->GetFormID())) {
                    const char* qn = gq->GetName();
                    const char* qe = gq->GetFormEditorID();
                    spdlog::info("[discover] JOURNAL QUEST '{}' wants '{}' — kept as item, "
                                 "no analysis",
                                 (qn && qn[0]) ? qn : ((qe && qe[0]) ? qe : "?"), potName);
                    return;
                }
                // Loot-pool guard: a potion no leveled list produces is quest/unique.
                if (!InLootPool(potForm)) {
                    spdlog::info("[discover] '{}' is in no leveled list (quest/unique) — kept "
                                 "as item, no analysis",
                                 potName);
                    return;
                }
                // LoTD museum: a potion an open display wants (unique/displayed only,
                // never a common potion) keeps its reserved copies; the rest analyzes.
                std::int32_t conv = count;
                if (const std::uint32_t reserve = museum::Reserve(potForm)) {
                    std::int32_t held = 0;
                    for (const auto& [obj, n] : player->GetInventoryCounts(
                             [alch](RE::TESBoundObject& o) { return &o == alch; })) {
                        held = n;
                    }
                    const std::uint32_t before = held > count ? static_cast<std::uint32_t>(held - count) : 0;
                    const std::int32_t  keep   = static_cast<std::int32_t>(
                        std::min(static_cast<std::uint32_t>(count),
                                 reserve > before ? reserve - before : 0u));
                    if (keep) {
                        conv -= keep;
                        spdlog::info("[discover] MUSEUM wants '{}' — kept {} (display still open)",
                                     potName, keep);
                        if (g_notify) {
                            RE::DebugNotification(
                                std::format("{} kept for the museum", potName).c_str());
                        }
                        if (conv == 0) {
                            // Kept whole: still learn the variant (discovery must not depend
                            // on what happens to the item), but no removal, no essence.
                            const bool eph = (potForm & 0xFF000000) == 0xFF000000;
                            bool learnedKept = false;
                            if (bpKey && !eph) {
                                std::scoped_lock lk(g_discoveredLock);
                                learnedKept = g_discovered.insert(potForm).second;
                            }
                            if (learnedKept) {
                                AwardAlchemyXP(kDiscoverXp);
                                spdlog::info("[discover] '{}' studied (item kept for the museum)",
                                             potName);
                                if (g_notify) {
                                    RE::DebugNotification(
                                        std::format("Discovered: {}", potName).c_str());
                                }
                            } else {
                                spdlog::info("[discover] '{}' kept (known variant)", potName);
                            }
                            return;
                        }
                    }
                }
                const FlaskCost fc = fcOne * static_cast<std::uint32_t>(conv);
                player->RemoveItem(alch, conv, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);
                bool learned = false;
                // Skip runtime-created (0xFF) forms — a potion crafted at a
                // bench is ephemeral; persisting its FormID would dangle or be
                // reused by a different created form next session. Still convert
                // it to essence, just don't record it as a discoverable variant.
                const bool ephemeral = (potForm & 0xFF000000) == 0xFF000000;
                if (bpKey && !ephemeral) {
                    std::scoped_lock lk(g_discoveredLock);
                    learned = g_discovered.insert(potForm).second;  // this SPECIFIC variant
                }
                if (fc.base)     CreditPouch(Tier::Base, fc.base);
                if (fc.catalyst) CreditPouch(Tier::Catalyst, fc.catalyst);
                if (fc.apex)     CreditPouch(Tier::Apex, fc.apex);
                if (learned) {  // learning a new variant trains Alchemy (like eating an ingredient)
                    AwardAlchemyXP(kDiscoverXp);
                }
                spdlog::info("[discover] '{}' analyzed ({}); effect '{}'; +{} (1 refill charge); "
                             "pouch B={} C={} A={}",
                             potName, bpKey ? (learned ? "NEW variant" : "known") : "no-effect",
                             bpName.empty() ? "?" : bpName, CostString(fc), g_pouch.base.load(),
                             g_pouch.catalyst.load(), g_pouch.apex.load());
                if (g_notify) {
                    if (learned) {
                        RE::DebugNotification(std::format("Discovered: {}", potName).c_str());
                    }
                    RE::DebugNotification(
                        std::format("+{} Essence ({})", CostString(fc), potName).c_str());
                }
            });
            return RE::BSEventNotifyControl::kContinue;
        }

        return RE::BSEventNotifyControl::kContinue;
    }
};

// ── Harvest tag: fires alongside the container event on a flora/creature
// harvest. P0 only logs it (the credit already happened in ContainerSink);
// it exists to prove we can source-tag harvests for the perks that will care
// (Field Extraction +10%, Pouch Expansion Tier-II proc). NEVER credits.
class HarvestSink : public RE::BSTEventSink<RE::TESHarvestedEvent::ItemHarvested> {
public:
    static HarvestSink* GetSingleton() {
        static HarvestSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESHarvestedEvent::ItemHarvested* a_event,
                                          RE::BSTEventSource<RE::TESHarvestedEvent::ItemHarvested>*)
        override {
        if (a_event && a_event->harvester && a_event->harvester->IsPlayerRef() &&
            a_event->produceItem) {
            g_lastHarvestForm.store(a_event->produceItem->GetFormID());
            g_lastHarvestMs.store(NowMs());
            const char* n = a_event->produceItem->GetName();
            spdlog::info("[harvest] player harvested '{}' (tagged for Pouch Expansion; "
                         "credit via container sink)",
                         n ? n : "?");
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

// ── The Field Kit viewer (M2). Read-only: it renders the pouch, takes no
// input beyond the open/close toggle, so no mouse/keyboard is routed into
// ImGui. P1 turns this window into the flask-configuration UI and swaps the
// hotkey opener for the lesser power (DESIGN §3.3).
namespace menuhook {

    ID3D11Device*        g_device  = nullptr;
    ID3D11DeviceContext* g_context = nullptr;
    std::atomic<bool>    g_d3dReady{ false };
    float                g_bbW = 0.0f;
    float                g_bbH = 0.0f;

    // Render-thread-only UI state.
    int   g_selectedSlot = -1;
    float g_cursorX = -1.0f;
    float g_cursorY = -1.0f;

    // Real typefaces (baked at backbuffer scale in D3DInit; optional — the
    // draw falls back per-font). Ported from MEO along with the skins.
    ImFont* g_fontBody = nullptr;
    ImFont* g_fontHead = nullptr;
    ImFont* g_fontSans = nullptr;

    // ── Menu skins (ported from MEO; re-titled for MAO). Square corners, flat
    // fills — ImGui's honest range, closer to Skyrim's UI than its debug grey.
    // iMenuStyle picks one live.
    struct MenuSkin {
        const char* name;
        ImVec4      winBg, panel, border, text, dim, sel, accent, btn, track, danger;
        bool        sans;
        const char* title;
    };
    inline constexpr MenuSkin kSkins[4] = {
        { "Ebony & Brass",
          { 0.04f, 0.04f, 0.06f, 0.95f }, { 0.07f, 0.07f, 0.10f, 0.95f },
          { 0.55f, 0.48f, 0.27f, 0.60f }, { 0.91f, 0.89f, 0.84f, 1.00f },
          { 0.58f, 0.55f, 0.47f, 1.00f }, { 0.34f, 0.29f, 0.16f, 0.85f },
          { 0.78f, 0.70f, 0.45f, 1.00f }, { 0.13f, 0.11f, 0.07f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.08f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          false, "FIELD KIT" },
        { "Dwemer Parchment",
          { 0.92f, 0.88f, 0.80f, 0.97f }, { 0.95f, 0.92f, 0.85f, 1.00f },
          { 0.54f, 0.45f, 0.25f, 0.85f }, { 0.21f, 0.17f, 0.12f, 1.00f },
          { 0.48f, 0.43f, 0.34f, 1.00f }, { 0.86f, 0.81f, 0.66f, 1.00f },
          { 0.43f, 0.29f, 0.16f, 1.00f }, { 0.89f, 0.84f, 0.72f, 1.00f },
          { 0.00f, 0.00f, 0.00f, 0.10f }, { 0.55f, 0.23f, 0.18f, 1.00f },
          false, "FIELD KIT" },
        { "Soul Cairn",
          { 0.07f, 0.06f, 0.13f, 0.95f }, { 0.10f, 0.08f, 0.19f, 0.95f },
          { 0.35f, 0.31f, 0.55f, 0.70f }, { 0.85f, 0.84f, 0.92f, 1.00f },
          { 0.55f, 0.52f, 0.66f, 1.00f }, { 0.16f, 0.14f, 0.31f, 0.90f },
          { 0.53f, 0.85f, 0.92f, 1.00f }, { 0.13f, 0.10f, 0.23f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.08f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          false, "FIELD KIT" },
        { "Quicksilver",
          { 0.04f, 0.05f, 0.06f, 0.88f }, { 0.07f, 0.08f, 0.10f, 0.92f },
          { 0.22f, 0.25f, 0.29f, 1.00f }, { 0.83f, 0.85f, 0.88f, 1.00f },
          { 0.47f, 0.50f, 0.54f, 1.00f }, { 0.14f, 0.19f, 0.23f, 0.90f },
          { 0.56f, 0.72f, 0.80f, 1.00f }, { 0.09f, 0.11f, 0.13f, 0.90f },
          { 1.00f, 1.00f, 1.00f, 0.07f }, { 0.76f, 0.29f, 0.24f, 1.00f },
          true, "F I E L D   K I T" },
    };
    ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) {
        return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w };
    }
    int g_appliedSkin = -1;

    void ApplyMenuStyle(const MenuSkin& s) {
        auto& style             = ImGui::GetStyle();
        style.WindowRounding    = 0.0f;
        style.ChildRounding     = 0.0f;
        style.FrameRounding     = 0.0f;
        style.ScrollbarRounding = 0.0f;
        style.WindowBorderSize  = 1.0f;
        style.ChildBorderSize   = 1.0f;
        style.WindowPadding     = ImVec2(18.0f, 14.0f);
        style.ItemSpacing       = ImVec2(10.0f, 7.0f);
        style.FramePadding      = ImVec2(10.0f, 7.0f);
        style.ScrollbarSize     = 14.0f;
        style.SelectableTextAlign = ImVec2(0.0f, 0.5f);
        auto* c                    = style.Colors;
        c[ImGuiCol_WindowBg]       = s.winBg;
        c[ImGuiCol_ChildBg]        = s.panel;
        c[ImGuiCol_PopupBg]        = s.panel;
        c[ImGuiCol_Border]         = s.border;
        c[ImGuiCol_Separator]      = s.border;
        c[ImGuiCol_Text]           = s.text;
        c[ImGuiCol_TextDisabled]   = s.dim;
        c[ImGuiCol_Header]         = s.sel;
        c[ImGuiCol_HeaderHovered]  = Mix(s.sel, s.accent, 0.25f);
        c[ImGuiCol_HeaderActive]   = Mix(s.sel, s.accent, 0.40f);
        c[ImGuiCol_Button]         = s.btn;
        c[ImGuiCol_ButtonHovered]  = Mix(s.btn, s.accent, 0.25f);
        c[ImGuiCol_ButtonActive]   = Mix(s.btn, s.accent, 0.40f);
        c[ImGuiCol_ScrollbarBg]    = s.track;
        c[ImGuiCol_ScrollbarGrab]  = ImVec4(s.dim.x, s.dim.y, s.dim.z, 0.60f);
        c[ImGuiCol_TitleBg]        = s.winBg;
        c[ImGuiCol_TitleBgActive]  = s.winBg;
        c[ImGuiCol_NavHighlight]   = s.accent;
    }

    // Keyboard/gamepad -> ImGui nav keys, so the menu drives from the pad (the
    // Steam Deck has no mouse). Ported from MEO's proven maps.
    ImGuiKey DIKToImGuiKey(std::uint32_t a_dik) {
        switch (a_dik) {
        case 0xC8: return ImGuiKey_UpArrow;
        case 0xD0: return ImGuiKey_DownArrow;
        case 0xCB: return ImGuiKey_LeftArrow;
        case 0xCD: return ImGuiKey_RightArrow;
        case 0x1C: return ImGuiKey_Enter;   // Return
        case 0x39: return ImGuiKey_Space;
        default:   return ImGuiKey_None;
        }
    }
    ImGuiKey GamepadToImGuiKey(std::uint32_t a_key) {
        using K = RE::BSWin32GamepadDevice::Key;
        switch (static_cast<K>(a_key)) {
        case K::kUp:    return ImGuiKey_GamepadDpadUp;
        case K::kDown:  return ImGuiKey_GamepadDpadDown;
        case K::kLeft:  return ImGuiKey_GamepadDpadLeft;
        case K::kRight: return ImGuiKey_GamepadDpadRight;
        case K::kA:     return ImGuiKey_GamepadFaceDown;   // activate
        default:        return ImGuiKey_None;
        }
    }

    // ── REMEMBERED WINDOW RECT ─────────────────────────────────────────────
    // The Field Kit's pos/size live in Data/SKSE/Plugins/MAO_UI.ini as FRACTIONS
    // of the display (resolution independent), game-root-relative like MAO.ini so
    // MO2's VFS lands it in overwrite. RENDER THREAD ONLY: read once lazily at the
    // first open, written synchronously when the kit closes and only if the rect
    // changed (tiny file, temp + rename so a crash cannot leave half a file). Not
    // the co-save, not the MCM store. Ported from MFO's MFO_UI.ini.
    constexpr const char* kUiPath = "Data/SKSE/Plugins/MAO_UI.ini";
    struct WinMem {
        bool  loaded = false;  // read attempted
        bool  have   = false;  // stored rect valid
        float x = 0, y = 0, w = 0, h = 0;      // fractions to restore
        bool  dirty = false;   // live rect differs from the saved baseline
        float lx = 0, ly = 0, lw = 0, lh = 0;  // live fractions
    };
    WinMem s_mem;
    bool   s_loggedMoveThisOpen = false;  // diagnostic: one "rect changed" line per open

    // Diagnostic: absolute form of kUiPath for log lines (falls back to the relative path).
    std::string UiAbsPath() {
        std::error_code ec;
        const auto      p = std::filesystem::absolute(kUiPath, ec);
        return ec ? std::string(kUiPath) : p.string();
    }

    bool ParseUiFloat(const std::string& a_v, float& a_out) {
        float       f = 0;
        const char* b = a_v.data();
        const char* e = b + a_v.size();
        const auto  r = std::from_chars(b, e, f);
        if (r.ec != std::errc() || r.ptr != e || !std::isfinite(f)) {
            return false;
        }
        a_out = f;
        return true;
    }

    void LoadWinMem() {
        s_mem.loaded = true;
        std::ifstream in(kUiPath);
        if (!in) {
            spdlog::info("[menu] window memory: none (file missing) at {} - using centred default",
                         UiAbsPath());
            return;
        }
        float       v[4]   = {};
        bool        got[4] = {};
        int         ver    = 0;
        std::string line;
        auto        trim = [](const std::string& t) {
            const auto a = t.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
            if (a == std::string::npos) {
                return std::string();
            }
            return t.substr(a, t.find_last_not_of(" \t\r\n") - a + 1);
        };
        static const char* names[4] = {"winX", "winY", "winW", "winH"};
        while (std::getline(in, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) {
                continue;
            }
            const std::string k = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
            for (int i = 0; i < 4; ++i) {
                if (k == names[i]) {
                    got[i] = ParseUiFloat(val, v[i]);
                }
            }
            if (k == "version") {
                float f;
                if (ParseUiFloat(val, f)) {
                    ver = static_cast<int>(f);
                }
            }
        }
        if (ver != 1 || !(got[0] && got[1] && got[2] && got[3])) {
            spdlog::info("[menu] window memory: none ({}) at {} - using centred default",
                         ver != 1 ? "version" : "invalid", UiAbsPath());
            return;
        }
        // Out of range -> centred default.
        // x/y may be slightly negative (the drag lets the window slide partly off an
        // edge); the restore path clamps the whole window back onto the display.
        if (v[0] < -1.0f || v[0] > 1.0f || v[1] < -1.0f || v[1] > 1.0f || v[2] < 0.05f ||
            v[2] > 1.0f || v[3] < 0.05f || v[3] > 1.0f) {
            spdlog::info("[menu] window memory: none (invalid) at {} - using centred default",
                         UiAbsPath());
            return;
        }
        s_mem.x = v[0]; s_mem.y = v[1]; s_mem.w = v[2]; s_mem.h = v[3];
        s_mem.have = true;
        spdlog::info("[menu] window memory: loaded {{{:.5f},{:.5f},{:.5f},{:.5f}}} from {}", v[0], v[1],
                     v[2], v[3], UiAbsPath());
    }

    void SaveWinMem() {
        // Any failure clears dirty (retried only after the next real change) and
        // warns once, so a read-only dir cannot cost file I/O + a log line per frame.
        static bool s_warned = false;
        auto        fail = [&](const std::string& a_msg) {
            s_mem.dirty = false;
            if (!s_warned) {
                s_warned = true;
                spdlog::warn("[menu] {}", a_msg);
            }
        };
        // std::to_chars is locale-independent (printf would write "0,52" under a
        // comma-decimal LC_NUMERIC and LoadWinMem's from_chars would reject it).
        std::string buf = "version=1\n";
        auto        put = [&](const char* a_key, float a_val) {
            char        num[48];
            const auto  r = std::to_chars(num, num + sizeof(num), a_val, std::chars_format::fixed, 5);
            buf += a_key;
            buf.append(num, r.ptr);
            buf += '\n';
        };
        put("winX=", s_mem.lx);
        put("winY=", s_mem.ly);
        put("winW=", s_mem.lw);
        put("winH=", s_mem.lh);
        const std::string tmp = std::string(kUiPath) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out) {
                fail("could not write " + tmp);
                return;
            }
            out << buf;
            out.close();
            if (out.fail()) {
                fail("short write to " + tmp);
                return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, kUiPath, ec);  // replaces an existing file
        if (ec) {
            fail("rename " + tmp + " failed: " + ec.message());
            std::error_code rec;
            std::filesystem::remove(tmp, rec);  // no orphan .tmp
            return;
        }
        s_mem.x = s_mem.lx; s_mem.y = s_mem.ly; s_mem.w = s_mem.lw; s_mem.h = s_mem.lh;
        s_mem.have  = true;
        s_mem.dirty = false;
        spdlog::info("[menu] window memory: saved to {}", UiAbsPath());
    }

    // Called EVERY frame from the Present thunk (render thread). Writes the
    // remembered rect once the kit has closed. Cheap when nothing changed.
    void FlushMenuWindowMemory(bool a_open) {
        static bool s_prevOpen = false;
        if (s_prevOpen && !a_open) {
            spdlog::info("[menu] window memory: kit closed, dirty={}, live=({:.4f},{:.4f},{:.4f},{:.4f})",
                         s_mem.dirty, s_mem.lx, s_mem.ly, s_mem.lw, s_mem.lh);
        }
        s_prevOpen = a_open;
        if (!a_open) {
            s_loggedMoveThisOpen = false;
        }
        if (!a_open && s_mem.dirty) {
            SaveWinMem();
        }
    }

    // The interactive Field Kit: essence stores, flask slots, and known
    // blueprints. Click a flask, then a blueprint, to configure it (P1c).
    void DrawFieldKit() {
        auto& io           = ImGui::GetIO();
        io.MouseDrawCursor = true;
        const int       skinIdx = std::clamp(g_menuStyle.load(), 0, 3);
        const MenuSkin& skin    = kSkins[skinIdx];
        if (g_appliedSkin != skinIdx) {
            ApplyMenuStyle(skin);
            g_appliedSkin = skinIdx;
            spdlog::info("[menu] skin: {}", skin.name);
        }
        ImFont* fBody = skin.sans ? (g_fontSans ? g_fontSans : g_fontBody) : g_fontBody;
        ImFont* fHead = skin.sans ? fBody : (g_fontHead ? g_fontHead : g_fontBody);
        // Real typeface is baked at backbuffer scale; global scale is only the
        // fallback when no font file loaded.
        io.FontGlobalScale = fBody ? 1.0f : std::max(1.0f, io.DisplaySize.y / 1080.0f);
        if (fBody) {
            ImGui::PushFont(fBody);
        }
        if (!s_mem.loaded) {
            LoadWinMem();
        }
        if (s_mem.have) {
            // Restore the remembered rect: size from fractions clamped to the
            // constraint range, then the position clamped so the whole window (so
            // the whole header) stays on this display.
            const float w = std::clamp(s_mem.w * io.DisplaySize.x, 640.0f,
                                       std::max(640.0f, io.DisplaySize.x));
            const float h = std::clamp(s_mem.h * io.DisplaySize.y, 420.0f,
                                       std::max(420.0f, io.DisplaySize.y));
            const float x = std::clamp(s_mem.x * io.DisplaySize.x, 0.0f,
                                       std::max(0.0f, io.DisplaySize.x - w));
            const float y = std::clamp(s_mem.y * io.DisplaySize.y, 0.0f,
                                       std::max(0.0f, io.DisplaySize.y - h));
            ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Appearing);
            ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Appearing);
        } else {
            ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                                    ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            // Sized to match MEO's socketing window (marth): 0.62 x 0.68 of the
            // display. Resizable from any edge; Appearing (never Always) so a
            // resize sticks, and MAO_UI.ini carries it across restarts.
            ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.62f, io.DisplaySize.y * 0.68f),
                                     ImGuiCond_Appearing);
        }
        ImGui::SetNextWindowSizeConstraints(ImVec2(640.0f, 420.0f),
                                            ImVec2(io.DisplaySize.x, io.DisplaySize.y));
        if (!ImGui::Begin("MAO Field Kit", nullptr,
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                              ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove)) {
            ImGui::End();
            if (fBody) {
                ImGui::PopFont();
            }
            return;
        }
        // Controller-focus recovery. A trackpad click outside the kit (or any
        // other focus loss) leaves NavWindow null/elsewhere and the D-pad then
        // drives nothing. On a nav key with focus lost, pull focus back here.
        ImGuiContext& gg = *ImGui::GetCurrentContext();
        static bool   s_navAliveLastFrame = false;
        const bool    navKey = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_UpArrow, false) ||
                            ImGui::IsKeyPressed(ImGuiKey_DownArrow, false);
        const bool recovering = navKey && (!gg.NavWindow || gg.NavWindow->RootWindow != ImGui::GetCurrentWindow());
        if (navKey) {
            spdlog::info("[menu] nav: key hasPad={} navWin=\"{}\" child={} navId={:08X} lastAlive={} curVis={} -> {}",
                         (io.BackendFlags & ImGuiBackendFlags_HasGamepad) != 0,
                         gg.NavWindow ? gg.NavWindow->Name : "null",
                         gg.NavWindow && (gg.NavWindow->Flags & ImGuiWindowFlags_ChildWindow) != 0, gg.NavId,
                         s_navAliveLastFrame, gg.NavCursorVisible, recovering ? "refocus kit" : "ok");
        }
        if (recovering) {
            ImGui::SetWindowFocus();
            ImGui::SetNavCursorVisible(true);
        }
        // Remember the live rect (fractions of the display). The first frame of an
        // open is the baseline (what we just set), so merely opening never dirties
        // the file; any later move/resize does.
        if (io.DisplaySize.x > 0.0f && io.DisplaySize.y > 0.0f) {
            const ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            const float  fx = wp.x / io.DisplaySize.x, fy = wp.y / io.DisplaySize.y;
            const float  fw = ws.x / io.DisplaySize.x, fh = ws.y / io.DisplaySize.y;
            const bool   differs = std::fabs(fx - s_mem.lx) > 0.0005f ||
                                   std::fabs(fy - s_mem.ly) > 0.0005f ||
                                   std::fabs(fw - s_mem.lw) > 0.0005f ||
                                   std::fabs(fh - s_mem.lh) > 0.0005f;
            const bool matchesSaved =
                s_mem.have && std::fabs(fx - s_mem.x) <= 0.0005f &&
                std::fabs(fy - s_mem.y) <= 0.0005f && std::fabs(fw - s_mem.w) <= 0.0005f &&
                std::fabs(fh - s_mem.h) <= 0.0005f;
            if (ImGui::IsWindowAppearing()) {
                s_mem.lx = fx; s_mem.ly = fy; s_mem.lw = fw; s_mem.lh = fh;
                s_mem.dirty = false;
            } else if (differs) {
                s_mem.lx = fx; s_mem.ly = fy; s_mem.lw = fw; s_mem.lh = fh;
                s_mem.dirty = !matchesSaved;
                if (!s_loggedMoveThisOpen) {
                    s_loggedMoveThisOpen = true;
                    spdlog::info("[menu] window memory: rect changed -> dirty={} (have={}, appearing={})",
                                 s_mem.dirty, s_mem.have, ImGui::IsWindowAppearing());
                }
            }
        }
        {  // centered title in the display face + accent color
            if (fHead) {
                ImGui::PushFont(fHead);
            }
            const float tw = ImGui::CalcTextSize(skin.title).x;
            ImGui::SetCursorPosX(std::max(0.0f, (ImGui::GetWindowSize().x - tw) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Text, skin.accent);
            ImGui::TextUnformatted(skin.title);
            ImGui::PopStyleColor();
            // Header-strip drag. The window is NoTitleBar + NoMove, so the body can
            // never move it (ConfigWindowsMoveFromTitleBarOnly does not apply
            // without a title bar). The strip is the window's top edge down past
            // the title text, hit-tested in SCREEN space (scroll-proof) with no
            // widget, so it adds no nav item and the pad/keyboard walk is unchanged.
            // The press must start on the strip over empty space (no item under it).
            static bool s_dragging = false;
            const ImVec2 wp        = ImGui::GetWindowPos();
            const float  stripH    = ImGui::GetStyle().WindowPadding.y + ImGui::GetTextLineHeight() +
                                 ImGui::GetStyle().ItemSpacing.y;
            const ImVec2 sMin = wp, sMax(wp.x + ImGui::GetWindowWidth(), wp.y + stripH);
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::IsWindowHovered() &&
                !ImGui::IsAnyItemHovered() && ImGui::IsMouseHoveringRect(sMin, sMax, false)) {
                s_dragging = true;
            }
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                s_dragging = false;
            }
            if (s_dragging) {
                // Keep a slice of the header on screen so it can always be grabbed back.
                const ImVec2 ws = ImGui::GetWindowSize();
                const float  nx = std::clamp(wp.x + io.MouseDelta.x, 64.0f - ws.x,
                                             std::max(64.0f - ws.x, io.DisplaySize.x - 64.0f));
                const float  ny = std::clamp(wp.y + io.MouseDelta.y, 0.0f,
                                             std::max(0.0f, io.DisplaySize.y - stripH));
                ImGui::SetWindowPos(ImVec2(nx, ny));
            }
            if (fHead) {
                ImGui::PopFont();
            }
        }
        ImGui::Separator();
        if (IngredientMode()) {
            ImGui::Text("INGREDIENT MODE — flasks consume recipe ingredients");
        } else {
            ImGui::Text("Essence   Base %u    Catalyst %u    Apex %u", g_pouch.base.load(),
                        g_pouch.catalyst.load(), g_pouch.apex.load());
        }
        ImGui::Spacing();

        // ── Convert to essence (station only, ingredient auto-convert OFF) ──
        // The manual conversion path (marth): you keep INGREDIENTS on pickup and
        // deposit them here at a station to bank essence on demand. Gated on the
        // ingredient toggle only (this list is ingredients). Reads the render-safe
        // g_convertList snapshot; the convert action re-checks guards on the task
        // thread (ConvertIngredientStack).
        if (g_menu.station.load() && !g_autoConvertIngredients.load()) {
            ImGui::TextDisabled("CONVERT TO ESSENCE  —  banked  B %u  C %u  A %u",
                                g_pouch.base.load(), g_pouch.catalyst.load(), g_pouch.apex.load());
            ImGui::Separator();
            std::scoped_lock lk(g_convertLock);
            if (g_convertList.empty()) {
                ImGui::TextDisabled("No ingredients to convert.");
            } else {
                // Convert ALL needs a confirm (Fable review #2): a one-click dump
                // of every ingredient is a footgun in ingredient mode (it dissolves
                // your flask fuel). First click ARMS; a second click within 4s
                // executes.
                static std::uint64_t s_confirmAllMs = 0;
                const std::uint64_t  now   = NowMs();
                const bool           armed = (now - s_confirmAllMs) < 4000;
                if (ImGui::Selectable(armed ? "  Convert ALL — click again to CONFIRM##convall"
                                            : "  Convert ALL ingredients##convall")) {
                    if (!armed) {
                        s_confirmAllMs = now;  // arm; require a second, deliberate click
                    } else {
                        s_confirmAllMs = 0;
                        std::vector<std::pair<RE::FormID, std::uint32_t>> all;
                        all.reserve(g_convertList.size());
                        for (const auto& e : g_convertList) {
                            if (e.kept) {
                                continue;
                            }
                            all.emplace_back(e.form, e.count);
                        }
                        SKSE::GetTaskInterface()->AddTask([all]() {
                            std::uint32_t total = 0;
                            int           done  = 0;
                            for (const auto& [f, c] : all) {
                                if (const std::uint32_t got = ConvertIngredientStack(f, c, false)) {
                                    total += got;
                                    ++done;
                                }
                            }
                            RefreshConvertList();
                            RefreshHeldIngredients();
                            if (total > 0 && g_notify) {  // ONE summary toast, not one per stack
                                RE::DebugNotification(
                                    std::format("+{} Essence ({} stacks converted)", total, done)
                                        .c_str());
                            }
                        });
                    }
                }
                ImGui::BeginChild("convlist",
                                  ImVec2(0, ImGui::GetTextLineHeightWithSpacing() * 6.0f),
                                  ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
                for (const auto& e : g_convertList) {
                    if (e.kept) {  // reserved for the museum: greyed, not clickable
                        ImGui::TextDisabled("  %-28.60s  (kept for museum)", e.name.c_str());
                        continue;
                    }
                    char label[224];
                    std::snprintf(label, sizeof(label), "%-28.60s  x%u    +%u %s##cv%08X",
                                  e.name.c_str(), e.count, e.yield, TierName(e.tier), e.form);
                    if (ImGui::Selectable(label)) {
                        const RE::FormID    f = e.form;
                        const std::uint32_t c = e.count;
                        SKSE::GetTaskInterface()->AddTask([f, c]() {
                            ConvertIngredientStack(f, c, true);
                            RefreshConvertList();
                            RefreshHeldIngredients();
                        });
                    }
                }
                ImGui::EndChild();
            }
            ImGui::Spacing();
        }

        // ── Flasks ──
        ImGui::TextDisabled("FLASKS  —  select one, then a variant below");
        ImGui::Separator();
        // Snapshot the perk-scaled charge cap under the lock — RecomputeCapacity
        // writes it from the task thread while this menu renders.
        std::uint32_t chargesCap  = 2;
        RE::FormID    selectedRep = 0;  // selected slot's current load, for the description box
        {
            std::scoped_lock lk(g_flasksLock);
            chargesCap = g_chargesPerFlask;
            if (g_selectedSlot >= static_cast<int>(g_flaskCount)) {
                g_selectedSlot = -1;
            }
            if (g_selectedSlot >= 0) {
                selectedRep = g_flasks[g_selectedSlot].repPotion;
            }
            for (int i = 0; i < static_cast<int>(g_flaskCount); ++i) {
                const auto& f    = g_flasks[i];
                const char* name = "(empty)";
                if (f.repPotion) {
                    if (auto* p = RE::TESForm::LookupByID<RE::AlchemyItem>(f.repPotion)) {
                        if (p->GetName() && *p->GetName()) {
                            name = p->GetName();
                        }
                    }
                }
                char label[160];
                std::snprintf(label, sizeof(label), "Flask %d:  %s    [%u/%u]##flask%d", i + 1,
                              name, f.charges, chargesCap, i);
                if (ImGui::Selectable(label, g_selectedSlot == i)) {
                    g_selectedSlot = i;
                }
            }
        }
        ImGui::Spacing();

        // ── Discovered variants (the specific potions you've found/bought) ──
        ImGui::TextDisabled("VARIANTS  —  cost fills all %u charges", chargesCap);
        ImGui::Separator();
        {
            std::scoped_lock lk(g_discoveredLock);
            const bool field = !g_menu.station.load();  // power opener = limited field kit
            if (field) {
                const int left = std::max(0, kFieldChangeLimit - g_fieldChanges.load());
                ImGui::TextDisabled("FIELD KIT — %d change(s) left; a field change starts empty",
                                    left);
            }
            if (g_discovered.empty()) {
                ImGui::TextDisabled("None yet — pick up potions to analyze them.");
            } else {
                if (g_selectedSlot < 0) {
                    ImGui::TextDisabled("Select a flask above first.");
                }
                // Reserve a description box below the list (marth) plus the two
                // footer lines. Whatever variant is hovered or nav-focused fills
                // it; nothing focused falls back to the selected slot's current
                // load, so the box is never empty once a flask is chosen.
                RE::AlchemyItem*  descAlch = nullptr;
                const char*       descName = nullptr;
                // The box is sized to its CURRENT text; the list gets the rest
                // (marth). Which description shows depends on what's hovered THIS
                // frame, so the list is sized from the LAST frame's measured
                // height (a one-frame settle, imperceptible) and the box is
                // re-measured to its content below.
                static float      s_descH = ImGui::GetTextLineHeightWithSpacing() * 2.0f;
                const float       footerH = ImGui::GetFrameHeightWithSpacing() * 2.2f;
                // NavFlattened on all three children: a non-flattened child is a nav
                // trap (only nav-cancel leaves it, and B/Esc close the kit here),
                // total when it holds no enabled item (variants after the field
                // change, a convert list of only "(kept for museum)" rows).
                ImGui::BeginChild("variants", ImVec2(0, -(s_descH + footerH)), ImGuiChildFlags_NavFlattened);
                // Sort by TYPE with commonly-used categories up top (marth),
                // instead of g_discovered's hash order. Category from the
                // primary effect's name; within a category, cluster by effect
                // then potion name. Category headers make the grouping visible.
                struct VEntry {
                    RE::FormID         pid;
                    RE::AlchemyItem*   alch;
                    RE::EffectSetting* eff;
                    bool               coat;
                    int                cat;
                    const char*        effName;
                    const char*        potName;
                };
                static const char* kCatLabels[] = { "Restoratives", "Fortify",
                                                    "Resist / Cure", "Other", "Coatings" };
                std::vector<VEntry> vlist;
                vlist.reserve(g_discovered.size());
                for (const RE::FormID pid : g_discovered) {
                    auto* a = RE::TESForm::LookupByID<RE::AlchemyItem>(pid);
                    if (!a || a->effects.empty() || !a->effects[0] || !a->effects[0]->baseEffect) {
                        continue;
                    }
                    auto*                  e   = a->effects[0]->baseEffect;
                    const bool             c   = e->IsHostile() || e->IsDetrimental();
                    const char*            en  = e->GetName();
                    const std::string_view ev  = en ? en : "";
                    auto has = [&](const char* s) { return ev.find(s) != std::string_view::npos; };
                    int cat = 3;  // other beneficial
                    if (c) {
                        cat = 4;  // coatings last
                    } else if (has("Restore")) {
                        cat = 0;  // most-used
                    } else if (has("Fortify")) {
                        cat = 1;
                    } else if (has("Resist") || has("Cure")) {
                        cat = 2;
                    }
                    const char* pn2 = a->GetName();
                    vlist.push_back({ pid, a, e, c, cat, en ? en : "", (pn2 && *pn2) ? pn2 : "(unknown)" });
                }
                std::sort(vlist.begin(), vlist.end(), [](const VEntry& x, const VEntry& y) {
                    if (x.cat != y.cat) return x.cat < y.cat;
                    if (int d = std::strcmp(x.effName, y.effName)) return d < 0;
                    return std::strcmp(x.potName, y.potName) < 0;
                });
                int lastCat = -1;
                for (const auto& v : vlist) {
                    if (v.cat != lastCat) {
                        lastCat = v.cat;
                        ImGui::TextDisabled("%s", kCatLabels[v.cat]);
                    }
                    const RE::FormID pid  = v.pid;
                    auto*            alch = v.alch;
                    auto*            eff  = v.eff;
                    const char*      pn   = v.potName;
                    const bool       coat = v.coat;
                    const bool       ingrMode = IngredientMode();
                    const FlaskCost cost     = VariantCost(alch) * chargesCap;
                    IngrCharge      ic{};
                    std::string     costStr;
                    if (ingrMode) {  // recipe items, from the render-safe snapshot
                        ic      = IngrCostPerCharge(alch);
                        costStr = IngrCostString(ic, chargesCap);
                    } else {
                        costStr = CostString(cost);
                    }
                    char label[224];
                    std::snprintf(label, sizeof(label), "%-26.80s %s %s##v%08X",
                                  (pn && *pn) ? pn : "(unknown)", coat ? "[coating]" : "        ",
                                  costStr.c_str(), pid);
                    // Coatings are selectable only once Vanguard is held (P2);
                    // relaxed for testing via kCoatingsRequireVanguard.
                    const bool coatOk = !coat || !kCoatingsRequireVanguard || g_hasVanguard.load();
                    // Field mode is free up front (fills over time) but capped per
                    // trip; station mode pays essence — or ingredients when OFF.
                    // A no-recipe variant (pairs == 0) is unpriceable in
                    // ingredient mode and could NEVER refill — gray it in field
                    // mode too (Fable 3f73d4b finding 1).
                    const bool canChange =
                        field ? (g_fieldChanges.load() < kFieldChangeLimit &&
                                 (!ingrMode || ic.pairs > 0))
                              : (ingrMode ? CanAffordIngrSnapshot(ic, chargesCap)
                                          : CanAfford(cost));
                    const bool enabled   = g_selectedSlot >= 0 && coatOk && canChange;
                    if (!enabled) {
                        ImGui::BeginDisabled();
                    }
                    if (ImGui::Selectable(label)) {
                        const std::size_t slot  = static_cast<std::size_t>(g_selectedSlot);
                        const RE::FormID  p     = pid;
                        const bool        field = !g_menu.station.load();  // power = field mode
                        // Debounce identical re-selects (marth: MEO's gem pouch
                        // double-counted click+release). ImGui itself fires once
                        // per click, but a duplicated input event in the frame's
                        // list would double-dispatch — and in FIELD mode that
                        // silently burns the one change/trip. Cheap insurance.
                        static RE::FormID    lastPid  = 0;
                        static std::size_t   lastSlot = static_cast<std::size_t>(-1);
                        static std::uint64_t lastMs   = 0;
                        const std::uint64_t  now      = NowMs();
                        if (!(p == lastPid && slot == lastSlot && now - lastMs < 250)) {
                            lastPid  = p;
                            lastSlot = slot;
                            lastMs   = now;
                            SKSE::GetTaskInterface()->AddTask(
                                [slot, p, field]() { ConfigureFlask(slot, p, field); });
                        }
                    }
                    // Feed the description box from whatever the cursor is over or
                    // gamepad nav has focused. AllowWhenDisabled so you can still
                    // read a variant you can't currently afford.
                    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) ||
                        ImGui::IsItemFocused()) {
                        descAlch = alch;
                        descName = pn;
                    }
                    if (!enabled) {
                        ImGui::EndDisabled();
                    }
                }
                ImGui::EndChild();
                // Nothing hovered/focused → show the selected slot's current load,
                // so the box is populated the moment a flask is chosen.
                if (!descAlch && selectedRep) {
                    if (auto* rp = RE::TESForm::LookupByID<RE::AlchemyItem>(selectedRep)) {
                        descAlch = rp;
                        if (const char* n = rp->GetName(); n && *n) {
                            descName = n;
                        }
                    }
                }
                // Resolve the body ONCE (measured and rendered from the same
                // string), then size the box to exactly name + wrapped body,
                // clamped to [1 line, 8 lines] so a many-effect potion can't eat
                // the list and a scrollbar takes over past the cap.
                const ImGuiStyle& st = ImGui::GetStyle();
                std::string       body;
                if (descAlch) {
                    body = VariantDescription(descAlch);
                    if (body.empty()) {
                        body = "No description.";
                    }
                } else {
                    body = "Hover a variant to read its effects.";
                }
                const float lineH = ImGui::GetTextLineHeightWithSpacing();
                const float wrapW =
                    std::max(1.0f, ImGui::GetContentRegionAvail().x - st.WindowPadding.x * 2.0f);
                const float bodyH = ImGui::CalcTextSize(body.c_str(), nullptr, false, wrapW).y;
                const float nameH = (descAlch && descName) ? lineH : 0.0f;
                s_descH           = std::clamp(st.WindowPadding.y * 2.0f + nameH + bodyH,
                                     st.WindowPadding.y * 2.0f + lineH,
                                     st.WindowPadding.y * 2.0f + lineH * 8.0f);
                ImGui::BeginChild("desc", ImVec2(0, s_descH), ImGuiChildFlags_Borders | ImGuiChildFlags_NavFlattened);
                if (descAlch) {
                    if (descName) {
                        ImGui::PushStyleColor(ImGuiCol_Text, skin.accent);
                        ImGui::TextUnformatted(descName);
                        ImGui::PopStyleColor();
                    }
                    ImGui::TextWrapped("%s", body.c_str());
                } else {
                    ImGui::TextDisabled("%s", body.c_str());
                }
                ImGui::EndChild();
            }
        }
        ImGui::Separator();
        ImGui::TextDisabled("Pad: D-pad/stick move, A select, B close.  KB: arrows, Enter, Esc.");
        {
            static ImGuiWindow* s_lastNavWin = nullptr;
            const bool          aliveDrop    = s_navAliveLastFrame && !gg.NavIdIsAlive;
            if (gg.NavWindow != s_lastNavWin || aliveDrop) {
                spdlog::info("[menu] nav: focus -> win=\"{}\" navId={:08X} alive={}",
                             gg.NavWindow ? gg.NavWindow->Name : "null", gg.NavId, gg.NavIdIsAlive);
                s_lastNavWin = gg.NavWindow;
            }
            s_navAliveLastFrame = gg.NavIdIsAlive;
        }
        ImGui::End();
        if (fBody) {
            ImGui::PopFont();
        }
    }

    // Renderer-init hook: grab the device/context/swapchain, stand up ImGui.
    struct D3DInitHook {
        static void thunk() {
            func();
            auto* renderer = RE::BSGraphics::Renderer::GetSingleton();
            if (!renderer) {
                spdlog::error("[menu] renderer singleton missing — viewer disabled");
                return;
            }
            // CommonLib types these as REX::W32; same COM objects, the SDK types are what ImGui needs.
            auto* swapChain = reinterpret_cast<IDXGISwapChain*>(renderer->data.renderWindows[0].swapChain);
            if (!swapChain) {
                spdlog::error("[menu] swapchain missing — viewer disabled");
                return;
            }
            DXGI_SWAP_CHAIN_DESC sd{};
            if (swapChain->GetDesc(&sd) < 0) {
                spdlog::error("[menu] IDXGISwapChain::GetDesc failed — viewer disabled");
                return;
            }
            g_device  = reinterpret_cast<ID3D11Device*>(renderer->data.forwarder);
            g_context = reinterpret_cast<ID3D11DeviceContext*>(renderer->data.context);
            ImGui::CreateContext();
            auto& io       = ImGui::GetIO();
            io.IniFilename = nullptr;  // never write imgui.ini into the game dir
            io.ConfigWindowsResizeFromEdges = true;  // explicit guard (ImGui default); the kit resizes from any edge
            io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            // Bake real typefaces at backbuffer scale (the default bitmap font
            // is blurry above 1080p). All optional; each falls back per-font.
            {
                const float uiScale =
                    std::max(1.0f, static_cast<float>(sd.BufferDesc.Height) / 1080.0f);
                constexpr const char* kBodyTTF = "Data/SKSE/Plugins/MAO/fonts/body.ttf";
                constexpr const char* kHeadTTF = "Data/SKSE/Plugins/MAO/fonts/head.ttf";
                constexpr const char* kSansTTF = "Data/SKSE/Plugins/MAO/fonts/sans.ttf";
                if (std::ifstream(kBodyTTF).good()) {
                    g_fontBody = io.Fonts->AddFontFromFileTTF(kBodyTTF, std::floor(19.0f * uiScale));
                }
                if (std::ifstream(kHeadTTF).good()) {
                    g_fontHead = io.Fonts->AddFontFromFileTTF(kHeadTTF, std::floor(27.0f * uiScale));
                }
                if (std::ifstream(kSansTTF).good()) {
                    g_fontSans = io.Fonts->AddFontFromFileTTF(kSansTTF, std::floor(16.5f * uiScale));
                }
                if (!g_fontHead) {
                    g_fontHead = g_fontBody;
                }
                spdlog::info("[menu] fonts: body={} head={} sans={} (scale {:.2f})",
                             g_fontBody ? "ok" : "default", g_fontHead ? "ok" : "default",
                             g_fontSans ? "ok" : "default", uiScale);
            }
            if (!ImGui_ImplWin32_Init(sd.OutputWindow) || !ImGui_ImplDX11_Init(g_device, g_context)) {
                spdlog::error("[menu] ImGui backend init failed — viewer disabled");
                return;
            }
            g_bbW = static_cast<float>(sd.BufferDesc.Width);
            g_bbH = static_cast<float>(sd.BufferDesc.Height);
            g_d3dReady.store(true);
            spdlog::info("[menu] ImGui initialized ({}x{})", sd.BufferDesc.Width,
                         sd.BufferDesc.Height);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id     = REL::RelocationID(75595, 77226);
        static constexpr auto                          offset = REL::VariantOffset(0x9, 0x275, 0x0);
    };

    // Present hook: draw the viewer each frame while it is open.
    struct DXGIPresentHook {
        static void thunk(std::uint32_t a_p1) {
            func(a_p1);
            FlushMenuWindowMemory(g_menu.open.load());  // save the rect once the kit has closed
            if (!g_d3dReady.load() || !g_menu.open.load()) {
                return;
            }
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            auto& io = ImGui::GetIO();
            if (g_bbW > 0.0f) {
                io.DisplaySize = ImVec2(g_bbW, g_bbH);
            }
            // On open, push the cursor to center once — ImGui only ever learns
            // it from move events, so the first click before any mouse move
            // would otherwise land at an invalid position.
            if (g_menu.cursorInit.exchange(false)) {
                io.ClearInputKeys();  // drop any key/button state carried over from before the open
                g_cursorX = (g_bbW > 0.0f ? g_bbW : io.DisplaySize.x) * 0.5f;
                g_cursorY = (g_bbH > 0.0f ? g_bbH : io.DisplaySize.y) * 0.5f;
                io.AddMousePosEvent(g_cursorX, g_cursorY);
            } else if (g_cursorX >= 0.0f) {
                // ONE cursor position source. ImGui_ImplWin32_NewFrame (above) has
                // already queued the OS cursor (its GetCursorPos fallback runs every
                // frame: no WndProc feeds the backend a WM_MOUSEMOVE) behind the
                // raw-delta position the input sink queued, so the drawn cursor and
                // the click point flipped between two positions (double cursor +
                // misclicks). Re-assert the raw-delta position LAST.
                io.AddMousePosEvent(g_cursorX, g_cursorY);
            }
            ImGui::NewFrame();
            DrawFieldKit();
            ImGui::EndFrame();
            ImGui::Render();
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id     = REL::RelocationID(75461, 77246);
        static constexpr auto                          offset = REL::Offset(0x9);
    };

    // Input dispatch hook. While the menu is open it feeds ImGui (mouse +
    // keyboard/gamepad nav) and swallows everything so the world stays deaf;
    // while closed it only watches for the optional button opener (the power
    // is the primary opener). Ported from MEO's proven routing.
    struct InputDispatchHook {
        static void thunk(RE::BSTEventSource<RE::InputEvent*>* a_source, RE::InputEvent** a_events) {
            if (!a_events || !g_d3dReady.load()) {
                func(a_source, a_events);
                return;
            }
            constexpr std::uint32_t kGamepadB = 0x2000;  // BSWin32GamepadDevice::Key::kB
            auto  isOpener = [&](RE::INPUT_DEVICE a_dev, std::uint32_t a_code) {
                return (a_dev == RE::INPUT_DEVICE::kKeyboard && g_openHotkey != 0 &&
                        a_code == g_openHotkey) ||
                       (a_dev == RE::INPUT_DEVICE::kGamepad && g_openButtonGamepad != 0 &&
                        a_code == g_openButtonGamepad);
            };
            // The POWER opens the kit via its cast event — but while the kit is
            // open we null the whole event list below, so the game never sees
            // the shout/power button and no second cast event can ever fire.
            // The toggle-close therefore has to be handled HERE. Resolve the
            // shout binding through the game's own control map so a rebound
            // button (or the Deck's layout) still works.
            auto isShout = [&](RE::INPUT_DEVICE a_dev, std::uint32_t a_code) {
                auto* cm = RE::ControlMap::GetSingleton();
                if (!cm) {
                    return false;
                }
                std::uint32_t mapped = RE::ControlMap::kInvalid;
                if (RE::ControlMap::IsRuntimeDataVerified()) {
                    mapped =
                        cm->GetMappedKey("Shout", a_dev, RE::ControlMap::InputContextID::kGameplay);
                } else {
                    // The fork refuses lookups on unverified runtimes, but controlMap[]
                    // (+0x60) and context 0 sit at the same place on every build.
                    const auto* ctx = cm->controlMap[RE::ControlMap::InputContextID::kGameplay];
                    if (ctx && static_cast<std::uint32_t>(a_dev) <
                                   static_cast<std::uint32_t>(RE::INPUT_DEVICES::kTotal)) {
                        for (const auto& mapping : ctx->deviceMappings[a_dev]) {
                            if (mapping.eventID == "Shout") {
                                mapped = mapping.inputKey;
                                break;
                            }
                        }
                    }
                }
                return mapped != 0xFF && mapped != static_cast<std::uint32_t>(-1) &&
                       mapped == a_code;
            };
            const bool wasOpen  = g_menu.open.load();
            bool       justOpen = false;
            auto&      io        = ImGui::GetIO();

            for (auto* e = *a_events; e; e = e->next) {
                if (e->eventType == RE::INPUT_EVENT_TYPE::kMouseMove && wasOpen) {
                    auto* m  = static_cast<RE::MouseMoveEvent*>(e);
                    g_cursorX = std::clamp(g_cursorX + static_cast<float>(m->mouseInputX), 0.0f,
                                           io.DisplaySize.x);
                    g_cursorY = std::clamp(g_cursorY + static_cast<float>(m->mouseInputY), 0.0f,
                                           io.DisplaySize.y);
                    io.AddMousePosEvent(g_cursorX, g_cursorY);
                    continue;
                }
                if (e->eventType == RE::INPUT_EVENT_TYPE::kThumbstick && wasOpen) {
                    auto* th = static_cast<RE::ThumbstickEvent*>(e);
                    if (th->IsLeft()) {
                        auto        edge    = [&](int a_i, bool a_on, ImGuiKey a_k) {
                            if (g_stickHeld[a_i] != a_on) {
                                g_stickHeld[a_i] = a_on;
                                io.AddKeyEvent(a_k, a_on);
                            }
                        };
                        edge(0, th->yValue > 0.5f, ImGuiKey_GamepadDpadUp);
                        edge(1, th->yValue < -0.5f, ImGuiKey_GamepadDpadDown);
                        edge(2, th->xValue < -0.5f, ImGuiKey_GamepadDpadLeft);
                        edge(3, th->xValue > 0.5f, ImGuiKey_GamepadDpadRight);
                    }
                    continue;
                }
                if (e->eventType != RE::INPUT_EVENT_TYPE::kButton) {
                    continue;
                }
                auto* b = static_cast<RE::ButtonEvent*>(e);
                if (!b->IsDown() && !b->IsUp()) {
                    continue;  // ignore held-repeat
                }
                const bool          down = b->IsDown();
                const auto          dev  = b->device.get();
                const std::uint32_t code = b->GetIDCode();

                if (!wasOpen) {
                    if (down && isOpener(dev, code)) {
                        OpenFieldKit(false);
                        justOpen = true;
                    }
                    continue;
                }
                // Open: feed ImGui / handle close.
                switch (dev) {
                case RE::INPUT_DEVICE::kMouse:
                    if (code <= 4) {
                        io.AddMouseButtonEvent(static_cast<int>(code), down);
                    } else if (code == 8 && down) {
                        io.AddMouseWheelEvent(0.0f, 1.0f);
                    } else if (code == 9 && down) {
                        io.AddMouseWheelEvent(0.0f, -1.0f);
                    }
                    break;
                case RE::INPUT_DEVICE::kKeyboard:
                    if (code == 0x01 && down) {  // Esc closes
                        CloseFieldKit();
                    } else if (down && (isOpener(dev, code) || isShout(dev, code))) {
                        CloseFieldKit();  // opener OR the power/shout button toggles
                    } else if (auto k = DIKToImGuiKey(code); k != ImGuiKey_None) {
                        io.AddKeyEvent(k, down);
                    }
                    break;
                case RE::INPUT_DEVICE::kGamepad:
                    if (code == kGamepadB && down) {  // B closes
                        CloseFieldKit();
                    } else if (down && (isOpener(dev, code) || isShout(dev, code))) {
                        CloseFieldKit();  // opener OR the power/shout button toggles
                    } else if (auto k = GamepadToImGuiKey(code); k != ImGuiKey_None) {
                        io.AddKeyEvent(k, down);
                    }
                    break;
                default:
                    break;
                }
            }
            if (wasOpen || justOpen) {
                *a_events = nullptr;  // the game sees no input while the menu is open
            }
            func(a_source, a_events);
        }
        static inline REL::Relocation<decltype(thunk)> func;
        static constexpr auto                          id     = REL::RelocationID(67315, 68617);
        static constexpr auto                          offset = REL::Offset(0x7B);
    };

    template <class T>
    void write_thunk_call() {
        auto&                                 trampoline = SKSE::GetTrampoline();
        const REL::Relocation<std::uintptr_t> hook{ T::id, T::offset };
        T::func = trampoline.write_call<5>(hook.address(), T::thunk);
    }

    void Install() {
        SKSE::AllocTrampoline(64);
        write_thunk_call<D3DInitHook>();
        write_thunk_call<DXGIPresentHook>();
        write_thunk_call<InputDispatchHook>();
        spdlog::info("[menu] render + input hooks installed (kb key 0x{:X}, pad button 0x{:X})",
                     g_openHotkey.load(), g_openButtonGamepad.load());
    }

}  // namespace menuhook

// ── The Open Field Kit power (P1a). MAO is native-first: the DLL grants the
// lesser power and a cast-event sink TOGGLES the viewer — no Papyrus, no quest.
// The power is the opener (Marth's design). The gamepad-button opener is
// disabled by default (iOpenButtonGamepad=0) because on the Steam Deck the
// View button doubles as Select — binding the opener there collides. B still
// closes; a keyboard fallback stays available for non-Deck testing.
// The Field Kit opens via ALCHEMY STATION TAKEOVER (copied from MEO's proven
// enchanting-station takeover), replacing the old lesser-power opener. The
// The "Open Field Kit" lesser power opens the kit in FIELD mode away from a
// station (view essences; limited flask changes). Grant it if the player lacks
// it (retries each load, so a mid-save ESP enable still lands).
void GrantFieldKitPower() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (player && g_fieldKitSpell && !player->HasSpell(g_fieldKitSpell)) {
        player->AddSpell(g_fieldKitSpell);
        spdlog::info("[power] granted the Open Field Kit power");
    }
}

// Casting the power opens the field kit. Lesser-power casts fire a spell-cast
// event; open on the task thread.
class CastSink : public RE::BSTEventSink<RE::TESSpellCastEvent> {
public:
    static CastSink* GetSingleton() {
        static CastSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::TESSpellCastEvent* a_event,
                                          RE::BSTEventSource<RE::TESSpellCastEvent>*) override {
        if (a_event && a_event->object && a_event->object->IsPlayerRef() && g_fieldKitSpell &&
            a_event->spell == g_fieldKitSpell->GetFormID()) {
            // TOGGLE: casting the power again closes the kit (marth). DEBOUNCED
            // — the engine can dispatch more than one cast event for a single
            // press, and an undebounced toggle would open-then-close within the
            // same press and look like nothing happened.
            static std::atomic<std::uint64_t> lastCastMs{ 0 };
            const std::uint64_t               now  = NowMs();
            const std::uint64_t               prev = lastCastMs.load();
            if (now - prev < 400) {
                return RE::BSEventNotifyControl::kContinue;  // same press
            }
            lastCastMs.store(now);
            SKSE::GetTaskInterface()->AddTask([]() {
                if (g_menu.open.load()) {
                    CloseFieldKit();
                } else {
                    OpenFieldKit(false);  // field mode
                }
            });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

class MenuSink : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    static MenuSink* GetSingleton() {
        static MenuSink singleton;
        return &singleton;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (a_event && a_event->opening && a_event->menuName == RE::CraftingMenu::MENU_NAME) {
            SKSE::GetTaskInterface()->AddTask([]() {
                auto* player = RE::PlayerCharacter::GetSingleton();
                auto  furn   = player ? player->GetOccupiedFurniture() : RE::ObjectRefHandle{};
                auto  ref    = furn.get();
                auto* base   = ref ? ref->GetBaseObject() : nullptr;
                auto* f      = base ? base->As<RE::TESFurniture>() : nullptr;
                using BT     = RE::TESFurniture::WorkBenchData::BenchType;
                if (f && (f->workBenchData.benchType == BT::kAlchemy ||
                          f->workBenchData.benchType == BT::kAlchemyExperiment)) {
                    // Alchemy is replaced by the Field Kit: dismiss the vanilla
                    // crafting menu and let our menu own the station.
                    if (auto* q = RE::UIMessageQueue::GetSingleton()) {
                        q->AddMessage(RE::CraftingMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide,
                                      nullptr);
                    }
                    OpenFieldKit(true);
                    // Stand the player out of the alchemy furniture immediately.
                    // Left seated, the engine sees "occupied alchemy table + no
                    // crafting menu" and re-activates the CraftingMenu every few
                    // seconds; each ~1-frame re-open flashes the vanilla menu
                    // chrome through our overlay. Ejecting breaks that loop.
                    player->NotifyAnimationGraph("IdleForceDefaultState");
                }
            });
        } else if (a_event && !a_event->opening &&
                   a_event->menuName == RE::JournalMenu::MENU_NAME) {
            // MCM lives in the Journal (pause) menu; MCM Helper flushes settings
            // to MAO.ini on close. Re-read config + reapply perk overrides now.
            SKSE::GetTaskInterface()->AddTask([]() {
                ReadConfig();
                RecomputeCapacity("mcm");
                SyncFlaskItems();  // reflow cards: perk-debug or bExtSynthAllBuffs may have changed
            });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

// Set when LoadCallback skips a record from a NEWER MAO. SKSE does NOT
// round-trip unread co-save records, so the next save silently destroys them —
// warn the player on-screen once per load (kPostLoadGame consumes the flag).
std::atomic<bool> g_newerCoSave{ false };

// ── SKSE co-save (kSerVersion 3): POCH (pouch counters) + BLPT (discovered
// variants, v3 potion-keyed) + FLSK (slots). Loader hardened per INVARIANTS.
void SaveCallback(SKSE::SerializationInterface* a_intfc) {
    if (!a_intfc->OpenRecord(kRecPouch, kSerVersion)) {
        spdlog::error("[save] OpenRecord('POCH') failed");
        return;
    }
    const std::uint32_t pb = g_pouch.base.load(), pc = g_pouch.catalyst.load(),
                        pa = g_pouch.apex.load();
    a_intfc->WriteRecordData(pb);  // plain u32s — never serialize the atomic object
    a_intfc->WriteRecordData(pc);
    a_intfc->WriteRecordData(pa);
    spdlog::info("[save] pouch B={} C={} A={}", pb, pc, pa);

    if (a_intfc->OpenRecord(kRecBlueprints, kSerVersion)) {  // v3: discovered potion forms
        std::scoped_lock lk(g_discoveredLock);
        const std::uint32_t n = static_cast<std::uint32_t>(g_discovered.size());
        a_intfc->WriteRecordData(n);
        for (const RE::FormID pid : g_discovered) {
            a_intfc->WriteRecordData(pid);
        }
        spdlog::info("[save] {} discovered variant(s)", n);
    } else {
        spdlog::error("[save] OpenRecord('BLPT') failed");
    }

    if (a_intfc->OpenRecord(kRecFlasks, kSerVersion)) {  // v2: adds repPotion per slot
        std::scoped_lock lk(g_flasksLock);
        a_intfc->WriteRecordData(g_flaskCount);
        a_intfc->WriteRecordData(g_chargesPerFlask);
        for (const auto& f : g_flasks) {  // always all kMaxFlaskSlots slots
            a_intfc->WriteRecordData(f.blueprint);
            a_intfc->WriteRecordData(f.repPotion);
            a_intfc->WriteRecordData(f.charges);
        }
        spdlog::info("[save] flasks: {} slot(s), {} charge cap", g_flaskCount, g_chargesPerFlask);
    } else {
        spdlog::error("[save] OpenRecord('FLSK') failed");
    }
}

void LoadCallback(SKSE::SerializationInterface* a_intfc) {
    g_pouch.Reset();
    {
        std::scoped_lock lk(g_discoveredLock);
        g_discovered.clear();
    }
    std::uint32_t type = 0, version = 0, length = 0;
    // Short-read helper: every count-driven read must be verified — a truncated
    // record must bail, never fabricate state (MEO INVARIANTS: bound counts,
    // bail on short read, clamp at ingestion).
    auto readOk = [&](auto& a_val) { return a_intfc->ReadRecordData(a_val) == sizeof(a_val); };
    while (a_intfc->GetNextRecordInfo(type, version, length)) {
        if (version > kSerVersion) {
            spdlog::error("[load] a co-save record (v{}) is from a NEWER MAO — skipped; "
                          "SAVING NOW WILL DESTROY IT",
                          version);
            g_newerCoSave.store(true);
            continue;
        }
        if (type == kRecPouch) {
            std::uint32_t pb = 0, pc = 0, pa = 0;
            if (readOk(pb) && readOk(pc) && readOk(pa)) {
                // v1.0.1 note: Catalyst/Apex were GOLD-denominated before this
                // version and are now valued in small tier units, so a balance
                // earned under the old economy buys much more. Deliberately NOT
                // rescaled (marth): "I have no interest in messing with
                // peoples stored essence, they have what they have."
                g_pouch.base.store(pb);
                g_pouch.catalyst.store(pc);
                g_pouch.apex.store(pa);
            } else {
                spdlog::error("[load] POCH: short read — pouch reset");
                g_pouch.Reset();
            }
        } else if (type == kRecBlueprints) {
            std::uint32_t n = 0;
            if (!readOk(n)) {
                spdlog::error("[load] BLPT: short read on count — record dropped");
                continue;
            }
            // Bound before looping: a corrupt count would otherwise drive up to
            // 2^32 iterations. Real saves hold hundreds of variants at most.
            constexpr std::uint32_t kMaxBlueprints = 65536;
            if (n > kMaxBlueprints) {
                spdlog::error("[load] BLPT: count {} is implausible — clamped to {} "
                              "(corrupt record?)",
                              n, kMaxBlueprints);
                n = kMaxBlueprints;
            }
            std::scoped_lock lk(g_discoveredLock);
            for (std::uint32_t i = 0; i < n; ++i) {
                if (version >= 3) {  // v3: a discovered potion form
                    RE::FormID pid = 0, res = 0;
                    if (!readOk(pid)) {
                        spdlog::error("[load] BLPT: short read at entry {}/{} — rest dropped", i, n);
                        break;
                    }
                    if (pid && a_intfc->ResolveFormID(pid, res) && res) {
                        g_discovered.insert(res);
                    }
                } else {  // v1/v2 were effect-keyed — migrate to a variant
                    RE::FormID    mgef = 0, rep = 0, mRes = 0, rRes = 0;
                    std::uint32_t repValue = 0;
                    if (!readOk(mgef)) {
                        spdlog::error("[load] BLPT: short read at entry {}/{} — rest dropped", i, n);
                        break;
                    }
                    if (version >= 2) {
                        if (!readOk(rep) || !readOk(repValue)) {
                            spdlog::error("[load] BLPT: short read at entry {}/{} — rest dropped",
                                          i, n);
                            break;
                        }
                    }
                    // v2 kept the found rep potion; v1 only the effect — fall
                    // back to the load-order rep so the known effect stays usable.
                    if (rep && a_intfc->ResolveFormID(rep, rRes) && rRes) {
                        g_discovered.insert(rRes);
                    } else if (a_intfc->ResolveFormID(mgef, mRes) && mRes) {
                        if (RE::FormID r = RepPotionFor(mRes)) {
                            g_discovered.insert(r);
                        } else {
                            spdlog::warn("[load] migration: effect {:08X} has no load-order potion "
                                         "— dropped (re-discover to restore)",
                                         mRes);
                        }
                    }
                }
            }
        } else if (type == kRecFlasks) {
            std::scoped_lock lk(g_flasksLock);
            if (!readOk(g_flaskCount) || !readOk(g_chargesPerFlask)) {
                spdlog::error("[load] FLSK: short read on header — record dropped");
                g_flaskCount      = 2;  // revert baseline (RevertCallback values)
                g_chargesPerFlask = 2;
                continue;
            }
            // Clamp against a corrupt/edited record — g_flaskCount bounds hot
            // loops (FindFlaskSlot on every container event + drink); an OOB
            // value would read/write past g_flasks[kMaxFlaskSlots].
            g_flaskCount      = std::min(g_flaskCount, static_cast<std::uint32_t>(kMaxFlaskSlots));
            g_chargesPerFlask = std::clamp(g_chargesPerFlask, 1u, 99u);
            for (auto& f : g_flasks) {
                RE::FormID bpId = 0, repId = 0, bpRes = 0, repRes = 0;
                bool       ok   = readOk(bpId);
                if (ok && version >= 2) {  // v2: rep potion form per slot
                    ok = readOk(repId);
                }
                if (ok) {
                    ok = readOk(f.charges);
                }
                if (!ok) {
                    spdlog::error("[load] FLSK: short read mid-slots — rest left empty");
                    f = Flask{};
                    break;
                }
                f.blueprint = (bpId && a_intfc->ResolveFormID(bpId, bpRes)) ? bpRes : 0;
                f.repPotion = (repId && a_intfc->ResolveFormID(repId, repRes)) ? repRes : 0;
            }
        }
    }
    // A slot's currently-equipped variant must be discoverable (so reconfiguring
    // that slot can re-select it). Migrated saves can have a flask rep that the
    // BLPT migration didn't seed — backfill it here.
    std::vector<RE::FormID> flaskReps;
    {
        std::scoped_lock lk(g_flasksLock);
        for (const auto& f : g_flasks) {
            if (f.repPotion) {
                flaskReps.push_back(f.repPotion);
            }
        }
    }
    std::size_t variants = 0;
    {
        std::scoped_lock lk(g_discoveredLock);
        for (const RE::FormID id : flaskReps) {
            g_discovered.insert(id);
        }
        variants = g_discovered.size();
    }
    spdlog::info("[load] pouch B={} C={} A={}; {} discovered variant(s)", g_pouch.base.load(),
                 g_pouch.catalyst.load(), g_pouch.apex.load(), variants);
}

void RevertCallback(SKSE::SerializationInterface*) {
    g_newerCoSave.store(false);  // re-armed per load; LoadCallback may set it again
    mainthread::Clear();  // nothing posted before a load may run against the next session
    museum::Reset();
    {
        std::scoped_lock lk(g_coatingLock);  // coating clock is runtime-only
        g_coatingExpiryMs = 0;
        g_coatingPoison   = 0;
    }
    g_pouch.Reset();
    {
        std::scoped_lock lk(g_discoveredLock);
        g_discovered.clear();
    }
    {
        std::scoped_lock lk(g_flasksLock);
        g_flasks = {};
        g_flaskCount      = 2;
        g_chargesPerFlask = 2;
    }
    g_menu.open.store(false);
    spdlog::info("[revert] pouch + blueprints + flasks cleared");
}

void OnMessage(SKSE::MessagingInterface::Message* a_message) {
    switch (a_message->type) {
    case SKSE::MessagingInterface::kDataLoaded: {
        EnsureMcmDefaults();  // seed new toggles into an existing save's store before anyone reads it
        ReadConfig();
        auto* holder = RE::ScriptEventSourceHolder::GetSingleton();
        holder->AddEventSink<RE::TESContainerChangedEvent>(ContainerSink::GetSingleton());
        holder->AddEventSink<RE::TESSleepStopEvent>(SleepSink::GetSingleton());
        holder->AddEventSink<RE::TESSpellCastEvent>(CastSink::GetSingleton());  // field-kit power
        RE::UI::GetSingleton()->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::GetSingleton());
        RE::TESHarvestedEvent::GetEventSource()->AddEventSink(HarvestSink::GetSingleton());
        if (auto* dh = RE::TESDataHandler::GetSingleton()) {
            g_fieldKitSpell = dh->LookupForm<RE::SpellItem>(kFieldKitSpellID, kPluginName);
            int nf          = 0;
            for (std::uint32_t i = 0; i < g_flaskForms.size(); ++i) {
                g_flaskForms[i] =
                    dh->LookupForm<RE::AlchemyItem>(kFlaskBaseID + i, kPluginName);
                nf += g_flaskForms[i] ? 1 : 0;
                // Snapshot the baked placeholder effect for later restore.
                if (auto* f = g_flaskForms[i]; f && !f->effects.empty() && f->effects[0]) {
                    const auto& ei       = f->effects[0]->effectItem;
                    g_flaskPlaceholder[i] = { f->effects[0]->baseEffect, ei.magnitude, ei.area,
                                              ei.duration, true };
                }
            }
            spdlog::info("[flask] {}/{} flask forms resolved", nf, g_flaskForms.size());
            // Resolve MAO's own flag perks (MEO vehicle: vanilla perks are no
            // longer touched — no renames, no reads).
            int np = 0, na = 0;
            for (int i = 0; i < PK_COUNT; ++i) {
                g_perkForm[i] = dh->LookupForm<RE::BGSPerk>(kPerkDefs[i].id, kPluginName);
                if (g_perkForm[i]) {
                    ++np;
                    if (i >= PK_ALCH1 && i <= PK_ALCH5) ++na;
                }
            }
            g_capacityPerksResolved = (na > 0);
            // Tree mode: the patcher puts MAO's perks into the AVAlchemy
            // constellation (player buys them with perk points); without it,
            // RecomputeCapacity auto-grants them by skill threshold.
            //
            // MEO m51b (marth: "detect if the files are present"): NO PLUGIN-NAME
            // GATE. The old check `LookupModByName("MAO - Patch.esp")` is the
            // filename the standalone installer writes — but the Synthesis
            // PIPELINE merges every patcher's records into one plugin named after
            // the GROUP (Synthesis.esp / "<Modlist> - Synthesis.esp"), so that
            // file never exists for a Synthesis user: tree mode was DEAD for all
            // of them, the patcher HAD put the perks in the tree, and the DLL
            // auto-granted them free anyway. Whether MAO's perk is in the WINNING
            // AVAlchemy tree is the real question, and it doesn't care what the
            // output plugin is named. Ask the engine's own AV table for the
            // winning tree (NOT LookupByEditorID — ActorValueInfo doesn't store a
            // runtime editorID, so that returns null for everyone without po3
            // Tweaks; MEO ENGINE_NOTES §9).
            g_treeMode.store(false);
            if (auto* avl = RE::ActorValueList::GetSingleton()) {
                if (const auto* avAlch = avl->GetActorValue(RE::ActorValue::kAlchemy)) {
                    for (auto* p : g_perkForm) {  // any MAO perk in the tree vouches
                        if (p && TreeContainsPerk(avAlch->perkTree, p)) {
                            g_treeMode.store(true);
                            break;
                        }
                    }
                }
            }
            // Fluid Motion: detect a drink-animation mod (plugin or SKSE dll);
            // absent -> the perk disables itself (marth 2026-07-16).
            const char* animHit = nullptr;
            for (const char* pl : kDrinkAnimPlugins) {
                if (dh->LookupModByName(pl)) {
                    animHit = pl;
                    break;
                }
            }
            if (!animHit) {
                for (const char* dl : kDrinkAnimDlls) {
                    if (std::filesystem::exists(dl)) {
                        animHit = dl;
                        break;
                    }
                }
            }
            g_drinkAnimMod.store(animHit != nullptr);
            spdlog::info("[perks] Fluid Motion: {}",
                         animHit ? std::format("drink-animation mod detected ({})", animHit)
                                 : "no drink-animation mod found — perk disables itself");
            spdlog::info("[perks] resolved {}/{} MAO flag perks ({}/5 calibration ranks); "
                         "mode {}; capacity {} (0=missing -> holds co-saved)",
                         np, static_cast<int>(PK_COUNT), na,
                         g_treeMode.load() ? "TREE (perks in winning AVAlchemy tree)" : "auto-grant",
                         g_capacityPerksResolved ? "live" : "held");
        }
        spdlog::info("[power] Open Field Kit spell: {}", g_fieldKitSpell ? "found" : "MISSING (is MAO.esp enabled?)");
        LoadTierMap();  // before BuildRecipeTable — it tiers ingredients per this map
        BuildRecipeTable();
        BuildEffectPotionTable();
        LoadLadders();  // after BOTH: family recipes resolve via g_effectRecipe, and the
                        // emitted quality anchor overrides the runtime fallback
        LoadQuestGuards();  // independent of the economy tables — the journal quest guard
        mainthread::Install();  // before museum::Detect — its VM reads need the main thread
        museum::Detect();       // LoTD museum awareness (inert without LOTD 6.x)
        InstallDrinkHook();
        StartRefillTimer();
        const auto gameVersion = REL::Module::get().version();
        if (auto* console = RE::ConsoleLog::GetSingleton()) {
            console->Print("MAO native v%s loaded", kPluginVersion);
        }
        spdlog::info("kDataLoaded: MAO v{} live on runtime {}; sinks + viewer + power registered",
                     kPluginVersion, gameVersion.string());
        break;
    }
    case SKSE::MessagingInterface::kPostLoadGame:
    case SKSE::MessagingInterface::kNewGame:
        // Player exists here (after LoadCallback/Revert). Grant the power if
        // absent; retries every load, so a mid-save ESP enable still lands.
        // The museum's open displays are save state: re-read them every load, on the MAIN
        // thread via the pump (AddTask drains on a worker). On a new game the API script
        // may not be bound yet; LOTD's MCMRefresh triggers the real read.
        museum::RequestRebuild(a_message->type == SKSE::MessagingInterface::kNewGame
                                   ? "new game"
                                   : "post-load");
        SKSE::GetTaskInterface()->AddTask([]() {
            GrantFieldKitPower();
            RecomputeCapacity("load");  // authoritative capacity BEFORE we sync items,
            SyncFlaskItems();           // so a shrunk kit doesn't grant now-dead slots
            StripStaleCoatings();       // time-based coatings never cross a reload
            // Downgrade warning: skipped newer-MAO records are NOT round-tripped
            // by SKSE — saving now destroys them. Say so where the player can
            // see it, not just the log (MEO release lesson).
            if (g_newerCoSave.exchange(false)) {
                RE::DebugMessageBox(
                    "MAO: this save contains data from a NEWER version of MAO, which "
                    "this older build cannot read. That data was NOT loaded — if you "
                    "save now, it will be PERMANENTLY LOST. Update MAO before saving.");
            }
        });
        break;
    default:
        break;
    }
}

}  // namespace

SKSEPluginLoad(const SKSE::LoadInterface* a_skse) {
    SKSE::Init(a_skse);
    SetupLog();
    // The INI is re-read at kDataLoaded, but the render hooks are installed
    // here (before the renderer initializes), so seed the hotkey now.
    ReadConfig();
    menuhook::Install();

    const auto gameVersion = REL::Module::get().version();
    spdlog::info("MAO native v{} loading; runtime {}", kPluginVersion, gameVersion.string());
    if (gameVersion != REL::Version(1, 6, 1170, 0)) {
        spdlog::warn("Untested runtime {} (built against 1.6.1170)", gameVersion.string());
    }

    auto* serialization = SKSE::GetSerializationInterface();
    serialization->SetUniqueID(kSerID);
    serialization->SetSaveCallback(SaveCallback);
    serialization->SetLoadCallback(LoadCallback);
    serialization->SetRevertCallback(RevertCallback);

    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    spdlog::info("SKSEPluginLoad complete; serialization + messaging registered");
    return true;
}
