# GTNH 2.9.3 Game Data Pack — Feedback & Findings

Collected during Iteration 6 evaluation and testing of `ProductionGenerator` against `build/bin/game_data/minecraft/gtnh-2.9.3`. Intended to share with the pack designer for review.

---

## 1. Waterline Duplicate Reagent-Free Recipes & Zero-Input Catalyst Creation (`gt-waterline.json`)

**Severity:** High (allows zero-reagent shortcuts & free catalyst creation in solver/generator)

The following purified-water recipes consume **only** the previous grade of water, yet share the exact same `900 L` output, `2400t` duration, and `eut` as their reagent-consuming counterparts (likely because `waterline_success_pct` is shared rather than modeled per recipe):

- `gt-waterline-0beeeadf0c` (Grade 3)
- `gt-waterline-54a6d1e7da` (Grade 4)
- `gt-waterline-bce99e98fd` (Grade 5)
- `gt-waterline-d0606f77c7` (Grade 6)
- `gt-waterline-8d42ab2c84` (Grade 8)

**Additional issue on `gt-waterline-8d42ab2c84` (Grade 8):** outputs `2× Unaligned Quark Releasing Catalyst` + `500 L Stabilised Baryonic Matter` for **zero** catalyst input.

**Suggested fix:**
- Differentiate reagent-free vs reagent-consuming recipes via distinct success-rate / yield / duration values or remove duplicate placeholder entries if unintentional.
- Verify Grade 8 recipe inputs so `Unaligned Quark Releasing Catalyst` is not produced without an input catalyst.

---

## 2. Waterline G7 / G8 Machine `unlock_tier` Mismatch

**Severity:** Medium (causes tier-filter inconsistencies when `max_unlocked_tier` is set to `uhv` or `uev`)

- `waterline-g7` has `unlock_tier: 10` (UEV), while its recipe has `min_tier: 9` (UHV).
- `waterline-g8` has `unlock_tier: 11` (UIV), while its recipe has `min_tier: 10` (UEV).

**Suggested fix:** Align `machine.unlock_tier` and `recipe.min_tier` for both Grade 7 and Grade 8 Waterline machines/recipes.

---

## 3. Monazite / Bastnasite `digester` `unlock_tier` Mismatch

**Severity:** Low–Medium (blocks EV-tier Monazite/Bastnasite digestion recipes even though the recipe `min_tier` is EV)

- The `digester` machine has `unlock_tier: 5` (IV).
- Crushed Monazite and Crushed Bastnasite digestion recipes have `min_tier: 4` (EV).

**Suggested fix:** Double-check whether `digester` should be `unlock_tier: 4` (EV) or whether the digestion recipes should be `min_tier: 5` (IV).

---

## 4. Naquadah Direct EBF Nugget Shortcut

**Severity:** Informational (likely a real GTNH recipe; worth noting for generator eval expectations)

- `gt-blastfurnace-a48d5540df` converts `2× Naquadah Oxide Mixture Dust + N2 → 1× Naquadah Nugget` directly at IV.
- In `gtnh_naquadah_iv_strict`, this `18:1` low-yield shortcut lets the solver bypass the full Fluoroantimonic Acid Naqline (`3` active nodes, `110` built EBF/support machines, `829k EU/t`).

**Suggested action:** Confirm whether this matches intended GTNH 2.9.3 recipes. If real, no pack change is needed (and eval scenarios targeting the full Fluoroantimonic Acid Naqline can blacklist `gt-blastfurnace-a48d5540df` if desired).

---

## 5. Known Upstream In-Game GTNH 2.9.3 Loops (Documented for Completeness)

These are real upstream GTNH in-game recipes rather than pack export bugs. They are recorded here so eval assertions are not mistaken for generator regressions:

1. **Glass Dust duplication loop (`+1× Glass Dust`):**
   - `gt-alloysmelter-ce678052a1` (`2× Glass Dust → 1× Elongated Glass Tube`, `item-bartworks-bwpumpparts`)
   - `gt-macerator-88546701a1` (`1× bwpumpparts → 3× Glass Dust`)
   - Causes `gtnh_polysilicon_lv_autoraw_clean` to legitimately synthesize PolySilicon with `0` inputs / `0` Water (`unused_listed_input:fluid-water`) and shifts `gtnh_polysilicon_hv_autoraw_clean` (`tiny_nodes=5..6`).
2. **TNM `+8H` loop:** `gt-chemicalreactor-e4d40fa425` (net hydrogen surplus in upstream GTNH 2.9.3; caught by strict-mode Farkas perpetual-motion checks).
3. **Fertilizer loop:** `gt-electrolyzer-b057bdea1e` (upstream GTNH loop caught by strict-mode perpetual-motion checks).
