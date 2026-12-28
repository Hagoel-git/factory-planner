# Production Generator Over-Complication & Fractional Multiblock Analysis (Implemented)

> **Status:** **Mostly implemented** (superseded for ongoing tracking by `docs/design/generator-quality-playbook.md` Iterations 2b–4).
> - **Implemented:** Step 1 (`PTFE.fpp` baseline & PTFE eval scenarios), Step 2 (`Stage 3c` severe-tiny right-sizing & transitive Tier A/B ordering), Step 3 (`complexity_weight` on GameData v4 `Profile` + per-`Machine` override, applied to `Balanced` MILP `yWeight`, Pareto/subset retention, and Stage 3c tie-breaking without multiplying continuous Stage 1 `costMach`), and `Free (0×)` input priority (with un-priority-shifted Stage 0b `rRef` anchoring so `Abundant`/`Scarce`/`Precious` no longer cancel out on single-input factories).
> - **Still optional / unimplemented:** raising the default `simplicity_tolerance` (`5%` → `8–10%`).
>
> **Scope:** Original analysis evaluating the user-supplied suggestion prompt on generator over-complication (too many nodes, tiny `~0.001` fractional multiblocks) against `ProductionGenerator` (`src/core/graph/ProductionGenerator.h` / `.cpp`) and hand-built player baselines (`build/bin/projects/PTFE.fpp`, `Factory_18.fpp`, `Platline.fpp`).

---

## 1. Empirical Evidence: Hand-Built `PTFE.fpp` vs Current Generator Output

Measured on `minecraft/gtnh-2.9.3` via `generate_tool`:

| Build | Active Recipes | Built (Eff.) Machines | Power | Key Shape / Observations |
|---|---:|---:|---:|---|
| **`PTFE.fpp` (player hand-built, HV, `13.89 L/s` Molten PTFE)** | `11` | `11` (`1.964` eff) | `624.4 EU/t` | `1×` LV Crop Manager (Snowbell -> Cryolite), `2×` HV Electrolyzer, `2×` MV/HV single-block Chemical Reactor (`Chloroform Cell`, `HCl Cell`) + `3×` passive Fluid Tank (`fluid-tank`, fluid↔cell canning), `3×` HV **Large Chemical Reactor** (`HF`, `Methane`, `PTFE`). Inputs: `O2 64.3 L/s`, `Water 16.4 L/s`, `Carbon 0.0185/s`. |
| **Generator `Balanced` (Auto-Raw HV, no magic/bees, `13.89 L/s` PTFE)** | `24` | `24` (`0.489` eff) | — | **`8×` Large Chemical Reactor (`0.0004..0.056`)**, **`4×` Oil Cracker (`0.001..0.017`)**, **`5×` Distillation Tower (`0.003..0.017`)**, `1×` Industrial Farm (`0.087`), `1×` Large Steel Boiler (`0.0004`), `4×` Electrolyzer, `1×` Fluid Extractor. **19 multiblocks running at `< 6%` utilization** (`0.02` eff avg!). `milp=FEASIBLE_TIME_LIMIT`, `overhead=4.82%` (pinned against the `5%` simplicity ceiling). |
| **Generator `Balanced` (`gtnh_hog_strict_oilberry_ev`, Strict EV, `1000 L/s` HOG)** | `26` | `33` (`11.686` eff) | — | **`13×` Large Chemical Reactor at `0.0004..0.0187`**, plus `0.0057` Large Steel Boiler and `0.0469` Distillation Tower. |

### Key Takeaway from `PTFE.fpp`
The player did **not** avoid multiblocks blindly: `PTFE.fpp` uses **3 Large Chemical Reactors** where LCR avoids messy multi-fluid cell loops (`HF`, `Methane`, `PTFE`), while using **single-block Chemical Reactors + passive Fluid Tanks (`fluid-tank`)** for `Chloroform` and `HCl`, and taking cheap direct inputs (`Carbon Dust`, `Water`, `Oxygen`) rather than building **19 fractional multiblocks** (`4` Oil Crackers + `5` Distillation Towers + `8` LCRs + `1` Industrial Farm) to squeeze `0.02/s` Carbon out of `3.87 L/s` Medium Oil.

---

## 2. Critical Fact-Check of the Suggestion Prompt

Several claims in the generated suggestion prompt are accurate; others are **factually wrong** against the current codebase or **actively harmful** if implemented as written.

### Claims That Are Accurate (Real Root Causes)
1. **Fractional multiblock blind spot in Stage 1 LP and Stage 3b MILP:**
   - Stage 1 LP (`costMach.x[k] = craft_time_s * candScale[k]`) prices every machine strictly linearly by fractional utilization. A `0.001` Large Chemical Reactor or `0.003` Distillation Tower costs `~0.001` machines — effectively zero — so Stage 1 freely adds 15+ tiny multiblocks to shave a few percent of raw input or power.
   - Stage 3b MILP (`Balanced`) currently uses **fractional** `eff_machines` (`mx[k]`) plus a **flat** node penalty `yWeight = lambda` (`4.0`) that treats a 100-block Distillation Tower, an Industrial Farm, a Large Chemical Reactor, a single-block LV Chemical Reactor, and a zero-power passive `fluid-tank` identically. Under flat `yWeight = 4.0`, `1× LCR` (cost `4.0`) always beats `1× single-block CR + 2× Fluid Tank` (cost `12.0`).
2. **Power term reinforces multiblock preference at tiny scales:**
   - While `costPower` delivered huge wins on Platline/PBI/RPP/HOG (`-44%` to `-91%` EU/t by killing gratuitous EV/IV overclocking), GTNH multiblocks have parallel/perfect-overclock EU discounts. At `0.001` utilization, an LCR draws marginally fewer EU/t than a singleblock (`0.12 EU/t` vs `3.0 EU/t`), so `costPower` also nudges Stage 1 and Stage 3c toward multiblocks.
3. **`simplicity_tolerance = 5%` caps MILP simplification on small-scale lines:**
   - On `GEN PTFE`, `primary_overhead_pct = 4.82%` (right against the `5%` budget wall) and `milp_status = FEASIBLE_TIME_LIMIT`. MILP cannot trade slightly more raw/power slack to collapse 15 fractional multiblocks into a 10-node line if doing so exceeds `5%` of Stage 1's raw-dominated objective.

### Claims / Proposals That Are Inaccurate or Dangerous (Do NOT Accept As Written)
1. **Proposal B ("Turn the per-node fixed cost on by default in Balanced mode, so it works without `--milp-node-weight`") — FALSE:**
   - Per-node fixed cost is **already ON by default** in `Balanced` (`ProductionGenerator.h`: `enable_milp = true`, `kDefaultMilpNodeWeight = 4.0`, `kDefaultSimplicityTolerance = 0.05`).
   - `--milp-node-weight` only helped slightly because (a) `tau = 5%` hard-caps how much primary cost MILP can spend to drop nodes, (b) `yWeight` is flat across multiblocks vs singleblocks vs passive tanks, and (c) MILP hit `FEASIBLE_TIME_LIMIT` on PTFE.
2. **Proposal D part 2 ("Consider a small default simplicity tolerance ~5%") — ALREADY IMPLEMENTED:**
   - Default `simplicity_tolerance` is already `0.05` (`5%`).
3. **Root Cause 6 ("Widening `balancedMachAlpha` clamp from `[1e-6, 100]` to `[1e-12, 1e6]` may play a part") — RED HERRING:**
   - The wider clamp was needed only for `10G EU/t` Naqfuel Mk 4–6 where `rRef / mStar ~ 1e-10`. On PTFE and HOG, `balancedMachAlpha` lies around `0.02..2.0`, completely inside `[1e-6, 100]`, so the clamp change had **zero** effect on PTFE or HOG.
4. **Proposal C ("Unlimited inputs get a near-zero raw weight 0.02×") — BROKEN / HIGH-RISK REGRESSION:**
   - In **Auto-Raw mode**, *every* natural raw resource in the pack defaults to `unlimited = true`. Multiplying all of them by `0.02×` is either cancelled out by Stage 0b's `rRef / mStar` ratio normalization or destroys the `0.02×` separation between ambient `raw: true` fluids (Water, Air) and scarce ores (Platinum, Monazite).
   - In **Strict mode**, *every* un-capped user-listed input defaults to `unlimited = true` (including Platline's `Platinum Metallic Powder` and HOG's `Oil Berry`). Giving all unlimited listed inputs `0.02×` breaks Platline Platinum recycling (`0.196/s -> 1.26/s`, failing `max_input_rates <= 0.25/s`), violates Playbook Axis 1, and erases the Water (`0.3×`) vs primary-feedstock (`1.0×`) parity calibrated in Iteration 1.
   - Users who want a specific feedstock treated as near-free already have the inline `Abundant (0.1×)` priority pill; if a "Free (`0.02×`)" tier is ever wanted, it must be an **explicit opt-in priority level**, never automatic for all `unlimited` inputs.
5. **Proposal A pitfall (`costMach.x[k] *= weight` in Stage 1 LP + per-machine manual weights):**
   - Multiplying continuous Stage 1 `costMach` by `8` still leaves a `0.001` LCR at `0.008` (near zero) while **penalizing genuine high-throughput multiblocks** (at `2.0` LCRs, `costMach` becomes `16.0`, encouraging `10` singleblocks over `2` LCRs — the opposite of what players want at high throughput!). The penalty belongs primarily on **discrete node/built-machine fixed setup cost (`y_k`)**, not linear throughput.
   - Requiring pack authors to hand-annotate `generator_weight` on hundreds of individual machines conflicts with Playbook Principle 5 (*"No subjective pack-author weight spam"*). If added to GameData v4, it should be **optional on `Profile` (inherited via `extends`) with per-`Machine` override** so a pack author annotates ~4–6 base profiles (e.g. `gt_multiblock`, `gt_singleblock`, `gt_tank`/passive) instead of 300+ machines.
   - Even with weighted `y_k` in MILP, **two-stage MILP narrowing (`selectNarrowedMilpSubset`)** currently only includes `topKDirect = 3, topKMultiStep = 1` alternatives around the LP incumbent. If Stage 1 LP picks a 1-recipe fluid-only LCR, a 3-node `Fluid Tank -> Singleblock CR -> Fluid Tank` cell-loop alternative will often **not even enter the MILP subset** unless narrowing explicitly considers multi-hop container/singleblock swaps or Stage 3c/post-MILP handles them!
6. **Guardrail doc target mismatch:**
   - The prompt asks to update `docs/solver.md` for this scoring change. `docs/solver.md` documents `FactorySolver` (the deterministic canvas LP), **not** `ProductionGenerator`. Generator scoring/schema changes should be documented in `docs/design/generator-quality-playbook.md` (and `docs/design/gamedata-v4-spec.md` + `docs/design/gamedata-tool.md` if adding a schema field).

---

## 3. Recommended Direction for Future Iteration (Post-Iteration 2)

If/when we tackle over-complication and fractional multiblocks in a dedicated iteration, follow the playbook's closed eval loop (`--eval --baseline` + `--fuzz` + pack-free synthetic CTests) and investigate these **in order of impact vs risk**:

### Step 1: Add PTFE & HOG Complexity Baselines to the Eval Suite First
- Add `PTFE.fpp` to Section 5 of `docs/design/generator-quality-playbook.md` (`11` active, `11` built, `1.964` eff, `624.4 EU/t`).
- Add curated PTFE scenarios (HV Auto-Raw no-magic/bees, HV Strict matching `PTFE.fpp` inputs `[Water, O2, Carbon]` + Snowbell/Cryolite) to `docs/benchmarks/generator_eval_suite.json`, alongside `gtnh_hog_strict_oilberry_ev`, tracking `active_recipes`, `total_built_machines`, and `tiny_nodes_lt_1e3` (and only adding `max_nodes` / `max_built` caps once empirically calibrated).

### Step 2: Engine-Only Fixes First (Zero Schema / Pack Churn)
Before introducing any new GameData v4 schema field, measure how much pure engine improvements recover:
1. **Fix `FEASIBLE_TIME_LIMIT` & MILP Objective in `Balanced`:**
   - Diagnose why `GEN PTFE` hit `FEASIBLE_TIME_LIMIT` in SCIP (1.5 s) and why `selectNarrowedMilpSubset` misses simpler chains.
   - Test incorporating **discrete built-machine awareness** (or a soft fixed-setup term per distinct multiblock/active node) alongside `eff_machines` in Balanced MILP: currently `19` nodes at `0.02` eff sum to `0.38` eff machines, masking `19` real built structures.
2. **Avoid Free-Loop / Tiny-Saving Sprawl Without Breaking Platline:**
   - Notice why `GEN PTFE` built 19 multiblocks to avoid `0.02/s` Carbon Dust: `Carbon Dust` was **not** a natural raw (`in=[]`), so Stage 1 had to synthesize Carbon from Oil, and the `balancedMachAlpha = 0.025` weight was too tiny to discourage a 15-node multi-cracker/DT detour over a 2-node Charcoal/Wood or Snowbell route.
   - Experiment with:
     - Modestly calibrating `balancedMachAlpha` (`0.025 -> 0.05..0.08`, paired proportionally with `balancedPowerAlpha` so EV/IV overclocking does **not** regress on Platline/PBI/RPP/HOG!), and/or
     - **Adaptive / higher default `simplicity_tolerance`** (e.g. `8%–10%` instead of `5%`, or an additive minimum budget floor for tiny-rate lines) so MILP has enough slack to prune `0.001`-utilization side loops without abandoning real high-value recycling like Platline (`84%` raw savings, far above `10%`!).
3. **Stage 3c Right-Sizing Utilization vs Marginal Power Tradeoff:**
   - Currently Stage 3c (`enforceMetricCap`) refuses to downsize a `0.001`-utilization mega-machine (e.g. `0.0004` LCR, `8e-9` Godforge) to a singleblock (`0.02` Electric Chemical Reactor, `1e-4` Electric Furnace) if the singleblock uses `0.5 EU/t` instead of `0.05 EU/t` (even when `0.5 EU/t` is `< 0.1%` of total factory power!).
   - Allowing Stage 3c to downsize under-utilized machines (`curMach < 0.25`) whenever the absolute power delta is negligible relative to total factory power (e.g. `< 0.5%` of total factory power) immediately fixes 1-to-1 compatible-machine downsizing (e.g. `mega-chemical-reactor -> electric-chemical-reactor`, `godforge-smelting -> electric-furnace`) with zero schema changes!

### Step 3: Optional Profile-Inheritable Build Complexity Weight (Only If Step 2 Isn't Enough)
If engine-only tuning still cannot beat `1× LCR` vs `1× Singleblock CR + 2× Fluid Tank` (because fluid↔cell canning inherently adds 2 extra nodes):
1. **Schema design (GameData v4, minimal author burden):**
   - Add an optional positive number `complexity_weight` (or `generator_weight`, default `1.0`) on **`Profile` (inherited via `extends`)** with optional per-`Machine` override (validated in `GameDataLoader`, `gamedata_tool validate` / `guide`, and `docs/design/gamedata-v4-spec.md`).
   - Example GTNH profile defaults (only ~4 profile edits in `factory-planner-packs`, not 300+ machines):
     - Passive zero-power adapters (`fluid-tank` / canning): `0.25`
     - Standard single-block machines (`gt_singleblock`): `1.0`
     - Standard multiblocks (`gt_multiblock`, LCR, EBF, DT, Oil Cracker): `4.0–6.0`
     - Endgame mega-multiblocks (`mega-*`, `godforge-*`): `8.0–12.0`
2. **Where to apply the weight (MILP fixed cost, NOT linear `costMach`):**
   - Apply `complexity_weight` to **MILP per-node fixed cost** (`yWeight = lambda * complexity_weight`) and **Stage 3c tie-breaking** (prefer lower `complexity_weight` when both fit in `<= 1` built machine and power delta is negligible).
   - **Do NOT multiply continuous `costMach` by `complexity_weight`** in Stage 1 LP (or cap any LP multiplier tightly near `1.0`), so high-throughput factories that genuinely need `>= 1` multiblock still prefer `1× LCR` over `8× single-block CR`.
   - Ensure `selectNarrowedMilpSubset` preserves singleblock+container-loop alternatives (e.g. up to 3-hop cell-canning chains for LCR-active recipes) so MILP can actually see and pick `Singleblock CR + Fluid Tanks` when `1× LCR (weight 6)` > `1× CR (1) + 2× Tank (0.25) = 1.5`.
   - Also check `GeneratorInputPriority`: optionally add an explicit **`Free (0.02×)`** (or `Trivial`) level alongside `Abundant (0.1×)` / `Normal (1×)` / `Scarce (5×)` / `Precious (25×)` for players who want a specific input treated as completely free without breaking Strict/Auto-Raw defaults.

---

## 4. Open Questions to Resolve Before Implementing
1. **What should `Balanced` target on `PTFE.fpp` inputs vs Auto-Raw?** In Auto-Raw HV (`no magic/bees`), `Carbon Dust` is not natural raw so any HV factory must derive Carbon from Oil or Wood (`Pyrolyse Oven` / `Coke Oven` -> `Charcoal`). Should Auto-Raw PTFE use Wood->Charcoal->Carbon + Cryolite (~10–12 nodes) instead of 4 Oil Crackers + 5 DTs?
2. **Is `fluid-tank` canning worth exposing to MILP multi-step narrowing?** On `PTFE.fpp`, `2× CR + 3× Fluid Tank` is 5 nodes for 2 reactions; some players prefer 1 LCR over cell plumbing even at `0.05` utilization, while others prefer singleblocks in HV before building extra LCRs. A profile-level `complexity_weight` (plus an optional UI simplicity slider / preset) lets that tradeoff stay transparent and tunable rather than hardcoded.
3. **Should `simplicity_tolerance` default move from `5%` to `8%–10%`?** Needs a full 63-scenario `--eval --baseline` sweep to confirm Platline, PBI, HOG, RPP, Satisfactory, Factorio, and Mindustry stay strictly positive with zero raw-efficiency regressions.
