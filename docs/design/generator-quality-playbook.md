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
  2. **GTNH 2.9.3 pack data gaps observed during energy-tier benchmarking:** `gen-steam` has a 13.4× steam consumption export bug; `gt-generators.json` omits `ucfe` from GT++ rocket fuel recipes; `ic2-nuclear-reactor` defaults `reactor_eut=0` and coolant-cell NBT loops collapse to self-loops; `extreme-heat-exchanger` outputs `densesupercriticalsteam` without a turbine consumer; Dyson Ground Unit and Antimatter SSASS/SLAM power machines are absent from `machines.json`; Eye of Harmony recipes export placeholder `eoh_eu_start == eoh_eu_output == 1e12` making net-positive `eu_out` unreachable; and `gt-chemicalreactor-e4d40fa425` (TNM) has a `+8H` stoichiometry bug (`9 H2O` instead of `5 H2O`).

