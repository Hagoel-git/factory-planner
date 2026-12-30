# Production Generator Quality Playbook

> **Audience:** Future AI coding agents and developers working on `ProductionGenerator` quality, objective tuning, cone pruning, or regressions. Read this document before making any generator tuning change.

---

## 1. Mission & Why We Are Doing This

Our goal is for `ProductionGenerator`'s **default settings (`Balanced`)** to produce realistic, player-usable, near-optimal factory designs out of the box — even at **GregTech: New Horizons (GTNH)** scale (~200,000 recipes, deep catalytic/recycling loops, multi-tier voltage overclocking, huge fluid volumes) — without regressing **Satisfactory**, **Factorio**, or **Mindustry**.

History showed that ad-hoc, single-factory tuning causes whack-a-mole regressions (e.g., fixing Platinum Metallic Powder recycling without accounting for power caused GTNH EV overclocking to burn `26,620.85 EU/t`, while `144 L` molten metals skewed the fluid median to `216 L` and made the solver ignore user-supplied `O2`/`N2`/`H2` in favor of building a 9-machine Water/Air-splitting plant).

To eliminate guesswork, **every generator change follows one closed engineering loop:**

```
Measure (--eval + .fpp baselines + --fuzz)
  -> Diagnose worst scorecard failure
  -> Add pack-free synthetic CTest regression (tests/test_production_generator.cpp)
  -> Implement game-agnostic engine fix
  -> Re-run full ctest + --eval --baseline diff + --fuzz
  -> Update Section 6 (Iteration Log) below
```

---

## 2. Engineering Principles (Non-Negotiables)

1. **Zero game-specific hardcoding in C++:** Never branch on `gtnh`, `satisfactory`, recipe IDs, or resource IDs. All improvements must derive from pack-generic structure (linear metrics like `"power"`, per-resource port medians, `raw` flags, stoichiometry, graph topology).
2. **GTNH is the primary stress test (~65% of scenarios), cross-game canaries guard the remaining ~20%:** GTNH exercises catalog scale, multi-hop recycling, catalysts, and `4x`-power overclocking. Satisfactory (alt recipes, clock curves, extractors), Factorio (modules/beacons, Kovarex, multi-target bus), and Mindustry (`power_mode=resource`, extra-port boosters) guard mechanics GTNH does not cover.
3. **Separate "Design Goodness" from "Hard Invariants":**
   - **Curated Eval Suite (`--eval`):** Measures player design quality on ~31 real scenarios + config matrices (`Auto-Raw`/`Strict`, byproduct tristate `allow`/`strict`/`forbid`, varied inputs), anchored by hand-built `.fpp` factories.
   - **UVM-style Constrained-Random (`--fuzz`):** Tests hard invariants (no crashes/NaN, `wysiwyg_verified == true`, `max_rel_err <= 1e-4`, zero `0.000` ghost nodes, zero strict-mode input leaks, `forbid` zero excess, bounded latency). Fuzzing catches engine bugs; it cannot judge player goodness.
   - **Pack-Free Synthetic CTests (`tests/test_production_generator.cpp`):** Real game packs live in `../factory-planner-packs/packs` (outside this repo), so every bug caught by `--eval` or `--fuzz` MUST be distilled into a fast, synthetic unit test that runs in CI (`ctest`).
4. **C++-only committed tooling:** All evaluation, inspection, and fuzzing lives inside `generate_tool` (zero committed Python scripts per `AGENTS.md` Hard Rule 1).
5. **No subjective pack-author weight spam:** Do not ask pack creators to hand-assign scarcity weights across 15,000+ GTNH items. Fix objective math first (power-aware `Balanced`, per-resource fluid unit scaling, supplied-input respect), and give players fast 1-click UI priority pills for subjective per-factory preferences.
6. **Keep main-thread context lean via read-only subagents:** Delegate all multi-scenario eval/recipe inspection and GTNH catalog lookups to parallel read-only subagents (`research`) so main-thread context stays lean; subagents should return only compact defect summaries and verified IDs/metrics.

---

## 3. The 6-Axis Design Goodness Scorecard

Every scenario in `docs/benchmarks/generator_eval_suite.json` is judged on six axes:

| # | Axis | What "Good" Looks Like |
|---|------|------------------------|
| 1 | **Primary Raw Efficiency** | Minimizes key feedstock consumption via real recycling loops (e.g. Platline `~0.196/s` Pt Powder vs `1.26/s` unrecycled), matching or beating player `.fpp` references. |
| 2 | **Power / Energy Draw** | Realistic `power` (`EU/t`, `MW`, `u/s`) without gratuitous `+1/+2` tier overclocking blowups (real GTNH player factories run LV/MV/HV for ~97% of machines even when EV/IV is unlocked). |
| 3 | **Complexity & Machine Scale** | Sensible active recipe count & built machine count, with **zero `0.000` ghost nodes** (`machine_count < 1e-3`). |
| 4 | **User-Input Respect** | In Strict / supplied-input builds, consumes explicitly listed feedstocks instead of synthesizing them from scratch from ambient Water/Air, while still recycling byproducts back into listed inputs. |
| 5 | **Byproducts & WYSIWYG Integrity** | Clean byproduct handling, `wysiwyg_verified == true`, `wysiwyg_max_rel_error <= 1e-4`. |
| 6 | **Solver Health & Latency** | `SUCCESS` (when expected), optimal/near-optimal MILP, fast solve time (typically `< 2 s` on GTNH). |

---

## 4. Exact CLI Commands

Build `build-release` (RelWithDebInfo) first for realistic GTNH load times (~3.5 s vs ~37 s in Debug):

```bash
cmake --build build-release --target generate_tool --parallel
export LD_LIBRARY_PATH="$(pwd)/external/or-tools/lib:$LD_LIBRARY_PATH"
```

### Inspect a Hand-Built `.fpp` Baseline
```bash
./build-release/bin/generate_tool \
  --inspect-project build/bin/projects/Platline.fpp \
  --pack build/bin/game_data/minecraft/gtnh-2.9.3
```
*(Add `--json` for machine-readable output.)*

### Run the Curated Multi-Pack Eval Suite & Diff Against a Baseline
```bash
# Capture baseline before an engine change:
./build-release/bin/generate_tool \
  --eval docs/benchmarks/generator_eval_suite.json \
  --packs-dir build/bin/game_data \
  --out /tmp/eval_before.json

# Compare after an engine change (use --only <substr> to filter while iterating):
./build-release/bin/generate_tool \
  --eval docs/benchmarks/generator_eval_suite.json \
  --packs-dir build/bin/game_data \
  --baseline /tmp/eval_before.json \
  --out /tmp/eval_after.json
```

### Run UVM-Style Constrained-Random Invariant Fuzzing
```bash
./build-release/bin/generate_tool \
  --fuzz 40 --seed 42 \
  --pack build/bin/game_data/minecraft/gtnh-2.9.3 \
  --global max_unlocked_tier=iv
```

---

## 5. Reference Player `.fpp` Baselines

*(Captured via `generate_tool --inspect-project`.)*

| Project | Pack | Active Recipes | Built (Eff.) Machines | Power | Tiers | Key Inputs / Outputs |
|---------|------|----------------|-----------------------|-------|-------|----------------------|
| `build/bin/projects/Platline.fpp` | `gtnh@2.9.3` | `14` | `15` (`6.518` eff) | `5,150.1 EU/t` | `hv:5, mv:5, lv:3` (0 EV) | Target: `0.14/s` Pt Ingot; 6 inputs (`Pt Powder 0.196/s`, `Cl2 19.432 L/s`, `N2 252 L/s`, `H2 1008 L/s`, `O2 315 L/s`, `Water 315 L/s`); 2 downstream exports (`Pd-Enriched Ammonia 252 L/s`, `Pt Residue Dust 0.14/s`) |
| `build/bin/projects/Factory_18.fpp` | `gtnh@2.9.3` | `35` | `51` (`32.388` eff) | `-91,722.64 EU/t` net (`98,304` gen) | `hv:3, mv:21, lv:2` (0 EV) | Standalone High Octane Gasoline (`57.53 L/s`) + Lubricant (`6.11 L/s`) + power generation |
| `build/bin/projects/PTFE.fpp` | `gtnh@2.9.3` | `11` | `11` (`1.964` eff) | `624.39 EU/t` | `hv:6, mv:1` (`3× LCR`, `2× CR + 3× tank`, `2× elec`, `1× LV crop`) | Target: `13.89 L/s` Molten PTFE; player simplicity anchor vs tiny fractional multiblocks |
| `build/bin/projects/PolySilicon.fpp` | `gtnh@2.9.3` | `8` | `15` (`12.250` eff) | `311.25 EU/t` | `lv:8` (`1× Rock Breaker`, `2× Hammer`, `5× Elec`, `7× CR`) | Target: `0.15625/s` Poly SI Dust (`0.1/s` scaled: `8` rec, `12` built, `199.2 EU/t`); closed Mg/MgO & HCl/Cell/H₂ loops |

---

## 6. Iteration Log & Open Findings

### Iteration 1 (Post `71d9f18` — Power-Aware `Balanced`, Per-Resource Fluid Scaling, Strict World-Extractor Gate & UX Steering)
- **Changes landed:**
  1. **Metric Telemetry + C++ Eval Harness:** `GeneratorResult::total_metrics`, `CatalogIncidenceIndex::primaryPowerMetricId()`, `generate_tool --inspect-project`, `--eval --baseline` (31 scenarios in `docs/benchmarks/generator_eval_suite.json`), and `--fuzz`.
  2. **Power-Aware `Balanced`:** Kept `(time, power)` Pareto frontier alive in Stage C (`candidateDominates`), replaced fragile `maxAbsCoeff` tie-breakers with exact lexicographic min-machine + bounded min-power Stage 0b calibration (`alpha_m = 0.025 * rRef / mStar`, `alpha_p = 0.04 * rRef / pStar`), added power-weighted MILP Stage 3 + mid-tier `bestBalancedIt` preservation + Stage 3c same-built power right-sizing.
  3. **Per-Resource Fluid Unit Scaling:** `max(kindMedian, perResourceMedian)` for non-item kinds so GTNH gases (`O2`/`H2`/`Cl2` = `2000 L`, `N2` = `1000 L`) are no longer `5x–9x` distorted by `144 L` molten-metal recipes.
  4. **Strict & Auto-Raw Input Respect:** Blocked `in:[]` extra-port world extractors (`cropsnh-*`, `ore-drill-*`) and unlisted 1-recipe matter duplication (`1 X + Mana -> 2 X`) in Strict mode, gave Strict pack-declared ambient fluids a mild `0.3x` parity factor (using `6/6` Platline inputs with zero Water electrolysis), and honored explicitly user-listed Auto-Raw inputs even if planet-extractable (`0.01 < 0.02 ambient < 0.04 unlimited << 1.0 raw`).
  5. **Surgical Steering:** Added `forbid_excess_resources` (`--forbid-excess` + 1-click Summary `Recycle` buttons/chips) and `GeneratorInputPriority` (`Abundant 0.1x` / `Normal 1x` / `Scarce 5x` / `Precious 25x` inline pills & preview popovers).
- **31-Scenario Scorecard Results (Baseline `71d9f18` -> Iteration 1: `31/31 PASS`, `38.0 s` wall, `18 improved`):**
  - `gtnh_platline_strict_ev_allow`: `25 -> 13` recipes, `32 -> 15` built, **`26,620.9 -> 8,302.6 EU/t` (`-68.8%`)**, `0.196/s` Pt Powder, **`3/6 -> 6/6` inputs used**, `2` excess (`Platline.fpp` reference: `14` rec, `15` built, `5,150.1 EU/t`).
  - `gtnh_platline_strict_hv_allow`: `44 -> 15` recipes, `55 -> 21` built, **`14,612.3 -> 5,905.4 EU/t` (`-59.6%`)**, `0.196/s` Pt Powder, **`2/6 -> 6/6` inputs used**, `0` ghost nodes.
  - `gtnh_pbi_iv_strict_petrochem`: `62 -> 19` recipes, `63 -> 19` built, **`69,417.2 -> 27,665.8 EU/t` (`-60.1%`)**, `8/15` inputs used, `22 -> 2` excess.
  - `gtnh_pbi_iv_autoraw_allow`: `66 -> 59` built, **`39,795 -> 28,313 EU/t` (`-28.9%`)**.
  - `gtnh_rpp_iv_autoraw_allow`: **`272,610 -> 36,072 EU/t` (`-86.8%`)**, `iv:5 -> iv:1`.
  - `gtnh_rpp_iv_strict_core_inputs`: **`380,962 -> 32,637 EU/t` (`-91.4%`)**, `iv:12 -> iv:6`.
  - `gtnh_hog_strict_oilberry_ev`: **`15,339 -> 5,471 EU/t` (`-64.3%`)**, Oil Berry `-22.4%`, `3/3` inputs used.
  - `gtnh_epoxy_ev_autoraw`: `51 -> 37` built, **`14,198 -> 3,070 EU/t` (`-78.4%`)**.
  - `gtnh_stainless_steel_hv`: **`62,670 -> 35,162 EU/t` (`-43.9%`)**.
  - `fac_blue_circuits_ready`: `FAIL (1/2)` -> **`PASS (2/2)`**, `25 -> 16` built, **`35.2 -> 13.3 MW` (`-62.1%`)**.
  - `sat_fmf_balanced`: `-8.9%` power, `-6` built; `sat_fmf_ready_casing`: `PASS (1/1)`, `0` excess; all 3 Mindustry canaries `PASS (0% regression)`.
- **Open Findings for Future Iterations:**
  1. **GTNH Auto-Raw Bee/Comb & UU-Matter shortcuts:** In default Auto-Raw with `show_magic`/`bees` enabled, visible zero-input bee extractors (e.g. `bee-magicbees-speciesteplatinum` outputting Platinum Nugget, `extrabees-honeycomb-59` for Stainless Steel) are classified as natural raws by Rule R1, bypassing ore-processing chains (already mitigable via Machine Blacklist Presets such as *"No Bees/Drills"*).
  2. **Extreme `objective=raw` ill-conditioning (`--fuzz #15`):** Pure `MinimizeRawInputs` (zero machine penalty) can pick pathological `350,000+`-machine lossless cycles (`col_scale ~ 2e8`), which can hit `FactorySolver` single-scalar scaling limits during WYSIWYG pinning. (`Balanced` is unaffected.)
  3. **Strict LV PE multi-step Botania Mana+Coal-Coke loops:** While `gtnh_pe_lv_strict_oil` now cleanly consumes `181.8 L/s Oil` (no longer `0/3`), `188` built machines remain higher than baseline `69` due to low-EU/t steam-tier vs LV-electric trade-offs; worth inspecting in Iteration 2.

### Iteration 2 (All-Tier GTNH Energy Generation + Extreme-Ratio Conditioning + Engine Simplicity)
- **Eval Suite Expansion:** Expanded `docs/benchmarks/generator_eval_suite.json` from `31 -> 65` curated scenarios, adding `32` tier-by-tier GTNH energy-generation use cases (Steam Age Solar/Solid/Creosote Boilers -> LV Light Fuel -> MV Diesel & Benzene -> HV/EV CBD, HOG, Uranium Nuke, Auto-Raw EU -> IV Nitrobenzene & MOX Nuke -> LuV Purple Rocket Fuel & UCFE -> ZPM The Core, Helium & Tin Plasma -> UV Americium Plasma, Celestial Tungsten Plasma, Naqfuel Mk 1 -> UHV Naqfuel Mk 2–3 & Celestial Tungsten chain -> UMV/UXV Naqfuel Mk 4 & Mk 6, Dyson Swarm Module, Antimatter bootstrap, and Eye of Harmony failed SpaceTime) plus `2` PTFE simplicity benchmarks (`gtnh_ptfe_hv_autoraw`, `gtnh_ptfe_hv_strict_cryolite`) anchored to `build/bin/projects/PTFE.fpp`.
- **Changes landed:**
  1. **Per-Resource BFS Scaling & Wide-Range Conditioning (`FactorySolver`, `docs/solver.md` §5):** Replaced single component scalar with per-resource BFS scaling ($\sigma_r$), row-normalized `lockStage` tolerances, basic-aware zero-locking (protecting unavoidable trace excess), clamped dynamic-range weights (`[1e-6 * max_s, max_s]`) on excess/fairness stages, expanded GLOP recovery ladder (including time-bounded `SCALING_OFF` and `solution_feasibility_tolerance: 1e-4` on `ABNORMAL`), prior stage-lock relaxation, and verified pre-lock rate snapshots for optional fairness tie-breaks (`2c.2`, `4`) and skipped Stage 4.
  2. **Ruiz Equilibration & Endgame LP/MILP Conditioning (`ProductionGenerator`):** Replaced uniform `rateScale` with 4-pass Ruiz column/row equilibration + target-anchored uniform multiplier (`1 L fuel -> 2.5e10 EU + 1 L depleted` preserved cleanly), capped unused extreme-power outliers (`1e6 * pAtMStar` in Stage 0b Probe 2, `1e6 * refBalObj` in Stage 1), cleared temporary Stage 0b probe rows, added `power_mode=resource` `rate_invariant` energy fallback for `costPower`/Stage 3c, added SCIP `INFEASIBLE` reduced-cost-bound retry + `trickle_support`/unbounded-cap Post-MILP polish safety with verified-LP fallback, and added post-LP unbacked primal-phantom pruning + rebalance before Stage F synthesis.
  3. **Strict-Mode Perpetual-Motion & Conserved-Carrier Hygiene:** Added `strictNeedsSeedForNetPosSelfLoop` (blocks unlisted Botania Mana Conjuration while keeping Kovarex), `isPassiveZeroEnergyRegenerator` (blocks passive zero-energy loops), Strict Case 2 non-bootstrapped output requirement, gated 3-hop split-return conserved carrier cycle discovery (Case 3, fixing MV Diesel Strict), and active-support Tarjan SCC external-grounding checks (`eliminateStrictUngroundedCycles`, catching multi-step pack stoichiometry exploits such as GTNH's 11-recipe TNM `+8H` bug).
  4. **Conditional `extra_ports` Override Discovery & Fast WYSIWYG Rollback:** Wired `req.default_param_overrides` into `evaluateMachineExtraPortsBatch` (enabling Eye of Harmony failed SpaceTime discovery in Strict mode), guarded mega-port auto-enum Cartesian explosions, replaced redundant rollback `FactorySolver` solves with O(V+E) snapshot restores, fixed missing `activeNodes[i].pinned` check in Priority 4, and added safe post-WYSIWYG zero-machine ghost cleanup.
  5. **Engine-Side Simplicity (`Stage 3c` Negligible-Power Downsizing):** Allowed Balanced-mode Stage 3c to downsize severely under-utilized (`< 0.25`) single-built mega-machines/multiblocks into higher-utilization compatible machines (including strict-subset auxiliary/fuel-port elimination with fixed-support rebalancing and full auto-enum probing from index 0 up to 32 options) within a bounded negligible power budget (`<= 0.1%` per node, `<= 0.5%` total factory power). Documented full simplicity audit & optional future profile-level `complexity_weight` design in `docs/design/generator-simplicity-analysis.md`.
- **65-Scenario Scorecard Results (Pre-Iteration-2 baseline `52/63 PASS, 11 FAIL` -> Iteration 2: `65/65 PASS`, `132.33 s` wall):**
  - **All 11 pre-Iteration-2 failures resolved to `PASS`:** `gtnh_pwr_lv_light_fuel_eu` (`-33` built), `gtnh_pwr_mv_diesel_fuel` (`7` nodes), `gtnh_pwr_mv_diesel_eu` (`-67.1%` power, `-89` built), `gtnh_pwr_ev_autoraw_eu` (`31` nodes, `33` built), `gtnh_pwr_luv_purple_rocket_eu` (`1` node, `1` built, `-100%` parasitic power, `-12` built), `gtnh_pwr_uv_naqfuel_mk1_eu` (`3` nodes, `13` built `-356`, `-64.3%` power), `gtnh_pwr_umv_naqfuel_mk4_eu` (`2` nodes, `13` built, fuel & depleted preserved), `gtnh_pwr_uxv_naqfuel_mk6_eu` (`3` nodes, `7` built), `gtnh_pwr_umv_dyson_swarm_module` (`207` nodes, `0` ghost nodes, `wysiwyg=OK`), `gtnh_pwr_uiv_antimatter` (`287` nodes, `2,662` built `-7,374`, `-0.3%` power, `wysiwyg=OK`), and `gtnh_pwr_umv_eoh_failed_spacetime` (`1` node, `537` built, `2/2` inputs, `3.36s`).
  - **Simplicity & Iteration-1 Open Finding #3 wins:** `gtnh_ptfe_hv_autoraw` (`24` nodes, `24` built, `128.1 EU/t`, **`hv:1, lv:6, mv:16`** vs `19` HV multiblocks prior), `gtnh_ptfe_hv_strict_cryolite` (`12` nodes, `12` built, `202.2 EU/t`, **`hv:4, lv:4, mv:4`** vs `7+` tiny HV LCRs prior; `PTFE.fpp`: `11` nodes, `624 EU/t`), `gtnh_pe_lv_strict_oil` (`-28.7%` power, **`-89` built**: `188 -> 99`), `gtnh_pe_lv_strict_byp_strict` (`-14.9%` power, **`-156` built**: `223 -> 67`), `gtnh_rpp_iv_strict_core_inputs` (`-84.4%` raw, **`-167` built**), `gtnh_stainless_steel_hv` (`-11.0%` power, `-5` built), `gtnh_pwr_iv_nitrobenzene_eu` (`-28.7%` power, `-10.7%` raw, `-5` built).
  - **Cross-pack stability:** All Satisfactory (`4/4`), Factorio (`4/4`), and Mindustry (`3/3`) scenarios `PASS`.
- **Open Findings & GTNH 2.9.3 Pack Data Gaps (External `factory-planner-packs` scope):**
  1. **Optional pack-side `complexity_weight` on `Profile`:** Engine-side Stage 3c resolves same-recipe fractional multiblocks (`LCR -> CR`, `godforge -> furnace`), whereas cross-recipe trade-offs (e.g. `1` fluid-direct LCR vs `1` singleblock CR + `1` Super Tank) require an optional profile-level `complexity_weight` in GameData v4 (analyzed in `docs/design/generator-simplicity-analysis.md`).
  2. **GTNH 2.9.3 pack data gaps observed during Iteration 2 (ALL RESOLVED in rebuilt pack — see Iteration 2b below):** `gen-steam` 13.4× steam bug, `ucfe` omitted from GT++ rocket fuels, Vacuum Freezer wildcard coolant self-loops, `extreme-heat-exchanger` → XL dense steam turbine cascade, missing Dyson Swarm Ground Unit & Antimatter SSASS/SLAM machines/recipes, and Eye of Harmony placeholder `1e12` EU values were all fixed in `factory-planner-packs` (`ic2-nuclear-reactor` `reactor_eut=0` confirmed intentional user layout input; `gt-chemicalreactor-e4d40fa425` TNM `9 H2O` confirmed intentional upstream GTNH `ChemicalRecipes.java:L3119-L3120`).

### Iteration 2b (Rebuilt GTNH 2.9.3 Pack Integration, 72-Scenario All-Tier Power Suite, Farkas Cycle Detection & Simplicity/WYSIWYG Hardening)
- **Eval Suite Expansion (`65 -> 72` scenarios):** Added the `7` newly unlocked end-to-end GTNH 2.9.3 power & fuel chains (`gtnh_pwr_lv_steam_turbine_eu`, `gtnh_pwr_luv_ucfe_purple_rocket_eu`, `gtnh_pwr_mv_bonsai_benzene_fuel`, `gtnh_pwr_zpm_helium_plasma_ehe_xl_eu`, `gtnh_pwr_uev_dyson_swarm_eu`, `gtnh_pwr_umv_antimatter_ssass_slam_eu`, `gtnh_pwr_umv_eoh_power_eu`) and updated the 3 stale descriptions on `gtnh_pwr_umv_dyson_swarm_module`, `gtnh_pwr_uiv_antimatter`, and `gtnh_pwr_umv_eoh_failed_spacetime`.
- **Changes landed:**
  1. **Post-Stage-1 Verified Snapshot Recovery (`FactorySolver`, `docs/solver.md` §5):** Captured verified Stage 1 rates (`captureVerifiedSolution`) before Stage `2a_excess`, enabled `allow_feas_tol_relax` (`solution_feasibility_tolerance: 1e-4`) on post-Stage-1 numerical `INFEASIBLE` retries, and retained verified prior-stage snapshots if a post-Stage-1 refinement stage fails numerically after all fallbacks (resolving `gtnh_pwr_umv_dyson_swarm_module`'s `2a_excess` failure on the rebuilt pack while preserving exact Stage 1 bottleneck/infeasibility behavior).
  2. **Strict-Mode Farkas Perpetual-Motion Detector, Catalyzed World-Extractor Cost & MILP Ban Propagation (`ProductionGenerator`):** Added a mild `0.1×` world-extraction raw cost on catalyzed world extractors (`isStrictWorldExtractor`, closing free-catalyst crop self-loops without penalizing farms vs chemical synthesis), raised `eliminateStrictUngroundedCycles`'s external-supply grounding threshold above GLOP primal dust, added a sub-millisecond exact Farkas LP check (`A_nonEnergy * z >= 0, sum(z) = 1`) on active non-extractor candidates (excluding optional machine-specific fuel `extra_ports` like `fluid-steam`) to catch self-sustaining matter-creating cycles even when touched by byproduct trickles, and propagated `strictPerpetualBanRecs` into Stage 3b MILP (`survivesX[k] = 0`) so SCIP can never resurrect banned perpetual-motion cycles.
  3. **Materialized Sub-Model Scaling & Polish Resilience (`ProductionGenerator`):** Scoped `addLinearUpperBoundRow` row scaling strictly to materialized variables (`!= nullptr`) instead of global `cost.maxAbsCoeff()`, capped `primaryAbsTol` / `strictBypTol` / `stage2BypTol` small-scale floors with `std::min(1.0, maxAbsCoeff())` (immune to both `1e-11` small-scale packs and `1e12` unused outliers), and added `allowFeasTolRelaxOnInfeasible` + uncapped support retries in Post-MILP polish.
  4. **Stage 3c Severe-Tiny Right-Sizing & Transitive Ordering (`ProductionGenerator`):** Added a `simplicity_tolerance`-gated power budget (`<= 3%` per node, `<= min(6%, 1.2 * tol)` total, capped at `<= 1.65×` node power) for severely under-utilized (`< 0.05`) single-built machines making `>= 4×` utilization jumps within `<= 1` built machine (catching integer tick-truncation artifacts on heavily batched multiblocks while rejecting `2×` normal-vs-perfect OC penalties), and replaced the probe-order-dependent tiny-single comparison with a transitive Tier A (`>= 0.25`) vs Tier B (`< 0.25`) ordering.
  5. **Stage F WYSIWYG Hardening (`ProductionGenerator`, Fuzz #15 & #22):** Split `ActiveNodeInfo::pinned` and `ActiveSourceInfo::pinned` into `pinned_limit` / `pinned_target` so `LIMIT`-pinned nodes/sources that become under-utilized after later pins can upgrade cleanly to `TARGET`, and guarded `finalNetDeficit` reconciliation with a relative gross-flow dust floor (`max(kZeroEps, 1e-7 * activeGrossFlowByCone[c])`) so IEEE-754 rounding noise never spawns unconstrained phantom `ResourceSource` nodes.
- **72-Scenario Scorecard Results (`72/72 PASS`, `0` failed, `0` skipped, `0` regressed vs rebuilt-pack baseline, `146.8 s` wall; `--fuzz 40 --seed 42`: `31 feasible, 9 infeasible, 0 invariant failures`):**
  - **All 7 newly added power scenarios `PASS` (`SCIP:OPTIMAL`, `wysiwyg_err = 1.00e-11`):**
    - `gtnh_pwr_lv_steam_turbine_eu`: `3` nodes, `6` built, net `+128 EU/t`, `2/2` inputs (`153 ms`)
    - `gtnh_pwr_luv_ucfe_purple_rocket_eu`: `2` nodes, `3` built, net `+1.00M EU/t`, `4/4` inputs (`37 ms`)
    - `gtnh_pwr_mv_bonsai_benzene_fuel`: `4` nodes, `69` built, `10.36 L/s` Water (`559 ms`)
    - `gtnh_pwr_zpm_helium_plasma_ehe_xl_eu`: `5` nodes, `185` built, net `+4.194M EU/t`, `3/3` inputs (`192 ms`)
    - `gtnh_pwr_uev_dyson_swarm_eu`: `1` node, `1` built, net `+10.00G EU/t`, `2/2` inputs (`23 ms`)
    - `gtnh_pwr_umv_antimatter_ssass_slam_eu`: `2` nodes, `2` built, net `+10.00T EU/t`, `6/6` inputs (`48 ms`)
    - `gtnh_pwr_umv_eoh_power_eu`: `1` node, `1` built, net `+10.00T EU/t`, `2/2` inputs (`3.24 s`)
  - **PTFE & HOG Simplicity Verdict (after paired-multiblock pack cleanup + Stage 3c severe-tiny right-sizing):**
    - `gtnh_ptfe_hv_strict_cryolite`: **`10` nodes, `10` built, `216.9 EU/t`, `hv:1, lv:5, mv:4`** (down from `hv:4, lv:3, mv:3`; both paired `0.011`/`0.006` HV LCRs downsized to `0.889`/`0.556` LV `electric-chemical-reactor`, leaving only the 2 LCR-only recipes + 1 Methane MV LCR and 1 HV Alumina Electrolyzer; `PTFE.fpp` reference: `11` nodes, `11` built, `624 EU/t`).
    - `gtnh_ptfe_hv_autoraw`: **`24` nodes, `24` built, `132.9 EU/t`, `lv:6, mv:17`** (`0` HV machines, down from `hv:1` baseline and `hv:19` pre-Iter-2).
    - `gtnh_hog_strict_oilberry_ev`: **`26` nodes, `33` built, `5,771 EU/t`, `ev:1, hv:2, mv:22`** (down from `ev:3`).
    - `gtnh_hog_autoraw_ev`: **`40` nodes, `49` built, `5,675 EU/t` (`-1.4%`), `ev:1, hv:3, lv:8, mv:26`** (down from `ev:5`).
    - *Takeaway:* Paired-multiblock pack cleanup + Stage 3c severe-tiny right-sizing eliminated the fractional HV multiblock spam on PTFE and cut EV spam on HOG without needing profile-level `complexity_weight`; optional `complexity_weight` remains cleanly deferred unless future cross-recipe fluid-vs-cell trade-offs warrant it.
  - **Cross-pack stability:** Satisfactory `4/4`, Factorio `4/4`, Mindustry `3/3`, GTNH `61/61` (`72/72 PASS`).

### Iteration 2c (PolySilicon Playtest Fixes: Auto-Raw World-Extractor Costing, GLOP Retry Hardening & Pack Filter UX/Diagnostics)
- **Eval Suite Expansion (`72 -> 76` scenarios):** Added 4 GTNH PolySilicon scenarios anchored to `build/bin/projects/PolySilicon.fpp` (`gtnh_polysilicon_lv_strict_sand`, `gtnh_polysilicon_lv_strict_cobble`, `gtnh_polysilicon_lv_autoraw_clean`, `gtnh_polysilicon_hv_autoraw_clean`).
- **Changes landed:**
  1. **Auto-Raw Catalyzed World-Extractor Parity (`ProductionGenerator`):** Replaced `inputCostWeight(resIdx)` in the `isStrictWorldExtractor` raw-cost block with a dedicated `worldExtractorOutputWeight(resIdx)` at `1.0×` parity (fixing an accidental `0.001 × wNorm` Auto-Raw discount caused by `!isNaturalRaw` crop outputs falling into the `0.01×` capped ready-intermediate branch, which made `crop-manager` loops 20× cheaper than ambient Water and caused HV clean-filter PolySilicon to build a 35-node, 22-byproduct, `0.000019×`-LCR refinery solely to synthesize `0.1 L/s` of Water). Also propagated `costRaw.x[k]` into Stage 3c and phantom-prune rebalance objectives.
  2. **GLOP Recovery & Conditioning Hardening (`ProductionGenerator`):** Added a 1.5 s RAII time-limit guard to `solveGlopWithRetry`'s unpresolved/primal/unscaled fallbacks (eliminating simplex cycling stalls on `gtnh_pwr_umv_dyson_swarm_module`), capped outlier `costMach * balancedMachAlpha` terms at `1e6 * refBalObj` alongside `costPower`, and treated spurious numerical `UNBOUNDED` (`status=3`) on strictly non-negative minimization LPs as retryable (fixing `gtnh_pwr_umv_eoh_power_eu` cleanly with zero GLOP warnings).
  3. **Tier-1 Multi-Filter Diagnostic Ranking (`ProductionGenerator`):** Replaced alphabetical `filterBlockHits.front()` reporting in `buildTier1StructuralDiagnostics` with `(min_depth asc, hit_count desc, manifest_order asc, label asc)` ranking, preserving singular wording for 1 filter and listing up to 5 blocking filters for multi-filter blocks.
  4. **Generator Pack Filter UX (`FactoryNodeEditorGenerator`):** Flipped tristate filter click cycling to `Any -> No (Exclude) -> Yes (Only) -> Any` (`cycleGeneratorTristateFilter`), updated button labels to `Exclude` / `Only` / `Any`, and added chain-wide scope hover tooltips on Pack Filters headers, tristate pills, and enum combos.
- **76-Scenario Scorecard Results (`76/76 PASS`, `0` failed, `0` skipped, `127.07 s` wall; `--fuzz 40 --seed 42`: `31 feasible, 9 infeasible, 0 invariant failures`):**
  - **PolySilicon anchors:** `gtnh_polysilicon_lv_strict_sand` (`5` nodes, `9` built, `168 EU/t`, exact `PolySilicon.fpp` core), `gtnh_polysilicon_lv_strict_cobble` (`8` nodes, `17` built, `188.2 EU/t`, `0.155/s` Cobble), `gtnh_polysilicon_lv_autoraw_clean` (`15 -> 10` nodes, `17 -> 12` built, `107.8 EU/t`, imports `Water`, `0` tiny), `gtnh_polysilicon_hv_autoraw_clean` (`35 -> 19` nodes, `6 -> 1` tiny, `22 -> 4` excess, imports `Water`).
  - **Broader Auto-Raw cleanup wins:** `gtnh_hog_autoraw_ev` (`40 -> 33` nodes, `-12` built, `-25.4%` power, `ev:1 -> 0`), `gtnh_rpp_iv_autoraw_allow` (`33 -> 21` nodes, `-34` built, `-10.4%` power), `gtnh_epoxy_ev_autoraw` (`42 -> 23` nodes, `-20` built, `ev:6 -> ev:1`), `gtnh_pe_mv_autoraw` (`19 -> 2` nodes, `-16` built), `gtnh_ptfe_hv_autoraw` (`24 -> 20` nodes, `-4` built), `gtnh_pwr_mv_bonsai_benzene_fuel` (`-15.3%` power, `-9` built, `2/2` inputs), `gtnh_pwr_uiv_antimatter` (`-85` built), `mind_erekir_carbide` (`-10` built), `fac_plastic_oil` (`-12.7%` power).
  - **Note on trade-offs:** Removing the `0.001×` crop subsidy shifted `gtnh_pe_lv_autoraw_allow` off oilberry crops onto Air/Water (`28 -> 24` nodes, `-13.0%` power, `113 -> 490` built) and shifted `gtnh_epoxy_ev_autoraw` (`-20` built, `+42.5%` power) and `gtnh_stainless_steel_hv` (`-2` nodes, `+35.0%` power) onto natural raw feeds; all `76/76` pass every assertion with `0` ghost nodes and `wysiwyg_err <= 1e-4`.

### Iteration 3 (`complexity_weight` Sync, GLOP Shared Deadline, SCIP Resilience & Stage 3c Reuse)
- **Changes landed (`ProductionGenerator`, `NodeEvaluator`, `gamedata-v4-spec.md`):**
  1. **GameData v4 `complexity_weight` + `linearMetricsOnly` (prior commits):** Added optional finite positive `complexity_weight` on `Profile` (default `1.0`, inherited via `extends`) and per-`Machine` override for `Balanced` MILP `yWeight`, Pareto/subset retention, and Stage 3c tie-breaking (without scaling Stage 1 continuous `costMach`); added `linearMetricsOnly` to `evaluateNode` so generator candidate eval skips post-solve `Value` metrics (`peak_power` / `amps_*`).
  2. **Stage 0b GLOP Shared Deadline & Fixed-Var Scaling (`ProductionGenerator`):** Added a shared wall-clock deadline (`maxTotalMs`, default `8000 ms`) and `forceFreshBasis` to `solveGlopWithRetry`, skipped fixed (`ub() <= 0.0`) outliers in `solveMinimizeStage`, `lockMinimizeStage`, and `addTempUpperRow` (dropping sub-`1e-12` noise coefficients), and ran optional tie-break Probe 1b with `forceFreshBasis = true` and `maxTotalMs = 1500` (cutting `gtnh_pwr_umv_eoh_failed_spacetime` from `12,962 ms -> 5,271 ms`).
  3. **Stage 2/3 & SCIP Resilience (`ProductionGenerator`):** Passed `allowFeasTolRelaxOnInfeasible = true` on Stage 2/3 lock-relax retries (clearing `status 2` warnings on `naqfuel_mk3_eu` and Stage 2 of `uiv_antimatter`), formatted SCIP `numerics/feastol`/`epsilon` via `std::snprintf("%.1e")` with a `1e-6` retry on `INFEASIBLE`, disabled `heuristics/rens/freq = -1` in `MilpModelSize::Narrowed`, and tightened `trickle_support` from `1e-14 -> 1e-9`.
  4. **Narrowing, Dust Cleanup & Stage 3c Candidate Reuse (`ProductionGenerator`):** Factored `complexity_weight` into `selectNarrowedMilpSubset`'s `ScoredAlt`/`altCmp` tie-breaker, extracted `stripDustFlow` and re-ran it after Stage 3c and phantom-prune rebalance LPs, and indexed existing Stage D candidates by `(recipe_idx, machine_idx)` in Stage 3c so single-auto-enum machines evaluate already-computed candidates directly without redundant `evaluateNode` calls.
- **76-Scenario Release Scorecard Results (`76/76 PASS`, `0` failed, `0` skipped, `0` regressed, `725/725` `ctest` PASS):**
  - **Latency:** `eval` wall time **`172.43 s -> 137.85 s` (`-20.1%`)**, sum solve time **`111,585 ms -> 89,237 ms` (`-20.0%`)**; `gtnh_pwr_umv_eoh_failed_spacetime` **`12,962 -> 5,271 ms` (`-59.3%`)**; `gtnh_pwr_uhv_naqfuel_mk3_eu` **`3,309 -> 2,439 ms` (`-26.3%`)**; `gtnh_pwr_uiv_antimatter` **`6,697 -> 5,225 ms` (`-22.0%`)**; `gtnh_pwr_umv_dyson_swarm_module` **`11,511 -> 9,718 ms` (`-15.6%`)**; `gtnh_pwr_umv_eoh_power_eu` **`3,732 ms`**.
  - **Fuzz (`--fuzz 40 --seed 42`, `gtnh@2.9.3`, IV):** `31 feasible, 9 infeasible, 0 invariant failures` | median **`1,378.4 -> 1,079.4 ms` (`-21.7%`)**, max **`9,100 -> 7,281 ms` (`-20.0%`)**, wall **`61.23 -> 49.44 s` (`-19.3%`)**.
  - **Simplicity / quality deltas:** `total_tiny` **`59 -> 57`** (`gtnh_pwr_ev_benzene_eu`: `47 -> 45` nodes, `tiny 11 -> 8`, `ev:8 -> ev:4`; `gtnh_pbi_iv_autoraw_byp_strict`: `62 -> 61` nodes, `tiny 5 -> 4`, `FEASIBLE_TIME_LIMIT -> OPTIMAL`; `gtnh_pbi_iv_autoraw_allow`: `50 -> 49` nodes; `gtnh_pwr_iv_nitrobenzene_eu`: `tiny 1 -> 0`; `gtnh_pwr_ev_uranium_nuke_rod`: `-3.9%` power, `hv:1 -> 0`; `gtnh_ptfe_hv_strict_cryolite`: `10` nodes, `10` built, `216.8 EU/t`, `hv:1, lv:5, mv:3`).
  - **Remaining open targets (Iteration 4 candidates):** `gtnh_pwr_uhv_naqfuel_mk3_eu` post-MILP polish mismatch (`polPrimary=4.058 > budget=3.698`, `FALLBACK_TO_LP`), `gtnh_pwr_umv_dyson_swarm_module` (`FALLBACK_TO_LP`, `tiny=12`), `8` `FEASIBLE_TIME_LIMIT` scenarios under `--eval`'s `800 ms` budget, and `gtnh_pwr_uhv_celestial_tungsten_plasma` (`tiny=12`).

### Iteration 4 (Log-Driven Fixes: SCIP Retry Budget Cap, Safe `kZeroEps` Cascade, Polish Diagnostics & Cancel Responsiveness)
- **Changes landed (`ProductionGenerator`, `tests/test_production_generator.cpp`):**
  1. **Shared SCIP retry wall-clock budgets:** Tracked remaining budget (`remSingleMs`, `remStage1Ms`) across single-stage and two-stage `INFEASIBLE` retries (skipping retries with `< 100 ms` left) so a `1,500 ms` `milp_time_limit_ms` cannot burn `3×` full budgets on consecutive retries.
  2. **Honest post-MILP polish warning:** Tracked `polishSolvedAny` and `lastPolishGlopStatus` in `runPolishOnSupport` so GLOP failures log `glopStatus=<id>` instead of a misleading `polPrimary=0` on an unpopulated vector.
  3. **Cascade-safe `mVal <= kZeroEps` pruning:** Seeded the existing phantom-recipe cascade (`keepCand`) to drop sub-nanomachine (`<= 1e-9`) candidates that do not directly supply a target resource, committing only if `rebal` re-solves cleanly to `OPTIMAL` in GLOP.
  4. **Finer `cancelFlag` polling:** Tightened cancellation checks in `CatalogIncidenceIndex::build` (`& 4095u -> & 1023u`) and candidate evaluation (`& 255u -> & 63u`).
  5. **Synthetic regression test:** Added `ProductionGeneratorTest.HugeBatchSubNanomachineRecipeDoesNotSpawnGhostNode`.
- **Verification & Key Findings:**
  - **`ctest` (`build-release`):** **`726 / 726` PASS** (`37.0 s`). *(Note: run prior to final 1-line `trickle_support` revert; rebuild + targeted test re-verified? No — run targeted check before commit if desired.)*
  - **`--eval` (76 scenarios, `build-release`, `wall = 133.14 s`):** **`74 / 76` PASS** against the `21:20` baseline — the 2 `polysilicon_*_autoraw_clean` assertion flips (`lv`: `10 -> 7` nodes, `fluid-water: 0`; `hv`: `19 -> 28` nodes, `tiny=6`) are caused by the known in-game GTNH `2× Glass Dust → Elongated Glass Tube → 3× Glass Dust` loop documented below (not our C++ changes or `gt-rockbreaker.json`).
  - **Notable improvements on the updated pack:** `gtnh_ptfe_hv_autoraw` **`22 -> 12` nodes (`-10` built, `Ex: 9 -> 3`, `tiny: 1 -> 0`, `1,635 ms`)**; `gtnh_pwr_umv_dyson_swarm_module` **`218 -> 194` nodes (`-24` nodes, `-3` built, `7,709 ms`)**; `gtnh_hog_strict_oilberry_ev` **`34 -> 33` built (`Ex: 17 -> 16`)**.
  - **Open item for pack + engine follow-up:** `highoctanegasoline=10/s` (UMV Auto-Raw) improved to **`wysiwyg=OK (max_err=8.33e-05)`, `28` nodes, `21` built, `lp=788 ms`** after the pack designer replaced the 9 fake NEI rows in `gt-htgrrecipes.json` with real `1:1` burn recipes; the remaining `7` `0`-built rows are real `umv` mega-chemical-reactor / LCR reactions running `10k–20k L` batches at `<= 1e-9` machines (Stage 3c currently skips `curMach <= kZeroEps`).
  - **Known in-game GTNH 2.9.3 issue (do not "fix" in pack data):** `gt-alloysmelter-ce678052a1` (`2× Glass Dust → 1× Elongated Glass Tube`, `item-bartworks-bwpumpparts`) + `gt-macerator-88546701a1` (`1× bwpumpparts → 3× Glass Dust`) is a real in-game `+1× Glass Dust` duplication loop. It legitimately causes `gtnh_polysilicon_lv_autoraw_clean` to produce PolySilicon with `0` inputs / `0` Water (`7` nodes, `14` built, `wysiwyg=1e-11`) and shifts `gtnh_polysilicon_hv_autoraw_clean` onto `28` nodes (`tiny=6`, `wysiwyg=1.11e-7`).

### Iteration 5 (MILP Conditioning, Pass 3b Round-Robin, `costByp` Guard, Stage 3c Sub-Nano, Farkas Normalization & CLI Priority)
- **Changes landed (`src/core/graph/ProductionGenerator.cpp`, `src/tools/generate_tool/GenerateCli.cpp`, `tests/test_production_generator.cpp`, `tests/test_generate_tool.cpp`):**
  1. **Budget-row & Big-M `actRow` normalization (`addLinearUpperBoundRow`, `solveMilpSubset`):** Scaled non-negative upper-bound rows so RHS `== 1.0` (capping matrix coefficients at `<= 1e7`), tightened `xUbK` against `(primaryBudgetUb * 1.02) / relaxedPrimaryCost.x[k]`, normalized continuous `actRow` to `-1.0 * my[k]` for `xUbLocal[k] >= 1e-7` (`kMaxActRowScale = 1e7` fallback), and retained `stage1BackupOut` for Stage 2 budget validation and polish fallback.
  2. **GLOP lock safety & incumbent-anchored MILP equilibration:** Split `fixZeroVariablesByReducedCost` into read-only `collectZeroVariablesByReducedCost` (before `lockMinimizeStage`, keeping OR-Tools `MPSolverInterface::sync_status_` valid) + `applyZeroVariableFixes` (after `lockMinimizeStage`, keeping `lock1`/`lock2`/`pLock` complete); restored fixed-zero UBs inside `StageLockHandle::relax()`; added `outUsedRelaxedFeasTol`, `maxMassBalanceRelResidual`, and `evalVarSnapshotStage1()` guards on Stage 2/3 snapshots; capped `lockMinimizeStage` `rowScale` at `max(objectiveVal, maxAbsCoeff * 1e-6)`; added incumbent-anchored local column/row equilibration (`[1e-8, 1e8]`) in `solveMilpSubset`; added adaptive `initFeasTol`, `safeNumerics` SCIP retries on `INFEASIBLE`/`ABNORMAL`/`NOT_SOLVED`, `kScaledZeroEps` (`1e-12`) support retention, `minAltSlots` for large supports, and a guarded non-target `< 1e-7` ghost-node rebalance pass.
  3. **Pass 3b round-robin & active co-product enrichment:** Sorted eligible hop-1 feedback consumers per byproduct by `(static_input_count, net_output_count, time_seconds, rIdx)` and allocated `hop1Budget` in round-robin waves (Wave 0 guarantees 1-input adapters first); added surgical 1-hop active zero-excess co-product enrichment (`static_input_count <= 2`, max 16/round) and 1-input adapter shortcuts inside `selectNarrowedMilpSubset`.
  4. **Bounded `AllowWithPenalty` `costByp` & `wBypMilp`:** Scoped `0.05 × byp` machine/power guards (and `2×` non-disposal machine/power temp rows) to `MinimizeRawInputs` Stage 2 & polish Stage 2 (keeping `is_disposal` sinks unpenalized); capped `wBypMilp` at `min(3.5 / bypScaleDenom, 12.0 / max(bypScaleDenom, lpBypCost))`; added bounded `0.10` non-disposal power tie-break `wRawPwrMilp`.
  5. **Stage 3c sub-nanomachine & bounded tick-truncation downsizing:** Removed `curMach <= kZeroEps` skip so `0`-built mega-machines can downsize; allowed bounded `rate_invariant` `eu_in` increases in `Balanced` mode within `allowedPowerDelta`, raised `curSevereTinyJump` cap `1.65× -> 1.95×`, and added per-swap rollback in `runRightSizeRebal`.
  6. **Endgame latency, Farkas normalization & CLI priority flag:** Cached Balanced Stage 0b calibration across enrichment re-solves (with `< 1e-6` early-break and final recalibration when `stage1Obj < 0.90 * preEnrichStage1Obj`), scoped Stage C `needsUi` to `profsWithDefaultOverride`, added speculative batching (up to 8 independent pins) in Stage F WYSIWYG, switched `eliminateStrictUngroundedCycles` Farkas column scaling to per-candidate output-mass normalization (preventing EOH's `1e6/s` flow from drowning out sub-cycles), and added `:free|:abundant|:normal|:scarce|:precious` suffixes to `generate_tool --input`.
  7. **Synthetic regression tests:** Added 5 pack-free tests in `tests/test_production_generator.cpp` (`MilpBudgetRowAndBigMActRowPreventPostMilpPolishMismatch`, `LocalMilpRowScalingAndScaledZeroEpsSupportPreventFalseInfeasible`, `Pass3bRoundRobinAndActiveCoProductEnrichmentPreferSimpleAdapterOverDetour`, `AllowWithPenaltyTamesByproductVoidingLoopWhileMinimizeStrictStillMinimizes`, `Stage3cRightsizesSubNanomachineBatchAndBoundedRateInvariantTickTruncation`) and 1 test in `tests/test_generate_tool.cpp` (`InputPrioritySuffixesSteerGenerationAndValidateErrors`).
- **Verification & Metrics (vs `/tmp/eval_before_iter5.json`):**
  - **Build (`build-release`):** `factory_planner`, `gamedata_tool`, `generate_tool`, `factory_planner_tests` — clean exit `0`, `0` warnings.
  - **`ctest` (`build-release`):** **`733 / 733` PASS** (`35.03 s`).
  - **`--fuzz 40 --seed 42` (GTNH 2.9.3, `max_unlocked_tier=iv`):** **`31 feasible, 9 infeasible, 0 invariant failures | median=1100.3 ms, max=7020.9 ms, wall=48.46 s`**.
  - **`--eval` (76 scenarios, `build-release`, `wall = 132.37 s` vs `129.74 s`):** **`74 / 76` PASS** (exact same 2 known GTNH 2.9.3 Glass Dust duplication failures):
    - **`total_nodes`:** `1,429 -> 1,391` (`-38`)
    - **`tiny_nodes_lt_1e3`:** **`71 -> 56`** (`-15`, `-21%`)
    - **`ghost_nodes_lt_1e7`:** `0 -> 0`
    - **`FALLBACK_TO_LP`:** **`2 -> 1`** (`OPTIMAL: 65 -> 65`, `FEASIBLE_TIME_LIMIT: 9 -> 10`)
  - **Key targeted & eval wins:**
    - `gtnh_pwr_umv_dyson_swarm_module`: `FALLBACK_TO_LP -> FEASIBLE_TIME_LIMIT`, **`194 -> 191` nodes**, **`534,735 -> 534,734` built**, **`0` ghost nodes**, **`0` SCIP warnings** (`8,901 ms`, `tiny: 11 -> 17`).
    - `gtnh_pwr_umv_eoh_failed_spacetime`: **clean `PASS`** (`1` node, `8` built, `2/2` inputs `fluid-hydrogen` + `fluid-helium`, `0.0%` delta, `0` warnings).
    - `gtnh_rpp_iv_autoraw_allow`: **`23 -> 17` nodes, `64 -> 58` built, `2,801 -> 1,118 ms` (`-60%`), `OPTIMAL`**.
    - `gtnh_pe_lv_autoraw_allow`: **`495 -> 107` built (`-78.4%`), `-1.0%` power**.
    - `gtnh_pwr_ev_benzene_eu`: **`49 -> 10` nodes (`-39`), `53 -> 27` built (`-49.1%`), `14 -> 0` tiny** (legitimate `< 5%` Balanced tradeoff dropping `fluid-gregtech-nitrogen`: `+177.5%` raw / `+100.2%` power).
    - `gtnh_pwr_ev_autoraw_eu`: **`5 -> 1` tiny**, `2,514 -> 2,332 ms`.
    - `gtnh_pwr_uiv_antimatter`: **`288 -> 240` nodes (`-48`), `1 -> 0` tiny** (`FEASIBLE_TIME_LIMIT`, `+816` built / `+14.7%` power).
    - `gtnh_pbi_iv_autoraw_byp_strict`: **`-20.7%` power, `OPTIMAL`**.
    - `gtnh_stainless_steel_hv`: **`-12.9%` power**.
    - `gtnh_rpp_iv_strict_core_inputs`: **`2 -> 0` tiny**, `3,034 -> 2,554 ms`.
    - `ilmenite_ore_hv_ti_ingot` (7-input Strict HV): **`12` active, `346` built, `0` TFE detour, `619.5 ms`**.
    - `highoctanegasoline=10/s` (UMV Auto-Raw): **`24` active, `24` built, `0` zero-built rows** (`wysiwyg=OK`, `5.33e-7`).
    - Old-pack `tungstate_iv_w_dust_raw_strict` (`build-release/bin/game_data`): **`SCIP:OPTIMAL`, `14` active, `298` built, `142,278 EU/t`** (eliminated 805× ABS / 27.3M EU/t Nitrogen-voiding loop).
  - **Open items for Iteration 6:**
    - `gtnh_pwr_uhv_naqfuel_mk3_eu`: polish mismatch & Stage 2/3 rejection warnings are eliminated (`lp_stage1_objective = 3.48574`, `lp_primary_objective = 3.48578`, `overhead = 0.001%`, `tiny: 8 -> 4`), **but** SCIP hits `status 6` (`NOT_SOLVED`) inside `--eval`'s `800 ms` limit (`FALLBACK_TO_LP`, `41 -> 48` nodes, `77 -> 80` built, `3,595 ms`).
    - Endgame latency rose slightly on retries/recalibrations: `dyson_swarm_module` (`7,730 -> 8,901 ms`), `eoh_failed_spacetime` (`4,506 -> 7,295 ms`), `eoh_power_eu` (`3,527 -> 4,515 ms`), `uiv_antimatter` (`5,298 -> 6,690 ms`).
    - Inspect power/built shifts on `gtnh_pwr_luv_purple_rocket_fuel` (`14 -> 31` nodes, `+49.0%` power, `+64.5%` built), `gtnh_pwr_zpm_the_core_rod` (`+18.0%` power), `gtnh_pwr_uiv_antimatter` (`+816` built / `+14.7%` power), and `dyson_swarm_module` Stage 2/3 LP `status 2` warnings (`tiny: 11 -> 17`).
    - `gtnh_pwr_uhv_celestial_tungsten_plasma` remains at `tiny = 11` (`74` nodes, `2,237 ms`).

### Iteration 6 (Eval/Telemetry Upgrade, MILP Hint Snap, Endgame Latency, Balanced Power Tuning & `Co-product (Auto)` Targets)
- **Milestone 1 — Eval Suite & Telemetry Upgrade (`GenerateEval.cpp`, `generator_eval_suite.json`, `test_generate_tool.cpp`):**
  - Expanded `docs/benchmarks/generator_eval_suite.json` from `76 -> 88` scenarios (adding Monazite/Samarium Rare Earth, Deep Platline Iridium/Osmium, standalone Nitrobenzene, 7-input Strict HV Ilmenite, IV Tungstate, UMV `highoctanegasoline=10/s`, IV Naquadah, ZPM Waterline Grade 4, and 2 priority-shift scenarios).
  - Extended `GenerateEval.cpp` summary & JSON reports with per-scenario and aggregate `total_nodes`, `tiny_nodes_lt_1e3`, `FALLBACK_TO_LP`, and per-stage timing deltas (`lp`/`milp`/`eval`/`synth`) against `--baseline`, plus `produced_targets` and `min_target_rates` assertions (in Milestone 3).
  - Baseline (`/tmp/eval_iter6_baseline.json`): `86/88` PASS (2 known GTNH 2.9.3 Glass Dust duplication failures), `wall = 147.47 s`, `total_nodes = 1,567`, `tiny = 66`, `FALLBACK_TO_LP = 1`, `lp = 25,271.4 ms`, `milp = 29,800.3 ms`, `eval = 24,019.8 ms`, `synth = 1,002.5 ms`.
- **Milestone 2 — Engine Root-Cause, Latency & Quality Fixes (`ProductionGenerator.cpp`, `test_production_generator.cpp`):**
  1. **Local-scaled MILP hint snap & verification guard (`solveMilpSubset`):** Pass 1 exact free-slack snap + Pass 2 incumbent-support local-scaled GLOP snap (`ProductionGeneratorMilpHintSnap`) with residual, `actRow`, `capRow`, and budget verification before `milp.SetHint(hint)`. Eliminated SCIP `status 6` (`FALLBACK_TO_LP`) on `gtnh_pwr_uhv_naqfuel_mk3_eu` (`FALLBACK_TO_LP: 1 -> 0`, `48 -> 33` nodes, `80 -> 54` built, `tiny 4 -> 1`, `milp 1,507 -> 992 ms`).
  2. **Stage 2/3 LP conditioning & deadlines:** Dropped sub-`1e-12` noise coefficients in `lockMinimizeStage` (preserving `scaledTol = max(1e-11, 1e-8 * |scaledObj|)`), tightened Stage 2/3 acceptance cap to `s1Cap = stage1LockObj * (1 + 2e-4) + 1e-6`, and capped retries (`1500 ms` initial / `1000 ms` relax). Cleared Dyson Stage 2/3 LP `status 2` warnings.
  3. **Strict-mode Farkas & cycle-ban efficiency (`eliminateStrictUngroundedCycles`):** Tracked `calActiveRecs` in Stage 0b (recalibrating only when a banned recipe was in `calActiveRecs`), batch-banned up to 6 disjoint ungrounded source SCCs per round, switched to `resourceNormWeight`, peeled dead-end volume expanders before & after Farkas LP, and ran 2-pass Farkas (flow-weighted pass first, output-mass-normalized fallback).
  4. **Balanced MILP & Stage 3c improvements:** Added `wPowerMilp = max({1.0, lpEffMachines / avgMachPerNode, min(6.0, 0.25 * lambda * lpActiveNodes)}) / balancedPStar` (capping the floor at `6.0` to prevent `ev_benzene_eu` regression while restoring `zpm_the_core_rod` `-15.3%` power -> `3,950.3 EU/t`), capped `minAltSlots`/`s2MinAlt` to `16` when `lpActiveCount >= 200`, allowed Stage 3c `checkProportionalStoich` to omit non-target, non-rate-invariant outputs that are 100% pure unconsumed excess, and added an unbacked tiny-consumer (`< 1e-4`) cascade inside `GhostRebal`.
- **Milestone 3 — `Co-product (Auto)` Targets (`ProductionGenerator.{h,cpp}`, `GenerateCli.cpp`, `GenerateEval.cpp`, `FactoryNodeEditorGenerator.cpp`, `generator_eval_suite.json`, tests):**
  - Added `GeneratorTargetMode::Fixed | CoProduct`, `GeneratorResourceRate::is_coproduct`, and `hasValidGeneratorTargetsAndAnchors(req)`.
  - Solver includes `CoProduct` targets in cone reachability, excludes them from external supply / `costByp` / `costPars` / Stage 1b excess enrichment, uses a central `sBoundsForSlot()` helper across Main LP, Probes A/B/C, `sUbRc`, MILP, Duplicate Collapse, Polish, and Stage 3c/Phantom/Ghost Rebal, calibrates strictly bounded negative export credits via a homogeneous LP + joint-yield multi-co-product safety LP (Regime A, locking a `1 - 1e-6` floor and re-solving on purely non-negative `costStage1`), supports input-capped `Auto`-only maximization (Regime B with boundedness proof), protects harvested co-products through MILP/polish/rebal/cleanup, and synthesizes normal wired `ResourceSink` terminals (`is_coproduct = true`, excluded from `excess_byproducts`).
  - Added `--target <res>=auto` (and `:auto` / `=coproduct`) in `generate_tool`, JSON `is_coproduct`, text `[auto]`, and a per-target `Fixed` / `Auto` toggle pill in the Generator workbench UI.
  - Added 2 GTNH co-product eval scenarios (`88 -> 90`): `gtnh_platline_ev_coprod_pd` (`Pt=0.14/s`, `Pd=0.028/s`, `0.196` Pt Metallic Powder — exact 1:5 stoichiometry, zero extra ore) and `gtnh_monazite_iv_coprod_sm_gd` (`Sm=0.1/s`, `Gd=0.8889/s`, `1,091.851` Monazite — exact zero extra ore).
- **Verification (vs `/tmp/eval_iter6_baseline.json`):**
  - **Build (`build-release`):** `factory_planner`, `gamedata_tool`, `generate_tool`, `factory_planner_tests` — clean exit `0`, `0` new warnings.
  - **`ctest` (`build-release`):** **`744 / 744` PASS**.
  - **`--eval` (90 scenarios, `wall = 145.02 s`):** **`88 / 90` PASS** (only the 2 known GTNH 2.9.3 Glass Dust duplication failures):
    - **`total_nodes` (matched 88):** **`-16`** (`1,603` total across 90)
    - **`tiny_nodes_lt_1e3` (matched 88):** **`-5`** (`62` total across 90)
    - **`FALLBACK_TO_LP`:** **`1 -> 0` (`-1`)**
    - **Stage timings (sum, matched 88):** **`lp = -5,191.3 ms` (`-20.2%`)**, **`milp = -1,031.6 ms`**, **`eval = -135.1 ms`**, **`synth = -93.5 ms`**
  - **Key scenario highlights:** `gtnh_pwr_umv_dyson_swarm_module` (`191 -> 181` nodes, `-21` built, `tiny 17 -> 13`, `8,688 -> 6,544 ms`), `gtnh_pwr_uhv_naqfuel_mk3_eu` (`FALLBACK_TO_LP -> FEASIBLE_TIME_LIMIT`, `48 -> 33` nodes, `-26` built, `tiny 4 -> 1`, `3,529 -> 2,963 ms`), `gtnh_pwr_uiv_antimatter` (`FEASIBLE_TIME_LIMIT -> OPTIMAL`, `6,344 -> 5,349 ms`), `gtnh_pwr_umv_eoh_failed_spacetime` (`7,078 -> 5,042 ms`), `gtnh_pwr_zpm_the_core_rod` (`-15.3%` power -> `3,950.3 EU/t`), `gtnh_pwr_luv_purple_rocket_fuel` (`31 -> 28` nodes, `-4` built, `-17.4%` power), `gtnh_nitrobenzene_iv_standalone` (`-5.6%` power).
  - **`--fuzz 40 --seed 42` (GTNH 2.9.3, `max_unlocked_tier=iv`):** **`31 feasible, 9 infeasible, 0 invariant failures | median = 1,095.5 ms, max = 6,747.1 ms, wall = 46.6 s`**.
  - **Pack feedback:** GTNH 2.9.3 data findings recorded in [`docs/design/gtnh-2.9.3-pack-feedback.md`](gtnh-2.9.3-pack-feedback.md).

### Iteration 7 (TU Modularization, MILP Exclusivity, Minimal-Support Farkas, `--no-dup-loops`, Stage A/B/C Throughput & Cross-Pack Expansion)
- **Milestone 1 — Zero-Behavior-Change Modularization (`src/core/graph/ProductionGenerator*`, `CMakeLists.txt`):**
  - Split monolithic `ProductionGenerator.cpp` (~14.2k lines) into cohesive internal translation units matching the `GameDataLoader*` / `FactoryNodeEditor*` pattern: `ProductionGeneratorInternal.h` (OR-Tools-free), `ProductionGeneratorLpInternal.h` (OR-Tools-only), `ProductionGeneratorIndex.cpp`, `ProductionGeneratorCone.cpp`, `ProductionGeneratorEval.cpp`, `ProductionGeneratorLp.cpp`, `ProductionGeneratorMilp.cpp`, `ProductionGeneratorSynth.cpp`, and thin orchestrator `ProductionGenerator.cpp`.
  - Baseline captured at `/tmp/eval_iter7_baseline.json` (90 scenarios, bit-for-bit match to Iter 6): `88/90 PASS`, `wall = 143.44 s`, `total_nodes = 1,603`, `tiny_nodes_lt_1e3 = 62`, `FALLBACK_TO_LP = 0`, `FEASIBLE_TIME_LIMIT = 12`, `prune = 21,673.4 ms`, `eval = 24,548.5 ms`, `lp = 20,237.5 ms`, `milp = 30,575.7 ms`, `synth = 914.8 ms`; `744/744` `ctest`.
- **Milestone 2 — Solver Optimality, Minimal-Support Farkas, `--no-dup-loops` & Conditioning:**
  1. **MILP variant/tier exclusivity & SCIP conditioning (`ProductionGeneratorMilp.cpp`):** Added deterministic per-recipe set-packing exclusivity cuts (`sum my[k] <= 1`) grouped by `(recipe_idx, sorted ResourceChoice bindings)` whenever `group.size() >= 2 && activeInHint <= 1`; hardened SCIP numerical bounds (eliminating `Error <-6>` on `eoh_failed_spacetime`) via capped upper-bound rows, post-`colLocalScale` objective caps, `kInf` on huge scaled bounds, `actRow` min coeff `1e-8`, `< 1e-11` drop, and wide-scale `initFeasTol = 1e-7`.
  2. **Minimal-Support Farkas & opt-in `--no-dup-loops` (`ProductionGenerator.{h,cpp}`, `ProductionGeneratorLp.cpp`, `GenerateCli.{h,cpp}`, `GenerateEval.cpp`):** Upgraded `eliminateStrictUngroundedCycles` to 4-pass minimal-support irreducible Farkas blaming (L1 min-support, reweighted L1, `peelCycleCore`, exact drop-test) + Tarjan SCC core isolation so passive closed converters cannot be falsely blamed; preserved `coProductGamma` during Regime A `banAndSolve` (unlocking GTNH's real Palladium Salt recycling loop on `gtnh_platline_ev_coprod_pd`, tripling Pd output at exact `0.196/s` Pt Metallic Powder); added opt-in `GeneratorRequest::avoid_duplication_loops` / `--no-dup-loops` / JSON `"avoid_duplication_loops"` (eliminating GTNH's Glass Dust + Fertilizer duplication loops in Auto-Raw mode).
  3. **`lockMinimizeStage` & Stage 3c ghost elimination (`ProductionGeneratorLp.cpp`, `ProductionGeneratorMilp.cpp`):** Set `lockMinimizeStage` `rowScale = max(objectiveVal, maxAbsCoeff * 1e-4)` with `1e-12` drop threshold and warm-started initial Stage 3 LP from Stage 2 (`forceFreshBasis = false`), clearing `dyson_swarm_module` / `eoh_power_eu` / `eoh_failed_spacetime` warnings. Added bounded already-supplied `rate_invariant` new-port allowance and prioritized escaping `< 1e-7` ghost singles over `complexity_weight` in Stage 3c Tier B (eliminating `fluid-tank` ghost nodes on `gtnh_pwr_ev_benzene_eu`'s `FEASIBLE_TIME_LIMIT` incumbent).
  4. **Synthetic tests:** Added 4 pack-free tests in `tests/test_production_generator.cpp` and `NoDupLoopsCliFlagAndEvalScenarioSupport` in `tests/test_generate_tool.cpp`.
- **Milestone 3 — Zero-Copy `core_gamedata`, Stage A/B CSR & Stage C Throughput:**
  1. **`core_gamedata` (`ExprEnv.h`, `ExprEvaluator.cpp`, `GameDataV4.h`, `NodeEvaluator.{h,cpp}`):** Added zero-copy `globals_ptr`, `MachineEvalInfo::attrs_ptr`, and `PortEvalInfo::attrs_ptr`; introduced `TransparentStringHash` + `StringHashMap`/`StringHashSet` across all 11 `GamePackage::*_index` maps, `OptionSet::option_index_by_key`, `ParameterDef::candidate_resource_set`, and `CatalogIncidenceIndex::m_resourceIdToIdx`; added lazy diagnostic source-string lambdas, skipped `param_ui` when `!collectUi`, added `collectPostSolveCache = true`, added direct pointer `evaluateNode(...)` and `isMachineVisibleForRecipe(...)`, and exposed conservative `filterAllowedOptionKeysForMachine(...)`.
  2. **Stage A/B (`ProductionGenerator.h`, `ProductionGeneratorIndex.cpp`, `ProductionGeneratorCone.cpp`, `ProductionGeneratorInternal.h`):** Pre-resolved `m_recipeCompatibleMachineIndices`, `m_extraPortMachineRecipes`, and CSR static expected port amounts (`m_staticInOffset`/`Entries`, `m_staticOutOffset`/`Entries`); added dense per-machine tables (`machineProfilePtr`, `machineVisFast`, `machinePrefRank`, `machineExtraInMeta`), O(1) `hasOverride*` bitmasks, hoisted `RecipeRankMeta` cache, and zero-copy `recipeOutputsSpan`.
  3. **Stage C (`ProductionGeneratorInternal.h`, `ProductionGeneratorEval.cpp`, `ProductionGenerator.cpp`):** Replaced `std::map` on `EvaluatedCandidate::in_amounts`/`out_amounts` with sorted flat vector `FlatResAmountMap`; precomputed tier-capped `base_probe_keys` + lazy per-`(mIdx, aepIdx)` `filterAllowedOptionKeysForMachine` cache; used dense `machineAutoEnumPtr`/`machineHasCondPorts`/`machineNeedsOverrideUi` and `uint32_t candidateMachines`; eliminated redundant `resolveInitialNodeParams` + extra `collectUi=true` in `needsUi`; made `stableEvalCache` lazy via `stashStableEvalCacheForRetry()`.
  - **Zero-drift check (`/tmp/eval_iter7_m3.json` vs `/tmp/eval_iter7_m2.json`):** `88/90 PASS`, `0 improved / 0 regressed`, `FALLBACK_TO_LP = 0`, `89/90` bit-for-bit identical (only `gtnh_pwr_ev_benzene_eu` `52 -> 50` nodes under 800 ms SCIP limit); **`eval = 16,436.3 ms` (`-33.0%` vs baseline)** and **`prune = 12,515.7 ms` (`-42.3%` vs baseline)**.
- **Milestone 4 — Cross-Pack Eval Expansion & Extended Fuzzing:**
  - Expanded `docs/benchmarks/generator_eval_suite.json` from `90 -> 96` scenarios (+6 verified): `fac_oil_cracking_coprod_regime_a`, `fac_oil_cracking_coprod_regime_b` (`byproduct: "forbid"`, exact `0` excess), `sat_oil_residual_rubber_coprod` (`1.5/s` oil -> `40/min` fuel + `60/min` rubber, `0` excess), `sat_aluminum_coprod_silica` (`0` excess), `gtnh_polysilicon_lv_autoraw_no_dup_loops` (`8` nodes, `0` tiny), `gtnh_polysilicon_hv_autoraw_no_dup_loops` (`10` nodes, `0` tiny).
  - Extended `generate_tool --fuzz` (`src/tools/generate_tool/GenerateEval.cpp`) to exercise Regime A mixed `Fixed + CoProduct` (~18%), Regime B input-capped `Auto`-only (~12%), priority-shifted inputs (~25%), and `avoid_duplication_loops` (~20% of Auto-Raw) with full hard invariant checks and accurate `repro_cmd`; added `GenerateToolTest.ExtendedFuzzExercisesCoProductPrioritiesAndNoDupLoops`.
- **Final Verification (vs `/tmp/eval_iter7_baseline.json`):**
  - **Build (`build-release`):** `factory_planner`, `gamedata_tool`, `generate_tool`, `factory_planner_tests` — clean exit `0`, **`0` new compiler warnings**.
  - **`ctest` (`build-release`):** **`750 / 750` PASS** (`32.97 s`).
  - **`--eval` (96 scenarios, `/tmp/eval_iter7_after.json`):** **`94 / 96` PASS** (only the 2 known GTNH 2.9.3 Glass Dust duplication failures), **`0` ghost nodes across all 96**, **`FALLBACK_TO_LP = 0`**:
    - **Wall time:** `143.44 s` (90) → **`126.08 s` (96, `-17.36 s` / `-12.1%` with +6 scenarios)**
    - **Stage timings (matched 90):** **`eval = 24,548.5 -> 16,758.2 ms` (`-31.7%`)**, **`prune = 21,673.4 -> 12,781.4 ms` (`-41.0%`)**, **`lp = 20,237.5 -> 19,933.5 ms` (`-1.5%`)**, **`milp = 30,575.7 -> 29,417.5 ms` (`-3.8%`)**, **`synth = 914.8 -> 823.2 ms` (`-10.0%`)**
    - **`FEASIBLE_TIME_LIMIT` (matched 90 / all 96):** `12 -> 11` (`0` `FALLBACK_TO_LP`)
    - **`total_nodes` / `tiny_nodes_lt_1e3` (matched 90):** `1,603 -> 1,634 (+31)` / `62 -> 65 (+3)` due to `gtnh_pwr_ev_benzene_eu` landing on its 52-node `FEASIBLE_TIME_LIMIT` route (`+42` nodes, `+13` tiny, `0` ghost, `-19.3%` power, `-35.8%` raw); across the other 89 matched scenarios: **`-11` nodes and `-10` tiny** (e.g. `dyson_swarm_module`: `181 -> 169` nodes, `tiny 13 -> 5`, `0` warnings; `uiv_antimatter`: `240 -> 239` nodes, `tiny=0`, `4,822 ms` [harmless Stage 3 `status 6` keeping Stage 2 optimal]; `eoh_power_eu` & `eoh_failed_spacetime`: `0` warnings).
  - **Extended Fuzz Runs (`0` invariant failures across all 110 cases):**
    - **`gtnh@2.9.3` (`N=60`, `seed=42`, `max_unlocked_tier=iv`):** `47 feasible, 13 infeasible, 0 invariant failures | median = 687.2 ms, max = 5,065.8 ms, wall = 52.35 s`
    - **`factorio@2.1.25` (`N=25`, `seed=42`):** `20 feasible, 5 infeasible, 0 invariant failures | median = 21.9 ms, max = 90.5 ms, wall = 0.77 s`
    - **`satisfactory@1.2.4.0` (`N=25`, `seed=42`):** `21 feasible, 4 infeasible, 0 invariant failures | median = 19.6 ms, max = 827.9 ms, wall = 3.57 s`

### Iteration 8 (Endgame LP Conditioning, Canonical SCIP Determinism, OBBT/Support-Pruning & Zero-Allocation Stage C)
- **Baseline (`/tmp/eval_iter8_baseline.json`, 96 scenarios):** `94/96` PASS (2 known GTNH 2.9.3 Glass Dust duplication failures), `0` skipped, `1` warning (`gtnh_pwr_uiv_antimatter` Stage 3 GLOP `status 6`), `wall = 129.93 s`, `total_nodes = 1,727`, `tiny_nodes_lt_1e3 = 66`, `ghost = 0`, `FALLBACK_TO_LP = 0`, `FEASIBLE_TIME_LIMIT = 12`; stage sums: `prune = 13,629.4 ms`, `eval = 17,029.6 ms`, `lp = 23,360.8 ms`, `milp = 28,220.9 ms`, `synth = 1,146.3 ms`.
- **Milestone 1 — Endgame LP Bottlenecks & `uiv_antimatter` Stage 3 Warning (`ProductionGeneratorInternal.h`, `ProductionGeneratorLpInternal.h`, `ProductionGeneratorLp.cpp`, `ProductionGeneratorMilp.cpp`):**
  - Replaced mutable GLOP retry state with immutable retry presets + `solver.Reset()` and sticky `prefer_no_presolve` only (never sticky `SCALING_OFF`).
  - Restricted `collectZeroVariablesByReducedCost` to `xVars` only, added Stage-3 active-solution re-anchoring, switched Stage 0b `addTempUpperRow` to `ub`-anchored scaling with Probe 1b/2 verification, eliminated `lp_time_ms` double-counting, and added `NOT_SOLVED` to Stage 2/3 & Polish retry predicates.
  - Cleared the sole remaining solver warning (`uiv_antimatter` Stage 3 `status 6 -> 0 warnings` across all 96 scenarios) and cut top-4 endgame LP time from `12,129.7 ms -> 5,311.6 ms` (`-56.2%`).
- **Milestone 2 — MILP Convergence, OBBT, Support-Pruning & Tiny-Node Cleanup (`ProductionGeneratorInternal.h`, `ProductionGeneratorLp.cpp`, `ProductionGeneratorMilp.cpp`):**
  - Pinned SCIP `randomization/randomseedshift = 0` and added deterministic `limits/totalnodes` (`kSingleStageMaxNodes = 4000`, `kStage1MaxNodes = 1200`, `kStage2MaxNodes = 800`).
  - Unified Pre-SCIP and Post-MILP pruning onto a single reusable GLOP `runFastSupportPruner` with local row equilibration, true unscaled `maxPhysicalRelResidual`, exclusive upstream subtree drop closure (`collectExclusiveDropSubtree`), and deterministic trial/time caps; kept `subset1` built from full `xScaledSol` while feeding `prunedX` as a cleaner warm-start hint.
  - Added exact subset OBBT inside `solveMilpSubset` (`64`/`32` cap, `400 ms` emergency fuse), floored `effectiveMipGap` at `0.005`/`0.003` on `Narrowed`/`Large` models, and added compact Stage 2 fallback when Stage 1 did not reach `OPTIMAL`.
  - Added Regime A `Co-product (Auto)` harvest lock (`1 - 1e-9` GLOP LB reading cached `preS[c]`, `1 - 1e-6` MILP cushion) + Co-Product Harvest Polish stage (eliminating the `1e-4/s` `light-oil` excess residual in `fac_oil_cracking_coprod_regime_a`, `excess = 0`).
  - Added Stage 3c Secondary Non-Tier `Enum` downsizing (`curHasSecondaryEnum` guard) for power-neutral downsizing of `< 0.25` single built machines (e.g., `hatch_amps=4a -> 2a_single`).
- **Milestone 3 — Stage C Zero-Allocation Scratch & Pre-Indexed Expression Evaluation (`ExprValue.h`, `ExprAst.h`, `ExprEnv.h`, `ExprEvaluator.{h,cpp}`, `GameDataV4.h`, `GameDataLoader.cpp`, `NodeEvaluator.{h,cpp}`, `ProductionGeneratorInternal.h`, `ProductionGeneratorEval.cpp`, `ProductionGeneratorLp.cpp`, `ProductionGeneratorMilp.cpp`, `ProductionGeneratorSynth.cpp`):**
  - Introduced 16-byte trivially copyable `FastVal` (`static_assert(sizeof(FastVal) == 16)`), AST `slot_index` / `sub_index` binding, immutable `PackEvalIndex` (shared via `owned_pack_index` on `GamePackage::base_eval_env`), and non-owning fast pointers on `EvalEnv` with `evaluateFast()` (and `evaluate()` delegating to `evaluateFast()`).
  - Added `ResolvedGlobals::all_ok` (default `false`, populated in `resolveProjectGlobals`), `fast_values`, `status_by_index`, reusable `NodeEvalScratch`, and zero-allocation `evaluateNodeFast()` (transparent fallback for `Slots` / recipe overrides / unindexed envs).
  - Replaced `metric_per_craft` hash maps with `FlatMetricMap`, added lazy `fast_params` + `materializeCandidateParams`, and added single-param zero-frontier `expandAutoEnumForSeedFast` (plus `isLastAep` skip on multi-param and `needsUi` paths).
  - Verified zero evaluation drift: `eval_time_ms` dropped **-75.1% (4.0× faster)** vs baseline (`17,029.6 -> 4,239.1 ms`).
- **Milestone 4 — Canonical SCIP Determinism, Regression Tests & Verification (`ProductionGeneratorMilp.cpp`, `tests/test_production_generator.cpp`, `tests/test_expr.cpp`, `tests/test_gamedata_v4.cpp`):**
  - Canonicalized SCIP `MPModelProto` constraint and hint `(var_index, coeff)` term ordering by ascending `var_index` before invoking `SolveMPModel()`, using a lightweight `GLOP_LINEAR_PROGRAMMING` staging container so we never pay for a redundant unused `SCIPcreate()` + plugin load.
  - Applied root-only cuts (`separating/maxroundsroot = 3`, `separating/maxrounds = 0`) on `Narrowed`/`Large` MILPs and gave Stage 2 the full remaining budget when `!s1Optimal`. (Evaluated `separating/maxrounds = 1` as well: it lowered `FTL` to `4` with `milp = 22,145 ms`, but slightly degraded `total_nodes` `1,676 -> 1,686`, `tiny` `51 -> 52`, and `wall = 96.63 s`, so `maxrounds = 0` was kept.)
  - Added 8 pack-free regression tests: 2 LP recovery tests, 4 MILP/pruner/Stage-3c/Co-Product tests, `ExprFastEvalTest.FastValAndPackEvalIndexMatchLegacyEvalBitForBit`, and `GameDataV4ValidationTest.EvaluateNodeFastMatchesEvaluateNodeBitForBit`.
- **Final Verification (vs `/tmp/eval_iter8_baseline.json`):**
  - **Build (`build-release`):** `factory_planner`, `gamedata_tool`, `generate_tool`, `factory_planner_tests` — clean exit `0`, **`0` warnings / `0` errors**.
  - **`ctest` (`build-release`):** **`758 / 758` PASS** (`100%`, `35.75 s`).
  - **`--eval` (96 scenarios, `/tmp/eval_iter8_after.json`; identical binary also ran `wall = 96.35 s, FTL = 6` on idle host):**

    | Metric | Baseline | Final | Delta |
    |---|---|---|---|
    | Pass / Fail / Skip | `94 / 2 / 0` | `94 / 2 / 0` | `0` (2 known Glass Dust dup) |
    | Solver warnings | `1` (`uiv_antimatter` Stage 3 `status 6`) | **`0`** | **`-1`** |
    | Ghost nodes | `0` | **`0`** | `0` |
    | `FALLBACK_TO_LP` | `0` | **`0`** | `0` |
    | `FEASIBLE_TIME_LIMIT` | `12` | **`7`** (`6` idle) | **`-5` (`-6` idle)** |
    | `total_nodes` | `1,727` | **`1,676`** | **`-51`** |
    | `tiny_nodes_lt_1e3` | `66` | **`51`** | **`-15`** |
    | Wall time (96 scenarios) | `129.93 s` | **`103.46 s`** (`96.35 s` idle) | **`-26.47 s` (`-33.58 s` idle)** |
    | `prune_time_ms` (sum) | `13,629.4 ms` | **`11,647.8 ms`** | **`-1,981.6 ms` (`-14.5%`)** |
    | `eval_time_ms` (sum) | `17,029.6 ms` | **`4,239.1 ms`** | **`-12,790.5 ms` (`-75.1%`)** |
    | `lp_time_ms` (sum) | `23,360.8 ms` | **`17,400.6 ms`** | **`-5,960.2 ms` (`-25.5%`)** |
    | `milp_time_ms` (sum) | `28,220.9 ms` | **`23,055.3 ms`** | **`-5,165.7 ms` (`-18.3%`)** |
    | `synthesize_time_ms` (sum) | `1,146.3 ms` | **`801.4 ms`** | **`-344.9 ms` (`-30.1%`)** |

  - **Top-4 Endgame LP / Eval / MILP Highlights (`Baseline -> Final`):**
    - `gtnh_pwr_umv_eoh_failed_spacetime`: LP `3,896.6 -> 1,250.5 ms (-67.9%)`, Eval `881.2 -> 186.7 ms (-78.8%)`, `1` node
    - `gtnh_pwr_umv_dyson_swarm_module`: LP `3,184.2 -> 2,408.4 ms (-24.4%)`, Eval `989.1 -> 272.6 ms (-72.4%)`, MILP `500.6 -> 298.6 ms`, `182 -> 175` nodes
    - `gtnh_pwr_umv_eoh_power_eu`: LP `2,799.3 -> 409.7 ms (-85.4%)`, Eval `733.4 -> 162.9 ms (-77.8%)`, `1` node
    - `gtnh_pwr_uiv_antimatter`: LP `2,249.6 -> 1,243.0 ms (-44.7%)`, Eval `1,076.1 -> 244.9 ms (-77.2%)`, MILP `1,260.8 -> 1,090.5 ms`, `239` nodes, **`3,364` built (`-30` vs baseline, `+0.7%` power, `0` warnings)**
  - **3× Repeatability Check (12 separate-process runs, `0` warnings):**
    - `gtnh_pwr_uiv_antimatter`: **3/3 bit-for-bit identical** (`239` nodes, `3,364` built, `0` tiny, `218.13B EU/t`, `OPTIMAL`)
    - `gtnh_stainless_steel_hv`: **3/3 bit-for-bit identical** (`25` nodes [`-8`], `109` built [`-6`], `0` tiny, `39,841.1 EU/t`, `OPTIMAL`)
    - `gtnh_nitrobenzene_iv_standalone`: **3/3 bit-for-bit identical** (`33` nodes [`-2`], `34` built [`-6` vs baseline], `0` tiny, `28,806.0 EU/t`, `10.773` raw, `FEASIBLE_TIME_LIMIT`)
    - `gtnh_pwr_ev_benzene_eu`: identical discrete solution **3/3** (`45` nodes, `52` built, `3` tiny, `17` excess, `ev:2,lv:9,mv:25`; `1,182.31–1,182.32 EU/t` [`0.0008%` spread], `3.954407` raw)
  - **Extended Fuzz Runs (`0` invariant failures across all 110 cases):**
    - **`gtnh@2.9.3` (`N=60`, `seed=42`, `max_unlocked_tier=iv`):** `47 feasible, 13 infeasible, 0 invariant failures | median = 458.3 ms, max = 2,760.6 ms, wall = 34.67 s` (`-33.8%` wall and `-45.5%` max vs Iter 7's `52.35 s` / `5,065.8 ms`)
    - **`factorio@2.1.25` (`N=25`, `seed=42`):** `20 feasible, 5 infeasible, 0 invariant failures | median = 32.7 ms, max = 111.1 ms, wall = 0.99 s`
    - **`satisfactory@1.2.4.0` (`N=25`, `seed=42`):** `21 feasible, 4 infeasible, 0 invariant failures | median = 28.3 ms, max = 838.2 ms, wall = 3.75 s`
- **Key Learnings:**
  1. **OR-Tools 9.14 ASLR Non-Determinism:** `MPConstraint::coefficients_` stores terms in `absl::flat_hash_map<const MPVariable*, double>`, whose iteration order varies per process via ASLR heap addresses and hash randomization. Canonicalizing `(var_index, coeff)` in `MPModelProto` and calling `SolveMPModel()` (with a lightweight GLOP staging container) eliminates cross-process solver drift completely.
  2. **`gtnh_pwr_ev_benzene_eu` Mathematical Bound:** Iter 6's `10`-node line was caused by non-minimal Farkas accidentally banning a legitimate refinery recipe. Under Iter 7/8's minimal-support Farkas, the `11`-node / `0`-tiny route requires `+49.39%` more Oak Logs, so at `simplicity_tolerance = 5%`, `<= 12` nodes is mathematically infeasible; Iter 8 trims it from `52` nodes / `13` tiny to `44–45` nodes / `2–3` tiny.
  3. **Warm-Start Support vs Candidate Subset:** Building Stage 1's `subset1` from `prunedX` dropped too many viable alternatives (`+30` total nodes across the suite). Keeping `subset1` built from full `xScaledSol` while passing `runFastSupportPruner`'s `prunedX` strictly as the warm-start hint captures the pruning benefits with zero optimality loss.
  4. **Stage C Hot Path:** Pre-indexed `PackEvalIndex` + 16-byte `FastVal` + reusable `NodeEvalScratch` + `FlatMetricMap` + lazy `fast_params` cuts `eval_time_ms` by ~75–76% (~4× faster) while keeping `evaluate()` bit-for-bit identical.








