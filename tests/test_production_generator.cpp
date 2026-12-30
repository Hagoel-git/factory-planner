#include <gtest/gtest.h>

#include <absl/log/log.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "SyntheticPackageGenerator.h"
#include "core/data/GameDataLoader.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ProductionGenerator.h"
#include "core/graph/SubgraphView.h"
#include "services/UndoRedoSystem.h"

namespace {

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() /
              ("fp_gen_test_" + prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(dir);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::shared_ptr<const gamedata::GamePackage> loadPackageFromJson(const std::string& manifest) {
    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, *pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "load failed" : report.errors.front().formatted);
    return pkg;
}

std::shared_ptr<const gamedata::GamePackage> loadSatisfactoryFixture() {
    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport report;
    const std::filesystem::path path =
        std::filesystem::path(FP_TEST_DATA_DIR) / "satisfactory" / "game.json";
    const bool ok = gamedata::loadGamePackage(path, *pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "load failed" : report.errors.front().formatted);
    return pkg;
}

// Mandatory WYSIWYG parity & layout non-overlap verification helper (Spec §4.2)
void assertWysiwygAndLayout(const GeneratorResult& res, double tol = 1e-4) {
    ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
    ASSERT_NE(res.preview_graph, nullptr);
    ASSERT_NE(res.preview_solver, nullptr);
    EXPECT_TRUE(res.wysiwyg_verified) << "max_rel_err=" << res.wysiwyg_max_rel_error;
    EXPECT_LE(res.wysiwyg_max_rel_error, tol);

    // Independent fresh FactorySolver pass must match every target, input, and machine count
    FactorySolver freshSolver;
    const auto freshRes = freshSolver.solve(*res.preview_graph);
    ASSERT_EQ(freshRes.status, FactorySolver::SolverResultStatus::SUCCESS);

    for (const auto& ar : res.active_recipes) {
        const Node* n = res.preview_graph->getNode(ar.graph_node_id);
        ASSERT_NE(n, nullptr) << "Missing synthesized node for recipe " << ar.recipe_id;
        EXPECT_NEAR(n->machine_count, ar.machine_count, std::max(1e-5, tol * ar.machine_count))
            << "Machine count mismatch for recipe " << ar.recipe_id;
        EXPECT_NEAR(n->crafts, ar.crafts_per_s, std::max(1e-5, tol * ar.crafts_per_s))
            << "Craft rate mismatch for recipe " << ar.recipe_id;
    }

    // Verify every target sink achieves its requested rate
    for (const auto& t : res.produced_targets) {
        if (t.is_coproduct && t.rate_per_s <= 1e-9) {
            continue;
        }
        double sinkSum = 0.0;
        for (const Node& n : res.preview_graph->getNodes()) {
            if (n.kind == NodeKind::ResourceSink && n.virtual_resource_key == t.resource_id) {
                for (uint64_t pid : n.input_ports) {
                    if (const Port* p = res.preview_graph->getPort(pid)) {
                        sinkSum += p->rate;
                    }
                }
            }
        }
        EXPECT_NEAR(sinkSum, t.rate_per_s, std::max(1e-5, tol * t.rate_per_s))
            << "Target rate mismatch for " << t.resource_id;
    }

    // Verify 0 pairwise node AABB overlaps from Auto-Layout
    const auto& pkg = res.preview_graph->getGameData();
    std::vector<std::pair<uint64_t, Rect>> boxes;
    for (const Node& n : res.preview_graph->getNodes()) {
        const Vec2 sz = computeNodeLayout(n, pkg, NodeDensity::Default, res.preview_graph->getNodeEval(n.id)).size;
        boxes.emplace_back(n.id, Rect{n.position, Vec2{n.position.x + sz.x, n.position.y + sz.y}});
    }
    for (size_t i = 0; i < boxes.size(); ++i) {
        for (size_t j = i + 1; j < boxes.size(); ++j) {
            const Rect& a = boxes[i].second;
            const Rect& b = boxes[j].second;
            const bool overlapX = (a.min.x < b.max.x - 0.5f) && (b.min.x < a.max.x - 0.5f);
            const bool overlapY = (a.min.y < b.max.y - 0.5f) && (b.min.y < a.max.y - 0.5f);
            EXPECT_FALSE(overlapX && overlapY)
                << "Auto-layout overlap between nodes " << boxes[i].first << " and " << boxes[j].first;
        }
    }
}

const GeneratorActiveRecipeSummary* findActiveRecipe(const GeneratorResult& res, std::string_view recipeId) {
    for (const auto& ar : res.active_recipes) {
        if (ar.recipe_id == recipeId) return &ar;
    }
    return nullptr;
}

double findUsedInputRate(const GeneratorResult& res, std::string_view resourceId) {
    for (const auto& u : res.used_inputs) {
        if (u.resource_id == resourceId) return u.rate_per_s;
    }
    return 0.0;
}

double findExcessRate(const GeneratorResult& res, std::string_view resourceId) {
    for (const auto& ex : res.excess_byproducts) {
        if (ex.resource_id == resourceId) return ex.rate_per_s;
    }
    return 0.0;
}

bool hasFixKind(const GeneratorInfeasibilityReport& rep, GeneratorFixKind kind, std::string_view targetId = {}) {
    for (const auto& d : rep.diagnostics) {
        for (const auto& f : d.fixes) {
            if (f.kind == kind && (targetId.empty() || f.target_id == targetId)) {
                return true;
            }
        }
    }
    return false;
}

const GeneratorFixAction* findFix(const GeneratorInfeasibilityReport& rep,
                                  GeneratorFixKind kind,
                                  std::string_view targetId = {}) {
    for (const auto& d : rep.diagnostics) {
        for (const auto& f : d.fixes) {
            if (f.kind == kind && (targetId.empty() || f.target_id == targetId)) {
                return &f;
            }
        }
    }
    return nullptr;
}

// Rich synthetic test pack covering chains, alternates, objectives, byproducts, cycles,
// fluids vs items, extra_ports, chance, requires, globals visibility, and picker filters.
std::shared_ptr<const gamedata::GamePackage> makeRichGeneratorTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gen_rich", "name": "Generator Rich Test Pack" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",  "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L", "display_scale": 1 }
      },
      "attributes": {
        "machine": {
          "power": { "type": "number", "default": 10 },
          "min_tier": { "type": "number", "default": 1 },
          "max_tier": { "type": "number", "default": 3 }
        },
        "recipe": {
          "tier": { "type": "number", "default": 1 },
          "alternate": { "type": "bool", "default": false }
        }
      },
      "option_sets": {
        "tiers": {
          "attrs": { "t": { "type": "number", "default": 1 } },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1 } },
            { "key": "mv", "label": "MV", "attrs": { "t": 2 } },
            { "key": "hv", "label": "HV", "attrs": { "t": 3 } }
          ]
        }
      },
      "globals": {
        "unlock_advanced": { "label": "Unlock Advanced", "type": "bool", "default": true }
      },
      "parameters": {
        "clock": { "label": "Clock", "type": "number", "default": 100, "min": 10, "max": 250 },
        "tier": {
          "label": "Tier", "type": "enum", "option_set": "tiers", "default": "lv",
          "allowed_if": "option.t >= machine.min_tier && option.t <= machine.max_tier"
        },
        "fuel_choice": {
          "label": "Fuel", "type": "resource_choice",
          "resources": ["coal", "wood"], "default": "coal"
        }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "split_sign": true, "display": ["totals", "body"] },
        "ceil_cost": { "label": "Ceil Cost", "unit": "", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "std": {
          "params": ["clock"],
          "craft_time": "recipe.time / (machine.speed * (param.clock / 100))",
          "metrics": {
            "power": { "per_machine": "machine.power * (param.clock / 100)" },
            "ceil_cost": { "value": "ceil(node.machines) * 5" }
          }
        },
        "tiered": {
          "params": ["tier"],
          "requires": [{ "expr": "param.tier.t >= recipe.tier", "message": "Tier too low for recipe" }],
          "craft_time": "recipe.time / machine.speed",
          "metrics": {
            "power": { "per_machine": "machine.power * param.tier.t" }
          }
        },
        "burner": {
          "params": ["fuel_choice"],
          "craft_time": "recipe.time / machine.speed",
          "extra_ports": [
            { "id": "fuel", "dir": "in", "resource_param": "fuel_choice", "amount": "1.0" }
          ],
          "metrics": {
            "power": { "per_machine": "0" }
          }
        },
        "generator": {
          "craft_time": "recipe.time / machine.speed",
          "metrics": {
            "power": { "per_machine": "-machine.power" }
          }
        }
      },
      "recipe_picker": {
        "filters": [
          {
            "id": "max_tier", "label": "Max Tier", "type": "enum", "option_set": "tiers",
            "match": "recipe.tier <= option.t"
          },
          {
            "id": "no_alt", "label": "Alternate Only", "type": "tristate",
            "match": "recipe.alternate"
          }
        ]
      },
      "resources": [
        { "id": "iron-ore", "name": "Iron Ore", "kind": "item" },
        { "id": "copper-ore", "name": "Copper Ore", "kind": "item" },
        { "id": "crude-oil", "name": "Crude Oil", "kind": "fluid" },
        { "id": "water", "name": "Water", "kind": "fluid" },
        { "id": "coal", "name": "Coal", "kind": "item" },
        { "id": "wood", "name": "Wood", "kind": "item" },
        { "id": "diamond", "name": "Diamond", "kind": "item" },
        { "id": "iron-ingot", "name": "Iron Ingot", "kind": "item" },
        { "id": "copper-ingot", "name": "Copper Ingot", "kind": "item" },
        { "id": "iron-plate", "name": "Iron Plate", "kind": "item" },
        { "id": "iron-rod", "name": "Iron Rod", "kind": "item" },
        { "id": "screws", "name": "Screws", "kind": "item" },
        { "id": "rip", "name": "Reinforced Iron Plate", "kind": "item" },
        { "id": "plastic", "name": "Plastic", "kind": "item" },
        { "id": "hor", "name": "Heavy Oil Residue", "kind": "fluid" },
        { "id": "fuel", "name": "Fuel", "kind": "fluid" },
        { "id": "polymer", "name": "Polymer", "kind": "item" },
        { "id": "widget", "name": "Widget", "kind": "item" },
        { "id": "crystal", "name": "Crystal", "kind": "item" },
        { "id": "u238", "name": "Uranium-238", "kind": "item" },
        { "id": "u235", "name": "Uranium-235", "kind": "item" },
        { "id": "cat", "name": "Catalyst", "kind": "item" },
        { "id": "spent-cat", "name": "Spent Catalyst", "kind": "item" },
        { "id": "chem-prod", "name": "Chemical Product", "kind": "item" },
        { "id": "recyc-feed", "name": "Recycle Feed", "kind": "item" },
        { "id": "recyc-prod", "name": "Recycle Product", "kind": "item" },
        { "id": "recyc-byp", "name": "Recycle Byproduct", "kind": "item" },
        { "id": "byp-mid", "name": "Byproduct Mid", "kind": "item" },
        { "id": "loop-a", "name": "Loop A", "kind": "item" },
        { "id": "loop-b", "name": "Loop B", "kind": "item" },
        { "id": "rare-dust", "name": "Rare Dust", "kind": "item" },
        { "id": "adv-chip", "name": "Advanced Chip", "kind": "item" },
        { "id": "burner-brick", "name": "Burner Brick", "kind": "item" },
        { "id": "hv-core", "name": "HV Core", "kind": "item" }
      ],
      "machines": [
        { "id": "smelter-eco", "name": "Eco Smelter", "profile": "std", "speed": 1.0, "attrs": { "power": 2 } },
        { "id": "smelter-fast", "name": "Fast Smelter", "profile": "std", "speed": 4.0, "attrs": { "power": 40 } },
        { "id": "assembler", "name": "Assembler", "profile": "std", "speed": 1.0, "attrs": { "power": 15 } },
        { "id": "refinery", "name": "Refinery", "profile": "std", "speed": 1.0, "attrs": { "power": 30 } },
        { "id": "sink", "name": "Awesome Sink", "profile": "std", "speed": 1.0, "attrs": { "power": 1 } },
        { "id": "coal-gen", "name": "Coal Generator", "profile": "generator", "speed": 1.0, "attrs": { "power": 75 } },
        { "id": "kiln", "name": "Burner Kiln", "profile": "burner", "speed": 1.0, "attrs": { "power": 0 } },
        { "id": "gt-mach", "name": "Tiered Machine", "profile": "tiered", "speed": 1.0, "attrs": { "power": 10, "min_tier": 1, "max_tier": 3 } },
        { "id": "hv-only-mach", "name": "HV Dedicated Machine", "profile": "tiered", "speed": 2.0, "attrs": { "power": 20, "min_tier": 3, "max_tier": 3 } }
      ],
      "recipes": [
        { "id": "smelt-iron", "name": "Iron Ingot", "time": 2.0, "machines": ["smelter-eco", "smelter-fast"],
          "in": [["iron-ore", 2]], "out": [["iron-ingot", 2]] },
        { "id": "smelt-iron-alloy", "name": "Alternate: Iron Alloy Ingot", "time": 2.0, "machines": ["smelter-eco"],
          "attrs": { "alternate": true },
          "in": [["iron-ore", 1], ["copper-ore", 1]], "out": [["iron-ingot", 3]] },
        { "id": "smelt-copper", "name": "Copper Ingot", "time": 2.0, "machines": ["smelter-eco", "smelter-fast"],
          "in": [["copper-ore", 2]], "out": [["copper-ingot", 2]] },
        { "id": "iron-plate", "name": "Iron Plate", "time": 2.0, "machines": ["assembler"],
          "in": [["iron-ingot", 3]], "out": [["iron-plate", 2]] },
        { "id": "iron-rod", "name": "Iron Rod", "time": 2.0, "machines": ["assembler"],
          "in": [["iron-ingot", 1]], "out": [["iron-rod", 1]] },
        { "id": "screws", "name": "Screws", "time": 1.0, "machines": ["assembler"],
          "in": [["iron-rod", 1]], "out": [["screws", 4]] },
        { "id": "rip-base", "name": "Reinforced Iron Plate", "time": 6.0, "machines": ["assembler"],
          "in": [["iron-plate", 6], ["screws", 12]], "out": [["rip", 1]] },
        { "id": "rip-stitched", "name": "Alternate: Stitched Iron Plate", "time": 4.0, "machines": ["assembler"],
          "attrs": { "alternate": true },
          "in": [["iron-plate", 4], ["copper-ingot", 4]], "out": [["rip", 1]] },

        { "id": "plastic-byp", "name": "Plastic (With HOR)", "time": 2.0, "machines": ["refinery"],
          "in": [["crude-oil", 1000]], "out": [["plastic", 2], ["hor", 500]] },
        { "id": "plastic-clean", "name": "Plastic (Clean)", "time": 4.0, "machines": ["refinery"],
          "attrs": { "alternate": true },
          "in": [["crude-oil", 1500]], "out": [["plastic", 2]] },
        { "id": "hor-to-fuel", "name": "Diluted Fuel", "time": 2.0, "machines": ["refinery"],
          "in": [["hor", 500], ["water", 1000]], "out": [["fuel", 1000]] },
        { "id": "fuel-to-plastic", "name": "Recycled Plastic", "time": 2.0, "machines": ["refinery"],
          "in": [["fuel", 500], ["polymer", 1]], "out": [["plastic", 2]] },
        { "id": "sink-hor", "name": "Sink HOR", "time": 1.0, "machines": ["sink"],
          "in": [["hor", 1000]], "out": [] },
        { "id": "burn-coal", "name": "Burn Coal", "time": 4.0, "machines": ["coal-gen"],
          "in": [["coal", 1], ["water", 1000]], "out": [] },

        { "id": "widget-eco-raw", "name": "Widget (Low Raw, High Machines/Power)", "time": 10.0, "machines": ["smelter-fast"],
          "in": [["iron-ore", 1]], "out": [["widget", 1]] },
        { "id": "widget-fast-mach", "name": "Widget (Few Machines, High Raw/Power)", "time": 1.0, "machines": ["smelter-fast"],
          "in": [["iron-ore", 5]], "out": [["widget", 1]] },
        { "id": "widget-low-power", "name": "Widget (Low Power, Mid Raw/Machines)", "time": 4.0, "machines": ["smelter-eco"],
          "in": [["iron-ore", 3]], "out": [["widget", 1]] },

        { "id": "crystal-fluid", "name": "Crystal (Lots of Water + 1 Diamond)", "time": 2.0, "machines": ["refinery"],
          "in": [["water", 1000], ["diamond", 1]], "out": [["crystal", 1]] },
        { "id": "crystal-diamonds", "name": "Crystal (10 Diamonds, No Water)", "time": 2.0, "machines": ["refinery"],
          "in": [["diamond", 10]], "out": [["crystal", 1]] },

        { "id": "kovarex", "name": "Kovarex Enrichment", "time": 1.0, "machines": ["assembler"],
          "in": [["u238", 2], ["u235", 40]], "out": [["u238", 1], ["u235", 41]] },

        { "id": "cat-use", "name": "Catalyzed Synthesis", "time": 1.0, "machines": ["refinery"],
          "in": [["iron-ore", 2], ["cat", 10]], "out": [["chem-prod", 2], ["spent-cat", 10]] },
        { "id": "cat-regen-full", "name": "Full Catalyst Regen", "time": 1.0, "machines": ["refinery"],
          "in": [["spent-cat", 10]], "out": [["cat", 10]] },
        { "id": "cat-regen-lossy", "name": "Lossy Catalyst Regen", "time": 1.0, "machines": ["refinery"],
          "in": [["spent-cat", 10]], "out": [["cat", 9]] },

        { "id": "two-hop-make", "name": "Make Recyc Prod + Byp", "time": 1.0, "machines": ["refinery"],
          "in": [["recyc-feed", 4]], "out": [["recyc-prod", 2], ["recyc-byp", 4]] },
        { "id": "two-hop-step1", "name": "Recyc Byp to Mid", "time": 1.0, "machines": ["refinery"],
          "in": [["recyc-byp", 4]], "out": [["byp-mid", 2]] },
        { "id": "two-hop-step2", "name": "Mid back to Recyc Feed", "time": 1.0, "machines": ["refinery"],
          "in": [["byp-mid", 2]], "out": [["recyc-feed", 2]] },
        { "id": "ext-recyc-feed", "name": "Extract Recyc Feed", "time": 1.0, "machines": ["refinery"],
          "in": [], "out": [["recyc-feed", 1]] },

        { "id": "loop-ab", "name": "A to B", "time": 1.0, "machines": ["assembler"],
          "in": [["loop-a", 1]], "out": [["loop-b", 1]] },
        { "id": "loop-ba", "name": "B to A", "time": 1.0, "machines": ["assembler"],
          "in": [["loop-b", 1]], "out": [["loop-a", 1]] },
        { "id": "make-loop-a", "name": "Make Loop A", "time": 1.0, "machines": ["assembler"],
          "in": [["iron-ore", 1]], "out": [["loop-a", 1]] },

        { "id": "chance-dust", "name": "Sift Rare Dust", "time": 2.0, "machines": ["assembler"],
          "in": [["iron-ore", 2]],
          "out": [{ "res": "rare-dust", "amount": 1, "chance": 0.25 }] },

        { "id": "adv-chip-rec", "name": "Advanced Chip", "time": 2.0, "machines": ["assembler"],
          "visible_if": "global.unlock_advanced",
          "in": [["iron-ingot", 2]], "out": [["adv-chip", 1]] },

        { "id": "bake-brick", "name": "Bake Burner Brick", "time": 2.0, "machines": ["kiln"],
          "in": [["iron-ore", 1]], "out": [["burner-brick", 1]] },

        { "id": "hv-core-rec", "name": "HV Core", "time": 2.0, "machines": ["gt-mach", "hv-only-mach"],
          "attrs": { "tier": 3 },
          "in": [["iron-ingot", 2]], "out": [["hv-core", 1]] }
      ]
    })JSON";
    return loadPackageFromJson(manifest);
}

} // namespace

// ============================================================================
// 1. Core Chains, Diamond Shared Intermediate, Multi-Target & Ready Intermediates
// ============================================================================

TEST(ProductionGeneratorTest, LinearChainAndFormulaPreservation) {
    auto pkg = loadSatisfactoryFixture();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    GeneratorRequest req;
    GeneratorTargetSpec t;
    t.resource_id = "iron-plate";
    t.rate_expr = "10 * 2"; // 20/min = 1/3 /s
    t.rate_unit = gamedata::RateUnit::PerMinute;
    t.canonical_rate_per_s = 20.0 / 60.0;
    req.targets.push_back(t);

    const auto res = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(res);

    // Hand math:
    // iron-plate: 3 iron-ingot -> 2 iron-plate in 6s (20/min per Constructor). Need 20/min => 1.0 Constructor, 30/min iron-ingot.
    // iron-ingot: 1 iron-ore -> 1 iron-ingot in 2s (30/min per Smelter). Need 30/min => 1.0 Smelter, 30/min iron-ore.
    const auto* plateRec = findActiveRecipe(res, "iron-plate");
    const auto* ingotRec = findActiveRecipe(res, "iron-ingot");
    ASSERT_NE(plateRec, nullptr);
    ASSERT_NE(ingotRec, nullptr);
    EXPECT_NEAR(plateRec->machine_count, 1.0, 1e-5);
    EXPECT_NEAR(ingotRec->machine_count, 1.0, 1e-5);
    EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 0.5, 1e-5); // 30/min = 0.5/s

    // Verify formula expression preserved on ResourceSink
    bool foundFormula = false;
    for (const Node& n : res.preview_graph->getNodes()) {
        if (n.kind == NodeKind::ResourceSink && n.virtual_resource_key == "iron-plate") {
            const Port* p = res.preview_graph->getPort(n.input_ports.front());
            ASSERT_NE(p, nullptr);
            EXPECT_EQ(p->constraint_expr, "10 * 2");
            EXPECT_EQ(p->constraint_mode, ConstraintMode::TARGET);
            foundFormula = true;
        }
    }
    EXPECT_TRUE(foundFormula);
}

TEST(ProductionGeneratorTest, DiamondSharedIntermediateAndMultiTarget) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // Target 1: 10/min Reinforced Iron Plate (using base recipe by blacklisting stitched alt)
    //   rip-base: 6 iron-plate + 12 screws -> 1 rip (6s)
    //   10/min rip = 1/6 /s -> needs 1/s iron-plate (1.5/s iron-ingot) and 2/s screws (0.5/s iron-rod -> 0.5/s iron-ingot)
    //   Total iron-ingot = 2.0/s -> shared between iron-plate & iron-rod (diamond!)
    // Target 2: 60/min Copper Ingot (1.0/s)
    GeneratorRequest req;
    req.targets.push_back({"rip", "", gamedata::RateUnit::PerMinute, 10.0 / 60.0});
    req.targets.push_back({"copper-ingot", "", gamedata::RateUnit::PerMinute, 1.0});
    addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "rip-stitched");
    addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "smelt-iron-alloy");

    const auto res = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(res);

    const auto* smeltIron = findActiveRecipe(res, "smelt-iron");
    const auto* smeltCopper = findActiveRecipe(res, "smelt-copper");
    ASSERT_NE(smeltIron, nullptr);
    ASSERT_NE(smeltCopper, nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 2.0, 1e-5);
    EXPECT_NEAR(findUsedInputRate(res, "copper-ore"), 1.0, 1e-5);
}

TEST(ProductionGeneratorTest, ReadyIntermediateCappedConsumedFirstAndUnlimitedSkipsUpstream) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // Base request: 10/min RIP -> needs 120/min (2.0/s) Screws + 60/min (1.0/s) Iron Plate.
    GeneratorRequest req;
    req.targets.push_back({"rip", "", gamedata::RateUnit::PerMinute, 10.0 / 60.0});
    addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "rip-stitched");
    addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "smelt-iron-alloy");

    // Add capped ready intermediate: 60/min (1.0/s) Screws
    GeneratorInputSpec readyScrews;
    readyScrews.resource_id = "screws";
    readyScrews.enabled = true;
    readyScrews.unlimited = false;
    readyScrews.limit_expr = "60";
    readyScrews.limit_unit = gamedata::RateUnit::PerMinute;
    readyScrews.canonical_limit_per_s = 1.0;
    req.inputs.push_back(readyScrews);

    const auto resCapped = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(resCapped);

    // Must consume all 1.0/s ready screws and craft only remaining 1.0/s screws (= 0.25/s rods)
    EXPECT_NEAR(findUsedInputRate(resCapped, "screws"), 1.0, 1e-5);
    const auto* screwRec = findActiveRecipe(resCapped, "screws");
    ASSERT_NE(screwRec, nullptr);
    EXPECT_NEAR(screwRec->crafts_per_s, 0.25, 1e-5); // 0.25 * 4 = 1.0/s crafted
    // Total iron ore = 1.5 (for 1.0 plate) + 0.25 (for 0.25 rods) = 1.75/s
    EXPECT_NEAR(findUsedInputRate(resCapped, "iron-ore"), 1.75, 1e-5);

    // Now make Screws UNLIMITED -> must skip upstream screws & iron-rod recipes completely!
    req.inputs.back().unlimited = true;
    const auto resUnlimited = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(resUnlimited);

    EXPECT_NEAR(findUsedInputRate(resUnlimited, "screws"), 2.0, 1e-5);
    EXPECT_EQ(findActiveRecipe(resUnlimited, "screws"), nullptr);
    EXPECT_EQ(findActiveRecipe(resUnlimited, "iron-rod"), nullptr);
    EXPECT_NEAR(findUsedInputRate(resUnlimited, "iron-ore"), 1.5, 1e-5);
}

TEST(ProductionGeneratorTest, InvalidRequestsReturnClearStatus) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // Empty targets
    {
        GeneratorRequest req;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        EXPECT_EQ(res.status, GeneratorStatus::InvalidRequest);
    }
    // Unknown target resource
    {
        GeneratorRequest req;
        req.targets.push_back({"does-not-exist", "", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        EXPECT_EQ(res.status, GeneratorStatus::InvalidRequest);
    }
    // Non-linear Value metric requested for MinimizeMetric
    {
        GeneratorRequest req;
        req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMetric;
        req.objective_metric_id = "ceil_cost";
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        EXPECT_EQ(res.status, GeneratorStatus::InvalidRequest);
    }
}

// ============================================================================
// 2. All Objectives, Negative-Power Coercivity & Fluid/Item Normalization
// ============================================================================

TEST(ProductionGeneratorTest, ObjectivesChooseDistinctOptimaAndNegativePowerBounded) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    EXPECT_TRUE(index.isLinearMetric("power"));
    EXPECT_FALSE(index.isLinearMetric("ceil_cost"));

    // 1. MinimizeRawInputs -> widget-eco-raw (1 ore/widget)
    {
        GeneratorRequest req;
        req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "widget-eco-raw"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "burn-coal"), nullptr);
    }

    // 2. MinimizeMachines -> widget-fast-mach (0.25 machines/widget in smelter-fast speed 4)
    {
        GeneratorRequest req;
        req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "widget-fast-mach"), nullptr);
    }

    // 3. MinimizeMetric("power") -> widget-low-power (4 machines * 2 MW = 8 MW vs 10 MW / 100 MW)
    //    AND burn-coal (-75 MW generator) MUST NOT cause UNBOUNDED or run spuriously!
    {
        GeneratorRequest req;
        req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMetric;
        req.objective_metric_id = "power";
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "widget-low-power"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "burn-coal"), nullptr);
    }

    // 4. MinimizeByproducts -> plastic-clean (0 HOR) instead of plastic-byp (500 HOR)
    {
        GeneratorRequest req;
        req.targets.push_back({"plastic", "", gamedata::RateUnit::PerSecond, 2.0});
        req.objective = GeneratorObjectiveKind::MinimizeByproducts;
        req.allow_disposal_sinks = false;
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "hor-to-fuel");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "plastic-clean"), nullptr);
        EXPECT_EQ(findExcessRate(res, "hor"), 0.0);
    }

    // 5. CustomWeighted: heavy machine weight picks widget-fast-mach; heavy power weight picks widget-low-power
    {
        GeneratorRequest req;
        req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::CustomWeighted;
        req.objective_metric_id = "power";
        req.weights.raw_input_weight = 0.0;
        req.weights.machine_weight = 100.0;
        req.weights.metric_weight = 0.0;
        req.weights.byproduct_weight = 0.0;
        const auto resMach = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(resMach);
        EXPECT_NE(findActiveRecipe(resMach, "widget-fast-mach"), nullptr);

        req.weights.machine_weight = 0.0;
        req.weights.metric_weight = 100.0;
        const auto resPow = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(resPow);
        EXPECT_NE(findActiveRecipe(resPow, "widget-low-power"), nullptr);
    }
}

TEST(ProductionGeneratorTest, FluidVsItemNormalizationPreventsFluidDominance) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // crystal-fluid uses 1000 L Water + 1 Diamond; crystal-diamonds uses 10 Diamonds.
    // Median fluid port amount is ~1000 L, median item amount is ~2 -> normalized cost:
    //   crystal-fluid ≈ 1000/1000 + 1/2 = 1.5  <  crystal-diamonds ≈ 10/2 = 5.0!
    // Unnormalized cost:
    //   crystal-fluid = 1001  >  crystal-diamonds = 10!
    GeneratorRequest req;
    req.targets.push_back({"crystal", "", gamedata::RateUnit::PerSecond, 1.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;

    req.weights.normalize_resource_kinds = true;
    const auto resNorm = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resNorm);
    EXPECT_NE(findActiveRecipe(resNorm, "crystal-fluid"), nullptr);

    req.weights.normalize_resource_kinds = false;
    const auto resRaw = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resRaw);
    EXPECT_NE(findActiveRecipe(resRaw, "crystal-diamonds"), nullptr);
}

// ============================================================================
// 3. Alternates & Blacklist Workflow (Reverse Chronological, Undo Last, Clear)
// ============================================================================

TEST(ProductionGeneratorTest, AlternatesAndBlacklistWorkflow) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"iron-ingot", "", gamedata::RateUnit::PerSecond, 6.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;

    // 1. Default: smelt-iron-alloy uses 2 ore -> 3 ingots (total 4 ore for 6 ingots) vs smelt-iron (6 ore)
    const auto res0 = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res0);
    ASSERT_NE(findActiveRecipe(res0, "smelt-iron-alloy"), nullptr);
    EXPECT_EQ(findActiveRecipe(res0, "smelt-iron-alloy")->machine_id, "smelter-eco");

    // 2. Blacklist smelt-iron-alloy -> switches to smelt-iron
    addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "smelt-iron-alloy", "Iron Alloy");
    const auto res1 = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res1);
    ASSERT_NE(findActiveRecipe(res1, "smelt-iron"), nullptr);
    EXPECT_EQ(findActiveRecipe(res1, "smelt-iron-alloy"), nullptr);

    // 3. Blacklist smelter-fast -> forces smelter-eco on MinimizeMachines
    req.objective = GeneratorObjectiveKind::MinimizeMachines;
    const auto resFast = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resFast);
    EXPECT_EQ(findActiveRecipe(resFast, "smelt-iron")->machine_id, "smelter-fast");

    addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "smelter-fast", "Fast Smelter");
    const auto resEco = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resEco);
    EXPECT_EQ(findActiveRecipe(resEco, "smelt-iron")->machine_id, "smelter-eco");

    // 4. Reverse chronological ordering, Undo Last, and Clear All
    addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "copper-ore", "Copper Ore");
    const auto ordered = orderedBlacklistNewestFirst(req);
    ASSERT_EQ(ordered.size(), 3u);
    EXPECT_EQ(ordered[0].kind, GeneratorBlacklistKind::ResourceInput);
    EXPECT_EQ(ordered[0].id, "copper-ore");
    EXPECT_EQ(ordered[1].kind, GeneratorBlacklistKind::Machine);
    EXPECT_EQ(ordered[1].id, "smelter-fast");
    EXPECT_EQ(ordered[2].kind, GeneratorBlacklistKind::Recipe);
    EXPECT_EQ(ordered[2].id, "smelt-iron-alloy");

    // Verify ResourceInput synced to req.inputs as disabled
    bool copperDisabledInInputs = false;
    for (const auto& inp : req.inputs) {
        if (inp.resource_id == "copper-ore" && !inp.enabled) {
            copperDisabledInInputs = true;
        }
    }
    EXPECT_TRUE(copperDisabledInInputs);

    // Undo Last restores copper-ore
    const auto undone = undoLastBlacklistEntry(req);
    ASSERT_TRUE(undone.has_value());
    EXPECT_EQ(undone->id, "copper-ore");
    for (const auto& inp : req.inputs) {
        if (inp.resource_id == "copper-ore") {
            EXPECT_TRUE(inp.enabled);
        }
    }

    // Clear All recovers original optimum
    clearBlacklist(req);
    EXPECT_TRUE(req.blacklist.empty());
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    const auto resRecovered = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resRecovered);
    EXPECT_NE(findActiveRecipe(resRecovered, "smelt-iron-alloy"), nullptr);

    // Disabling copper-ore input switches smelt-iron-alloy -> smelt-iron automatically
    addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "copper-ore", "Copper Ore");
    const auto resNoCopper = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resNoCopper);
    EXPECT_NE(findActiveRecipe(resNoCopper, "smelt-iron"), nullptr);
    EXPECT_EQ(findActiveRecipe(resNoCopper, "smelt-iron-alloy"), nullptr);
}

// ============================================================================
// 4. Byproducts, Catalytic Loops, Self-Loops, Lossless Cycles & Policies
// ============================================================================

TEST(ProductionGeneratorTest, KovarexSelfLoopComputesExactMakeupAndSelfWire) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // Kovarex: 2 u238 + 40 u235 -> 1 u238 + 41 u235 (net: 1 u238 -> 1 u235)
    GeneratorRequest req;
    req.targets.push_back({"u235", "", gamedata::RateUnit::PerSecond, 2.0});
    // Ensure u235 is NOT supplied as external input
    req.auto_raw_inputs = false;
    req.inputs.push_back({"u238", true, true});

    const auto res = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(res);

    const auto* kov = findActiveRecipe(res, "kovarex");
    ASSERT_NE(kov, nullptr);
    EXPECT_NEAR(kov->crafts_per_s, 2.0, 1e-5);
    EXPECT_NEAR(findUsedInputRate(res, "u238"), 2.0, 1e-5);
    EXPECT_NEAR(findUsedInputRate(res, "u235"), 0.0, 1e-5);

    // Must wire self-loops on u235 and u238
    size_t selfLoops = 0;
    for (const Connection& c : res.preview_graph->getConnections()) {
        const Port* fp = res.preview_graph->getPort(c.from_port);
        const Port* tp = res.preview_graph->getPort(c.to_port);
        if (fp && tp && fp->node_id == kov->graph_node_id && tp->node_id == kov->graph_node_id) {
            ++selfLoops;
        }
    }
    EXPECT_EQ(selfLoops, 2u);
}

TEST(ProductionGeneratorTest, CatalyticCycleClosedAndLossyMakeup) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // 1. Closed 100% regeneration cycle (0 external catalyst needed!)
    {
        GeneratorRequest req;
        req.targets.push_back({"chem-prod", "", gamedata::RateUnit::PerSecond, 4.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "cat-regen-lossy");
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "cat");

        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "cat-use"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "cat-regen-full"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "cat"), 0.0, 1e-5);
        EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 4.0, 1e-5);
    }

    // 2. Lossy 90% regeneration cycle (needs 10% external catalyst makeup!)
    {
        GeneratorRequest req;
        req.targets.push_back({"chem-prod", "", gamedata::RateUnit::PerSecond, 4.0});
        // Use MinimizeRawInputs + 0% simplicity tolerance: with unlimited ready intermediate
        // 'cat' (weight 1e-4), Balanced or 5% tolerance intentionally trades extra cheap ready
        // catalyst to drop the 2 extra regeneration machines.
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.simplicity_tolerance = 0.0;
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "cat-regen-full");
        // cat is not a natural raw since cat-regen outputs it; supply it as ready makeup input
        req.inputs.push_back({"cat", true, true});

        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        // 4 chem-prod/s -> 2 crafts/s of cat-use -> 20 cat/s used -> 18 cat/s regenerated -> 2 cat/s makeup!
        EXPECT_NEAR(findUsedInputRate(res, "cat"), 2.0, 1e-5);
        EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 4.0, 1e-5);
    }
}

TEST(ProductionGeneratorTest, TwoHopByproductRecyclingAndLosslessCycleZeroFlow) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // 2-hop recycling: two-hop-make (4 recyc-feed -> 2 recyc-prod + 4 recyc-byp)
    //   -> two-hop-step1 (4 recyc-byp -> 2 byp-mid) -> two-hop-step2 (2 byp-mid -> 2 recyc-feed)
    // Net recyc-feed needed for 2 recyc-prod = 2 recyc-feed instead of 4!
    {
        GeneratorRequest req;
        req.targets.push_back({"recyc-prod", "", gamedata::RateUnit::PerSecond, 2.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NE(findActiveRecipe(res, "two-hop-make"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "two-hop-step1"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "two-hop-step2"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "recyc-feed"), 2.0, 1e-5);
        EXPECT_NEAR(findExcessRate(res, "recyc-byp"), 0.0, 1e-5);
    }

    // Lossless A <-> B cycle must yield x_AB = x_BA = 0 (no phantom flow)
    {
        GeneratorRequest req;
        req.targets.push_back({"loop-a", "", gamedata::RateUnit::PerSecond, 3.0});
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NE(findActiveRecipe(res, "make-loop-a"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "loop-ab"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "loop-ba"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 3.0, 1e-5);
    }
}

TEST(ProductionGeneratorTest, ByproductPoliciesAndDisposalSinks) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // Base: produce 2/s Plastic. Block recycling so HOR is a pure byproduct.
    GeneratorRequest baseReq;
    baseReq.targets.push_back({"plastic", "", gamedata::RateUnit::PerSecond, 2.0});
    baseReq.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    addBlacklistEntry(baseReq, GeneratorBlacklistKind::Recipe, "hor-to-fuel");
    addBlacklistEntry(baseReq, GeneratorBlacklistKind::Recipe, "two-hop-step1");

    // 1. AllowWithPenalty + sinks OFF -> picks plastic-byp (1000 oil < 1500 oil) with 500 HOR excess
    {
        auto req = baseReq;
        req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        req.allow_disposal_sinks = false;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "plastic-byp"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "sink-hor"), nullptr);
        EXPECT_NEAR(findExcessRate(res, "hor"), 500.0, 1e-4);
    }

    // 2. AllowWithPenalty + sinks ON -> picks plastic-byp AND sinks 500 HOR into sink-hor (0 excess!)
    {
        auto req = baseReq;
        req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        req.allow_disposal_sinks = true;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "plastic-byp"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "sink-hor"), nullptr);
        EXPECT_NEAR(findExcessRate(res, "hor"), 0.0, 1e-4);
    }

    // 3. MinimizeStrict + sinks OFF -> prefers plastic-clean (0 byproduct > lower oil!)
    {
        auto req = baseReq;
        req.byproduct_policy = GeneratorByproductPolicy::MinimizeStrict;
        req.allow_disposal_sinks = false;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "plastic-clean"), nullptr);
        EXPECT_NEAR(findExcessRate(res, "hor"), 0.0, 1e-4);
    }

    // 4. ForbidExcess + sinks OFF -> picks plastic-clean (hard s_hor = 0)
    {
        auto req = baseReq;
        req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
        req.allow_disposal_sinks = false;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "plastic-clean"), nullptr);
        EXPECT_NEAR(findExcessRate(res, "hor"), 0.0, 1e-4);
    }
}

// ============================================================================
// 5. GameData v4 Mechanics: extra_ports, chance, requires, globals, filters, extractors
// ============================================================================

TEST(ProductionGeneratorTest, ExtraPortsDynamicFuelChoiceChanceRequiresAndGlobals) {
    auto pkg = makeRichGeneratorTestPackage();

    // 1. Dynamic extra_ports resource_choice: bake-brick uses kiln (xin:fuel = coal or wood).
    //    Disable coal -> generator automatically expands resource_choice and selects wood!
    {
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"burner-brick", "", gamedata::RateUnit::PerSecond, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "coal");

        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "coal"), 0.0, 1e-5);
        EXPECT_NEAR(findUsedInputRate(res, "wood"), 1.0, 1e-5);
    }

    // 2. Chance < 1: chance-dust has amount=1, chance=0.25 -> needs 4 crafts/s for 1 dust/s
    {
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"rare-dust", "", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        const auto* dustRec = findActiveRecipe(res, "chance-dust");
        ASSERT_NE(dustRec, nullptr);
        EXPECT_NEAR(dustRec->crafts_per_s, 4.0, 1e-5);
        EXPECT_NEAR(findUsedInputRate(res, "iron-ore"), 8.0, 1e-5);
    }

    // 3. requires + default_param_overrides:
    //    hv-core-rec requires tier >= 3. Default tier on gt-mach is lv (1) -> gt-mach BLOCKED,
    //    while hv-only-mach (min_tier=3) resolves to hv (3) and succeeds.
    //    If we blacklist hv-only-mach, default lv blocks gt-mach (Infeasible Tier 1),
    //    and setting default_param_overrides["tier"] = "hv" unlocks gt-mach!
    {
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"hv-core", "", gamedata::RateUnit::PerSecond, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "hv-only-mach");

        const auto resBlocked = ProductionGenerator::generate(pkg, req, globals);
        EXPECT_EQ(resBlocked.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(resBlocked.infeasibility.tier, 1);

        req.default_param_overrides["tier"] = gamedata::ParamValue::string("hv");
        const auto resUnlocked = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(resUnlocked);
        ASSERT_NE(findActiveRecipe(resUnlocked, "hv-core-rec"), nullptr);
        EXPECT_EQ(findActiveRecipe(resUnlocked, "hv-core-rec")->machine_id, "gt-mach");
    }

    // 4. Out-of-range default_param_overrides clamped safely (clock=999 -> clamped to 250, no error/BLOCKED)
    {
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerSecond, 1.0});
        req.default_param_overrides["clock"] = gamedata::ParamValue::number(999.0);
        // Invalid enum override on hv-only-mach ("lv" not in [hv]) must be ignored safely
        req.default_param_overrides["tier"] = gamedata::ParamValue::string("lv");
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        const auto* plateRec = findActiveRecipe(res, "iron-plate");
        ASSERT_NE(plateRec, nullptr);
        const Node* n = res.preview_graph->getNode(plateRec->graph_node_id);
        ASSERT_NE(n, nullptr);
        auto clockOpt = res.preview_graph->getNodeParam(n->id, "clock");
        ASSERT_TRUE(clockOpt.has_value());
        EXPECT_NEAR(clockOpt->asNumber(), 250.0, 1e-6);
    }

    // 5. Project Globals visible_if: adv-chip-rec hidden when unlock_advanced == false
    {
        std::unordered_map<std::string, gamedata::ParamValue> storedGlobals;
        storedGlobals["unlock_advanced"] = gamedata::ParamValue::boolean(false);
        const auto globalsOff = gamedata::resolveProjectGlobals(*pkg, storedGlobals);

        GeneratorRequest req;
        req.targets.push_back({"adv-chip", "", gamedata::RateUnit::PerSecond, 1.0});
        const auto resHidden = ProductionGenerator::generate(pkg, req, globalsOff, {}, &storedGlobals);
        EXPECT_EQ(resHidden.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(resHidden.infeasibility.tier, 1);

        storedGlobals["unlock_advanced"] = gamedata::ParamValue::boolean(true);
        const auto globalsOn = gamedata::resolveProjectGlobals(*pkg, storedGlobals);
        const auto resVisible = ProductionGenerator::generate(pkg, req, globalsOn, {}, &storedGlobals);
        assertWysiwygAndLayout(resVisible);
    }

    // 6. Pack recipe_picker.filters: setting max_tier = lv blocks tier 3 hv-core-rec,
    //    and setting no_alt = No excludes alternate recipes (smelt-iron-alloy).
    {
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"iron-ingot", "", gamedata::RateUnit::PerSecond, 6.0});
        req.picker_filters.tristate_filters["no_alt"] = gamedata::RecipePickerTristate::No;
        const auto res = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(findActiveRecipe(res, "smelt-iron-alloy"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "smelt-iron"), nullptr);
    }
}

TEST(ProductionGeneratorTest, IncludeExtractorNodesRespectsObjectivesAndCaps) {
    auto pkg = loadSatisfactoryFixture();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. include_extractor_nodes = false -> ResourceSource(iron-ore), no iron-ore recipe node
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
        req.include_extractor_nodes = false;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(findActiveRecipe(res, "iron-ore"), nullptr);
    }

    // 2. include_extractor_nodes = true + MinimizeMachines -> picks Miner Mk3 (speed 4, fewest machines)
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
        req.include_extractor_nodes = true;
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* ext = findActiveRecipe(res, "iron-ore");
        ASSERT_NE(ext, nullptr);
        EXPECT_EQ(ext->machine_id, "miner-mk3");
    }

    // 3. include_extractor_nodes = true + MinimizeMetric("power") -> picks Miner Mk1 (5 MW/(item/s) < 7.5 < 11.25)
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
        req.include_extractor_nodes = true;
        req.objective = GeneratorObjectiveKind::MinimizeMetric;
        req.objective_metric_id = "power";
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* ext = findActiveRecipe(res, "iron-ore");
        ASSERT_NE(ext, nullptr);
        EXPECT_EQ(ext->machine_id, "miner-mk1");
    }

    // 4. Extractor MUST respect iron-ore limit = 0 (disabled) and finite cap (< needed)
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
        req.include_extractor_nodes = true;
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "iron-ore");
        const auto resDisabled = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(resDisabled.status, GeneratorStatus::Infeasible);

        clearBlacklist(req);
        req.inputs.clear();
        // Need 30/min (0.5/s) iron-ore, cap at 15/min (0.25/s) -> must be Infeasible with 50% max saturation!
        req.inputs.push_back({"iron-ore", true, false, "15", gamedata::RateUnit::PerMinute, 0.25});
        const auto resCapped = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(resCapped.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(resCapped.infeasibility.tier, 2);
        EXPECT_NEAR(resCapped.infeasibility.max_achievable_saturation, 0.5, 1e-4);
    }

    // 5. preferred_machines_only narrows Miner Mk1/Mk2/Mk3 to Miner Mk2
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
        req.include_extractor_nodes = true;
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        req.preferred_machines_only = true;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals, {"miner-mk2"});
        assertWysiwygAndLayout(res);
        const auto* ext = findActiveRecipe(res, "iron-ore");
        ASSERT_NE(ext, nullptr);
        EXPECT_EQ(ext->machine_id, "miner-mk2");
    }
}

// ============================================================================
// 6. 3-Tier Infeasibility Diagnostics & 1-Click Repair Actions
// ============================================================================

TEST(ProductionGeneratorTest, Tier1InfeasibilityDiagnosticsAndFixes) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1a. Blacklisted-only recipe -> ReenableRecipe fix resolves it
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerSecond, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "iron-plate");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        const auto* fix = findFix(res.infeasibility, GeneratorFixKind::ReenableRecipe, "iron-plate");
        ASSERT_NE(fix, nullptr);
        EXPECT_TRUE(applyGeneratorFixAction(req, *fix, *pkg));
        const auto fixed = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(fixed);
    }

    // 1b. Blacklisted-only machine -> ReenableMachine fix resolves it
    {
        GeneratorRequest req;
        req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerSecond, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "assembler");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        const auto* fix = findFix(res.infeasibility, GeneratorFixKind::ReenableMachine, "assembler");
        ASSERT_NE(fix, nullptr);
        EXPECT_TRUE(applyGeneratorFixAction(req, *fix, *pkg));
        const auto fixed = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(fixed);
    }

    // 1c. Disabled raw input -> EnableInputResource fix resolves it
    {
        GeneratorRequest req;
        req.targets.push_back({"plastic", "", gamedata::RateUnit::PerSecond, 2.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "crude-oil");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        const auto* fix = findFix(res.infeasibility, GeneratorFixKind::EnableInputResource, "crude-oil");
        ASSERT_NE(fix, nullptr);
        EXPECT_TRUE(applyGeneratorFixAction(req, *fix, *pkg));
        const auto fixed = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(fixed);
    }

    // 1d. Blocking pack filter -> ClearPickerFilters fix resolves it
    {
        GeneratorRequest req;
        req.targets.push_back({"hv-core", "", gamedata::RateUnit::PerSecond, 1.0});
        req.picker_filters.enum_filters["max_tier"] = "lv";
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        const auto* fix = findFix(res.infeasibility, GeneratorFixKind::ClearPickerFilters);
        ASSERT_NE(fix, nullptr);
        EXPECT_TRUE(applyGeneratorFixAction(req, *fix, *pkg));
        const auto fixed = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(fixed);
    }
}

TEST(ProductionGeneratorTest, Tier2InfeasibilityNumericCapAndForbidExcessFixes) {
    auto pkg = makeRichGeneratorTestPackage();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 2a. Numeric input cap shortfall: need 1500/s Crude Oil for 3/s Plastic (clean), capped at 1000/s -> 66.67% max!
    {
        GeneratorRequest req;
        req.targets.push_back({"plastic", "", gamedata::RateUnit::PerSecond, 3.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "plastic-clean");
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "hor-to-fuel");
        // plastic-byp needs 1000 crude-oil for 2 plastic -> 1500 crude-oil for 3 plastic
        req.inputs.push_back({"crude-oil", true, false, "1000", gamedata::RateUnit::PerSecond, 1000.0});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 2);
        EXPECT_NEAR(res.infeasibility.max_achievable_saturation, 2.0 / 3.0, 1e-4);

        const auto* scaleFix = findFix(res.infeasibility, GeneratorFixKind::ScaleTargetsToMax);
        const auto* raiseFix = findFix(res.infeasibility, GeneratorFixKind::RaiseInputLimit, "crude-oil");
        ASSERT_NE(scaleFix, nullptr);
        ASSERT_NE(raiseFix, nullptr);
        EXPECT_NEAR(raiseFix->suggested_value, 1500.0, 1e-3);

        // Applying ScaleTargetsToMax succeeds at 2.0/s
        auto reqScaled = req;
        EXPECT_TRUE(applyGeneratorFixAction(reqScaled, *scaleFix, *pkg));
        const auto resScaled = ProductionGenerator::generate(pkg, reqScaled, index, globals);
        assertWysiwygAndLayout(resScaled);
        EXPECT_NEAR(resScaled.produced_targets.front().rate_per_s, 2.0, 1e-3);

        // Applying RaiseInputLimit succeeds at full 3.0/s
        auto reqRaised = req;
        EXPECT_TRUE(applyGeneratorFixAction(reqRaised, *raiseFix, *pkg));
        const auto resRaised = ProductionGenerator::generate(pkg, reqRaised, index, globals);
        assertWysiwygAndLayout(resRaised);
        EXPECT_NEAR(resRaised.produced_targets.front().rate_per_s, 3.0, 1e-3);
    }

    // 2b. ForbidExcess with unavoidable HOR byproduct & sinks disabled -> offers BOTH AllowByproductExcess and EnableDisposalSinks
    {
        GeneratorRequest req;
        req.targets.push_back({"plastic", "", gamedata::RateUnit::PerSecond, 2.0});
        req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
        req.allow_disposal_sinks = false;
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "plastic-clean");
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "hor-to-fuel");
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "two-hop-step1");

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 2);

        const auto* allowFix = findFix(res.infeasibility, GeneratorFixKind::AllowByproductExcess);
        const auto* sinkFix = findFix(res.infeasibility, GeneratorFixKind::EnableDisposalSinks);
        ASSERT_NE(allowFix, nullptr);
        ASSERT_NE(sinkFix, nullptr);

        auto reqAllow = req;
        EXPECT_TRUE(applyGeneratorFixAction(reqAllow, *allowFix, *pkg));
        assertWysiwygAndLayout(ProductionGenerator::generate(pkg, reqAllow, index, globals));

        auto reqSink = req;
        EXPECT_TRUE(applyGeneratorFixAction(reqSink, *sinkFix, *pkg));
        const auto resSink = ProductionGenerator::generate(pkg, reqSink, index, globals);
        assertWysiwygAndLayout(resSink);
        EXPECT_NE(findActiveRecipe(resSink, "sink-hor"), nullptr);
    }
}

// ============================================================================
// 7. Parallel-Branch WYSIWYG Pinning Parity
// ============================================================================

TEST(ProductionGeneratorTest, ParallelAlternateSplitPinsMinimallyForWysiwygParity) {
    // Construct a case where Generator MUST blend two parallel recipes producing the SAME output:
    //   Recipe A: 1 copper-ore -> 1 widget (time 10s, 10 machines per widget, LOW power 2 MW/mach = 20 MW)
    //   Recipe B: 1 iron-ore   -> 1 widget (time 1s,   1 machine  per widget, HIGH power 50 MW/mach = 50 MW)
    // Cap copper-ore at 3/s, target widget = 5/s, objective = MinimizeMetric("power"):
    //   Generator picks A = 3/s (30 machines) + B = 2/s (2 machines) to minimize power.
    //   Without pinning, FactorySolver Stage 2b (which minimizes MACHINES) would shift all 5/s to B (5 machines)!
    //   Minimal WYSIWYG pinning MUST cap B at 2 machines (or push copper-ore) so FactorySolver matches 100%!
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wysiwyg_split", "name": "WYSIWYG Split Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": { "machine": { "power": { "type": "number", "default": 10 } } },
      "metrics": { "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals"] } },
      "profiles": {
        "p": { "metrics": { "power": { "per_machine": "machine.power" } } }
      },
      "resources": [
        { "id": "copper", "name": "Copper" },
        { "id": "iron", "name": "Iron" },
        { "id": "widget", "name": "Widget" }
      ],
      "machines": [
        { "id": "m-eco", "name": "Eco", "profile": "p", "attrs": { "power": 2 } },
        { "id": "m-fast", "name": "Fast", "profile": "p", "attrs": { "power": 50 } }
      ],
      "recipes": [
        { "id": "rec-a", "name": "Rec A", "time": 10.0, "machines": ["m-eco"], "in": [["copper", 1]], "out": [["widget", 1]] },
        { "id": "rec-b", "name": "Rec B", "time": 1.0,  "machines": ["m-fast"], "in": [["iron", 1]],   "out": [["widget", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    GeneratorRequest req;
    req.targets.push_back({"widget", "", gamedata::RateUnit::PerSecond, 5.0});
    req.inputs.push_back({"copper", true, false, "3", gamedata::RateUnit::PerSecond, 3.0});
    req.objective = GeneratorObjectiveKind::MinimizeMetric;
    req.objective_metric_id = "power";

    const auto res = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(res, 1e-5);

    const auto* a = findActiveRecipe(res, "rec-a");
    const auto* b = findActiveRecipe(res, "rec-b");
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NEAR(a->crafts_per_s, 3.0, 1e-5);
    EXPECT_NEAR(a->machine_count, 30.0, 1e-5);
    EXPECT_NEAR(b->crafts_per_s, 2.0, 1e-5);
    EXPECT_NEAR(b->machine_count, 2.0, 1e-5);
    EXPECT_GE(res.stats.wysiwyg_pins_added, 1u);
}

// ============================================================================
// 8. Placement & Subgraph Integration (Flat & Wrap as Subgraph + Single Undo/Redo)
// ============================================================================

TEST(ProductionGeneratorTest, FlatAndSubgraphPlacementWithUndoRedoAndProxyPins) {
    auto pkg = loadSatisfactoryFixture();
    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    GeneratorRequest req;
    req.targets.push_back({"iron-plate", "", gamedata::RateUnit::PerMinute, 20.0 / 60.0});
    const auto gen = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(gen);

    // Pre-existing graph with one Copper Ingot line at (0, 0)
    FactoryGraph targetGraph(pkg);
    const uint64_t existingSmelter = targetGraph.addNode("Existing Copper", "copper-ingot", "smelter");
    targetGraph.setNodePosition(existingSmelter, Vec2{0.0f, 0.0f});
    const Node* exNode = targetGraph.getNode(existingSmelter);
    ASSERT_NE(exNode, nullptr);
    targetGraph.setPortConstraint(exNode->output_ports.front(), 0.5, ConstraintMode::TARGET);
    targetGraph.evaluateAllNodes();

    const size_t baseNodeCount = targetGraph.getNodes().size();
    const size_t basePortCount = targetGraph.getPorts().size();
    const size_t baseConnCount = targetGraph.getConnections().size();
    const size_t baseSgCount = targetGraph.getSubgraphs().size();

    UndoRedoManager undoMgr;

    // 8a. Flat Placement
    {
        auto cmd = std::make_unique<PlaceGeneratedGraphCommand>(
            *gen.preview_graph, kRootSubgraphId, /*wrapAsSubgraph=*/false);
        const auto* cmdPtr = cmd.get();
        undoMgr.executeCommand(std::move(cmd), targetGraph);

        EXPECT_EQ(cmdPtr->getCreatedSubgraphId(), kRootSubgraphId);
        EXPECT_EQ(cmdPtr->getCreatedNodeIds().size(), gen.preview_graph->getNodes().size());
        EXPECT_EQ(cmdPtr->getCreatedConnectionIds().size(), gen.preview_graph->getConnections().size());

        // Placed nodes must sit to the right of existingSmelter with zero overlap
        const Vec2 exSize = computeNodeLayout(*targetGraph.getNode(existingSmelter), *pkg,
                                              NodeDensity::Default, targetGraph.getNodeEval(existingSmelter)).size;
        for (uint64_t nid : cmdPtr->getCreatedNodeIds()) {
            const Node* n = targetGraph.getNode(nid);
            ASSERT_NE(n, nullptr);
            EXPECT_GT(n->position.x, exSize.x);
        }

        // Solve combined graph: both existing Copper and generated Iron Plate solve accurately
        FactorySolver solver;
        ASSERT_EQ(solver.solve(targetGraph).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_NEAR(targetGraph.getNode(existingSmelter)->machine_count, 1.0, 1e-5);

        // Single Undo cleans up completely
        undoMgr.undo(targetGraph);
        EXPECT_EQ(targetGraph.getNodes().size(), baseNodeCount);
        EXPECT_EQ(targetGraph.getPorts().size(), basePortCount);
        EXPECT_EQ(targetGraph.getConnections().size(), baseConnCount);
        EXPECT_EQ(targetGraph.getSubgraphs().size(), baseSgCount);

        // Single Redo restores exact node/connection count and solver state
        undoMgr.redo(targetGraph);
        EXPECT_EQ(targetGraph.getNodes().size(), baseNodeCount + gen.preview_graph->getNodes().size());
        ASSERT_EQ(solver.solve(targetGraph).status, FactorySolver::SolverResultStatus::SUCCESS);

        // Undo again before testing Wrap as Subgraph
        undoMgr.undo(targetGraph);
    }

    // 8b. Wrap as Subgraph Placement
    {
        auto cmd = std::make_unique<PlaceGeneratedGraphCommand>(
            *gen.preview_graph, kRootSubgraphId, /*wrapAsSubgraph=*/true);
        const auto* cmdPtr = cmd.get();
        undoMgr.executeCommand(std::move(cmd), targetGraph);

        const uint64_t sgId = cmdPtr->getCreatedSubgraphId();
        ASSERT_NE(sgId, kRootSubgraphId);
        const Subgraph* sg = targetGraph.getSubgraph(sgId);
        ASSERT_NE(sg, nullptr);
        EXPECT_FALSE(sg->name.empty());

        // Solve combined graph (INV-SOLVE-1 parity across Subgraph boundary)
        FactorySolver solver;
        ASSERT_EQ(solver.solve(targetGraph).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_NEAR(targetGraph.getNode(existingSmelter)->machine_count, 1.0, 1e-5);

        // Build Root canvas view -> new Subgraph Card must expose iron-ore input & iron-plate output proxy pins!
        const SubgraphCanvasView rootView = buildSubgraphCanvasView(targetGraph, &solver, kRootSubgraphId);
        ASSERT_EQ(rootView.subgraph_cards.size(), 1u);
        const SubgraphCardView& card = rootView.subgraph_cards.front();
        EXPECT_EQ(card.subgraph_id, sgId);
        EXPECT_NEAR(card.total_machines, gen.total_machines, 1e-5);

        bool hasIronOreInPin = false;
        for (const auto& pin : card.input_pins) {
            if (pin.resource_key == "iron-ore" && pin.has_stub_terminals) {
                hasIronOreInPin = true;
                EXPECT_NEAR(pin.stub_rate, 0.5, 1e-5);
            }
        }
        bool hasIronPlateOutPin = false;
        for (const auto& pin : card.output_pins) {
            if (pin.resource_key == "iron-plate" && pin.has_stub_terminals) {
                hasIronPlateOutPin = true;
                EXPECT_NEAR(pin.stub_rate, 20.0 / 60.0, 1e-5);
            }
        }
        EXPECT_TRUE(hasIronOreInPin);
        EXPECT_TRUE(hasIronPlateOutPin);

        // Single Undo deletes the Subgraph and every inner node/port/connection
        undoMgr.undo(targetGraph);
        EXPECT_EQ(targetGraph.getSubgraphs().size(), baseSgCount);
        EXPECT_EQ(targetGraph.getNodes().size(), baseNodeCount);
        EXPECT_EQ(targetGraph.getPorts().size(), basePortCount);
        EXPECT_EQ(targetGraph.getConnections().size(), baseConnCount);

        // Redo restores exact Subgraph ID and inner nodes
        undoMgr.redo(targetGraph);
        EXPECT_NE(targetGraph.getSubgraph(sgId), nullptr);
        EXPECT_EQ(targetGraph.getNodes().size(), baseNodeCount + gen.preview_graph->getNodes().size());
    }
}

// ============================================================================
// 9. 50k Synthetic Pack Scale, GTNH Hub Stop Rule & Cancellation
// ============================================================================

TEST(ProductionGeneratorTest, Synthetic50kScaleHubStopAndCancellation) {
    TempDirGuard tmp("50k_gen");
    test_helpers::SyntheticPackageConfig cfg;
    cfg.recipe_count = 50000;
    cfg.resource_count = 3500;
    cfg.machine_count = 200;
    cfg.category_count = 50;
    cfg.shard_count = 20;

    const auto written = test_helpers::writeSyntheticPackage(tmp.dir, cfg);
    ASSERT_TRUE(written.ok) << written.error;

    // Append a realistic target chain + Water/Ore raw hubs + 2,000 incidental Water byproduct recipes
    // chained into the 50k synthetic recipes so we genuinely stress the GTNH Hub Stop Rule!
    {
        std::string extraShard;
        extraShard.reserve(256 * 1024);
        extraShard += R"JSON({
          "resources": [
            { "id": "hub-water", "name": "Hub Water", "kind": "fluid" },
            { "id": "hub-ore",   "name": "Hub Ore",   "kind": "item" },
            { "id": "chain-mid1","name": "Chain Mid 1", "kind": "item" },
            { "id": "chain-mid2","name": "Chain Mid 2", "kind": "item" },
            { "id": "chain-end", "name": "Chain End",   "kind": "item" }
          ],
          "recipes": [
            { "id": "hub-ext-water", "name": "Infinite Water", "category": "cat-00", "time": 20, "attrs": { "eut": 16 },
              "in": [], "out": [["hub-water", 1000]] },
            { "id": "chain-step1", "name": "Chain Step 1", "category": "cat-00", "time": 40, "attrs": { "eut": 16 },
              "in": [["hub-ore", 2], ["hub-water", 500]], "out": [["chain-mid1", 1]] },
            { "id": "chain-step2", "name": "Chain Step 2", "category": "cat-01", "time": 60, "attrs": { "eut": 30 },
              "in": [["chain-mid1", 2], ["hub-water", 1000]], "out": [["chain-mid2", 1]] },
            { "id": "chain-step3", "name": "Chain Step 3", "category": "cat-02", "time": 80, "attrs": { "eut": 30 },
              "in": [["chain-mid2", 1], ["hub-ore", 1]], "out": [["chain-end", 1]] })JSON";
        for (size_t k = 0; k < 2000; ++k) {
            extraShard += ",\n            {\"id\":\"byp-water-";
            extraShard += test_helpers::paddedIndex(k, 4);
            extraShard += "\",\"name\":\"Incidental Water ";
            extraShard += std::to_string(k);
            extraShard += "\",\"category\":\"cat-00\",\"time\":40,\"attrs\":{\"eut\":16},\"in\":[[\"res-";
            extraShard += test_helpers::paddedIndex(k % cfg.resource_count, 4);
            extraShard += "\",1]],\"out\":[[\"res-";
            extraShard += test_helpers::paddedIndex((k + 1) % cfg.resource_count, 4);
            extraShard += "\",1],[\"hub-water\",100]]}";
        }
        extraShard += "\n          ]\n        }\n";
        std::string err;
        ASSERT_TRUE(atomicWriteFile(tmp.dir / "recipes" / "shard_99_chain.json", extraShard, &err)) << err;
    }

    auto pkg = std::make_shared<gamedata::GamePackage>();
    gamedata::LoadReport loadRep;
    ASSERT_TRUE(gamedata::loadGamePackage(tmp.dir / "game.json", *pkg, loadRep))
        << (loadRep.errors.empty() ? "" : loadRep.errors.front().formatted);
    ASSERT_GE(pkg->recipes.size(), 52004u);

    const auto globals = gamedata::resolveProjectGlobals(*pkg);

    // 9a. Cancellation test on index build & generate
    {
        std::atomic<bool> cancel{true};
        const auto cancelledIdx = CatalogIncidenceIndex::build(*pkg, globals, 1, &cancel);
        EXPECT_TRUE(cancelledIdx.cancelled());
    }

    // 9b. Build index once, verify hub resources classified as natural raw
    const auto index = CatalogIncidenceIndex::build(*pkg, globals, 1);
    EXPECT_FALSE(index.cancelled());
    EXPECT_TRUE(index.isNaturalRaw("hub-water"));
    EXPECT_TRUE(index.isNaturalRaw("hub-ore"));
    EXPECT_FALSE(index.isNaturalRaw("chain-end"));

    {
        std::atomic<bool> cancel{true};
        GeneratorRequest req;
        req.targets.push_back({"chain-end", "", gamedata::RateUnit::PerSecond, 1.0});
        const auto cancelledRes = ProductionGenerator::generate(pkg, req, index, globals, {}, nullptr, &cancel);
        EXPECT_EQ(cancelledRes.status, GeneratorStatus::Cancelled);
    }

    // 9c. Generate on 50k pack: cone must stay tiny (3 recipes) and solve fast with WYSIWYG parity
    GeneratorRequest req;
    req.targets.push_back({"chain-end", "", gamedata::RateUnit::PerSecond, 1.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    EXPECT_LE(res.stats.backward_cone_recipes, 10u);
    EXPECT_EQ(res.active_recipes.size(), 3u);
    // Hand math for 1 chain-end/s:
    //   step3: 1 chain-mid2 + 1 hub-ore -> 1 chain-end
    //   step2: 2 chain-mid1 + 1000 hub-water -> 1 chain-mid2
    //   step1: 4 hub-ore + 1000 hub-water -> 2 chain-mid1
    //   Total: 5 hub-ore/s, 2000 hub-water/s!
    EXPECT_NEAR(findUsedInputRate(res, "hub-ore"), 5.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "hub-water"), 2000.0, 1e-3);

    LOG(INFO) << "[50k Generator Benchmark] pack_recipes=" << res.stats.total_pack_recipes
              << " cone=" << res.stats.final_cone_recipes
              << " cands=" << res.stats.evaluated_candidates
              << " index_ms=" << res.stats.index_time_ms
              << " prune_ms=" << res.stats.prune_time_ms
              << " eval_ms=" << res.stats.eval_time_ms
              << " lp_ms=" << res.stats.lp_time_ms
              << " synth_ms=" << res.stats.synthesize_time_ms
              << " layout_ms=" << res.stats.layout_time_ms
              << " total_ms=" << res.stats.total_time_ms;

    // 9d. With include_extractor_nodes = true, hub-water MUST still only expand hub-ext-water (cone == 4, NOT 52,000!)
    req.include_extractor_nodes = true;
    const auto resExt = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(resExt);
    EXPECT_LE(resExt.stats.backward_cone_recipes, 10u);
    EXPECT_NE(findActiveRecipe(resExt, "hub-ext-water"), nullptr);
}

TEST(ProductionGeneratorTest, EdgeCasesStrictModeTier3CycleExprParsingRawTargetAndTargetExcess) {
    // 1. Strict mode missing raw input -> Tier 1 EnableInputResource fix resolves it
    {
        auto pkg = loadSatisfactoryFixture();
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.auto_raw_inputs = false; // Strict whitelist mode
        // Parse purely from rate_expr (canonical_rate_per_s = 0) + merge duplicate targets (10/min + 10/min = 20/min)
        req.targets.push_back({"iron-plate", "5 * 2", gamedata::RateUnit::PerMinute, 0.0});
        req.targets.push_back({"iron-plate", "10", gamedata::RateUnit::PerMinute, 0.0});

        const auto resStrict = ProductionGenerator::generate(pkg, req, globals);
        ASSERT_EQ(resStrict.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(resStrict.infeasibility.tier, 1);
        const auto* fix = findFix(resStrict.infeasibility, GeneratorFixKind::EnableInputResource, "iron-ore");
        ASSERT_NE(fix, nullptr);

        EXPECT_TRUE(applyGeneratorFixAction(req, *fix, *pkg));
        const auto resFixed = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(resFixed);
        EXPECT_NEAR(resFixed.produced_targets.front().rate_per_s, 20.0 / 60.0, 1e-5);
        EXPECT_NEAR(findUsedInputRate(resFixed, "iron-ore"), 0.5, 1e-5);
    }

    // 2. Natural raw target directly (iron-ore = 30/min) with include_extractor_nodes OFF vs ON
    {
        auto pkg = loadSatisfactoryFixture();
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        GeneratorRequest req;
        req.targets.push_back({"iron-ore", "30", gamedata::RateUnit::PerMinute, 0.5});

        req.include_extractor_nodes = false;
        const auto resSrcOnly = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(resSrcOnly);
        EXPECT_TRUE(resSrcOnly.active_recipes.empty());
        EXPECT_NEAR(findUsedInputRate(resSrcOnly, "iron-ore"), 0.5, 1e-5);

        req.include_extractor_nodes = true;
        const auto resExt = ProductionGenerator::generate(pkg, req, globals);
        assertWysiwygAndLayout(resExt);
        EXPECT_NE(findActiveRecipe(resExt, "iron-ore"), nullptr);
    }

    // 3. Tier 3 closed net-consuming cycle infeasibility + co-product target excess parity
    {
        const std::string manifest = R"JSON({
          "schema_version": 4,
          "game": { "id": "edge_cases", "name": "Edge Cases" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "raw", "name": "Raw" },
            { "id": "pa",  "name": "Prod A" },
            { "id": "pb",  "name": "Prod B" },
            { "id": "ca",  "name": "Cycle A" },
            { "id": "cb",  "name": "Cycle B" }
          ],
          "machines": [{ "id": "m", "name": "M" }],
          "recipes": [
            { "id": "make-ab", "name": "Make A+B", "time": 1.0, "machines": ["m"],
              "in": [["raw", 1]], "out": [["pa", 2], ["pb", 1]] },
            { "id": "loss-1", "name": "Lossy 1", "time": 1.0, "machines": ["m"],
              "in": [["ca", 2]], "out": [["cb", 1]] },
            { "id": "loss-2", "name": "Lossy 2", "time": 1.0, "machines": ["m"],
              "in": [["cb", 1]], "out": [["ca", 1]] }
          ]
        })JSON";
        auto pkg = loadPackageFromJson(manifest);
        const auto globals = gamedata::resolveProjectGlobals(*pkg);

        // 3a. Co-product target excess: need pa=1/s and pb=1/s -> make-ab runs at 1/s producing 2 pa (1 excess!) + 1 pb
        {
            GeneratorRequest req;
            req.targets.push_back({"pa", "", gamedata::RateUnit::PerSecond, 1.0});
            req.targets.push_back({"pb", "", gamedata::RateUnit::PerSecond, 1.0});
            const auto res = ProductionGenerator::generate(pkg, req, globals);
            assertWysiwygAndLayout(res);
            EXPECT_NEAR(findExcessRate(res, "pa"), 1.0, 1e-5);
        }

        // 3b. Closed net-consuming cycle -> Tier 3 conflict diagnostic (never crashes or returns cryptic empty report)
        {
            GeneratorRequest req;
            req.targets.push_back({"ca", "", gamedata::RateUnit::PerSecond, 1.0});
            const auto res = ProductionGenerator::generate(pkg, req, globals);
            ASSERT_EQ(res.status, GeneratorStatus::Infeasible);
            EXPECT_EQ(res.infeasibility.tier, 3);
            EXPECT_FALSE(res.infeasibility.diagnostics.empty());
        }
    }
}

TEST(ProductionGeneratorTest, AutomatedExtractableRawsBeatBiomassAndConvertersWithZeroDust) {
    // Models Satisfactory-style pack structure:
    // - Automated extractable raw resources (coal, ore-copper, ore-iron, sam, sulfur, water)
    // - Non-extractable hand-gathered leaf resource (alien-remains) with 120x amplification into coal
    // - SAM converter raw-transmutation recipes (coal -> ore-copper, iron -> coal)
    // - Net-negative self-loop recipe (uranium-cell: 8 sulfuric-acid -> 2 sulfuric-acid)
    // - Competing faster-machine alternate to verify reduced-cost zero-fixing prevents ~1e-7 dust nodes
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sat_integrity", "name": "Satisfactory Integrity Test" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resources": [
        { "id": "coal",          "name": "Coal" },
        { "id": "ore-copper",    "name": "Copper Ore" },
        { "id": "ore-iron",      "name": "Iron Ore" },
        { "id": "sam",           "name": "SAM" },
        { "id": "sulfur",        "name": "Sulfur" },
        { "id": "water",         "name": "Water" },
        { "id": "alien-remains", "name": "Hatcher Remains" },
        { "id": "biomass",       "name": "Biomass" },
        { "id": "sam-ingot",     "name": "Reanimated SAM" },
        { "id": "sulfuric-acid", "name": "Sulfuric Acid" },
        { "id": "uranium-cell",  "name": "Uranium Cell" },
        { "id": "copper-ingot",  "name": "Copper Ingot" },
        { "id": "steel-ingot",   "name": "Steel Ingot" },
        { "id": "alien-dna",     "name": "Alien DNA" }
      ],
      "machines": [
        { "id": "miner",       "name": "Miner" },
        { "id": "constructor", "name": "Constructor" },
        { "id": "smelter",     "name": "Smelter" },
        { "id": "foundry",     "name": "Foundry" },
        { "id": "refinery",    "name": "Refinery" },
        { "id": "converter",   "name": "Converter" }
      ],
      "recipes": [
        { "id": "ext-coal",    "name": "Extract Coal",       "time": 1, "machines": ["miner"], "in": [], "out": [["coal", 1]] },
        { "id": "ext-copper",  "name": "Extract Copper Ore", "time": 1, "machines": ["miner"], "in": [], "out": [["ore-copper", 1]] },
        { "id": "ext-iron",    "name": "Extract Iron Ore",   "time": 1, "machines": ["miner"], "in": [], "out": [["ore-iron", 1]] },
        { "id": "ext-sam",     "name": "Extract SAM",        "time": 1, "machines": ["miner"], "in": [], "out": [["sam", 1]] },
        { "id": "ext-sulfur",  "name": "Extract Sulfur",     "time": 1, "machines": ["miner"], "in": [], "out": [["sulfur", 1]] },
        { "id": "ext-water",   "name": "Extract Water",      "time": 1, "machines": ["miner"], "in": [], "out": [["water", 1]] },

        { "id": "make-biomass", "name": "Biomass (Alien)", "time": 4, "machines": ["constructor"],
          "in": [["alien-remains", 1]], "out": [["biomass", 100]] },
        { "id": "make-biocoal", "name": "Alternate: Biocoal", "time": 8, "machines": ["constructor"],
          "in": [["biomass", 5]], "out": [["coal", 6]] },
        { "id": "make-sam-ingot", "name": "Reanimated SAM", "time": 2, "machines": ["constructor"],
          "in": [["sam", 4]], "out": [["sam-ingot", 1]] },
        { "id": "convert-copper-coal", "name": "Copper Ore (Coal)", "time": 6, "machines": ["converter"],
          "in": [["sam-ingot", 1], ["coal", 12]], "out": [["ore-copper", 12]] },
        { "id": "convert-coal-iron", "name": "Coal (Iron)", "time": 6, "machines": ["converter"],
          "in": [["sam-ingot", 1], ["ore-iron", 18]], "out": [["coal", 12]] },

        { "id": "make-acid", "name": "Sulfuric Acid", "time": 6, "machines": ["refinery"],
          "in": [["sulfur", 5], ["water", 5]], "out": [["sulfuric-acid", 5]] },
        { "id": "make-uranium-cell", "name": "Uranium Cell", "time": 12, "machines": ["refinery"],
          "in": [["sam-ingot", 1], ["biomass", 1], ["sulfuric-acid", 8]],
          "out": [["uranium-cell", 5], ["sulfuric-acid", 2]] },

        { "id": "copper-smelt", "name": "Copper Ingot", "time": 2, "machines": ["smelter"],
          "in": [["ore-copper", 1]], "out": [["copper-ingot", 1]] },
        { "id": "copper-leached", "name": "Alternate: Leached Copper", "time": 12, "machines": ["refinery"],
          "in": [["ore-copper", 9], ["sulfuric-acid", 5]], "out": [["copper-ingot", 22]] },
        { "id": "copper-fast-expensive", "name": "Fast Copper", "time": 0.5, "machines": ["foundry"],
          "in": [["ore-copper", 2]], "out": [["copper-ingot", 1]] },

        { "id": "steel-basic", "name": "Steel Ingot", "time": 4, "machines": ["foundry"],
          "in": [["ore-iron", 3], ["coal", 3]], "out": [["steel-ingot", 3]] },
        { "id": "make-dna", "name": "Alien DNA", "time": 6, "machines": ["constructor"],
          "in": [["alien-remains", 1]], "out": [["alien-dna", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    EXPECT_TRUE(index.packHasExtractors());

    // Net-negative self-loop make-uranium-cell must NOT be indexed as a producer of sulfuric-acid
    const uint32_t acidIdx = static_cast<uint32_t>(pkg->resource_index.at("sulfuric-acid"));
    const uint32_t ucellRecIdx = static_cast<uint32_t>(pkg->recipe_index.at("make-uranium-cell"));
    const auto& acidProds = index.producersOf(acidIdx);
    EXPECT_EQ(std::find(acidProds.begin(), acidProds.end(), ucellRecIdx), acidProds.end());

    // 1. Copper Ingot must mine Copper Ore directly (no biocoal, no converter, no phantom fast-copper dust)
    {
        GeneratorRequest req;
        req.targets.push_back({"copper-ingot", "60", gamedata::RateUnit::PerMinute, 1.0});
        req.include_extractor_nodes = true;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NE(findActiveRecipe(res, "ext-copper"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "convert-copper-coal"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "make-biocoal"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "make-biomass"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "make-uranium-cell"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "copper-fast-expensive"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "alien-remains"), 0.0, 1e-9);
    }

    // 2. Steel Ingot must extract Coal directly instead of using Alien Remains -> Biocoal
    {
        GeneratorRequest req;
        req.targets.push_back({"steel-ingot", "60", gamedata::RateUnit::PerMinute, 1.0});
        req.include_extractor_nodes = true;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NE(findActiveRecipe(res, "ext-coal"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "ext-iron"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "make-biocoal"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "alien-remains"), 0.0, 1e-9);
    }

    // 3. Even when Coal is disabled, automated Coal (Iron) conversion beats non-extractable Alien Remains
    {
        GeneratorRequest req;
        req.targets.push_back({"steel-ingot", "60", gamedata::RateUnit::PerMinute, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "coal", "Coal");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NE(findActiveRecipe(res, "convert-coal-iron"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "make-biocoal"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "alien-remains"), 0.0, 1e-9);
    }

    // 4. Targeting Alien DNA (which only comes from non-extractable alien-remains) still succeeds
    {
        GeneratorRequest req;
        req.targets.push_back({"alien-dna", "10", gamedata::RateUnit::PerMinute, 10.0 / 60.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "make-dna"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "alien-remains"), 10.0 / 60.0, 1e-5);
    }
}

TEST(ProductionGeneratorTest, WideDynamicRangeStage3WithPowerExtraPortsAndSpoilageSucceeds) {
    // Models Factorio power_mode=resource with small power extra_ports (0.005 MW), long passive
    // spoilage craft_time_s (7200 s), and unavoidable byproducts under AllowWithPenalty.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "fac_stage3", "name": "Factorio Stage 3 Conditioning Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",   "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "",   "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "MW", "display_scale": 1, "rate_invariant": true }
      },
      "attributes": {
        "machine": { "power": { "type": "number", "default": 0 } }
      },
      "profiles": {
        "elec": {
          "craft_time": "recipe.time / machine.speed",
          "extra_ports": [
            { "id": "power_in", "dir": "in", "resource": "power", "amount": "machine.power * craft_time" }
          ]
        },
        "passive": {
          "craft_time": "recipe.time"
        }
      },
      "resources": [
        { "id": "power",    "name": "Power",    "kind": "power" },
        { "id": "seed",     "name": "Seed",     "kind": "item" },
        { "id": "fruit",    "name": "Fruit",    "kind": "item" },
        { "id": "mash",     "name": "Mash",     "kind": "item" },
        { "id": "bacteria", "name": "Bacteria", "kind": "item" },
        { "id": "ore",      "name": "Ore",      "kind": "item" },
        { "id": "spoilage", "name": "Spoilage", "kind": "item" },
        { "id": "pack",     "name": "Science",  "kind": "item" }
      ],
      "machines": [
        { "id": "solar",     "name": "Solar",     "profile": "passive", "speed": 1.0, "attrs": { "power": 0 } },
        { "id": "tower",     "name": "Tower",     "profile": "elec",    "speed": 1.0, "attrs": { "power": 0.005 } },
        { "id": "bio",       "name": "Bio",       "profile": "passive", "speed": 2.0, "attrs": { "power": 0 } },
        { "id": "assembler", "name": "Assembler", "profile": "elec",    "speed": 1.25,"attrs": { "power": 0.375 } },
        { "id": "spoil",     "name": "Spoiling",  "profile": "passive", "speed": 1.0, "attrs": { "power": 0 } }
      ],
      "recipes": [
        { "id": "solar-power", "name": "Solar", "time": 1, "machines": ["solar"], "in": [], "out": [["power", 1]] },
        { "id": "grow-fruit",  "name": "Grow",  "time": 10, "machines": ["tower"], "in": [["seed", 1]], "out": [["fruit", 50]] },
        { "id": "proc-fruit",  "name": "Proc",  "time": 1,  "machines": ["bio"], "in": [["fruit", 1]], "out": [["seed", 0.05], ["mash", 2]] },
        { "id": "make-bact",   "name": "Bact",  "time": 1,  "machines": ["bio"], "in": [["mash", 1]], "out": [["bacteria", 1], ["spoilage", 1]] },
        { "id": "spoil-bact",  "name": "Spoil", "time": 7200, "machines": ["spoil"], "in": [["bacteria", 1]], "out": [["ore", 1]] },
        { "id": "make-pack",   "name": "Pack",  "time": 24, "machines": ["assembler"], "in": [["ore", 4]], "out": [["pack", 2]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    GeneratorRequest req;
    req.targets.push_back({"pack", "1", gamedata::RateUnit::PerSecond, 1.0});
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;

    const auto res = ProductionGenerator::generate(pkg, req, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NE(findActiveRecipe(res, "make-pack"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "solar-power"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "power"), 0.0, 1e-9);
}

TEST(ProductionGeneratorTest, LargeCatalogHubExplosionTriggersGuidedBoundedCone) {
    // Models GTNH-style mega-hub explosion (> 2500 recipes reachable via an Empty Cell uncanning hub)
    // alongside a clean 3-hop fluid production chain for High Octane Gasoline.
    std::ostringstream os;
    os << R"JSON({
      "schema_version": 4,
      "game": { "id": "gtnh_hub_test", "name": "GTNH Mega-Hub Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "oil",        "name": "Oil" },
        { "id": "naphtha",    "name": "Naphtha" },
        { "id": "gasoline",   "name": "Gasoline" },
        { "id": "hog",        "name": "High Octane Gasoline" },
        { "id": "tin-ore",    "name": "Tin Ore" },
        { "id": "empty-cell", "name": "Empty Cell" },
        { "id": "gas-cell",   "name": "Gasoline Cell" })JSON";
    constexpr int kHubFluids = 3000;
    for (int i = 0; i < kHubFluids; ++i) {
        os << ",{\"id\":\"rf_" << i << "\",\"name\":\"Random Fluid " << i << "\"}"
           << ",{\"id\":\"rc_" << i << "\",\"name\":\"Random Cell " << i << "\"}";
    }
    os << R"JSON(
      ],
      "machines": [
        { "id": "rig",     "name": "Fluid Rig" },
        { "id": "ref",     "name": "Refinery" },
        { "id": "canner",  "name": "Canner" }
      ],
      "recipes": [
        { "id": "drill-oil", "name": "Drill Oil", "time": 1, "machines": ["rig"], "in": [], "out": [["oil", 10]] },
        { "id": "drill-tin", "name": "Mine Tin",  "time": 1, "machines": ["rig"], "in": [], "out": [["tin-ore", 1]] },
        { "id": "make-naphtha",  "name": "Naphtha",  "time": 1, "machines": ["ref"], "in": [["oil", 2]], "out": [["naphtha", 2]] },
        { "id": "make-gasoline", "name": "Gasoline", "time": 1, "machines": ["ref"], "in": [["naphtha", 2]], "out": [["gasoline", 2]] },
        { "id": "make-hog-fluid","name": "HOG",      "time": 1, "machines": ["ref"], "in": [["gasoline", 2]], "out": [["hog", 2]] },
        { "id": "make-empty-cell","name": "Empty Cell", "time": 1, "machines": ["ref"], "in": [["tin-ore", 2]], "out": [["empty-cell", 1]] },
        { "id": "can-gasoline",  "name": "Can Gas",  "time": 1, "machines": ["canner"], "in": [["empty-cell", 1], ["gasoline", 2]], "out": [["gas-cell", 1]] },
        { "id": "make-hog-cell", "name": "HOG Cell", "time": 1, "machines": ["ref"], "in": [["gas-cell", 1]], "out": [["hog", 2], ["empty-cell", 1]] })JSON";
    for (int i = 0; i < kHubFluids; ++i) {
        os << ",{\"id\":\"uncan_" << i << "\",\"name\":\"Uncan " << i << "\",\"time\":1,\"machines\":[\"canner\"],"
           << "\"in\":[[\"rc_" << i << "\",1]],\"out\":[[\"empty-cell\",1],[\"rf_" << i << "\",10]]}";
    }
    os << "\n      ]\n    }";

    auto pkg = loadPackageFromJson(os.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"hog", "10", gamedata::RateUnit::PerSecond, 10.0});
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    // Guided cone must stay tightly bounded (far below the 3000-recipe uncanning mega-hub!)
    EXPECT_LT(res.stats.backward_cone_recipes, 500u);
    EXPECT_NE(findActiveRecipe(res, "make-hog-fluid"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "make-gasoline"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "make-naphtha"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "make-hog-cell"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "oil"), 10.0, 1e-5);
}

TEST(ProductionGeneratorTest, StageDColumnScalingHandles1e11ParallelCoefficients) {
    // Regression test for Task 7d.2: high-parallel recipes with 1e11 stoichiometric coefficients
    // sharing resource rows with normal 1x recipes must not inflate rowScale to 1e11 or cause
    // singular LU pivots, and must not be dropped by kZeroEps when active at normal target rates.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "col_scale_test", "name": "Column Scaling Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "raw_a",    "name": "Raw A" },
        { "id": "mid_b",    "name": "Mid B" },
        { "id": "target_c", "name": "Target C" }
      ],
      "machines": [
        { "id": "normal_m", "name": "Normal Machine" },
        { "id": "mega_m",   "name": "Mega Parallel Machine" }
      ],
      "recipes": [
        { "id": "normal_ab", "name": "Normal A->B", "time": 1.0, "machines": ["normal_m"],
          "in": [["raw_a", 1]], "out": [["mid_b", 1]] },
        { "id": "mega_ab_expensive", "name": "Mega A->B (Expensive)", "time": 1.0, "machines": ["mega_m"],
          "in": [["raw_a", 200000000000]], "out": [["mid_b", 100000000000]] },
        { "id": "normal_bc", "name": "Normal B->C", "time": 1.0, "machines": ["normal_m"],
          "in": [["mid_b", 2]], "out": [["target_c", 1]] },
        { "id": "mega_bc_efficient", "name": "Mega B->C (Efficient)", "time": 100000000000.0, "machines": ["mega_m"],
          "in": [["mid_b", 100000000000]], "out": [["target_c", 100000000000]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Case 1: Mixed normal + 1e11-parallel optimal path (normal_ab: 1 raw_a -> 1 mid_b,
    // mega_bc_efficient: 1e11 mid_b -> 1e11 target_c). Target = 10 target_c/s means
    // mega_bc_efficient runs at x_k = 1e-10 crafts/s (< kZeroEps = 1e-9), which must remain active!
    GeneratorRequest req;
    req.targets.push_back({"target_c", "10", gamedata::RateUnit::PerSecond, 10.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    req.capture_cone_trace = true;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    ASSERT_TRUE(res.cone_trace.has_value());
    EXPECT_LE(res.cone_trace->lp_max_row_scale, 1.0 + 1e-9);
    EXPECT_GE(res.cone_trace->lp_max_col_scale, 1e11);

    EXPECT_NE(findActiveRecipe(res, "normal_ab"), nullptr);
    const auto* megaBc = findActiveRecipe(res, "mega_bc_efficient");
    ASSERT_NE(megaBc, nullptr);
    EXPECT_NEAR(megaBc->crafts_per_s, 1e-10, 1e-15);
    EXPECT_NEAR(megaBc->machine_count, 10.0, 1e-4);
    EXPECT_EQ(findActiveRecipe(res, "mega_ab_expensive"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "normal_bc"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "raw_a"), 10.0, 1e-5);

    // Case 2: Blacklist mega_bc_efficient -> normal recipes win cleanly even with 2e11 candidate in cone
    GeneratorRequest reqNormal = req;
    addBlacklistEntry(reqNormal, GeneratorBlacklistKind::Recipe, "mega_bc_efficient", "Mega B->C");
    const auto resNormal = ProductionGenerator::generate(pkg, reqNormal, index, globals);
    assertWysiwygAndLayout(resNormal);
    ASSERT_TRUE(resNormal.cone_trace.has_value());
    EXPECT_LE(resNormal.cone_trace->lp_max_row_scale, 1.0 + 1e-9);
    EXPECT_GE(resNormal.cone_trace->lp_max_col_scale, 2e11);
    EXPECT_NE(findActiveRecipe(resNormal, "normal_ab"), nullptr);
    EXPECT_NE(findActiveRecipe(resNormal, "normal_bc"), nullptr);
    EXPECT_NEAR(findUsedInputRate(resNormal, "raw_a"), 20.0, 1e-5);
}

TEST(ProductionGeneratorTest, StageFAddNodeWithParamsEvaluatesOnce) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "batch_eval_test", "name": "Batch Eval Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "parameters": {
        "clock": { "label": "Clock", "type": "number", "default": 100, "min": 1, "max": 250 },
        "bonus": { "label": "Bonus", "type": "int",    "default": 1,   "min": 1, "max": 4 }
      },
      "profiles": {
        "mod_profile": {
          "params": ["clock", "bonus"],
          "craft_time": "recipe.time / (param.clock / 100.0)",
          "output_amount": "port.amount * param.bonus"
        }
      },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "plate", "name": "Plate" }
      ],
      "machines": [
        { "id": "smelter", "name": "Smelter", "profile": "mod_profile" }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["smelter"],
          "in": [["ore", 1]], "out": [["plate", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    FactoryGraph graphBatched(pkg);
    const uint64_t evalGenBefore = graphBatched.getEvalGen();
    const std::unordered_map<std::string, gamedata::ParamValue> params = {
        {"clock", gamedata::ParamValue::number(200.0)},
        {"bonus", gamedata::ParamValue::number(3.0)}
    };
    const uint64_t nidBatched = graphBatched.addNodeWithParams("Smelt", "smelt", "smelter", params);
    const uint64_t evalGenAfter = graphBatched.getEvalGen();

    // Must evaluate exactly once (not 1 + params.size())
    EXPECT_EQ(evalGenAfter - evalGenBefore, 1u);
    EXPECT_FALSE(graphBatched.hasDirtyNodes());

    // Must match addNode + setNodeParam identically
    FactoryGraph graphSeq(pkg);
    const uint64_t nidSeq = graphSeq.addNode("Smelt", "smelt", "smelter");
    for (const auto& [pid, pval] : params) {
        ASSERT_TRUE(graphSeq.setNodeParam(nidSeq, pid, pval));
    }

    const auto* evalBatched = graphBatched.getNodeEval(nidBatched);
    const auto* evalSeq = graphSeq.getNodeEval(nidSeq);
    ASSERT_NE(evalBatched, nullptr);
    ASSERT_NE(evalSeq, nullptr);
    EXPECT_NEAR(evalBatched->craft_time_s, evalSeq->craft_time_s, 1e-9);
    EXPECT_NEAR(evalBatched->craft_time_s, 1.0, 1e-9);

    const Port* pBatched = graphBatched.getPortBySlot(nidBatched, "out:0");
    const Port* pSeq = graphSeq.getPortBySlot(nidSeq, "out:0");
    ASSERT_NE(pBatched, nullptr);
    ASSERT_NE(pSeq, nullptr);
    EXPECT_NEAR(pBatched->amount_per_craft, pSeq->amount_per_craft, 1e-9);
    EXPECT_NEAR(pBatched->amount_per_craft, 3.0, 1e-9);
}

// ============================================================================
// 13. G11 — Discrete Simplicity & Node-Count MILP
// ============================================================================

TEST(ProductionGeneratorTest, DiscreteMinimizeMachinesAvoidsFragmentationTrap) {
    // 10 parallel "tiny" routes each capped at 0.1/s (0.1 machine each => 1.0 eff total, 10 built)
    // vs 1 clean route producing 1.0/s in 3.0 machines (3 built).
    // Pure continuous LP prefers the 10 x 0.1 trap (1.0 eff < 3.0 eff), whereas discrete
    // MinimizeMachines MUST choose the 1-node, 3-built route without getting trapped by Stage 1!
    std::ostringstream oss;
    oss << R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_trap1", "name": "MILP Trap 1" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": { "std": { "craft_time": "recipe.time" } },
      "resources": [
        { "id": "raw_clean", "name": "Clean Ore" },
        { "id": "target_item", "name": "Target" })JSON";
    for (int i = 0; i < 10; ++i) {
        oss << ",{\"id\":\"tiny_ore_" << i << "\",\"name\":\"Tiny Ore " << i << "\"}";
    }
    oss << R"JSON(
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "std" }
      ],
      "recipes": [
        { "id": "clean_route", "name": "Clean Route", "time": 3.0, "machines": ["asm"],
          "in": [["raw_clean", 1]], "out": [["target_item", 1]] })JSON";
    for (int i = 0; i < 10; ++i) {
        oss << ",{\"id\":\"tiny_route_" << i << "\",\"name\":\"Tiny Route " << i
            << "\",\"time\":1.0,\"machines\":[\"asm\"],"
            << "\"in\":[[\"tiny_ore_" << i << "\",1]],\"out\":[[\"target_item\",1]]}";
    }
    oss << "]}";

    auto pkg = loadPackageFromJson(oss.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"target_item", "1", gamedata::RateUnit::PerSecond, 1.0});
    for (int i = 0; i < 10; ++i) {
        req.inputs.push_back({"tiny_ore_" + std::to_string(i), true, false, "0.1", gamedata::RateUnit::PerSecond, 0.1});
    }
    req.objective = GeneratorObjectiveKind::MinimizeMachines;

    // Pure LP baseline falls into the 10 x 0.1 trap (10 built, 1.0 eff)
    GeneratorRequest lpReq = req;
    lpReq.enable_milp = false;
    const auto lpRes = ProductionGenerator::generate(pkg, lpReq, index, globals);
    assertWysiwygAndLayout(lpRes);
    EXPECT_EQ(lpRes.stats.milp_status, GeneratorMilpStatus::Skipped);
    EXPECT_EQ(lpRes.stats.milp_solver_name, "DISABLED");
    EXPECT_EQ(lpRes.active_recipes.size(), 10u);
    EXPECT_NEAR(lpRes.total_machines, 1.0, 1e-4);
    EXPECT_NEAR(lpRes.total_built_machines, 10.0, 1e-4);

    // Discrete MILP MinimizeMachines chooses the 1-node, 3-built route
    const auto milpRes = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(milpRes);
    EXPECT_EQ(milpRes.stats.milp_status, GeneratorMilpStatus::Optimal);
    EXPECT_EQ(milpRes.active_recipes.size(), 1u);
    EXPECT_NEAR(milpRes.total_built_machines, 3.0, 1e-4);
    EXPECT_NE(findActiveRecipe(milpRes, "clean_route"), nullptr);
}

TEST(ProductionGeneratorTest, MinimizeNodesPrioritizesNodeCountOverBuiltMachines) {
    // Route A: 1 node needing 8 built machines (direct slow craft)
    // Route B: 3-stage chain needing 1 built machine each (3 built machines total, 3 nodes)
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_nodes_vs_mach", "name": "MILP Nodes vs Machines" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": { "std": { "craft_time": "recipe.time" } },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "mid1",  "name": "Mid 1" },
        { "id": "mid2",  "name": "Mid 2" },
        { "id": "final", "name": "Final" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "std" }
      ],
      "recipes": [
        { "id": "direct_slow", "name": "Direct Slow", "time": 8.0, "machines": ["asm"],
          "in": [["ore", 1]], "out": [["final", 1]] },
        { "id": "step_1", "name": "Step 1", "time": 0.9, "machines": ["asm"],
          "in": [["ore", 1]], "out": [["mid1", 1]] },
        { "id": "step_2", "name": "Step 2", "time": 0.9, "machines": ["asm"],
          "in": [["mid1", 1]], "out": [["mid2", 1]] },
        { "id": "step_3", "name": "Step 3", "time": 0.9, "machines": ["asm"],
          "in": [["mid2", 1]], "out": [["final", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // MinimizeNodes -> picks 1-node direct_slow (8 built)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeNodes;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.stats.milp_status, GeneratorMilpStatus::Optimal);
        EXPECT_EQ(res.active_recipes.size(), 1u);
        EXPECT_NE(findActiveRecipe(res, "direct_slow"), nullptr);
    }

    // MinimizeMachines -> picks 3-node fast chain (3 built < 8 built)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.stats.milp_status, GeneratorMilpStatus::Optimal);
        EXPECT_EQ(res.active_recipes.size(), 3u);
        EXPECT_NEAR(res.total_built_machines, 3.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, SimplicityToleranceParetoAndPolishRecoverExactOverhead) {
    // Complex 4-node chain uses 100 ore/s (raw-optimal).
    // Simple 1-node recipe uses 102 ore/s (+2% overhead).
    // At tau = 0%: must pick 4-node chain (0% overhead).
    // At tau = 5%: must pick 1-node chain AND post-MILP polish must report exact ~2% overhead (not 5%).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_pareto", "name": "MILP Pareto" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": { "std": { "craft_time": "recipe.time" } },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "s1",    "name": "Stage 1" },
        { "id": "s2",    "name": "Stage 2" },
        { "id": "s3",    "name": "Stage 3" },
        { "id": "final", "name": "Final" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "std" }
      ],
      "recipes": [
        { "id": "simple_direct", "name": "Simple Direct", "time": 2.0, "machines": ["asm"],
          "in": [["ore", 102]], "out": [["final", 1]] },
        { "id": "c1", "name": "Complex 1", "time": 0.5, "machines": ["asm"],
          "in": [["ore", 100]], "out": [["s1", 1]] },
        { "id": "c2", "name": "Complex 2", "time": 0.5, "machines": ["asm"],
          "in": [["s1", 1]], "out": [["s2", 1]] },
        { "id": "c3", "name": "Complex 3", "time": 0.5, "machines": ["asm"],
          "in": [["s2", 1]], "out": [["s3", 1]] },
        { "id": "c4", "name": "Complex 4", "time": 0.5, "machines": ["asm"],
          "in": [["s3", 1]], "out": [["final", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // tau = 0%: strict raw optimum (4 nodes, 100 ore/s, 0% overhead)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.simplicity_tolerance = 0.0;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.active_recipes.size(), 4u);
        EXPECT_NEAR(findUsedInputRate(res, "ore"), 100.0, 1e-4);
        EXPECT_NEAR(res.primary_overhead_pct, 0.0, 1e-3);
    }

    // tau = 5%: simplifies to 1-node direct recipe with exact +2.0% raw overhead
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.simplicity_tolerance = 0.05;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.stats.milp_status, GeneratorMilpStatus::Optimal);
        EXPECT_EQ(res.active_recipes.size(), 1u);
        EXPECT_NE(findActiveRecipe(res, "simple_direct"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "ore"), 102.0, 1e-4);
        EXPECT_NEAR(res.primary_overhead_pct, 2.0, 1e-2);
    }
}

TEST(ProductionGeneratorTest, SimplicityByproductPolicyInteractions) {
    // Clean 4-node chain: 100 ore -> 1 final (0 byproduct).
    // Simple 1-node recipe: 102 ore -> 1 final + 0.2 slag (tiny byproduct, +2% raw).
    // Under AllowWithPenalty + tau=5%: drops Stage 2 hard lock and picks 1-node simple recipe.
    // Under MinimizeStrict + tau=5%: Stage 1 byproducts locked at 0% slack -> keeps 0-byproduct 4-node chain.
    // Under ForbidExcess + tau=5%: hard s_c = 0 -> keeps 0-byproduct 4-node chain.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_byp_inter", "name": "MILP Byproduct Interaction" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": { "std": { "craft_time": "recipe.time" } },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "slag",  "name": "Slag" },
        { "id": "m1",    "name": "M1" },
        { "id": "m2",    "name": "M2" },
        { "id": "m3",    "name": "M3" },
        { "id": "final", "name": "Final" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "std" }
      ],
      "recipes": [
        { "id": "simple_slag", "name": "Simple Slag", "time": 2.0, "machines": ["asm"],
          "in": [["ore", 102]], "out": [["final", 1], ["slag", 0.2]] },
        { "id": "clean_1", "name": "Clean 1", "time": 0.5, "machines": ["asm"],
          "in": [["ore", 100]], "out": [["m1", 1]] },
        { "id": "clean_2", "name": "Clean 2", "time": 0.5, "machines": ["asm"],
          "in": [["m1", 1]], "out": [["m2", 1]] },
        { "id": "clean_3", "name": "Clean 3", "time": 0.5, "machines": ["asm"],
          "in": [["m2", 1]], "out": [["m3", 1]] },
        { "id": "clean_4", "name": "Clean 4", "time": 0.5, "machines": ["asm"],
          "in": [["m3", 1]], "out": [["final", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // AllowWithPenalty + tau=5%: picks simple_slag (1 node)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        req.simplicity_tolerance = 0.05;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.active_recipes.size(), 1u);
        EXPECT_NE(findActiveRecipe(res, "simple_slag"), nullptr);
    }

    // MinimizeStrict + tau=5%: keeps 0 byproduct (4 nodes)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.byproduct_policy = GeneratorByproductPolicy::MinimizeStrict;
        req.simplicity_tolerance = 0.05;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.active_recipes.size(), 4u);
        EXPECT_NEAR(findExcessRate(res, "slag"), 0.0, 1e-6);
    }

    // ForbidExcess + tau=5%: keeps 0 byproduct (4 nodes)
    {
        GeneratorRequest req;
        req.targets.push_back({"final", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
        req.simplicity_tolerance = 0.05;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.active_recipes.size(), 4u);
        EXPECT_NEAR(findExcessRate(res, "slag"), 0.0, 1e-6);
    }
}

TEST(ProductionGeneratorTest, LosslessReducedCostTighteningPreservesSmallAlternates) {
    // Target = 100/s main + 1/s side.
    // main_r uses 100 ore (100/s total raw).
    // side_cheap uses 3-node chain costing 1 ore/s (total LP raw = 101, 5% budget = 5.05 ore/s).
    // side_simple uses 1-node costing 4 ore/s (reduced cost = 3 ore/unit, which is > 0,
    // and total extra cost = 3.0 <= 5.05 budget!).
    // Naive "rc > budget" pruning is safe here, AND even with large batch amount (100 side per craft,
    // so rc per craft = 300 >> budget = 5.05!) the recipe runs at 0.01 crafts/s costing only 3.0 <= 5.05!
    // Lossless bound tightening MUST preserve side_simple_batch and select it!
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_rc_lossless", "name": "MILP Lossless RC" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": { "std": { "craft_time": "recipe.time" } },
      "resources": [
        { "id": "ore",  "name": "Ore" },
        { "id": "main", "name": "Main" },
        { "id": "sm1",  "name": "SM1" },
        { "id": "sm2",  "name": "SM2" },
        { "id": "side", "name": "Side" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "std" }
      ],
      "recipes": [
        { "id": "main_r", "name": "Main R", "time": 1.0, "machines": ["asm"],
          "in": [["ore", 1]], "out": [["main", 1]] },
        { "id": "side_simple_batch", "name": "Side Simple Batch", "time": 100.0, "machines": ["asm"],
          "in": [["ore", 400]], "out": [["side", 100]] },
        { "id": "side_c1", "name": "Side C1", "time": 0.5, "machines": ["asm"],
          "in": [["ore", 1]], "out": [["sm1", 1]] },
        { "id": "side_c2", "name": "Side C2", "time": 0.5, "machines": ["asm"],
          "in": [["sm1", 1]], "out": [["sm2", 1]] },
        { "id": "side_c3", "name": "Side C3", "time": 0.5, "machines": ["asm"],
          "in": [["sm2", 1]], "out": [["side", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"main", "100", gamedata::RateUnit::PerSecond, 100.0});
    req.targets.push_back({"side", "1", gamedata::RateUnit::PerSecond, 1.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    req.simplicity_tolerance = 0.05;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_EQ(res.stats.milp_status, GeneratorMilpStatus::Optimal);
    EXPECT_EQ(res.active_recipes.size(), 2u);
    EXPECT_NE(findActiveRecipe(res, "main_r"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "side_simple_batch"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "ore"), 104.0, 1e-4);
}

// ============================================================================
// 14. Task 7d.4 — Stage B largeConeMode Hardening, Monotonicity & WYSIWYG
// ============================================================================

TEST(ProductionGeneratorTest, LargeConeForwardBfsNoSelfLoopOrInitCascadeLeak) {
    // Regression test for Task 7d.4 RC-1:
    //  1) Identity self-loops (glass -> glass) must not fabricate resources at dist=1 in strict mode.
    //  2) Higher-index chained recipes (r0 -> r1 -> r2) must not collapse to dist=1 during init.
    //  3) A 2-input recipe (raw + missing_item -> target) must not fire via double-decrement on dist=0.
    std::ostringstream os;
    os << R"JSON({
      "schema_version": 4,
      "game": { "id": "large_cone_bfs_integrity", "name": "Large Cone BFS Integrity" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "raw_berry", "name": "Oil Berry" },
        { "id": "mid1",      "name": "Mid 1" },
        { "id": "mid2",      "name": "Mid 2" },
        { "id": "target",    "name": "Target" },
        { "id": "glass",     "name": "Glass" },
        { "id": "missing",   "name": "Missing Item" },
        { "id": "hub",       "name": "Mega Hub" })JSON";
    constexpr int kHubCount = 2600;
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"hx_" << i << "\",\"name\":\"HX " << i << "\"}";
    }
    os << R"JSON(
      ],
      "machines": [
        { "id": "asm", "name": "Assembler" }
      ],
      "recipes": [
        { "id": "chisel_glass", "name": "Chisel Glass", "time": 1, "machines": ["asm"],
          "in": [["glass", 1]], "out": [["glass", 1]] },
        { "id": "glass_to_target", "name": "Glass Shortcut", "time": 1, "machines": ["asm"],
          "in": [["glass", 1]], "out": [["target", 10]] },
        { "id": "fake_two_input", "name": "Fake 2-Input", "time": 1, "machines": ["asm"],
          "in": [["raw_berry", 1], ["missing", 1]], "out": [["target", 10]] },
        { "id": "chain_0", "name": "Chain 0", "time": 1, "machines": ["asm"],
          "in": [["raw_berry", 1]], "out": [["mid1", 1]] },
        { "id": "chain_1", "name": "Chain 1", "time": 1, "machines": ["asm"],
          "in": [["mid1", 1]], "out": [["mid2", 1]] },
        { "id": "chain_2", "name": "Chain 2", "time": 1, "machines": ["asm"],
          "in": [["mid2", 1]], "out": [["target", 1]] },
        { "id": "hub_to_target", "name": "Hub To Target", "time": 1, "machines": ["asm"],
          "in": [["hub", 1]], "out": [["target", 1]] })JSON";
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"hub_prod_" << i << "\",\"name\":\"Hub Prod " << i
           << "\",\"time\":1,\"machines\":[\"asm\"],\"in\":[[\"hx_" << i
           << "\",1]],\"out\":[[\"hub\",1]]}";
    }
    os << "]}";

    auto pkg = loadPackageFromJson(os.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Strict mode with ONLY raw_berry: must reach target at exact distance 3 via chain_0 -> chain_1 -> chain_2,
    // with zero_dist_recipe_count == 1 (only chain_0, NOT chisel_glass, NOT chain_1/2, NOT fake_two_input).
    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"raw_berry", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
    req.targets.push_back({"target", "5", gamedata::RateUnit::PerSecond, 5.0});
    req.capture_cone_trace = true;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    ASSERT_TRUE(res.stats.large_cone_mode);
    ASSERT_TRUE(res.cone_trace.has_value());
    EXPECT_EQ(res.cone_trace->zero_dist_recipe_count, 1u);
    EXPECT_EQ(res.cone_trace->zero_dist_param_only_recipe_count, 0u);
    EXPECT_EQ(res.cone_trace->max_target_dist, 3u);
    EXPECT_NE(findActiveRecipe(res, "chain_0"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "chain_1"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "chain_2"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "chisel_glass"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "glass_to_target"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "fake_two_input"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "raw_berry"), 5.0, 1e-5);

    // Strict mode with NO inputs: chisel_glass must NOT fabricate glass -> target!
    GeneratorRequest reqEmpty = req;
    reqEmpty.inputs.clear();
    const auto resEmpty = ProductionGenerator::generate(pkg, reqEmpty, index, globals);
    EXPECT_EQ(resEmpty.status, GeneratorStatus::Infeasible);
    ASSERT_TRUE(resEmpty.cone_trace.has_value());
    EXPECT_EQ(resEmpty.cone_trace->zero_dist_recipe_count, 0u);
}

TEST(ProductionGeneratorTest, LargeConeForwardBfsTracksOreDictParamGroupsAndExtraPorts) {
    // Regression test for Task 7d.4 RC-2:
    //  1) OreDict-only resource_param recipes must not fire at dist=0 when no candidate is supplied.
    //  2) Extra-port outputs (boiler -> steam) propagate in forward BFS and wake steam-consuming machines.
    std::ostringstream os;
    os << R"JSON({
      "schema_version": 4,
      "game": { "id": "large_cone_oredict_ep", "name": "Large Cone OreDict & ExtraPorts" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "parameters": {
        "ore_choice": {
          "label": "OreDict Slot",
          "type": "resource_choice",
          "tag": "od_fuel"
        }
      },
      "profiles": {
        "std": { "craft_time": "recipe.time" },
        "ore_asm": {
          "params": ["ore_choice"],
          "craft_time": "recipe.time"
        },
        "boiler": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "steam_out", "dir": "out", "resource": "steam", "amount": "10" }
          ]
        },
        "steam_m": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "steam_in", "dir": "in", "resource": "steam", "amount": "5" }
          ]
        }
      },
      "resources": [
        { "id": "coal",     "name": "Coal",     "tags": ["od_fuel"] },
        { "id": "charcoal", "name": "Charcoal", "tags": ["od_fuel"] },
        { "id": "steam",    "name": "Steam" },
        { "id": "ash",      "name": "Ash" },
        { "id": "ingot",    "name": "Ingot" },
        { "id": "hub",      "name": "Hub" })JSON";
    constexpr int kHubCount = 2600;
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"ox_" << i << "\",\"name\":\"OX " << i << "\"}";
    }
    os << R"JSON(
      ],
      "machines": [
        { "id": "asm",     "name": "Asm",       "profile": "std" },
        { "id": "ore_m",   "name": "OreAsm",    "profile": "ore_asm" },
        { "id": "boiler",  "name": "Boiler",    "profile": "boiler" },
        { "id": "steam_m", "name": "SteamMach", "profile": "steam_m" }
      ],
      "recipes": [
        { "id": "oredict_burn", "name": "OreDict Burn", "time": 1, "machines": ["ore_m"],
          "in": [{ "resource_param": "ore_choice", "amount": 2 }], "out": [["ash", 1]] },
        { "id": "boil_ash", "name": "Boil Ash", "time": 1, "machines": ["boiler"],
          "in": [["ash", 1]], "out": [] },
        { "id": "steam_forge", "name": "Steam Forge", "time": 1, "machines": ["steam_m"],
          "in": [["ash", 1]], "out": [["ingot", 1]] },
        { "id": "hub_to_ingot", "name": "Hub To Ingot", "time": 1, "machines": ["asm"],
          "in": [["hub", 1]], "out": [["ingot", 1]] })JSON";
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"ohub_" << i << "\",\"name\":\"OHub " << i
           << "\",\"time\":1,\"machines\":[\"asm\"],\"in\":[[\"ox_" << i
           << "\",1]],\"out\":[[\"hub\",1]]}";
    }
    os << "]}";

    auto pkg = loadPackageFromJson(os.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Strict mode with NO inputs: OreDict-only recipe must NOT leak at dist=0!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.targets.push_back({"ingot", "2", gamedata::RateUnit::PerSecond, 2.0});
        req.capture_cone_trace = true;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
        ASSERT_TRUE(res.stats.large_cone_mode);
        ASSERT_TRUE(res.cone_trace.has_value());
        EXPECT_EQ(res.cone_trace->zero_dist_recipe_count, 0u);
        EXPECT_EQ(res.cone_trace->zero_dist_param_only_recipe_count, 0u);
    }

    // Strict mode with charcoal (2nd OreDict candidate): oredict_burn fires -> boil_ash produces steam
    // via extra_port -> steam_forge wakes up and produces ingot cleanly!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"charcoal", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
        req.targets.push_back({"ingot", "2", gamedata::RateUnit::PerSecond, 2.0});
        req.capture_cone_trace = true;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        ASSERT_TRUE(res.stats.large_cone_mode);
        EXPECT_NE(findActiveRecipe(res, "oredict_burn"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "boil_ash"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "steam_forge"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "charcoal"), 6.0, 1e-4); // 2 ash for forge + 1 ash for boiler = 3 ash = 6 charcoal
    }
}

TEST(ProductionGeneratorTest, LargeConeMonotonicityAddingInputNeverTurnsFeasibleInfeasible) {
    // Regression test for Task 7d.4 RC-3 (mirrors Strict: Oil Berry vs Strict: Oil Berry + Nitrogen):
    //  - A 4-hop working path from oil_berry reaches target cleanly.
    //  - Adding nitrogen unlocks 24 shorter (dist=1) producers of `mid_n2` whose machine `requires`
    //    returns BLOCKED in Stage C, crowding out Tier 0's per-resource fanout cap (4 spine / 16 alt).
    //  - Also tests adding a FINITELY CAPPED input (nitrogen=1/s) where oil_berry must supply the rest.
    // Monotonic iterative widening + capped-input union must keep every superset input query FEASIBLE
    // with non-increasing primary raw cost!
    std::ostringstream os;
    os << R"JSON({
      "schema_version": 4,
      "game": { "id": "large_cone_monotonic", "name": "Large Cone Monotonicity" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "recipe": { "blocked_flag": { "type": "bool", "default": false } }
      },
      "profiles": {
        "gated": {
          "craft_time": "recipe.time",
          "requires": [{ "expr": "!recipe.blocked_flag", "message": "Requires higher coil heat" }]
        }
      },
      "resources": [
        { "id": "oil_berry", "name": "Oil Berry" },
        { "id": "nitrogen",  "name": "Nitrogen" },
        { "id": "b1",        "name": "Berry Step 1" },
        { "id": "b2",        "name": "Berry Step 2" },
        { "id": "mid_n2",    "name": "Nitrous Mid" },
        { "id": "target",    "name": "HOG Target" },
        { "id": "hub",       "name": "Hub" })JSON";
    constexpr int kHubCount = 2600;
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"mx_" << i << "\",\"name\":\"MX " << i << "\"}";
    }
    os << R"JSON(
      ],
      "machines": [
        { "id": "chem", "name": "Chem", "profile": "gated" }
      ],
      "recipes": [
        { "id": "berry_to_b1", "name": "Berry->B1", "time": 1, "machines": ["chem"],
          "in": [["oil_berry", 2]], "out": [["b1", 1]] },
        { "id": "b1_to_b2", "name": "B1->B2", "time": 1, "machines": ["chem"],
          "in": [["b1", 1]], "out": [["b2", 1]] },
        { "id": "b2_to_mid", "name": "B2->Mid", "time": 1, "machines": ["chem"],
          "in": [["b2", 1]], "out": [["mid_n2", 1]] },
        { "id": "mid_to_target", "name": "Mid->Target", "time": 1, "machines": ["chem"],
          "in": [["mid_n2", 1]], "out": [["target", 1]] },
        { "id": "n2_direct_working", "name": "N2 Direct", "time": 1, "machines": ["chem"],
          "in": [["nitrogen", 1]], "out": [["mid_n2", 1]] },
        { "id": "hub_to_target", "name": "Hub->Target", "time": 1, "machines": ["chem"],
          "in": [["hub", 1]], "out": [["target", 1]] })JSON";
    // 24 shorter (dist=1) Stage-C-BLOCKED Nitrogen recipes ranked ahead of b2_to_mid (dist=3)
    for (int i = 0; i < 24; ++i) {
        os << ",{\"id\":\"n2_blocked_" << i << "\",\"name\":\"N2 Blocked " << i
           << "\",\"time\":1,\"machines\":[\"chem\"],\"in\":[[\"nitrogen\",1]],"
           << "\"out\":[[\"mid_n2\",1]],\"attrs\":{\"blocked_flag\":true}}";
    }
    for (int i = 0; i < kHubCount; ++i) {
        os << ",{\"id\":\"mhub_" << i << "\",\"name\":\"MHub " << i
           << "\",\"time\":1,\"machines\":[\"chem\"],\"in\":[[\"mx_" << i
           << "\",1]],\"out\":[[\"hub\",1]]}";
    }
    os << "]}";

    auto pkg = loadPackageFromJson(os.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1) Baseline: Strict Oil Berry alone -> feasible (10/s target needs 20/s oil_berry)
    GeneratorRequest reqBase;
    reqBase.auto_raw_inputs = false;
    reqBase.inputs.push_back({"oil_berry", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
    reqBase.targets.push_back({"target", "10", gamedata::RateUnit::PerSecond, 10.0});
    reqBase.capture_cone_trace = true;
    const auto resBase = ProductionGenerator::generate(pkg, reqBase, index, globals);
    assertWysiwygAndLayout(resBase);
    ASSERT_TRUE(resBase.stats.large_cone_mode);
    EXPECT_NEAR(findUsedInputRate(resBase, "oil_berry"), 20.0, 1e-4);

    // 2) Add unlimited Nitrogen: MUST stay feasible (widening excludes BLOCKED evictors) and cheaper!
    GeneratorRequest reqPlusN2 = reqBase;
    reqPlusN2.inputs.push_back({"nitrogen", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
    const auto resPlusN2 = ProductionGenerator::generate(pkg, reqPlusN2, index, globals);
    assertWysiwygAndLayout(resPlusN2);
    EXPECT_LE(resPlusN2.lp_stage1_objective, resBase.lp_stage1_objective + 1e-6);

    // 3) Add FINITELY CAPPED Nitrogen (2/s for 10/s target): MUST stay feasible via capped-input union
    //    using 2/s Nitrogen + 16/s Oil Berry!
    GeneratorRequest reqCappedN2 = reqBase;
    reqCappedN2.inputs.push_back({"nitrogen", true, false, "2", gamedata::RateUnit::PerSecond, 2.0});
    const auto resCappedN2 = ProductionGenerator::generate(pkg, reqCappedN2, index, globals);
    assertWysiwygAndLayout(resCappedN2);
    EXPECT_NEAR(findUsedInputRate(resCappedN2, "nitrogen"), 2.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(resCappedN2, "oil_berry"), 16.0, 1e-4);
    EXPECT_LE(resCappedN2.lp_stage1_objective, resBase.lp_stage1_objective + 1e-6);
}

TEST(ProductionGeneratorTest, Pass3bByproductClosureHandlesVectorGrowthAndWysiwygSourceTargetPin) {
    // Regression test for two Task 7d.4 bugs caught during Rung 2/5:
    //  1) Pass 3b mutating byproductResources inside a range-based for loop (iterator invalidation).
    //  2) WYSIWYG Priority 1 pinning an under-utilized ResourceSource with TARGET (not PUSH) when
    //     downstream nodes have unavoidable excess byproducts (PUSH locks no_overflow_ports!).
    std::ostringstream os;
    os << R"JSON({
      "schema_version": 4,
      "game": { "id": "byp_growth_wysiwyg", "name": "Byproduct Growth & WYSIWYG" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "raw_a",   "name": "Raw A" },
        { "id": "acid",    "name": "Acid" },
        { "id": "waste",   "name": "Unavoidable Waste" },
        { "id": "target",  "name": "Target" })JSON";
    for (int i = 0; i < 25; ++i) {
        os << ",{\"id\":\"byp_" << i << "\",\"name\":\"Byp " << i << "\"}";
    }
    os << R"JSON(
      ],
      "machines": [
        { "id": "asm", "name": "Assembler" }
      ],
      "recipes": [
        { "id": "main_craft", "name": "Main Craft", "time": 2.0, "machines": ["asm"],
          "in": [["raw_a", 1], ["acid", 2]], "out": [["target", 1], ["waste", 3], ["byp_0", 1]] },
        { "id": "acid_from_raw", "name": "Acid From Raw", "time": 0.5, "machines": ["asm"],
          "in": [["raw_a", 10]], "out": [["acid", 2]] })JSON";
    // Chain of 24 multi-output recycling recipes that feed back into `raw_a` while appending new
    // byproducts `byp_1..byp_24`, forcing multiple std::vector reallocations in Pass 3b!
    for (int i = 0; i < 24; ++i) {
        os << ",{\"id\":\"rec_" << i << "\",\"name\":\"Recycle " << i
           << "\",\"time\":1.0,\"machines\":[\"asm\"],\"in\":[[\"byp_" << i
           << "\",10]],\"out\":[[\"raw_a\",1],[\"byp_" << (i + 1) << "\",1]]}";
    }
    os << "]}";

    auto pkg = loadPackageFromJson(os.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Ready intermediate `acid` capped at 4/s (target=5/s needs 10/s acid -> 4/s ready + 6/s crafted)
    // alongside unavoidable `waste` byproduct: WYSIWYG must pin acid source via TARGET cleanly!
    GeneratorRequest req;
    req.targets.push_back({"target", "5", gamedata::RateUnit::PerSecond, 5.0});
    req.inputs.push_back({"raw_a", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
    req.inputs.push_back({"acid", true, false, "4", gamedata::RateUnit::PerSecond, 4.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    req.simplicity_tolerance = 0.0;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-6);
    EXPECT_NEAR(findUsedInputRate(res, "acid"), 4.0, 1e-4);
    EXPECT_GT(findExcessRate(res, "waste"), 1.0);
}

TEST(ProductionGeneratorTest, TraceRateSourcePreservedUnderLargeRateScaleNoUnconnectedInputs) {
    // Regression test for GTNH HOG=1000/s trace-rate catalyst/fuel inputs (e.g. 5e-5/s DTR or
    // Quicksilver Drop when rateScale=1000): dust-stripping must never delete an active
    // ResourceSource that a surviving recipe consumes, and WYSIWYG must stay exact.
    const std::string json = R"JSON({
      "schema_version": 4,
      "game": { "id": "trace_rate_scale", "name": "Trace Rate Scale" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "bulk_oil",  "name": "Bulk Oil" },
        { "id": "trace_cat", "name": "Trace Catalyst" },
        { "id": "hog",       "name": "High Octane Gasoline" }
      ],
      "machines": [
        { "id": "reactor", "name": "Reactor" }
      ],
      "recipes": [
        {
          "id": "make_hog",
          "name": "Make HOG",
          "time": 1.0,
          "machines": ["reactor"],
          "in": [["bulk_oil", 1000.0], ["trace_cat", 0.00005]],
          "out": [["hog", 1000.0]]
        }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(json);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"hog", "1000", gamedata::RateUnit::PerSecond, 1000.0});
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-6);
    EXPECT_NEAR(findUsedInputRate(res, "bulk_oil"), 1000.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "trace_cat"), 0.00005, 1e-8);

    // Every active input port on every recipe node must be wired (zero orphaned trace inputs)
    ASSERT_NE(res.preview_graph, nullptr);
    for (const Node& n : res.preview_graph->getNodes()) {
        if (n.isVirtualTerminal()) continue;
        for (uint64_t pid : n.input_ports) {
            const Port* p = res.preview_graph->getPort(pid);
            if (!p || !p->active) continue;
            EXPECT_FALSE(res.preview_graph->getConnectionsForPort(pid).empty())
                << "Orphaned active input port " << p->slot_key << " (" << p->resource_key << ")";
        }
    }
}

TEST(ProductionGeneratorTest, AutoRawRespectsPickerFiltersAndBlacklistedExtractorMachines) {
    // Regression test for GTNH auto_raw leakage: if a resource is classified as natural raw
    // solely because of an extractor recipe (e.g. magic bee, mob crusher, fluid drill, mass fab),
    // filtering out that extractor (e.g. magic=no) or blacklisting its machine must prevent
    // auto_raw from supplying that resource for free.
    const std::string json = R"JSON({
      "schema_version": 4,
      "game": { "id": "auto_raw_ext_filter", "name": "Auto Raw Extractor Filter" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "recipe": { "magic": { "type": "bool", "default": false } }
      },
      "resources": [
        { "id": "ore",    "name": "Platinum Ore" },
        { "id": "nugget", "name": "Platinum Nugget" },
        { "id": "ingot",  "name": "Platinum Ingot" }
      ],
      "machines": [
        { "id": "apiary",  "name": "Magic Apiary" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        {
          "id": "bee_nugget",
          "name": "Magic Bee Platinum",
          "time": 1.0,
          "machines": ["apiary"],
          "attrs": { "magic": true },
          "in": [],
          "out": [["nugget", 9.0]]
        },
        {
          "id": "ore_to_nugget",
          "name": "Smelt Ore to Nuggets",
          "time": 1.0,
          "machines": ["smelter"],
          "in": [["ore", 1.0]],
          "out": [["nugget", 9.0]]
        },
        {
          "id": "nugget_to_ingot",
          "name": "Pack Ingot",
          "time": 1.0,
          "machines": ["smelter"],
          "in": [["nugget", 9.0]],
          "out": [["ingot", 1.0]]
        }
      ],
      "recipe_picker": {
        "filters": [
          { "id": "magic", "label": "Magic", "type": "tristate", "match": "recipe.magic" }
        ]
      }
    })JSON";

    auto pkg = loadPackageFromJson(json);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    ASSERT_TRUE(index.isNaturalRaw("nugget"));

    // 1) Default auto_raw: magic bee extractor is allowed, so nugget can be used as raw input.
    GeneratorRequest reqBase;
    reqBase.targets.push_back({"ingot", "1", gamedata::RateUnit::PerSecond, 1.0});
    const auto resBase = ProductionGenerator::generate(pkg, reqBase, index, globals);
    assertWysiwygAndLayout(resBase);
    EXPECT_NEAR(findUsedInputRate(resBase, "nugget"), 9.0, 1e-4);

    // 2) Filter magic=no: bee extractor is disallowed -> nugget is NOT free raw; must smelt ore!
    GeneratorRequest reqNoMagic = reqBase;
    reqNoMagic.picker_filters.tristate_filters["magic"] = gamedata::RecipePickerTristate::No;
    const auto resNoMagic = ProductionGenerator::generate(pkg, reqNoMagic, index, globals);
    assertWysiwygAndLayout(resNoMagic);
    EXPECT_NEAR(findUsedInputRate(resNoMagic, "nugget"), 0.0, 1e-6);
    EXPECT_NEAR(findUsedInputRate(resNoMagic, "ore"), 1.0, 1e-4);

    // 3) Blacklist apiary machine (without magic filter): same result, must smelt ore!
    GeneratorRequest reqNoApiary = reqBase;
    addBlacklistEntry(reqNoApiary, GeneratorBlacklistKind::Machine, "apiary", "Magic Apiary");
    const auto resNoApiary = ProductionGenerator::generate(pkg, reqNoApiary, index, globals);
    assertWysiwygAndLayout(resNoApiary);
    EXPECT_NEAR(findUsedInputRate(resNoApiary, "nugget"), 0.0, 1e-6);
    EXPECT_NEAR(findUsedInputRate(resNoApiary, "ore"), 1.0, 1e-4);
}

TEST(ProductionGeneratorTest, MachineRightSizingPrefersCloserToOneWhenUnderOneMachine) {
    // Regression test for GTNH machine overkill bias:
    //  - Small (speed 1x), Large (speed 8x), Mega (speed 256x, parallel 256x stoichiometry)
    //  - At demand 0.6/s: Small needs 0.6 (1 built), Large 0.075 (1 built), Mega 0.0023 (1 built) -> picks Small!
    //  - At demand 4.0/s: Small needs 4.0 (4 built), Large 0.50 (1 built), Mega 0.0156 (1 built) -> picks Large!
    //  - At demand 32.0/s: Small needs 32, Large 4.0 (4 built), Mega 0.125 (1 built) -> keeps Mega!
    const std::string json = R"JSON({
      "schema_version": 4,
      "game": { "id": "machine_right_size", "name": "Machine Right Size" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "machine": { "parallel": { "type": "number", "default": 1.0 } }
      },
      "profiles": {
        "scaled_chem": {
          "craft_time": "recipe.time",
          "input_amount": "port.amount * machine.parallel",
          "output_amount": "port.amount * machine.parallel"
        }
      },
      "resources": [
        { "id": "oil",  "name": "Oil" },
        { "id": "fuel", "name": "Fuel" }
      ],
      "machines": [
        { "id": "small_cr", "name": "Electric Chemical Reactor", "profile": "scaled_chem", "attrs": { "parallel": 1.0 } },
        { "id": "large_cr", "name": "Large Chemical Reactor",    "profile": "scaled_chem", "attrs": { "parallel": 8.0 } },
        { "id": "mega_cr",  "name": "Mega Chemical Reactor",     "profile": "scaled_chem", "attrs": { "parallel": 256.0 } }
      ],
      "recipes": [
        {
          "id": "make_fuel",
          "name": "Make Fuel",
          "time": 1.0,
          "machines": ["small_cr", "large_cr", "mega_cr"],
          "in": [["oil", 2.0]],
          "out": [["fuel", 1.0]]
        }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(json);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1) 0.6/s: Small fits in 1 machine (0.60) -> picks small_cr over large_cr (0.075) & mega_cr (0.0023)
    {
        GeneratorRequest req;
        req.targets.push_back({"fuel", "0.6", gamedata::RateUnit::PerSecond, 0.6});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes[0].machine_id, "small_cr");
        EXPECT_NEAR(res.active_recipes[0].machine_count, 0.6, 1e-4);
    }

    // 2) 4.0/s: Small needs 4 (>1), Large needs 0.50 (<=1), Mega needs 0.0156 (<=1) -> picks large_cr!
    {
        GeneratorRequest req;
        req.targets.push_back({"fuel", "4", gamedata::RateUnit::PerSecond, 4.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes[0].machine_id, "large_cr");
        EXPECT_NEAR(res.active_recipes[0].machine_count, 0.5, 1e-4);
    }

    // 3) 32.0/s: Large needs 4 (>1), Mega needs 0.125 (<=1) -> keeps mega_cr!
    {
        GeneratorRequest req;
        req.targets.push_back({"fuel", "32", gamedata::RateUnit::PerSecond, 32.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes[0].machine_id, "mega_cr");
        EXPECT_NEAR(res.active_recipes[0].machine_count, 0.125, 1e-4);
    }

    // 4) Ultra-low rate (1e-5/s): Mega has m=3.9e-8 (<1e-6), Small has m=1e-5 -> still right-sizes to small_cr!
    {
        GeneratorRequest req;
        req.targets.push_back({"fuel", "0.00001", gamedata::RateUnit::PerSecond, 1e-5});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes[0].machine_id, "small_cr");
        EXPECT_NEAR(res.active_recipes[0].machine_count, 1e-5, 1e-8);
    }
}

TEST(ProductionGeneratorTest, OrphanNonExtractableRawPenalizedUnderNodesPowerAndMachines) {
    // Pack has an extractor for `oil`, while `plastic_can` and `unobtainable_ore` have zero
    // producers and zero extractors (orphan non-extractable raws).
    // - `pe_sheet` can be made via 1-node low-power orphan shortcut (`plastic_can -> pe_sheet`)
    //   OR via a 3-node higher-power extractable chain (`oil -> ethylene -> molten_pe -> pe_sheet`).
    // - `relic` can ONLY be made from `unobtainable_ore` (two recipes: 1 slow/cheap-raw, 1 fast/high-raw).
    const std::string json = R"JSON({
      "schema_version": 4,
      "game": { "id": "orphan_guard_test", "name": "Orphan Guard Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "machine": { "base_power": { "type": "number", "default": 100.0 } }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "powered": {
          "craft_time": "recipe.time",
          "metrics": {
            "power": { "per_machine": "machine.base_power" }
          }
        }
      },
      "resources": [
        { "id": "oil",              "name": "Oil" },
        { "id": "ethylene",         "name": "Ethylene" },
        { "id": "molten_pe",        "name": "Molten PE" },
        { "id": "pe_sheet",         "name": "PE Sheet" },
        { "id": "plastic_can",      "name": "Plastic Fuel Can" },
        { "id": "unobtainable_ore", "name": "Unobtainable Ore" },
        { "id": "relic",            "name": "Relic" }
      ],
      "machines": [
        { "id": "pump",    "name": "Pump",       "profile": "powered", "attrs": { "base_power": 20.0 } },
        { "id": "chem",    "name": "Chem Plant", "profile": "powered", "attrs": { "base_power": 100.0 } },
        { "id": "fext",    "name": "Fluid Ext",  "profile": "powered", "attrs": { "base_power": 10.0 } }
      ],
      "recipes": [
        { "id": "ext_oil",     "name": "Pump Oil",      "time": 1.0, "machines": ["pump"], "in": [],                     "out": [["oil", 10.0]] },
        { "id": "crack_oil",   "name": "Crack Oil",     "time": 1.0, "machines": ["chem"], "in": [["oil", 2.0]],         "out": [["ethylene", 1.0]] },
        { "id": "poly_eth",    "name": "Polymerize",    "time": 1.0, "machines": ["chem"], "in": [["ethylene", 1.0]],    "out": [["molten_pe", 1.0]] },
        { "id": "mold_pe",     "name": "Mold PE",       "time": 1.0, "machines": ["chem"], "in": [["molten_pe", 1.0]],   "out": [["pe_sheet", 1.0]] },
        { "id": "orphan_melt", "name": "Melt Fuel Can", "time": 0.5, "machines": ["fext"], "in": [["plastic_can", 1.0]], "out": [["pe_sheet", 1.0]] },
        { "id": "relic_slow",  "name": "Relic Slow",    "time": 4.0, "machines": ["chem"], "in": [["unobtainable_ore", 1.0]], "out": [["relic", 1.0]] },
        { "id": "relic_fast",  "name": "Relic Fast",    "time": 0.5, "machines": ["chem"], "in": [["unobtainable_ore", 5.0]], "out": [["relic", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(json);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    ASSERT_TRUE(index.packHasExtractors());
    ASSERT_TRUE(index.isNaturalRaw("plastic_can"));
    ASSERT_TRUE(index.extractorsOf(pkg->resource_index.at("plastic_can")).empty());

    // 1) MinimizeNodes avoids orphan plastic_can and uses extractable oil chain
    {
        GeneratorRequest req;
        req.targets.push_back({"pe_sheet", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeNodes;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "plastic_can"), 0.0, 1e-6);
        EXPECT_GT(findUsedInputRate(res, "oil"), 1.0);
        EXPECT_EQ(findActiveRecipe(res, "orphan_melt"), nullptr);
    }

    // 2) MinimizeMetric("power") avoids orphan plastic_can despite 10 W vs 300 W
    {
        GeneratorRequest req;
        req.targets.push_back({"pe_sheet", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMetric;
        req.objective_metric_id = "power";
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "plastic_can"), 0.0, 1e-6);
        EXPECT_GT(findUsedInputRate(res, "oil"), 1.0);
        EXPECT_EQ(findActiveRecipe(res, "orphan_melt"), nullptr);
    }

    // 3) MinimizeMachines avoids orphan plastic_can despite 0.5 vs 3.0 machines
    {
        GeneratorRequest req;
        req.targets.push_back({"pe_sheet", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "plastic_can"), 0.0, 1e-6);
        EXPECT_GT(findUsedInputRate(res, "oil"), 1.0);
    }

    // 4) Explicitly listing plastic_can as a user input (auto_added_raw = false) allows it!
    {
        GeneratorRequest req;
        req.targets.push_back({"pe_sheet", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeNodes;
        GeneratorInputSpec explicitCan;
        explicitCan.resource_id = "plastic_can";
        explicitCan.enabled = true;
        explicitCan.unlimited = true;
        explicitCan.auto_added_raw = false;
        req.inputs.push_back(explicitCan);
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "plastic_can"), 1.0, 1e-4);
        EXPECT_NE(findActiveRecipe(res, "orphan_melt"), nullptr);
    }

    // 5) Unavoidable orphan target (`relic`) stays feasible and MinimizeMachines picks relic_fast
    //    (proving Stage 0 does NOT cap the rate of an unavoidable non-extractable raw)
    {
        GeneratorRequest req;
        req.targets.push_back({"relic", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "relic_fast"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "unobtainable_ore"), 5.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, TwoStageMilpPruningLargeConeProvesOptimalAndSimplifies) {
    // Build a synthetic > 320-candidate cone where:
    //  - LP raw-optimal route for `final_prod` takes a 5-step chain costing 1.00 raw/s.
    //  - A clean 2-step direct shortcut costs 1.03 raw/s (within default 5% simplicity tolerance).
    //  - 320+ decoy parallel/noisy alternative recipes inflate the surviving MILP cone above the
    //    250-candidate two-stage threshold.
    // Verify two-stage MILP pre-narrowing prunes the binary space, proves OPTIMAL in < 500 ms,
    // and selects the cleaner 2-node shortcut over the 5-node LP chain!
    std::ostringstream oss;
    oss << R"JSON({
      "schema_version": 4,
      "game": { "id": "two_stage_milp_test", "name": "Two Stage MILP Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "raw_a", "name": "Raw A" },
        { "id": "raw_b", "name": "Raw B" },
        { "id": "mid_1", "name": "Mid 1" },
        { "id": "mid_2", "name": "Mid 2" },
        { "id": "mid_3", "name": "Mid 3" },
        { "id": "mid_4", "name": "Mid 4" },
        { "id": "short_mid", "name": "Short Mid" },
        { "id": "final_prod", "name": "Final Product" })JSON";
    for (int i = 0; i < 60; ++i) {
        oss << ",{\"id\":\"decoy_r_" << i << "\",\"name\":\"Decoy " << i << "\"}";
    }
    oss << R"JSON(
      ],
      "machines": [
        { "id": "m1", "name": "Machine 1" }
      ],
      "recipes": [
        { "id": "chain_1", "name": "Chain 1", "time": 1.0, "machines": ["m1"], "in": [["raw_a", 1.00]], "out": [["mid_1", 1.0]] },
        { "id": "chain_2", "name": "Chain 2", "time": 1.0, "machines": ["m1"], "in": [["mid_1", 1.00]], "out": [["mid_2", 1.0]] },
        { "id": "chain_3", "name": "Chain 3", "time": 1.0, "machines": ["m1"], "in": [["mid_2", 1.00]], "out": [["mid_3", 1.0]] },
        { "id": "chain_4", "name": "Chain 4", "time": 1.0, "machines": ["m1"], "in": [["mid_3", 1.00]], "out": [["mid_4", 1.0]] },
        { "id": "chain_5", "name": "Chain 5", "time": 1.0, "machines": ["m1"], "in": [["mid_4", 1.00]], "out": [["final_prod", 1.0]] },
        { "id": "short_1", "name": "Short 1", "time": 1.0, "machines": ["m1"], "in": [["raw_a", 1.03]], "out": [["short_mid", 1.0]] },
        { "id": "short_2", "name": "Short 2", "time": 1.0, "machines": ["m1"], "in": [["short_mid", 1.00]], "out": [["final_prod", 1.0]] })JSON";

    // Add 320 slightly worse alternatives (1.04..1.045 raw cost, so they survive 5% RC tightening!)
    for (int i = 0; i < 60; ++i) {
        const double cost = 1.04 + 0.0001 * i;
        oss << ",{\"id\":\"decoy_in_" << i << "\",\"name\":\"Decoy In " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"raw_a\"," << cost
            << "]],\"out\":[[\"decoy_r_" << i << "\",1.0]]}";
        oss << ",{\"id\":\"decoy_out_" << i << "\",\"name\":\"Decoy Out " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"decoy_r_" << i
            << "\",1.0]],\"out\":[[\"final_prod\",1.0]]}";
        // Multiple decoy alternatives per chain intermediate
        oss << ",{\"id\":\"decoy_m1_" << i << "\",\"name\":\"Decoy M1 " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"raw_a\"," << cost
            << "],[\"raw_b\",0.001]],\"out\":[[\"mid_1\",1.0]]}";
        oss << ",{\"id\":\"decoy_m2_" << i << "\",\"name\":\"Decoy M2 " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"mid_1\",1.0],[\"raw_b\",0.001]],\"out\":[[\"mid_2\",1.0]]}";
        oss << ",{\"id\":\"decoy_m3_" << i << "\",\"name\":\"Decoy M3 " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"mid_2\",1.0],[\"raw_b\",0.001]],\"out\":[[\"mid_3\",1.0]]}";
        oss << ",{\"id\":\"decoy_m4_" << i << "\",\"name\":\"Decoy M4 " << i
            << "\",\"time\":1.0,\"machines\":[\"m1\"],\"in\":[[\"mid_3\",1.0],[\"raw_b\",0.001]],\"out\":[[\"mid_4\",1.0]]}";
    }
    oss << "]}";

    auto pkg = loadPackageFromJson(oss.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Pure LP baseline picks the 5-node chain (1.00 raw/s)
    GeneratorRequest reqLp;
    reqLp.targets.push_back({"final_prod", "1", gamedata::RateUnit::PerSecond, 1.0});
    reqLp.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    reqLp.enable_milp = false;
    const auto resLp = ProductionGenerator::generate(pkg, reqLp, index, globals);
    assertWysiwygAndLayout(resLp);
    EXPECT_EQ(resLp.active_recipes.size(), 5u);

    // Two-stage MILP with default 5% tolerance prunes > 360 candidates, proves OPTIMAL quickly,
    // and picks the simpler 2-node shortcut (short_1 + short_2)!
    GeneratorRequest reqMilp = reqLp;
    reqMilp.enable_milp = true;
    reqMilp.simplicity_tolerance = 0.05;
    const auto resMilp = ProductionGenerator::generate(pkg, reqMilp, index, globals);
    assertWysiwygAndLayout(resMilp);
    EXPECT_GT(resMilp.stats.evaluated_candidates, 300u);
    EXPECT_LT(resMilp.stats.milp_surviving_candidates, resMilp.stats.evaluated_candidates);
    EXPECT_EQ(resMilp.stats.milp_status, GeneratorMilpStatus::Optimal);
    EXPECT_LT(resMilp.stats.milp_time_ms, 500.0);
    EXPECT_EQ(resMilp.active_recipes.size(), 2u);
    EXPECT_NE(findActiveRecipe(resMilp, "short_1"), nullptr);
    EXPECT_NE(findActiveRecipe(resMilp, "short_2"), nullptr);
}

TEST(ProductionGeneratorTest, ExtraPortConvertersAreNotExtractorsAndPowerTargetsBuildPlants) {
    // D1 + D2 regression test:
    // - A recipe with in:[] and active non-energy extra_ports (e.g. GTNH Eye of Harmony consuming
    //   H+He via extra_ports, or Factorio Heating Tower consuming fuel) is NOT a zero-input
    //   extractor and MUST NOT promote its outputs into free auto-raw inputs.
    // - An electric miner with in:[] and only a rate_invariant power extra_port IS an extractor.
    // - Rate-invariant energy resources (power, heat) with producers are NEVER free natural raws:
    //   targeting power builds real power plants (even with include_extractor_nodes=false),
    //   and targeting a craftable natural raw (ethylene) crafts it instead of a 0-node passthrough.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "d1_d2_test", "name": "D1 D2 Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",   "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L",  "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "MW", "display_scale": 1, "rate_invariant": true },
        "heat":  { "label": "Heat",  "display_unit": "H",  "display_scale": 1, "rate_invariant": true }
      },
      "profiles": {
        "plain": { "craft_time": "recipe.time" },
        "powered": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "power_in", "dir": "in", "resource": "power", "amount": "10.0 * craft_time" }
          ]
        },
        "eoh_prof": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "eoh_h",  "dir": "in", "resource": "hydrogen", "amount": "100.0" },
            { "id": "eoh_he", "dir": "in", "resource": "helium",   "amount": "50.0" }
          ]
        }
      },
      "resources": [
        { "id": "power",    "name": "Power",    "kind": "power" },
        { "id": "heat",     "name": "Heat",     "kind": "heat" },
        { "id": "ore",      "name": "Ore",      "kind": "item" },
        { "id": "coal",     "name": "Coal",     "kind": "item" },
        { "id": "hydrogen", "name": "Hydrogen", "kind": "fluid" },
        { "id": "helium",   "name": "Helium",   "kind": "fluid" },
        { "id": "oil",      "name": "Oil",      "kind": "fluid" },
        { "id": "ethylene", "name": "Ethylene", "kind": "fluid" },
        { "id": "endgame",  "name": "Endgame",  "kind": "item" }
      ],
      "machines": [
        { "id": "solar",   "name": "Solar",   "profile": "plain" },
        { "id": "heater",  "name": "Heater",  "profile": "powered" },
        { "id": "miner",   "name": "Miner",   "profile": "powered" },
        { "id": "eoh",     "name": "EOH",     "profile": "eoh_prof" },
        { "id": "drill",   "name": "Drill",   "profile": "plain" },
        { "id": "cracker", "name": "Cracker", "profile": "plain" },
        { "id": "burn",    "name": "Burner",  "profile": "plain" }
      ],
      "recipes": [
        { "id": "solar-power",  "name": "Solar",     "time": 1, "machines": ["solar"],   "in": [], "out": [["power", 20]] },
        { "id": "coal-power",   "name": "Coal Gen",  "time": 1, "machines": ["burn"],    "in": [["coal", 1]], "out": [["power", 50]] },
        { "id": "elec-heater",  "name": "Heater",    "time": 1, "machines": ["heater"],  "in": [], "out": [["heat", 10]] },
        { "id": "mine-ore",     "name": "Mine Ore",  "time": 1, "machines": ["miner"],   "in": [], "out": [["ore", 2]] },
        { "id": "eoh-endgame",  "name": "EOH Craft", "time": 1, "machines": ["eoh"],     "in": [], "out": [["endgame", 1]] },
        { "id": "drill-eth",    "name": "Drill Eth", "time": 1, "machines": ["drill"],   "in": [], "out": [["ethylene", 1]] },
        { "id": "crack-eth",    "name": "Crack Eth", "time": 1, "machines": ["cracker"], "in": [["oil", 2]], "out": [["ethylene", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // D1 checks
    EXPECT_TRUE(index.isExtractorRecipe(static_cast<uint32_t>(pkg->recipe_index.at("mine-ore"))));
    EXPECT_TRUE(index.isNaturalRaw("ore"));
    EXPECT_FALSE(index.isExtractorRecipe(static_cast<uint32_t>(pkg->recipe_index.at("eoh-endgame"))));
    EXPECT_FALSE(index.isNaturalRaw("endgame"));
    EXPECT_FALSE(index.isExtractorRecipe(static_cast<uint32_t>(pkg->recipe_index.at("solar-power"))));
    EXPECT_FALSE(index.isExtractorRecipe(static_cast<uint32_t>(pkg->recipe_index.at("elec-heater"))));
    EXPECT_FALSE(index.isNaturalRaw("power"));
    EXPECT_FALSE(index.isNaturalRaw("heat"));

    // Targeting EOH output must run EOH and consume Hydrogen + Helium (never free ResourceSource)
    {
        GeneratorRequest req;
        req.targets.push_back({"endgame", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "eoh-endgame"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "hydrogen"), 100.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "helium"), 50.0, 1e-4);
    }

    // D2: Targeting power builds real power plants (not 0-node passthrough)
    {
        GeneratorRequest req;
        req.targets.push_back({"power", "100", gamedata::RateUnit::PerSecond, 100.0});
        req.include_extractor_nodes = false;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_FALSE(res.active_recipes.empty());
        EXPECT_NE(findActiveRecipe(res, "solar-power"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "power"), 0.0, 1e-9);
    }

    // D2: Targeting heat builds elec-heater + solar-power (not free heat!)
    {
        GeneratorRequest req;
        req.targets.push_back({"heat", "20", gamedata::RateUnit::PerSecond, 20.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "elec-heater"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "solar-power"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "heat"), 0.0, 1e-9);
    }

    // D2: Targeting craftable natural raw (ethylene) with include_extractor_nodes=false crafts it
    {
        GeneratorRequest req;
        req.targets.push_back({"ethylene", "5", gamedata::RateUnit::PerSecond, 5.0});
        req.include_extractor_nodes = false;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "crack-eth"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "oil"), 10.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "ethylene"), 0.0, 1e-9);
    }

    // D10: Targeting natural raw with include_extractor_nodes=true does NOT list target in used_inputs
    {
        GeneratorRequest req;
        req.targets.push_back({"ethylene", "5", gamedata::RateUnit::PerSecond, 5.0});
        req.include_extractor_nodes = true;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "drill-eth"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "ethylene"), 0.0, 1e-9);
    }
}

TEST(ProductionGeneratorTest, MinimizeMachinesPolishAndDuplicateCollapseKeepOptimalMachines) {
    // D3 + D4 regression test:
    // 1) D3: Under MinimizeMachines + AllowWithPenalty, Post-MILP Polish must prioritize costMach
    //    before costByp so an active byproduct-consuming alternate cannot inflate machine counts.
    // 2) D4: At large scale (N > 5000 machines), dynamic MIP gap + parallel duplicate collapse
    //    must keep 1 machine recipe instead of splitting load across 2 identical-speed recipes.
    std::ostringstream oss;
    oss << R"JSON({
      "schema_version": 4,
      "game": { "id": "d3_d4_test", "name": "D3 D4 Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "raw_a",  "name": "Raw A" },
        { "id": "raw_b",  "name": "Raw B" },
        { "id": "byp",    "name": "Byproduct" },
        { "id": "target", "name": "Target" },
        { "id": "huge",   "name": "Huge Output" })JSON";
    for (int i = 0; i < 65; ++i) {
        oss << ",{\"id\":\"pad_" << i << "\",\"name\":\"Pad " << i << "\"}";
    }
    oss << R"JSON(
      ],
      "machines": [{ "id": "m", "name": "M" }],
      "recipes": [
        { "id": "fast_with_byp", "name": "Fast With Byp", "time": 1.0, "machines": ["m"],
          "in": [["raw_a", 1]], "out": [["target", 1], ["byp", 1]] },
        { "id": "slow_byp_eat", "name": "Slow Byp Eater", "time": 50.0, "machines": ["m"],
          "in": [["byp", 1]], "out": [["target", 0.01]] },
        { "id": "huge_a", "name": "Huge A", "time": 1.0, "machines": ["m"],
          "in": [["raw_a", 1]], "out": [["huge", 1]] },
        { "id": "huge_b", "name": "Huge B", "time": 1.0, "machines": ["m"],
          "in": [["raw_b", 1]], "out": [["huge", 1]] })JSON";
    // Add 65 extra candidates (> old 60 cap, <= new 128 cap) competing on target so integer N_k stays active
    for (int i = 0; i < 65; ++i) {
        oss << ",{\"id\":\"alt_" << i << "\",\"name\":\"Alt " << i
            << "\",\"time\":" << (10.0 + i * 0.1)
            << ",\"machines\":[\"m\"],\"in\":[[\"raw_a\",1]],\"out\":[[\"target\",1]]}";
    }
    oss << "]}";

    auto pkg = loadPackageFromJson(oss.str());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // D3 + D4 (>60 candidates): must use fast_with_byp (10 machines), NOT inflate to 500+ via slow_byp_eat
    {
        GeneratorRequest req;
        req.targets.push_back({"target", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_LE(res.total_built_machines, 11.0);
        EXPECT_EQ(findActiveRecipe(res, "slow_byp_eat"), nullptr);
    }

    // D4: Large-scale tie (7500 machines) must use 1 single node, never split across huge_a + huge_b
    {
        GeneratorRequest req;
        req.targets.push_back({"huge", "7500", gamedata::RateUnit::PerSecond, 7500.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.active_recipes.size(), 1u);
        EXPECT_NEAR(res.total_built_machines, 7500.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, IncludeExtractorsAttachesAfterPass3bRecycling) {
    // D10 regression test:
    // main_recipe makes target + byp. Pass 3b recycling consumes byp + water (a natural raw NOT
    // used anywhere in Pass 1 backward cone!) and returns feed. With include_extractor_nodes=true,
    // the water extractor MUST be attached so no raw ResourceSource(water) leaks into the graph.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "d10_pass3b_ext", "name": "D10 Pass3b Extractor Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "feed",   "name": "Feed" },
        { "id": "water",  "name": "Water" },
        { "id": "byp",    "name": "Byproduct" },
        { "id": "target", "name": "Target" }
      ],
      "machines": [
        { "id": "pump", "name": "Pump" },
        { "id": "asm",  "name": "Assembler" }
      ],
      "recipes": [
        { "id": "ext-feed",  "name": "Extract Feed",  "time": 1, "machines": ["pump"], "in": [], "out": [["feed", 1]] },
        { "id": "ext-water", "name": "Extract Water", "time": 1, "machines": ["pump"], "in": [], "out": [["water", 1]] },
        { "id": "make-tgt",  "name": "Make Target",   "time": 1, "machines": ["asm"],
          "in": [["feed", 10]], "out": [["target", 1], ["byp", 1]] },
        { "id": "recycle-byp", "name": "Recycle Byp", "time": 1, "machines": ["asm"],
          "in": [["byp", 1], ["water", 0.5]], "out": [["feed", 8]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"target", "1", gamedata::RateUnit::PerSecond, 1.0});
    req.include_extractor_nodes = true;
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    EXPECT_NE(findActiveRecipe(res, "recycle-byp"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "ext-water"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "ext-feed"), nullptr);

    // No raw ResourceSource nodes should exist since both feed and water have extractors
    for (const Node& node : res.preview_graph->getNodes()) {
        EXPECT_NE(node.kind, NodeKind::ResourceSource)
            << "Unexpected ResourceSource node leaked when include_extractor_nodes=true";
    }
}

TEST(ProductionGeneratorTest, ScaleInvariantByproductTradeoffAndZeroDustDisposal) {
    // D11 regression test:
    // Multi-target scaling (100/s main + 1/s side) must preserve the same byproduct-vs-node
    // simplification decision as 1/s alone, instead of over-weighting byproducts by ~10x.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "d11_scale_test", "name": "D11 Scale Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "slag",  "name": "Slag" },
        { "id": "m1",    "name": "M1" },
        { "id": "m2",    "name": "M2" },
        { "id": "m3",    "name": "M3" },
        { "id": "side",  "name": "Side" },
        { "id": "main",  "name": "Main" }
      ],
      "machines": [{ "id": "asm", "name": "Assembler" }],
      "recipes": [
        { "id": "make_main", "name": "Make Main", "time": 1, "machines": ["asm"],
          "in": [["ore", 1]], "out": [["main", 1]] },
        { "id": "side_simple", "name": "Side Simple", "time": 2, "machines": ["asm"],
          "in": [["ore", 102]], "out": [["side", 1], ["slag", 0.2]] },
        { "id": "side_c1", "name": "C1", "time": 0.5, "machines": ["asm"], "in": [["ore", 100]], "out": [["m1", 1]] },
        { "id": "side_c2", "name": "C2", "time": 0.5, "machines": ["asm"], "in": [["m1", 1]], "out": [["m2", 1]] },
        { "id": "side_c3", "name": "C3", "time": 0.5, "machines": ["asm"], "in": [["m2", 1]], "out": [["m3", 1]] },
        { "id": "side_c4", "name": "C4", "time": 0.5, "machines": ["asm"], "in": [["m3", 1]], "out": [["side", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.targets.push_back({"main", "100", gamedata::RateUnit::PerSecond, 100.0});
    req.targets.push_back({"side", "1", gamedata::RateUnit::PerSecond, 1.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    req.simplicity_tolerance = 0.05;
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NE(findActiveRecipe(res, "side_simple"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "side_c1"), nullptr);
}

TEST(ProductionGeneratorTest, BalancedObjectiveRejectsZeroRawMachineExploitsAndKeepsEcoAlternates) {
    // PR 2 regression test:
    // - Balanced is the default objective on GeneratorRequest.
    // - Rejects massive slow zero-raw exploits (100 machines, 0 raw) in favor of normal
    //   raw-consuming production (1 machine, 10 raw).
    // - Still chooses genuinely economical raw-saving alternates (50% raw savings at 2x machines)
    //   over wasteful fast recipes (10 raw, 1 machine).
    // - Trade-off decision is strictly invariant to target rate scaling (1/s vs 1000/s).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "balanced_obj_test", "name": "Balanced Objective Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "seed",  "name": "Seed" },
        { "id": "goods", "name": "Goods" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner" },
        { "id": "asm",   "name": "Assembler" },
        { "id": "farm",  "name": "Slow Farm" }
      ],
      "recipes": [
        { "id": "ext_ore",    "name": "Mine Ore",       "time": 1.0,   "machines": ["miner"], "in": [], "out": [["ore", 10]] },
        { "id": "fast_waste", "name": "Fast Wasteful",  "time": 1.0,   "machines": ["asm"],   "in": [["ore", 10]], "out": [["goods", 1]] },
        { "id": "eco_good",   "name": "Eco Alternate",  "time": 2.0,   "machines": ["asm"],   "in": [["ore", 5]],  "out": [["goods", 1]] },
        { "id": "zero_raw_a", "name": "Zero-Raw Seed",  "time": 50.0,  "machines": ["farm"],  "in": [["seed", 1]], "out": [["seed", 2]] },
        { "id": "zero_raw_b", "name": "Zero-Raw Goods", "time": 100.0, "machines": ["farm"],  "in": [["seed", 1]], "out": [["goods", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Default objective is Balanced
    GeneratorRequest defaultReq;
    EXPECT_EQ(defaultReq.objective, GeneratorObjectiveKind::Balanced);

    // 1. Pure MinimizeRawInputs falls for the 150-machine zero-raw farm exploit
    {
        GeneratorRequest req;
        req.targets.push_back({"goods", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "zero_raw_b"), nullptr);
    }

    // 2. Balanced (default) rejects the 150-machine zero-raw exploit AND picks eco_good over fast_waste
    for (double rate : {1.0, 1000.0}) {
        GeneratorRequest req;
        req.targets.push_back({"goods", "", gamedata::RateUnit::PerSecond, rate});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "eco_good"), nullptr) << "rate=" << rate;
        EXPECT_EQ(findActiveRecipe(res, "zero_raw_b"), nullptr) << "rate=" << rate;
        EXPECT_EQ(findActiveRecipe(res, "fast_waste"), nullptr) << "rate=" << rate;
        EXPECT_NEAR(findUsedInputRate(res, "ore"), 5.0 * rate, 1e-4 * rate);
    }
}

TEST(ProductionGeneratorTest, StrictModePrunesDisconnectedZeroInputLoopsAndPreservesSelfPoweredChains) {
    // PR 2 Strict-mode zero-input loop guard test:
    // - Disconnected 2-recipe perpetual-motion island (mana <-> coal -> eu) is pruned in Strict mode.
    // - Zero-input freebie generator (solar-panel -> eu) is pruned in Strict mode.
    // - Conditional-default extra_port crop loop (fertilia + water -> fertilia -> water) is pruned
    //   when water is not listed.
    // - Legitimate self-powered chain bootstrapped from listed feedstock (oil-berry + eu_in -> oil
    //   + eu_in -> fuel -> eu) succeeds cleanly with net positive EU.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "strict_loop_guard", "name": "Strict Loop Guard Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",   "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L",  "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU", "display_scale": 1, "rate_invariant": true }
      },
      "option_sets": {
        "hydration": {
          "options": [
            { "key": "water", "label": "Water" },
            { "key": "none",  "label": "None" }
          ]
        }
      },
      "parameters": {
        "cm_hydration": { "type": "enum", "option_set": "hydration", "default": "water" }
      },
      "profiles": {
        "plain": { "craft_time": "recipe.time" },
        "elec": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "eu_in", "dir": "in", "resource": "eu", "amount": "10.0 * craft_time" }
          ]
        },
        "crop_mgr": {
          "craft_time": "recipe.time",
          "params": ["cm_hydration"],
          "extra_ports": [
            { "id": "cm_water", "dir": "in", "resource": "water", "amount": "5.0",
              "enabled": "param.cm_hydration == 'water'" }
          ]
        }
      },
      "resources": [
        { "id": "oil_berry", "name": "Oil Berry", "kind": "item" },
        { "id": "oil",       "name": "Oil",       "kind": "fluid" },
        { "id": "fuel",      "name": "Fuel",      "kind": "fluid" },
        { "id": "eu",        "name": "EU",        "kind": "power" },
        { "id": "water",     "name": "Water",     "kind": "fluid" },
        { "id": "fertilia",  "name": "Fertilia",  "kind": "item" },
        { "id": "mana",      "name": "Mana",      "kind": "fluid" },
        { "id": "mcoal",     "name": "Magic Coal","kind": "item" }
      ],
      "machines": [
        { "id": "solar",   "name": "Solar",     "profile": "plain" },
        { "id": "gen",     "name": "Generator", "profile": "plain" },
        { "id": "elec_m",  "name": "Electric",  "profile": "elec" },
        { "id": "crop_m",  "name": "Crop Mgr",  "profile": "crop_mgr" },
        { "id": "magic_m", "name": "Magic",     "profile": "plain" }
      ],
      "recipes": [
        { "id": "solar_eu",     "name": "Solar EU",       "time": 1, "machines": ["solar"],   "in": [], "out": [["eu", 100]] },
        { "id": "mana_to_coal", "name": "Mana Conjure",   "time": 1, "machines": ["magic_m"], "in": [["mana", 1]], "out": [["mcoal", 2]] },
        { "id": "coal_to_mana", "name": "Coal Burn Mana", "time": 1, "machines": ["magic_m"], "in": [["mcoal", 1]], "out": [["mana", 2], ["eu", 100]] },
        { "id": "grow_fert",    "name": "Grow Fertilia",  "time": 1, "machines": ["crop_m"],  "in": [], "out": [["fertilia", 2]] },
        { "id": "fert_water",   "name": "Fert to Water",  "time": 1, "machines": ["magic_m"], "in": [["fertilia", 1]], "out": [["water", 10], ["eu", 100]] },
        { "id": "berry_to_oil", "name": "Extract Oil",    "time": 1, "machines": ["elec_m"],  "in": [["oil_berry", 1]], "out": [["oil", 10]] },
        { "id": "oil_to_fuel",  "name": "Distill Fuel",   "time": 1, "machines": ["elec_m"],  "in": [["oil", 10]], "out": [["fuel", 10]] },
        { "id": "burn_fuel",    "name": "Burn Fuel",      "time": 1, "machines": ["gen"],     "in": [["fuel", 10]], "out": [["eu", 200]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. Strict mode with only oil_berry listed: prunes solar, mana<->coal, and fertilia<->water;
    //    synthesizes self-powered oil_berry -> oil -> fuel -> eu!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"oil_berry", true, true});
        req.targets.push_back({"eu", "180", gamedata::RateUnit::PerSecond, 180.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);

        EXPECT_GE(res.stats.strict_pruned_recipes, 5u);
        EXPECT_NE(findActiveRecipe(res, "berry_to_oil"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "oil_to_fuel"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "burn_fuel"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "solar_eu"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "mana_to_coal"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "grow_fert"), nullptr);
        // 1 craft/s of berry_to_oil (10 EU) + oil_to_fuel (10 EU) + 180 EU target = 200 EU from 1 oil_berry/s
        EXPECT_NEAR(findUsedInputRate(res, "oil_berry"), 1.0, 1e-4);
    }

    // 2. Strict mode with NO listed inputs: cannot conjure EU from solar or zero-input loops
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.targets.push_back({"eu", "100", gamedata::RateUnit::PerSecond, 100.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_GE(res.stats.strict_pruned_recipes, 5u);
    }
}

TEST(ProductionGeneratorTest, StratifiedHubConePreservesDiverseFamiliesMultiOutAndDeeperYield) {
    // PR 3 Part 1: Verify stratified hub selection in largeConeMode prevents a single
    // machine family of shallow wasteful recipes from crowding out multi-output routes
    // (e.g. Distillation Tower) and deeper high-yield industrial chains (dist = myD + 1).
    nlohmann::json j = {
        {"schema_version", 4},
        {"game", {{"id", "stratified_hub_test"}, {"name", "Stratified Hub Test"}}},
        {"units", {{"recipe_time", "s"}, {"default_rate", "s"}}},
        {"resources", nlohmann::json::array({
            {{"id", "raw_oil"}, {"name", "Raw Oil"}},
            {{"id", "cracked_inter"}, {"name", "Cracked Intermediate"}},
            {{"id", "hub_mat"}, {"name", "Hub Material"}},
            {{"id", "coprod"}, {"name", "Co-Product"}},
            {{"id", "final_prod"}, {"name", "Final Product"}}
        })},
        {"machines", nlohmann::json::array({
            {{"id", "oil_rig"}, {"name", "Oil Rig"}},
            {{"id", "fam_junk"}, {"name", "Junk Mill"}},
            {{"id", "fam_distill"}, {"name", "Distillation Tower"}},
            {{"id", "fam_chem"}, {"name", "Chemical Plant"}},
            {{"id", "fam_asm"}, {"name", "Assembler"}}
        })},
        {"recipes", nlohmann::json::array()}
    };

    auto& recs = j["recipes"];
    auto onePort = [](const std::string& r, double amt) {
        return nlohmann::json::array({nlohmann::json::array({r, amt})});
    };
    // Extractor makes raw_oil extractable
    recs.push_back({
        {"id", "ext_oil"}, {"name", "Pump Oil"}, {"time", 1.0},
        {"machines", {"oil_rig"}}, {"in", nlohmann::json::array()}, {"out", onePort("raw_oil", 10.0)}
    });

    // 45 shallow dist=1 single-output wasteful recipes in fam_junk with lowest rIdx
    for (int i = 0; i < 45; ++i) {
        const std::string rid = "a_junk_hub_" + std::to_string(i);
        recs.push_back({
            {"id", rid}, {"name", "Junk Hub " + std::to_string(i)}, {"time", 1.0},
            {"machines", {"fam_junk"}},
            {"in", onePort("raw_oil", 50.0 + i)},
            {"out", onePort("hub_mat", 1.0)}
        });
    }

    // 2600 dummy downstream recipes producing final_prod via a chain that pushes unconstrained
    // backward BFS past kUnconstrainedConeThreshold (2500) so largeConeMode activates.
    for (int i = 0; i < 2600; ++i) {
        const std::string dRes = "dummy_res_" + std::to_string(i);
        j["resources"].push_back({{"id", dRes}, {"name", dRes}});
        recs.push_back({
            {"id", "dummy_chain_" + std::to_string(i)},
            {"name", "Dummy Chain " + std::to_string(i)},
            {"time", 10.0},
            {"machines", {"fam_junk"}},
            {"in", nlohmann::json::array({nlohmann::json::array({"raw_oil", 100.0}), nlohmann::json::array({dRes, 1.0})})},
            {"out", onePort("final_prod", 1.0)}
        });
    }

    // High-rIdx multi-output distillation route (4 raw -> 1 hub_mat + 1 coprod)
    recs.push_back({
        {"id", "z_distill_hub"}, {"name", "Distill Hub"}, {"time", 1.0},
        {"machines", {"fam_distill"}},
        {"in", onePort("raw_oil", 4.0)},
        {"out", nlohmann::json::array({nlohmann::json::array({"hub_mat", 1.0}), nlohmann::json::array({"coprod", 1.0})})}
    });

    // High-rIdx deeper 2-step high-yield industrial chain (dist=2 > myD=1 for hub_mat):
    // 1 raw_oil -> 1 cracked_inter -> 1 hub_mat (50x better raw yield than fam_junk!)
    recs.push_back({
        {"id", "z_crack_oil"}, {"name", "Crack Oil"}, {"time", 1.0},
        {"machines", {"fam_chem"}},
        {"in", onePort("raw_oil", 1.0)},
        {"out", onePort("cracked_inter", 1.0)}
    });
    recs.push_back({
        {"id", "z_chem_hub"}, {"name", "Synth Hub"}, {"time", 1.0},
        {"machines", {"fam_chem"}},
        {"in", onePort("cracked_inter", 1.0)},
        {"out", onePort("hub_mat", 1.0)}
    });

    // Final assembly: 1 hub_mat -> 1 final_prod
    recs.push_back({
        {"id", "z_make_final"}, {"name", "Make Final"}, {"time", 1.0},
        {"machines", {"fam_asm"}},
        {"in", onePort("hub_mat", 1.0)},
        {"out", onePort("final_prod", 1.0)}
    });

    auto pkg = loadPackageFromJson(j.dump());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. Default Balanced/Raw discovers the deeper 2-step z_chem_hub route despite 45 shallow fam_junk recipes
    {
        GeneratorRequest req;
        req.targets.push_back({"final_prod", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.capture_cone_trace = true;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_TRUE(res.stats.large_cone_mode);
        ASSERT_TRUE(res.cone_trace.has_value());
        EXPECT_GT(res.cone_trace->stratified_hub_resources, 0u);
        EXPECT_NE(findActiveRecipe(res, "z_chem_hub"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "z_crack_oil"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "raw_oil"), 1.0, 1e-4);
    }

    // 2. Blacklisting fam_chem falls back to the multi-output fam_distill route (4 raw, not 50 raw)
    {
        GeneratorRequest req;
        req.targets.push_back({"final_prod", "1", gamedata::RateUnit::PerSecond, 1.0});
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "fam_chem", "Chemical Plant");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_TRUE(res.stats.large_cone_mode);
        EXPECT_NE(findActiveRecipe(res, "z_distill_hub"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "raw_oil"), 4.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, ParetoAutoTierEnumExpansionRespectsTierCapUnlocksByproductsAndRightSizes) {
    // PR 3 Part 2: Verifies pack-generic Pareto (Auto) tier-aware enum expansion:
    // - Auto-detects no-default progression-tier enums (voltage_tier, multi_tier) while leaving
    //   explicit-default enums (quality) at pack default unless explicitly opted into (Auto).
    // - Enforces active global progression cap (max_unlocked_tier).
    // - Keeps (speed, power) Pareto tradeoff so MinimizeMetric(power) chooses LV while
    //   Balanced/MinimizeMachines overclocks heavy bottlenecks up to the unlocked cap.
    // - Automatically unlocks tier-gated byproducts (Macerator HV slot) when needed.
    // - Right-sizes <1 built machines back to the lowest fitting tier without dropping byproducts.
    // - Handles proportional multiblock parallel scaling and power_mode=resource EU tradeoffs.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "pareto_enum_test", "name": "Pareto Enum Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",   "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU", "display_scale": 1, "rate_invariant": true }
      },
      "attributes": {
        "machine": {
          "min_tier": { "type": "number", "default": 1 },
          "max_tier": { "type": "number", "default": 5 },
          "tier_gate_out": { "type": "bool", "default": false },
          "parallel_per_tier": { "type": "number", "default": 0 }
        },
        "recipe": {
          "min_tier": { "type": "number", "default": 1 },
          "eut": { "type": "number", "default": 32 }
        },
        "port": {
          "min_tier": { "type": "number", "default": 0 }
        }
      },
      "option_sets": {
        "tier_cap_set": {
          "attrs": { "t": { "type": "number", "default": 99 } },
          "options": [
            { "key": "all", "label": "All", "attrs": { "t": 99 } },
            { "key": "lv",  "label": "LV",  "attrs": { "t": 1 } },
            { "key": "mv",  "label": "MV",  "attrs": { "t": 2 } },
            { "key": "hv",  "label": "HV",  "attrs": { "t": 3 } },
            { "key": "ev",  "label": "EV",  "attrs": { "t": 4 } },
            { "key": "iv",  "label": "IV",  "attrs": { "t": 5 } }
          ]
        },
        "gt_tiers": {
          "attrs": {
            "t": { "type": "number", "default": 1 },
            "v": { "type": "number", "default": 32 }
          },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1, "v": 32 } },
            { "key": "mv", "label": "MV", "attrs": { "t": 2, "v": 128 } },
            { "key": "hv", "label": "HV", "attrs": { "t": 3, "v": 512 } },
            { "key": "ev", "label": "EV", "attrs": { "t": 4, "v": 2048 } },
            { "key": "iv", "label": "IV", "attrs": { "t": 5, "v": 8192 } }
          ]
        },
        "qualities": {
          "attrs": { "spd": { "type": "number", "default": 1.0 } },
          "options": [
            { "key": "normal", "label": "Normal", "attrs": { "spd": 1.0 } },
            { "key": "epic",   "label": "Epic",   "attrs": { "spd": 2.0 } }
          ]
        },
        "power_modes": {
          "options": [
            { "key": "metric",   "label": "Metric" },
            { "key": "resource", "label": "Resource" }
          ]
        }
      },
      "globals": {
        "max_unlocked_tier": {
          "type": "enum",
          "option_set": "tier_cap_set",
          "default": "hv"
        },
        "power_mode": {
          "type": "enum",
          "option_set": "power_modes",
          "default": "metric"
        }
      },
      "parameters": {
        "voltage_tier": {
          "label": "Voltage Tier",
          "type": "enum",
          "option_set": "gt_tiers",
          "allowed_if": "option.t >= machine.min_tier && option.t <= machine.max_tier && option.v >= recipe.eut"
        },
        "quality": {
          "label": "Quality",
          "type": "enum",
          "option_set": "qualities",
          "default": "normal"
        }
      },
      "metrics": {
        "power": {
          "label": "Power",
          "unit": "EU/t",
          "display": ["tooltip", "totals"],
          "aggregate": "sum"
        }
      },
      "profiles": {
        "gt_single": {
          "visible_if": "machine.min_tier <= global.max_unlocked_tier.t",
          "recipe_visible_if": "recipe.min_tier <= global.max_unlocked_tier.t",
          "params": ["voltage_tier", "quality"],
          "let": {
            "oc": "max(0, param.voltage_tier.t - recipe.min_tier)",
            "eu_use": "recipe.eut * (4 ^ oc)",
            "p": "if(machine.parallel_per_tier > 0, machine.parallel_per_tier * param.voltage_tier.t, 1)"
          },
          "craft_time": "recipe.time / ((2 ^ oc) * param.quality.spd)",
          "input_amount": "port.amount * p",
          "output_amount": "port.amount * p",
          "output_enabled": "!machine.tier_gate_out || port.min_tier <= param.voltage_tier.t",
          "extra_ports": [
            {
              "id": "eu_in", "dir": "in", "resource": "eu",
              "amount": "eu_use * craft_time",
              "enabled": "global.power_mode == 'resource'"
            }
          ],
          "metrics": {
            "power": {
              "enabled": "global.power_mode == 'metric'",
              "per_machine": "eu_use"
            }
          }
        },
        "gen_prof": {
          "craft_time": "recipe.time"
        }
      },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "fuel",  "name": "Fuel" },
        { "id": "dust",  "name": "Dust" },
        { "id": "rare",  "name": "Rare Byproduct" },
        { "id": "ingot", "name": "Ingot" },
        { "id": "eu",    "name": "EU", "kind": "power" }
      ],
      "machines": [
        { "id": "macerator", "name": "Macerator", "profile": "gt_single",
          "attrs": { "min_tier": 1, "max_tier": 5, "tier_gate_out": true } },
        { "id": "smelter", "name": "Smelter", "profile": "gt_single",
          "attrs": { "min_tier": 1, "max_tier": 5 } },
        { "id": "multi_smelter", "name": "Multi Smelter", "profile": "gt_single",
          "attrs": { "min_tier": 1, "max_tier": 5, "parallel_per_tier": 2 } },
        { "id": "power_gen", "name": "Power Gen", "profile": "gen_prof" }
      ],
      "recipes": [
        {
          "id": "macerate_ore", "name": "Macerate Ore", "time": 4.0,
          "machines": ["macerator"],
          "attrs": { "min_tier": 1, "eut": 32 },
          "in": [["ore", 1]],
          "out": [
            { "res": "dust", "amount": 2, "attrs": { "min_tier": 0 } },
            { "res": "rare", "amount": 1, "attrs": { "min_tier": 3 } }
          ]
        },
        {
          "id": "smelt_dust", "name": "Smelt Dust", "time": 4.0,
          "machines": ["smelter"],
          "attrs": { "min_tier": 1, "eut": 32 },
          "in": [["dust", 1]],
          "out": [["ingot", 1]]
        },
        {
          "id": "multi_smelt_ore", "name": "Multi Smelt", "time": 8.0,
          "machines": ["multi_smelter"],
          "attrs": { "min_tier": 1, "eut": 32 },
          "in": [["ore", 2]],
          "out": [["ingot", 2]]
        },
        {
          "id": "burn_fuel", "name": "Burn Fuel", "time": 1.0,
          "machines": ["power_gen"],
          "in": [["fuel", 1]],
          "out": [["eu", 1000]]
        }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto hvGlobals = gamedata::resolveProjectGlobals(*pkg); // default max_unlocked_tier=hv
    const auto hvIndex = CatalogIncidenceIndex::build(*pkg, hvGlobals);

    // 1. Pack auto-tier detection: voltage_tier = true, quality = false (explicit default)
    ASSERT_NE(pkg->findParameter("voltage_tier"), nullptr);
    ASSERT_NE(pkg->findParameter("quality"), nullptr);
    EXPECT_TRUE(isPackAutoTierEnumParam(*pkg, *pkg->findParameter("voltage_tier"), hvGlobals));
    EXPECT_FALSE(isPackAutoTierEnumParam(*pkg, *pkg->findParameter("quality"), hvGlobals));

    auto getNodeParamStr = [](const GeneratorResult& r, std::string_view recId, std::string_view paramId) -> std::string {
        const auto* ar = findActiveRecipe(r, recId);
        if (!ar || !r.preview_graph) return {};
        const Node* n = r.preview_graph->getNode(ar->graph_node_id);
        if (!n) return {};
        auto it = n->params.find(std::string(paramId));
        return (it != n->params.end() && it->second.isString()) ? it->second.asString() : std::string{};
    };

    // 2. Heavy demand under MinimizeMachines with max_unlocked_tier=hv:
    //    picks voltage_tier=hv (never ev/iv!) and keeps quality=normal (explicit default).
    {
        GeneratorRequest req;
        req.targets.push_back({"ingot", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "multi_smelter");
        const auto res = ProductionGenerator::generate(pkg, req, hvIndex, hvGlobals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "voltage_tier"), "hv");
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "quality"), "normal");
        // At HV (2 OCs => 4x speed, craft_time=1s), 10 ingots/s needs 10 smelters (vs 40 at LV)
        const auto* sm = findActiveRecipe(res, "smelt_dust");
        ASSERT_NE(sm, nullptr);
        EXPECT_NEAR(sm->machine_count, 10.0, 1e-4);
    }

    // 3. MinimizeMetric(power) chooses voltage_tier=lv (lowest power/craft!)
    {
        GeneratorRequest req;
        req.targets.push_back({"ingot", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeMetric;
        req.objective_metric_id = "power";
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "multi_smelter");
        const auto res = ProductionGenerator::generate(pkg, req, hvIndex, hvGlobals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "voltage_tier"), "lv");
        EXPECT_GT(res.stats.enum_expanded_candidates, 0u);
    }

    // 4. Tier-gated byproduct (rare, min_tier=3):
    //    - Unlocked automatically at HV under max_unlocked_tier=hv (even at light rate 0.1/s,
    //      Right-Sizing MUST NOT downgrade below HV because LV/MV drop the rare output!)
    {
        GeneratorRequest req;
        req.targets.push_back({"rare", "0.1", gamedata::RateUnit::PerSecond, 0.1});
        const auto res = ProductionGenerator::generate(pkg, req, hvIndex, hvGlobals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "macerate_ore", "voltage_tier"), "hv");
    }
    //    - With max_unlocked_tier=mv (t=2), rare is infeasible (tier cap blocks HV!)
    {
        std::unordered_map<std::string, gamedata::ParamValue> mvStored = {
            {"max_unlocked_tier", gamedata::ParamValue::string("mv")}
        };
        const auto mvGlobals = gamedata::resolveProjectGlobals(*pkg, mvStored);
        const auto mvIndex = CatalogIncidenceIndex::build(*pkg, mvGlobals);
        GeneratorRequest req;
        req.targets.push_back({"rare", "0.1", gamedata::RateUnit::PerSecond, 0.1});
        const auto res = ProductionGenerator::generate(pkg, req, mvIndex, mvGlobals, {}, &mvStored);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 5. Stage 3c Right-Sizing on <1 built machine:
    //    Light demand on smelt_dust (0.2/s ingot -> 0.8 LV smelters vs 0.2 HV smelters,
    //    identical stoichiometry across tiers) downsizes back to LV (0.8 eff, 1 built, lowest power)!
    {
        GeneratorRequest req;
        req.targets.push_back({"ingot", "0.2", gamedata::RateUnit::PerSecond, 0.2});
        req.inputs.push_back({"dust", true, true});
        req.objective = GeneratorObjectiveKind::Balanced;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "multi_smelter");
        const auto res = ProductionGenerator::generate(pkg, req, hvIndex, hvGlobals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "voltage_tier"), "lv");
        const auto* sm = findActiveRecipe(res, "smelt_dust");
        ASSERT_NE(sm, nullptr);
        EXPECT_NEAR(sm->machine_count, 0.8, 1e-4);
    }

    // 6. Explicit (Auto) opt-in on quality upgrades to epic; fixed_default_enum_params pins voltage_tier to lv
    {
        GeneratorRequest req;
        req.targets.push_back({"ingot", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeMachines;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "multi_smelter");
        req.auto_enum_params.insert("quality");
        req.fixed_default_enum_params.insert("voltage_tier");
        const auto res = ProductionGenerator::generate(pkg, req, hvIndex, hvGlobals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "voltage_tier"), "lv");
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "quality"), "epic");
        // LV (4s) / epic (2x) = 2s => 20 machines for 10/s
        const auto* sm = findActiveRecipe(res, "smelt_dust");
        ASSERT_NE(sm, nullptr);
        EXPECT_NEAR(sm->machine_count, 20.0, 1e-4);
    }

    // 7. power_mode=resource: LV consumes 1x EU/craft while HV consumes 4x EU/craft ->
    //    MinimizeRawInputs prefers LV to minimize fuel consumption!
    {
        std::unordered_map<std::string, gamedata::ParamValue> resPwrStored = {
            {"max_unlocked_tier", gamedata::ParamValue::string("hv")},
            {"power_mode", gamedata::ParamValue::string("resource")}
        };
        const auto resPwrGlobals = gamedata::resolveProjectGlobals(*pkg, resPwrStored);
        const auto resPwrIndex = CatalogIncidenceIndex::build(*pkg, resPwrGlobals);
        GeneratorRequest req;
        req.targets.push_back({"ingot", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "multi_smelter");
        const auto res = ProductionGenerator::generate(pkg, req, resPwrIndex, resPwrGlobals, {}, &resPwrStored);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(getNodeParamStr(res, "smelt_dust", "voltage_tier"), "lv");
    }
}

TEST(ProductionGeneratorTest, ExplicitRawResourceFlagOverridesAutoClassificationAndOrphanGuard) {
    // Tests optional GameData v4 resource "raw": true | false:
    //  - `water` has "raw": true, a crafting route (`melt_ice: ice -> water`), and a gated
    //    `hv_water_drill` extractor. Even when `hv_water_drill` is blacklisted, `water` stays
    //    a legitimate natural raw with zero orphan penalty.
    //  - `steam_via_water` vs `steam_via_oil` verifies `water` ("raw": true) competes fairly
    //    with extractor-backed `oil` (no 500x kNonExtractableRawPenalty or Stage 0 orphan block).
    //  - `orphan_can` (raw omitted, 0 producers/extractors) still triggers orphan guard.
    //  - `quest_relic` ("raw": false, 0 producers) is NEVER auto-supplied under auto_raw_inputs.
    //  - `gated_ore` ("raw": false, has extractor) is also excluded from natural raws.
    const std::string json = R"JSON({
      "schema_version": 4,
      "game": { "id": "explicit_raw_flag_gen", "name": "Explicit Raw Flag Gen" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "oil",         "name": "Oil" },
        { "id": "ice",         "name": "Ice" },
        { "id": "water",       "name": "Water",       "raw": true },
        { "id": "steam",       "name": "Steam" },
        { "id": "orphan_can",  "name": "Orphan Can" },
        { "id": "quest_relic", "name": "Quest Relic", "raw": false },
        { "id": "relic_gear",  "name": "Relic Gear" },
        { "id": "gated_ore",   "name": "Gated Ore",   "raw": false }
      ],
      "machines": [
        { "id": "oil_pump",      "name": "Oil Pump" },
        { "id": "hv_water_drill","name": "HV Water Drill" },
        { "id": "ore_miner",     "name": "Ore Miner" },
        { "id": "boiler",        "name": "Boiler" },
        { "id": "melter",        "name": "Melter" },
        { "id": "assembler",     "name": "Assembler" }
      ],
      "recipes": [
        { "id": "pump_oil",   "name": "Pump Oil",   "time": 1.0, "machines": ["oil_pump"],       "in": [],                    "out": [["oil", 10.0]] },
        { "id": "mine_ice",   "name": "Mine Ice",   "time": 1.0, "machines": ["oil_pump"],       "in": [],                    "out": [["ice", 10.0]] },
        { "id": "drill_water","name": "Drill Water","time": 1.0, "machines": ["hv_water_drill"], "in": [],                    "out": [["water", 10.0]] },
        { "id": "mine_gated", "name": "Mine Gated", "time": 1.0, "machines": ["ore_miner"],      "in": [],                    "out": [["gated_ore", 1.0]] },
        { "id": "melt_ice",   "name": "Melt Ice",   "time": 1.0, "machines": ["melter"],         "in": [["ice", 2.0]],        "out": [["water", 1.0]] },
        { "id": "boil_water", "name": "Boil Water", "time": 1.0, "machines": ["boiler"],         "in": [["water", 1.0]],      "out": [["steam", 1.0]] },
        { "id": "burn_oil",   "name": "Burn Oil",   "time": 1.0, "machines": ["boiler"],         "in": [["oil", 4.0]],        "out": [["steam", 1.0]] },
        { "id": "orphan_boil","name": "Orphan Boil","time": 0.5, "machines": ["boiler"],         "in": [["orphan_can", 0.5]], "out": [["steam", 1.0]] },
        { "id": "craft_relic","name": "Craft Relic","time": 1.0, "machines": ["assembler"],      "in": [["quest_relic", 1.0]],"out": [["relic_gear", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(json);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    ASSERT_TRUE(index.packHasExtractors());
    EXPECT_TRUE(index.isNaturalRaw("water"));
    EXPECT_TRUE(index.isExplicitRaw("water"));
    EXPECT_TRUE(index.isNaturalRaw("oil"));
    EXPECT_FALSE(index.isExplicitRaw("oil"));
    EXPECT_TRUE(index.isNaturalRaw("orphan_can"));
    EXPECT_FALSE(index.isExplicitRaw("orphan_can"));
    EXPECT_FALSE(index.isNaturalRaw("quest_relic"));
    EXPECT_FALSE(index.isExplicitRaw("quest_relic"));
    EXPECT_FALSE(index.isNaturalRaw("gated_ore"));
    EXPECT_FALSE(index.isExplicitRaw("gated_ore"));

    // 1. Even with hv_water_drill blacklisted, water ("raw": true) stays available as auto-raw
    //    with normal cost (beats 4x oil AND avoids orphan_can) across Balanced & MinimizeNodes!
    for (auto obj : {GeneratorObjectiveKind::Balanced,
                     GeneratorObjectiveKind::MinimizeRawInputs,
                     GeneratorObjectiveKind::MinimizeNodes}) {
        GeneratorRequest req;
        req.targets.push_back({"steam", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = obj;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "hv_water_drill", "HV Water Drill");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "boil_water"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "melt_ice"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "orphan_boil"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "water"), 10.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "oil"), 0.0, 1e-6);
        EXPECT_NEAR(findUsedInputRate(res, "orphan_can"), 0.0, 1e-6);
    }

    // 2. Disabling water input (limit 0) falls back cleanly to crafting water from ice or oil
    {
        GeneratorRequest req;
        req.targets.push_back({"steam", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
        addBlacklistEntry(req, GeneratorBlacklistKind::Machine, "hv_water_drill", "HV Water Drill");
        addBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, "water", "Water");
        addBlacklistEntry(req, GeneratorBlacklistKind::Recipe, "burn_oil", "Burn Oil");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "water"), 0.0, 1e-6);
        EXPECT_NE(findActiveRecipe(res, "melt_ice"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "ice"), 20.0, 1e-4);
    }

    // 3. Strict mode (auto_raw_inputs = false) does NOT auto-supply "raw": true water
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.targets.push_back({"steam", "10", gamedata::RateUnit::PerSecond, 10.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 4. "raw": false prevents zero-producer quest_relic from becoming a free auto-raw input
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"relic_gear", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 5. Explicitly supplying quest_relic ("raw": false) in req.inputs makes relic_gear feasible!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"relic_gear", "2", gamedata::RateUnit::PerSecond, 2.0});
        req.inputs.push_back({"quest_relic", true, true, {}, gamedata::RateUnit::PerSecond, 0.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "craft_relic"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "quest_relic"), 2.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, ActiveByproductMultiHopRecyclingClosureUnderLargeCone) {
    // Regression test for GTNH Platline-style multi-hop byproduct recycling:
    // - Triggers largeConeMode (> 2,500 recipes) and adds > 200 unrelated 1-hop recycling noise
    //   recipes so pre-LP Pass 3b cannot hold everything by itself.
    // - Main process turns 10 feed -> 2 product + 8 salt_byp, where feed is an unlimited
    //   user-supplied intermediate (non-raw).
    // - A 3-hop recovery loop (salt_byp -> mid1 (0.95x) -> mid2 -> feed) reduces net feed
    //   consumption from 10.0/s down to 2.4/s (10 - 8 * 0.95 = 2.4).
    // - Verifies Post-LP Active-Byproduct Multi-Hop Recycling Enrichment discovers the 3-hop chain
    //   and both default Balanced and MinimizeRawInputs adopt it with WYSIWYG parity.
    auto port = [](const std::string& r, double amt) {
        return nlohmann::json::array({r, amt});
    };
    auto ports1 = [&](const std::string& r, double amt) {
        return nlohmann::json::array({port(r, amt)});
    };
    nlohmann::json j = {
        {"schema_version", 4},
        {"game", {{"id", "multihop_recycle_test"}, {"name", "Multi-Hop Recycling Test"}}},
        {"units", {{"recipe_time", "s"}, {"default_rate", "s"}}},
        {"resources", nlohmann::json::array({
            {{"id", "raw_base"},   {"name", "Raw Base"}},
            {{"id", "feed"},       {"name", "Metallic Powder"}},
            {{"id", "product"},    {"name", "Final Ingot"}},
            {{"id", "salt_byp"},   {"name", "Salt Byproduct"}},
            {{"id", "mid1"},       {"name", "Refined Salt"}},
            {{"id", "mid2"},       {"name", "Roasted Salt"}},
            {{"id", "noise_hub"},  {"name", "Noise Hub"}},
            {{"id", "noise_byp"},  {"name", "Noise Byproduct"}}
        })},
        {"machines", nlohmann::json::array({
            {{"id", "miner"},   {"name", "Miner"}},
            {{"id", "reactor"}, {"name", "Reactor"}},
            {{"id", "sifter"},  {"name", "Sifter"}},
            {{"id", "roaster"}, {"name", "Roaster"}},
            {{"id", "ebf"},     {"name", "Blast Furnace"}}
        })},
        {"recipes", nlohmann::json::array({
            {{"id", "mine_base"}, {"name", "Mine Base"}, {"time", 1.0}, {"machines", {"miner"}},
             {"in", nlohmann::json::array()}, {"out", ports1("raw_base", 10)}},
            // Upstream producer of feed (so feed is a non-raw intermediate)
            {{"id", "make_feed_slow"}, {"name", "Make Feed"}, {"time", 5.0}, {"machines", {"reactor"}},
             {"in", ports1("raw_base", 20)}, {"out", ports1("feed", 1)}},
            // Primary target chain with unavoidable salt_byp
            {{"id", "main_process"}, {"name", "Main Process"}, {"time", 2.0}, {"machines", {"reactor"}},
             {"in", ports1("feed", 10)}, {"out", nlohmann::json::array({
                 port("product", 2), port("salt_byp", 8), port("noise_byp", 1)
             })}},
            // 3-hop recycling chain: salt_byp -> mid1 (0.95) -> mid2 -> feed
            {{"id", "recycle_hop1"}, {"name", "Sift Salt"}, {"time", 1.0}, {"machines", {"sifter"}},
             {"in", ports1("salt_byp", 1)}, {"out", nlohmann::json::array({
                 nlohmann::json::array({"mid1", 8, 0.1}),
                 nlohmann::json::array({"mid1", 1, 0.15})
             })}},
            {{"id", "recycle_hop2"}, {"name", "Roast Salt"}, {"time", 1.0}, {"machines", {"roaster"}},
             {"in", ports1("mid1", 1)}, {"out", ports1("mid2", 1)}},
            {{"id", "recycle_hop3"}, {"name", "Smelt Salt"}, {"time", 1.0}, {"machines", {"ebf"}},
             {"in", ports1("mid2", 1)}, {"out", ports1("feed", 1)}}
        })}
    };

    // Add 2,600 dummy recipes attached to product/noise_hub to trigger largeConeMode (> 2,500)
    // plus 220 1-hop recycling noise recipes on noise_byp to saturate Pass 3b Hop 1.
    for (int i = 0; i < 2600; ++i) {
        const std::string rid = "noise_res_" + std::to_string(i);
        j["resources"].push_back({{"id", rid}, {"name", rid}});
        j["recipes"].push_back({
            {"id", "noise_make_" + std::to_string(i)},
            {"name", "Noise Make " + std::to_string(i)},
            {"time", 10.0},
            {"machines", {"reactor"}},
            {"in", ports1("raw_base", 50)},
            {"out", nlohmann::json::array({port(rid, 1), port("noise_hub", 1)})}
        });
    }
    j["recipes"].push_back({
        {"id", "noise_to_product"},
        {"name", "Noise To Product"},
        {"time", 10.0},
        {"machines", {"reactor"}},
        {"in", ports1("noise_hub", 100)},
        {"out", ports1("product", 1)}
    });
    for (int i = 0; i < 220; ++i) {
        j["recipes"].push_back({
            {"id", "churn_1hop_" + std::to_string(i)},
            {"name", "Churn 1-Hop " + std::to_string(i)},
            {"time", 50.0},
            {"machines", {"reactor"}},
            {"in", ports1("noise_byp", 10)},
            {"out", ports1("raw_base", 0.01)}
        });
    }

    auto pkg = loadPackageFromJson(j.dump());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    EXPECT_FALSE(index.isNaturalRaw("feed"));

    for (auto obj : {GeneratorObjectiveKind::Balanced, GeneratorObjectiveKind::MinimizeRawInputs}) {
        GeneratorRequest req;
        req.auto_raw_inputs = false; // Strict mode with unlimited feed
        req.inputs.push_back({"feed", true, true});
        req.targets.push_back({"product", "2", gamedata::RateUnit::PerSecond, 2.0});
        req.objective = obj;
        req.capture_cone_trace = true;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_TRUE(res.stats.large_cone_mode);
        EXPECT_GE(res.stats.recycling_enrichment_recipes, 3u);
        ASSERT_TRUE(res.cone_trace.has_value());
        EXPECT_GE(res.cone_trace->recycling_enrichment_recipes, 3u);
        EXPECT_NE(findActiveRecipe(res, "main_process"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "recycle_hop1"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "recycle_hop2"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "recycle_hop3"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "feed"), 2.4, 1e-4);
        EXPECT_NEAR(findExcessRate(res, "salt_byp"), 0.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, InputWeightingStrictParityAmbientRawAndBalancedRecycling) {
    // Regression test for input weight symmetry:
    // - Explicit ambient "raw": true fluids (water) are priced lower (0.1x) than primary feedstocks
    //   so the solver does not build excessive water-saving loops.
    // - Non-raw user-supplied feedstocks (ore_conc) are NOT crushed to 1e-4 in Strict or Auto-Raw
    //   unlimited mode, so default Balanced still recycles byproducts back into ore_conc.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "input_weight_parity", "name": "Input Weight Parity Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",  "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L", "display_scale": 1 }
      },
      "resources": [
        { "id": "raw_rock", "name": "Raw Rock",  "kind": "item" },
        { "id": "water",    "name": "Water",     "kind": "fluid", "raw": true },
        { "id": "ore_conc", "name": "Ore Conc",  "kind": "item" },
        { "id": "salt_byp", "name": "Salt Byp",  "kind": "item" },
        { "id": "ingot",    "name": "Ingot",     "kind": "item" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "reactor", "name": "Reactor" },
        { "id": "sifter",  "name": "Sifter" }
      ],
      "recipes": [
        { "id": "mine_rock",  "name": "Mine Rock",  "time": 1.0,  "machines": ["miner"],   "in": [],                                      "out": [["raw_rock", 10]] },
        { "id": "make_conc",  "name": "Make Conc",  "time": 4.0,  "machines": ["reactor"], "in": [["raw_rock", 10]],                      "out": [["ore_conc", 1]] },
        { "id": "process",    "name": "Process",    "time": 1.0,  "machines": ["reactor"], "in": [["ore_conc", 10], ["water", 1000]],     "out": [["ingot", 1], ["salt_byp", 8]] },
        { "id": "recycle",    "name": "Recycle",    "time": 1.0,  "machines": ["sifter"],  "in": [["salt_byp", 1]],                       "out": [["ore_conc", 0.95]] },
        { "id": "dry_slow",   "name": "Dry Slow",   "time": 40.0, "machines": ["reactor"], "in": [["ore_conc", 10]],                      "out": [["ingot", 1], ["salt_byp", 8]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    EXPECT_TRUE(index.isExplicitRaw("water"));
    EXPECT_FALSE(index.isNaturalRaw("ore_conc"));

    // 1. Strict mode (default Balanced): recycles salt_byp -> ore_conc (2.4/s vs 10.0/s)
    //    AND uses cheap ambient water instead of 40-machine dry_slow!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"ore_conc", true, true});
        req.inputs.push_back({"water", true, true});
        req.targets.push_back({"ingot", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "process"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "recycle"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "dry_slow"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "ore_conc"), 2.4, 1e-4);
    }

    // 2. Auto-Raw mode with unlimited ore_conc (default Balanced): STILL recycles salt_byp -> ore_conc!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.inputs.push_back({"ore_conc", true, true});
        req.targets.push_back({"ingot", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "process"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "recycle"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "ore_conc"), 2.4, 1e-4);
    }
}

TEST(ProductionGeneratorTest, StrictModeDrivenCatalyticCyclesBootstrapWithoutFakeCatalystInputs) {
    // Regression test for GTNH Platline strict-mode catalytic cycles:
    // - Two chained 2-recipe closed catalytic cycles (Empty Cell <-> Acid Cell making Acid Mix,
    //   and Calcium <-> CaCl2 making Metal Dust) must bootstrap in Strict mode from ONLY the
    //   true steady-state external inputs (feed_dust + acid_base + reagent), without listing
    //   empty_cell or calcium as fake external inputs.
    // - Disconnected zero-input perpetual-motion islands (mana <-> coal) and exact reverse no-op
    //   loops (reagent + empty_cell <-> reagent_cell) must remain rejected/unused.
    // - Verified under BOTH normal (small-cone) AND largeConeMode (> 2,500 recipes).
    auto makeManifest = [](bool largeCone) {
        auto port = [](const std::string& r, double amt) {
            return nlohmann::json::array({r, amt});
        };
        auto ports1 = [&](const std::string& r, double amt) {
            return nlohmann::json::array({port(r, amt)});
        };
        auto ports2 = [&](const std::string& r1, double a1, const std::string& r2, double a2) {
            return nlohmann::json::array({port(r1, a1), port(r2, a2)});
        };
        nlohmann::json j = {
            {"schema_version", 4},
            {"game", {{"id", largeCone ? "strict_cat_large" : "strict_cat_small"}, {"name", "Strict Catalytic Test"}}},
            {"units", {{"recipe_time", "s"}, {"default_rate", "s"}}},
            {"resources", nlohmann::json::array({
                {{"id", "feed_dust"},    {"name", "Feed Dust"}},
                {{"id", "acid_base"},    {"name", "Acid Base"}},
                {{"id", "reagent"},      {"name", "Reagent"}},
                {{"id", "empty_cell"},   {"name", "Empty Cell"}},
                {{"id", "acid_cell"},    {"name", "Acid Cell"}},
                {{"id", "reagent_cell"}, {"name", "Reagent Cell"}},
                {{"id", "acid_mix"},     {"name", "Acid Mix"}},
                {{"id", "concentrate"},  {"name", "Concentrate"}},
                {{"id", "calcium"},      {"name", "Calcium"}},
                {{"id", "cacl2"},        {"name", "CaCl2"}},
                {{"id", "metal_ingot"},  {"name", "Metal Ingot"}},
                {{"id", "mana"},         {"name", "Mana"}},
                {{"id", "mcoal"},        {"name", "Magic Coal"}}
            })},
            {"machines", nlohmann::json::array({
                {{"id", "canner"},  {"name", "Canner"}},
                {{"id", "mixer"},   {"name", "Mixer"}},
                {{"id", "reactor"}, {"name", "Reactor"}},
                {{"id", "elec"},    {"name", "Electrolyzer"}}
            })},
            {"recipes", nlohmann::json::array({
                // Driven catalytic cycle #1: Empty Cell <-> Acid Cell -> Acid Mix
                {{"id", "fill_acid"}, {"name", "Fill Acid Cell"}, {"time", 1.0}, {"machines", {"canner"}},
                 {"in", ports2("acid_base", 1, "empty_cell", 1)}, {"out", ports1("acid_cell", 1)}},
                {{"id", "mix_acid"},  {"name", "Mix Acid"},       {"time", 1.0}, {"machines", {"mixer"}},
                 {"in", ports2("acid_cell", 1, "reagent", 3)}, {"out", ports2("empty_cell", 1, "acid_mix", 4)}},
                // Trivial reverse no-op loop (must NOT bootstrap empty_cell by itself)
                {{"id", "fill_reag"},  {"name", "Fill Reagent"},   {"time", 1.0}, {"machines", {"canner"}},
                 {"in", ports2("reagent", 1, "empty_cell", 1)}, {"out", ports1("reagent_cell", 1)}},
                {{"id", "uncan_reag"}, {"name", "Uncan Reagent"},  {"time", 1.0}, {"machines", {"canner"}},
                 {"in", ports1("reagent_cell", 1)}, {"out", ports2("reagent", 1, "empty_cell", 1)}},
                // Main intermediate step
                {{"id", "dissolve"},  {"name", "Dissolve Feed"},   {"time", 1.0}, {"machines", {"reactor"}},
                 {"in", ports2("feed_dust", 1, "acid_mix", 4)}, {"out", ports1("concentrate", 4)}},
                // Driven catalytic cycle #2: Calcium <-> CaCl2 -> Metal Ingot + Reagent
                {{"id", "reduce_pt"}, {"name", "Reduce Metal"},    {"time", 1.0}, {"machines", {"reactor"}},
                 {"in", ports2("concentrate", 4, "calcium", 1)}, {"out", ports2("metal_ingot", 2, "cacl2", 3)}},
                {{"id", "elec_cacl2"},{"name", "Electrolyze CaCl2"},{"time", 1.0}, {"machines", {"elec"}},
                 {"in", ports1("cacl2", 3)}, {"out", ports2("calcium", 1, "reagent", 2)}},
                // Disconnected zero-input perpetual-motion island (MUST be pruned in Strict mode)
                {{"id", "mana_to_coal"}, {"name", "Mana->Coal"}, {"time", 1.0}, {"machines", {"reactor"}},
                 {"in", ports1("mana", 1)}, {"out", ports1("mcoal", 2)}},
                {{"id", "coal_to_mana"}, {"name", "Coal->Mana"}, {"time", 1.0}, {"machines", {"reactor"}},
                 {"in", ports1("mcoal", 1)}, {"out", ports2("mana", 2, "metal_ingot", 1)}}
            })}
        };
        if (largeCone) {
            for (int i = 0; i < 2600; ++i) {
                const std::string rid = "pad_" + std::to_string(i);
                j["resources"].push_back({{"id", rid}, {"name", rid}});
                j["recipes"].push_back({
                    {"id", "pad_rec_" + std::to_string(i)},
                    {"name", "Pad " + std::to_string(i)},
                    {"time", 10.0},
                    {"machines", {"reactor"}},
                    {"in", ports1(rid, 1)},
                    {"out", ports1("metal_ingot", 1)}
                });
            }
        }
        return j.dump();
    };

    for (bool largeCone : {false, true}) {
        auto pkg = loadPackageFromJson(makeManifest(largeCone));
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        const auto index = CatalogIncidenceIndex::build(*pkg, globals);

        GeneratorRequest req;
        req.auto_raw_inputs = false; // Strict mode: list ONLY real steady-state inputs
        req.inputs.push_back({"feed_dust", true, true});
        req.inputs.push_back({"acid_base", true, true});
        req.inputs.push_back({"reagent", true, true});
        req.targets.push_back({"metal_ingot", "2", gamedata::RateUnit::PerSecond, 2.0});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(res.stats.large_cone_mode, largeCone);
        EXPECT_NE(findActiveRecipe(res, "fill_acid"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "mix_acid"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "dissolve"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "reduce_pt"), nullptr);
        EXPECT_NE(findActiveRecipe(res, "elec_cacl2"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "mana_to_coal"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "coal_to_mana"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "fill_reag"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "uncan_reag"), nullptr);
        // Net consumption for 2 metal_ingot/s: 1 feed_dust + 1 acid_base + (3 - 2 = 1) reagent, 0 calcium/empty_cell!
        EXPECT_NEAR(findUsedInputRate(res, "feed_dust"), 1.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "acid_base"), 1.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "reagent"), 1.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "calcium"), 0.0, 1e-6);
        EXPECT_NEAR(findUsedInputRate(res, "empty_cell"), 0.0, 1e-6);
        for (const auto& ar : res.active_recipes) {
            EXPECT_GT(ar.machine_count, 1e-5) << "Ghost node found: " << ar.recipe_id;
        }
    }
}

TEST(ProductionGeneratorTest, BalancedObjectiveRejectsGratuitousOverclockPowerBlowup) {
    // Regression test for power-aware Balanced objective (Stage C Pareto frontier, Stage 0b
    // lexicographic calibration immune to 7500s outlier recipes, MILP Stage 3 & Stage 3c):
    // - A multi-tier machine (lv -> mv -> hv -> ev) gives 2x speed at 4x power (2x energy/craft).
    // - An unused 7500s outlier spoilage recipe sits in the cone (must NOT corrupt Stage 0b).
    // - A raw-saving recycling loop saves 75% feed at modest machine+power overhead.
    // Expected:
    //   1) Balanced picks LV/MV (NOT EV), keeping power near base-tier draw while still recycling.
    //   2) MinimizeMachines picks EV (fastest, ~8x power draw) for direct contrast.
    //   3) GeneratorResult::total_metrics populates post-solve "power" metric.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "balanced_power_oc", "name": "Balanced Power Overclock Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "tiers": {
          "attrs": {
            "t": { "type": "number", "default": 1 },
            "spd": { "type": "number", "default": 1.0 },
            "pwr": { "type": "number", "default": 32.0 }
          },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1, "spd": 1.0, "pwr": 32.0 } },
            { "key": "mv", "label": "MV", "attrs": { "t": 2, "spd": 2.0, "pwr": 128.0 } },
            { "key": "hv", "label": "HV", "attrs": { "t": 3, "spd": 4.0, "pwr": 512.0 } },
            { "key": "ev", "label": "EV", "attrs": { "t": 4, "spd": 8.0, "pwr": 2048.0 } }
          ]
        }
      },
      "globals": {
        "max_tier": { "type": "enum", "option_set": "tiers", "default": "ev" }
      },
      "parameters": {
        "vtier": {
          "type": "enum",
          "option_set": "tiers",
          "allowed_if": "option.t <= global.max_tier.t"
        }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "EU/t", "aggregate": "sum" }
      },
      "profiles": {
        "tiered_machine": {
          "params": ["vtier"],
          "craft_time": "recipe.time / param.vtier.spd",
          "metrics": {
            "power": { "per_machine": "param.vtier.pwr" }
          }
        }
      },
      "resources": [
        { "id": "feed",     "name": "Feed" },
        { "id": "ingot",    "name": "Ingot" },
        { "id": "salt_byp", "name": "Salt Byproduct" },
        { "id": "fish",     "name": "Fish" }
      ],
      "machines": [
        { "id": "reactor", "name": "Reactor", "profile": "tiered_machine" }
      ],
      "recipes": [
        { "id": "smelt_main", "name": "Smelt Main", "time": 2.0, "machines": ["reactor"],
          "in": [["feed", 10]], "out": [["ingot", 1], ["salt_byp", 8]] },
        { "id": "recycle_salt", "name": "Recycle Salt", "time": 1.0, "machines": ["reactor"],
          "in": [["salt_byp", 1]], "out": [["feed", 0.95]] },
        { "id": "spoil_outlier", "name": "Spoil Outlier", "time": 7550.0, "machines": ["reactor"],
          "in": [["fish", 1]], "out": [["feed", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    ASSERT_TRUE(index.primaryPowerMetricId().has_value());
    EXPECT_EQ(*index.primaryPowerMetricId(), "power");

    auto getPower = [](const GeneratorResult& res) -> double {
        for (const auto& mt : res.total_metrics) {
            if (mt.has_value && mt.metric_id == "power") return mt.value;
        }
        return -1.0;
    };

    // 1. Balanced rejects gratuitous EV overclocking AND keeps the salt_byp recycling loop
    GeneratorRequest reqBal;
    reqBal.auto_raw_inputs = false;
    reqBal.inputs.push_back({"feed", true, true});
    reqBal.inputs.push_back({"fish", true, true});
    reqBal.targets.push_back({"ingot", "2", gamedata::RateUnit::PerSecond, 2.0});
    reqBal.objective = GeneratorObjectiveKind::Balanced;

    const auto resBal = ProductionGenerator::generate(pkg, reqBal, index, globals);
    assertWysiwygAndLayout(resBal);
    const double balPower = getPower(resBal);
    ASSERT_GT(balPower, 0.0);
    EXPECT_NE(findActiveRecipe(resBal, "recycle_salt"), nullptr);
    EXPECT_NEAR(findUsedInputRate(resBal, "feed"), 4.8, 1e-4);

    // 2. MinimizeRawInputs runs the same recycled route (feed=4.8/s) but freely picks EV (~5120 EU/t),
    //    whereas Balanced keeps the exact same 4.8/s raw savings at LV/MV (<= 1500 EU/t, ~4x less power!).
    GeneratorRequest reqRaw = reqBal;
    reqRaw.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    const auto resRaw = ProductionGenerator::generate(pkg, reqRaw, index, globals);
    assertWysiwygAndLayout(resRaw);
    const double rawPower = getPower(resRaw);
    ASSERT_GT(rawPower, 0.0);
    EXPECT_NEAR(findUsedInputRate(resRaw, "feed"), 4.8, 1e-4);

    // Base LV power for 2/s ingot + 16/s recycle is (4 + 16) * 32 = 640 EU/t (MV = 1280 EU/t);
    // EV overclocking is 5120 EU/t. Balanced must stay far below EV power!
    EXPECT_LT(balPower, rawPower * 0.5)
        << "Balanced power (" << balPower << ") should stay far below unpenalized EV power (" << rawPower << ")";
    EXPECT_LE(balPower, 1500.0);

    // 3. InputPriority::Precious vs Abundant cleanly steers between two equal-stoichiometry feedstocks
    {
        const std::string prioManifest = R"JSON({
          "schema_version": 4,
          "game": { "id": "prio_steer_test", "name": "Priority Steering Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resources": [
            { "id": "ore_a", "name": "Ore A" },
            { "id": "ore_b", "name": "Ore B" },
            { "id": "plate", "name": "Plate" }
          ],
          "machines": [{ "id": "smelter", "name": "Smelter" }],
          "recipes": [
            { "id": "from_a", "name": "From A", "time": 1.0, "machines": ["smelter"],
              "in": [["ore_a", 1]], "out": [["plate", 1]] },
            { "id": "from_b", "name": "From B", "time": 1.0, "machines": ["smelter"],
              "in": [["ore_b", 1]], "out": [["plate", 1]] }
          ]
        })JSON";
        auto pPkg = loadPackageFromJson(prioManifest);
        const auto pGlobals = gamedata::resolveProjectGlobals(*pPkg);
        const auto pIdx = CatalogIncidenceIndex::build(*pPkg, pGlobals);

        GeneratorRequest reqA;
        reqA.auto_raw_inputs = false;
        GeneratorInputSpec inA{"ore_a", true, true};
        inA.priority = GeneratorInputPriority::Precious;
        GeneratorInputSpec inB{"ore_b", true, true};
        inB.priority = GeneratorInputPriority::Abundant;
        reqA.inputs.push_back(inA);
        reqA.inputs.push_back(inB);
        reqA.targets.push_back({"plate", "2", gamedata::RateUnit::PerSecond, 2.0});
        const auto resA = ProductionGenerator::generate(pPkg, reqA, pIdx, pGlobals);
        assertWysiwygAndLayout(resA);
        EXPECT_NEAR(findUsedInputRate(resA, "ore_a"), 0.0, 1e-6);
        EXPECT_NEAR(findUsedInputRate(resA, "ore_b"), 2.0, 1e-4);

        // Flip priorities: now ore_a is Abundant and ore_b is Precious -> switches to from_a
        reqA.inputs[0].priority = GeneratorInputPriority::Abundant;
        reqA.inputs[1].priority = GeneratorInputPriority::Precious;
        const auto resB = ProductionGenerator::generate(pPkg, reqA, pIdx, pGlobals);
        assertWysiwygAndLayout(resB);
        EXPECT_NEAR(findUsedInputRate(resB, "ore_a"), 2.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(resB, "ore_b"), 0.0, 1e-6);
    }
}

TEST(ProductionGeneratorTest, PerResourceFluidMedianPreventsMoltenMetalGasDistortion) {
    // Regression test for GTNH fluid unit-scale distortion:
    // 20 molten-metal recipes (144 L) drag the global "fluid" kind median down to 144 L, while
    // chemical gases (O2, H2) transact at 2000 L. Per-resource fluid scaling must use
    // max(kindMedian, perResourceMedian) so O2/H2 get scale >= 2000 L and Strict mode consumes
    // user-supplied O2/H2/Water directly instead of running power-heavy Water electrolysis.
    auto port = [](const std::string& r, double amt) { return nlohmann::json::array({r, amt}); };
    nlohmann::json j = {
        {"schema_version", 4},
        {"game", {{"id", "fluid_median_test"}, {"name", "Fluid Median Test"}}},
        {"units", {{"recipe_time", "s"}, {"default_rate", "s"}}},
        {"resource_kinds", {
            {"item",  {{"label", "Item"},  {"display_unit", ""},  {"display_scale", 1}}},
            {"fluid", {{"label", "Fluid"}, {"display_unit", "L"}, {"display_scale", 1}}}
        }},
        {"metrics", {
            {"power", {{"label", "Power"}, {"unit", "EU/t"}, {"aggregate", "sum"}}}
        }},
        {"profiles", {
            {"elec", {{"metrics", {{"power", {{"per_machine", 120.0}}}}}}}
        }},
        {"resources", nlohmann::json::array({
            {{"id", "water"},   {"name", "Water"},   {"kind", "fluid"}, {"raw", true}},
            {{"id", "oxygen"},  {"name", "Oxygen"},  {"kind", "fluid"}},
            {{"id", "hydrogen"},{"name", "Hydrogen"},{"kind", "fluid"}},
            {{"id", "product"}, {"name", "Product"}, {"kind", "item"}}
        })},
        {"machines", nlohmann::json::array({
            {{"id", "reactor"}, {"name", "Reactor"}, {"profile", "elec"}}
        })},
        {"recipes", nlohmann::json::array({
            {{"id", "make_product"}, {"name", "Make Product"}, {"time", 1.0}, {"machines", {"reactor"}},
             {"in", nlohmann::json::array({port("oxygen", 2000), port("hydrogen", 2000), port("water", 100)})},
             {"out", nlohmann::json::array({port("product", 1)})}},
            {{"id", "electrolyze_water"}, {"name", "Electrolyze Water"}, {"time", 10.0}, {"machines", {"reactor"}},
             {"in", nlohmann::json::array({port("water", 1000)})},
             {"out", nlohmann::json::array({port("hydrogen", 1000), port("oxygen", 500)})}},
            {{"id", "burn_h2_o2"}, {"name", "Burn H2+O2"}, {"time", 1.0}, {"machines", {"reactor"}},
             {"in", nlohmann::json::array({port("hydrogen", 2000), port("oxygen", 1000)})},
             {"out", nlohmann::json::array({port("water", 1000)})}}
        })}
    };
    for (int i = 0; i < 20; ++i) {
        const std::string mid = "molten_" + std::to_string(i);
        const std::string iid = "ingot_" + std::to_string(i);
        j["resources"].push_back({{"id", mid}, {"name", mid}, {"kind", "fluid"}});
        j["resources"].push_back({{"id", iid}, {"name", iid}, {"kind", "item"}});
        j["recipes"].push_back({
            {"id", "melt_" + std::to_string(i)}, {"name", "Melt " + std::to_string(i)},
            {"time", 1.0}, {"machines", {"reactor"}},
            {"in", nlohmann::json::array({port(iid, 1)})},
            {"out", nlohmann::json::array({port(mid, 144)})}
        });
    }
    // Add extra 2000 L gas recipes so O2 & H2 medians are unambiguously 2000 L
    for (int i = 0; i < 4; ++i) {
        const std::string dummy = "gas_out_" + std::to_string(i);
        j["resources"].push_back({{"id", dummy}, {"name", dummy}, {"kind", "item"}});
        j["recipes"].push_back({
            {"id", "gas_use_" + std::to_string(i)}, {"name", "Gas Use " + std::to_string(i)},
            {"time", 1.0}, {"machines", {"reactor"}},
            {"in", nlohmann::json::array({port("oxygen", 2000), port("hydrogen", 2000)})},
            {"out", nlohmann::json::array({port(dummy, 1)})}
        });
    }

    auto pkg = loadPackageFromJson(j.dump());
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    EXPECT_LE(index.kindUnitScale("fluid"), 250.0);
    const uint32_t o2Idx = static_cast<uint32_t>(pkg->resource_index.at("oxygen"));
    const uint32_t h2Idx = static_cast<uint32_t>(pkg->resource_index.at("hydrogen"));
    EXPECT_GE(index.resourceUnitScale(o2Idx), 1999.0);
    EXPECT_GE(index.resourceUnitScale(h2Idx), 1999.0);

    GeneratorRequest req;
    req.auto_raw_inputs = false; // Strict: user explicitly supplies all 3 fluids
    req.inputs.push_back({"water", true, true});
    req.inputs.push_back({"oxygen", true, true});
    req.inputs.push_back({"hydrogen", true, true});
    req.targets.push_back({"product", "1", gamedata::RateUnit::PerSecond, 1.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_EQ(findActiveRecipe(res, "electrolyze_water"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "burn_h2_o2"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "oxygen"), 2000.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "hydrogen"), 2000.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "water"), 100.0, 1e-4);
}

TEST(ProductionGeneratorTest, StrictModeBlocksExtraPortWorldExtractorsAndMatterDuplication) {
    // Regression test for Strict-mode loopholes:
    // 1) Recipes with empty static inputs (in=[]) that only consume a machine extra_port (e.g.
    //    GTNH cropsnh Industrial Farm or Ore Drilling Plant consuming Water/Drilling Fluid) must
    //    NOT conjure unlisted raw materials in Strict mode when include_extractor_nodes is false.
    // 2) Unlisted 1-recipe matter duplication (1 X + Mana -> 2 X) must NOT bootstrap unlisted X
    //    in Strict mode.
    // 3) In Auto-Raw mode, an explicitly user-listed input must still be preferred even when the
    //    pack also has an extractor for it (making isNaturalRaw == true).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "strict_world_ext_test", "name": "Strict World Extractor Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "profiles": {
        "farm_prof": {
          "extra_ports": [
            { "id": "water_in", "dir": "in", "resource": "water", "amount": 10 }
          ]
        }
      },
      "resources": [
        { "id": "water",   "name": "Water",   "raw": true },
        { "id": "ore",     "name": "Ore" },
        { "id": "mana",    "name": "Mana" },
        { "id": "sand",    "name": "Soul Sand" },
        { "id": "oil",     "name": "Oil" },
        { "id": "acid",    "name": "Acid" },
        { "id": "sulfur",  "name": "Sulfur" },
        { "id": "plastic", "name": "Plastic" }
      ],
      "machines": [
        { "id": "farm",    "name": "Water Farm", "profile": "farm_prof" },
        { "id": "pump",    "name": "Geyser Pump" },
        { "id": "reactor", "name": "Reactor" }
      ],
      "recipes": [
        { "id": "farm_ore", "name": "Farm Ore (in=[] + extra water)", "time": 1.0, "machines": ["farm"],
          "in": [], "out": [["ore", 10]] },
        { "id": "water_to_mana", "name": "Water to Mana", "time": 1.0, "machines": ["reactor"],
          "in": [["water", 1]], "out": [["mana", 10]] },
        { "id": "dupe_sand", "name": "Conjure Soul Sand", "time": 1.0, "machines": ["reactor"],
          "in": [["sand", 1], ["mana", 1]], "out": [["sand", 2]] },
        { "id": "sand_to_oil", "name": "Sand to Oil", "time": 1.0, "machines": ["reactor"],
          "in": [["sand", 1]], "out": [["oil", 10]] },
        { "id": "ore_to_oil", "name": "Ore to Oil", "time": 1.0, "machines": ["reactor"],
          "in": [["ore", 1]], "out": [["oil", 10]] },
        { "id": "pump_acid", "name": "Pump Acid", "time": 1.0, "machines": ["pump"],
          "in": [], "out": [["acid", 1]] },
        { "id": "make_acid", "name": "Craft Acid from Sulfur+Water", "time": 1.0, "machines": ["reactor"],
          "in": [["sulfur", 0.1], ["water", 1]], "out": [["acid", 10]] },
        { "id": "make_plastic", "name": "Make Plastic", "time": 1.0, "machines": ["reactor"],
          "in": [["oil", 1], ["acid", 1]], "out": [["plastic", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);
    EXPECT_TRUE(index.isNaturalRaw("acid"));

    // 1. Strict mode with [oil, acid, water]: must consume listed oil & acid, NOT farm_ore or dupe_sand
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"oil", true, true});
        req.inputs.push_back({"acid", true, true});
        req.inputs.push_back({"water", true, true});
        req.targets.push_back({"plastic", "5", gamedata::RateUnit::PerSecond, 5.0});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(findActiveRecipe(res, "farm_ore"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "dupe_sand"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "sand_to_oil"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "oil"), 5.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "acid"), 5.0, 1e-4);
    }

    // 2. Auto-Raw mode with user-explicitly-listed acid (even though pump_acid makes acid natural raw):
    //    must prefer using user's ready acid over crafting acid from sulfur+water!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.inputs.push_back({"oil", true, true});
        req.inputs.push_back({"acid", true, true});
        req.targets.push_back({"plastic", "5", gamedata::RateUnit::PerSecond, 5.0});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_EQ(findActiveRecipe(res, "make_acid"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "acid"), 5.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, PerResourceForbidExcessRecyclesSelectedByproductOnly) {
    // Regression test for surgical per-byproduct recycle (`req.forbid_excess_resources`):
    // Main recipe outputs target + wanted_byp (unrecyclable downstream export) + unwanted_byp
    // (recyclable back to feed, slightly expensive in machines so AllowWithPenalty skips it).
    // Global ForbidExcess is infeasible because wanted_byp has no consumer, whereas
    // req.forbid_excess_resources = {"unwanted_byp"} cleanly forces unwanted_byp == 0 while
    // keeping wanted_byp exported.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "per_res_forbid_excess", "name": "Per-Resource Forbid Excess Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "feed",         "name": "Feed" },
        { "id": "target_out",   "name": "Target" },
        { "id": "wanted_byp",   "name": "Wanted Downstream Export" },
        { "id": "unwanted_byp", "name": "Unwanted Byproduct" }
      ],
      "machines": [
        { "id": "reactor", "name": "Reactor" }
      ],
      "recipes": [
        { "id": "main_proc", "name": "Main Process", "time": 1.0, "machines": ["reactor"],
          "in": [["feed", 10]],
          "out": [["target_out", 1], ["wanted_byp", 2], ["unwanted_byp", 5]] },
        { "id": "recycle_unwanted", "name": "Recycle Unwanted", "time": 50.0, "machines": ["reactor"],
          "in": [["unwanted_byp", 5]],
          "out": [["feed", 0.5]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. Global ForbidExcess is infeasible (wanted_byp has no sink or consumer)
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"feed", true, true});
        req.targets.push_back({"target_out", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.byproduct_policy = GeneratorByproductPolicy::ForbidExcess;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 2. Default AllowWithPenalty leaves unwanted_byp as excess because recycle_unwanted is 50s slow
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"feed", true, true});
        req.targets.push_back({"target_out", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_GT(findExcessRate(res, "unwanted_byp"), 4.9);
        EXPECT_NEAR(findExcessRate(res, "wanted_byp"), 2.0, 1e-4);
    }

    // 3. Per-resource forbid_excess_resources = {"unwanted_byp"} forces recycling ONLY unwanted_byp
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"feed", true, true});
        req.targets.push_back({"target_out", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.forbid_excess_resources.insert("unwanted_byp");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "recycle_unwanted"), nullptr);
        EXPECT_NEAR(findExcessRate(res, "unwanted_byp"), 0.0, 1e-5);
        EXPECT_NEAR(findExcessRate(res, "wanted_byp"), 2.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "feed"), 9.5, 1e-4);
    }
}

TEST(ProductionGeneratorTest, RuizEquilibrationPreservesExtremeFuelToPowerRatioAndDepletedByproduct) {
    // Regression test for GTNH Naqfuel Mk 4 / Mk 6 extreme stoichiometry (~2.5e10 EU per 1 L fuel):
    // Ruiz equilibration must preserve both the tiny fuel import (0.4/s) and the depleted fuel
    // byproduct (0.4/s) at eu=1e10 instead of erasing them below GLOP's primal tolerance.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ruiz_extreme_eu", "name": "Ruiz Extreme EU Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",     "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "naq_fuel",      "name": "Naq Fuel" },
        { "id": "depleted_fuel", "name": "Depleted Fuel" },
        { "id": "eu",            "name": "EU", "kind": "power" }
      ],
      "machines": [
        { "id": "lnr", "name": "Large Naquadah Reactor" }
      ],
      "recipes": [
        { "id": "burn_naq", "name": "Burn Naq Fuel", "time": 1.0, "machines": ["lnr"],
          "in": [["naq_fuel", 1.0]],
          "out": [["eu", 2.5e10], ["depleted_fuel", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"naq_fuel", true, true});
    req.targets.push_back({"eu", "1e10", gamedata::RateUnit::PerSecond, 1e10});
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NE(findActiveRecipe(res, "burn_naq"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "naq_fuel"), 0.4, 1e-5);
    EXPECT_NEAR(findExcessRate(res, "depleted_fuel"), 0.4, 1e-5);
}

TEST(ProductionGeneratorTest, StrictModeBlocksUnlistedMatterDuplicationPassiveRegeneratorAndUngroundedCycle) {
    // Regression test covering all three Strict-mode perpetual-motion guards:
    //  1. Unlisted self-loop matter duplication (`1 coal + mana -> 2 coal`) fueled by derived mana
    //     from listed water is blocked, while Kovarex (`40 u235 + 2 u238 -> 41 u235 + 1 u238`)
    //     directly consuming listed `u238` still works.
    //  2. Passive zero-energy 1-in 1-out regenerator (`cold <-> hot`) is blocked.
    //  3. Multi-step zero-input amplifying cycle (`a -> b -> c -> 2 a + product`) is detected and
    //     eliminated by Tarjan active-support external-grounding check so the grounded route wins.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "strict_perpetual_guards", "name": "Strict Perpetual Guards" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "water",   "name": "Water", "raw": true },
        { "id": "mana",    "name": "Mana" },
        { "id": "coal",    "name": "Coal" },
        { "id": "u238",    "name": "U-238" },
        { "id": "u235",    "name": "U-235" },
        { "id": "cold",    "name": "Cold Salt" },
        { "id": "hot",     "name": "Hot Salt" },
        { "id": "steam",   "name": "Steam" },
        { "id": "feed",    "name": "Feed" },
        { "id": "cyc_a",   "name": "Cycle A" },
        { "id": "cyc_b",   "name": "Cycle B" },
        { "id": "cyc_c",   "name": "Cycle C" },
        { "id": "product", "name": "Product" }
      ],
      "machines": [
        { "id": "flower",     "name": "Flower" },
        { "id": "pool",       "name": "Mana Pool" },
        { "id": "centrifuge", "name": "Centrifuge" },
        { "id": "solar",      "name": "Passive Solar" },
        { "id": "boiler",     "name": "Boiler" },
        { "id": "reactor",    "name": "Reactor" }
      ],
      "recipes": [
        { "id": "water_to_mana", "name": "Water to Mana", "time": 1.0, "machines": ["flower"],
          "in": [["water", 10]], "out": [["mana", 100]] },
        { "id": "conjure_coal", "name": "Conjure Coal", "time": 1.0, "machines": ["pool"],
          "in": [["coal", 1], ["mana", 100]], "out": [["coal", 2]] },
        { "id": "kovarex", "name": "Kovarex", "time": 1.0, "machines": ["centrifuge"],
          "in": [["u235", 40], ["u238", 2]], "out": [["u235", 41], ["u238", 1]] },
        { "id": "solar_heat", "name": "Solar Heat", "time": 1.0, "machines": ["solar"],
          "in": [["cold", 10]], "out": [["hot", 10]] },
        { "id": "salt_boil", "name": "Salt Boil", "time": 1.0, "machines": ["boiler"],
          "in": [["hot", 10], ["water", 10]], "out": [["cold", 10], ["steam", 100]] },
        { "id": "real_prod", "name": "Real Product", "time": 1.0, "machines": ["reactor"],
          "in": [["feed", 5]], "out": [["product", 1]] },
        { "id": "cyc_1", "name": "Cyc 1", "time": 1.0, "machines": ["reactor"],
          "in": [["cyc_a", 1]], "out": [["cyc_b", 1]] },
        { "id": "cyc_2", "name": "Cyc 2", "time": 1.0, "machines": ["reactor"],
          "in": [["cyc_b", 1]], "out": [["cyc_c", 1]] },
        { "id": "cyc_3", "name": "Cyc 3", "time": 1.0, "machines": ["reactor"],
          "in": [["cyc_c", 1]], "out": [["cyc_a", 2], ["product", 1]] },
        { "id": "seed_cyc", "name": "Seed Cyc", "time": 10.0, "machines": ["reactor"],
          "in": [["feed", 100]], "out": [["cyc_a", 1]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1a. Unlisted coal conjuration from derived mana is blocked in Strict mode
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"water", true, true});
        req.targets.push_back({"coal", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 1b. Kovarex consuming listed u238 remains feasible in Strict mode
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"u238", true, true});
        req.targets.push_back({"u235", "1", gamedata::RateUnit::PerSecond, 1.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "kovarex"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "u238"), 1.0, 1e-4);
    }

    // 2. Passive zero-energy 1-in 1-out regenerator (cold <-> hot) is blocked in Strict mode
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"water", true, true});
        req.targets.push_back({"steam", "10", gamedata::RateUnit::PerSecond, 10.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // 3. Multi-step ungrounded amplifying cycle (cyc_1 -> cyc_2 -> cyc_3) is eliminated so the
    //    externally grounded real_prod route wins
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"feed", true, true});
        req.targets.push_back({"product", "2", gamedata::RateUnit::PerSecond, 2.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "real_prod"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "cyc_3"), nullptr);
        EXPECT_NEAR(findUsedInputRate(res, "feed"), 10.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, StrictModeAllows3HopSplitReturnConservedCarrierCycle) {
    // Regression test for GTNH MV Diesel Strict: a 3-recipe split-return conserved cell cycle
    // (empty_cell + h2 -> h2_cell; feed + 2 h2_cell -> diesel + empty_cell + h2s_cell;
    // h2s_cell -> empty_cell + h2s) must be discovered in Strict mode without listing empty_cell.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "strict_3hop_carrier", "name": "Strict 3-Hop Carrier Cycle" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "feed",       "name": "Sulfuric Fuel" },
        { "id": "h2",         "name": "Hydrogen" },
        { "id": "empty_cell", "name": "Empty Cell" },
        { "id": "h2_cell",    "name": "H2 Cell" },
        { "id": "h2s_cell",   "name": "H2S Cell" },
        { "id": "h2s",        "name": "H2S" },
        { "id": "diesel",     "name": "Diesel" }
      ],
      "machines": [
        { "id": "canner",  "name": "Canner" },
        { "id": "reactor", "name": "Reactor" }
      ],
      "recipes": [
        { "id": "fill_h2", "name": "Fill H2", "time": 1.0, "machines": ["canner"],
          "in": [["empty_cell", 1], ["h2", 1000]], "out": [["h2_cell", 1]] },
        { "id": "desulfurize", "name": "Desulfurize", "time": 1.0, "machines": ["reactor"],
          "in": [["feed", 1000], ["h2_cell", 2]],
          "out": [["diesel", 1000], ["empty_cell", 1], ["h2s_cell", 1]] },
        { "id": "empty_h2s", "name": "Empty H2S", "time": 1.0, "machines": ["canner"],
          "in": [["h2s_cell", 1]], "out": [["empty_cell", 1], ["h2s", 1000]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"feed", true, true});
    req.inputs.push_back({"h2", true, true});
    req.targets.push_back({"diesel", "1000", gamedata::RateUnit::PerSecond, 1000.0});
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NE(findActiveRecipe(res, "fill_h2"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "desulfurize"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "empty_h2s"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "feed"), 1000.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "h2"), 2000.0, 1e-4);
}

TEST(ProductionGeneratorTest, PowerModeResourceFallbackAndStage3cNegligiblePowerDownsize) {
    // Verifies:
    //  1. When power is modeled solely as a rate_invariant resource (`eu`, no linear "power" metric),
    //     Balanced mode avoids gratuitous 4x tier overclocking (picks LV over HV).
    //  2. Stage 3c negligible-power downsizing + auxiliary-input drop replaces a severely
    //     under-utilized (< 0.25) mega-machine carrying an extra auxiliary fuel port with a
    //     higher-utilization singleblock when the power delta is negligible (<= 0.1% of factory).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "power_res_and_3c_downsize", "name": "Power Res & Stage 3c Downsize" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",     "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "option_sets": {
        "tiers": {
          "attrs": {
            "t":     { "type": "number", "default": 1 },
            "speed": { "type": "number", "default": 1.0 },
            "eu":    { "type": "number", "default": 10.0 }
          },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1, "speed": 1.0, "eu": 10.0 } },
            { "key": "hv", "label": "HV", "attrs": { "t": 3, "speed": 4.0, "eu": 160.0 } }
          ]
        }
      },
      "parameters": {
        "tier": { "type": "enum", "label": "Tier", "option_set": "tiers", "default": "lv" }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "res_power_prof": {
          "params": ["tier"],
          "craft_time": "recipe.time / param.tier.speed",
          "extra_ports": [
            { "id": "eu_in", "dir": "in", "resource": "eu", "amount": "param.tier.eu * craft_time" }
          ]
        },
        "mega_side_prof": {
          "craft_time": "recipe.time",
          "input_amount": "port.amount * 1000",
          "output_amount": "port.amount * 1000",
          "extra_ports": [
            { "id": "aux_in", "dir": "in", "resource": "aux_fuel", "amount": "1.0" }
          ],
          "metrics": { "power": { "per_machine": "10.0" } }
        },
        "small_side_prof": {
          "craft_time": "recipe.time",
          "metrics": { "power": { "per_machine": "20.0" } }
        },
        "main_heavy_prof": {
          "craft_time": "recipe.time",
          "metrics": { "power": { "per_machine": "10000.0" } }
        }
      },
      "resources": [
        { "id": "ore",      "name": "Ore" },
        { "id": "ingot",    "name": "Ingot" },
        { "id": "fuel",     "name": "Fuel" },
        { "id": "aux_fuel", "name": "Aux Fuel" },
        { "id": "eu",       "name": "EU", "kind": "power" },
        { "id": "heavy",    "name": "Heavy Part" },
        { "id": "side_out", "name": "Side Part" }
      ],
      "machines": [
        { "id": "smelter",   "name": "Smelter",      "profile": "res_power_prof" },
        { "id": "gen",       "name": "EU Generator" },
        { "id": "mega_m",    "name": "Mega Machine", "profile": "mega_side_prof" },
        { "id": "small_m",   "name": "Small Machine","profile": "small_side_prof" },
        { "id": "heavy_m",   "name": "Heavy Machine","profile": "main_heavy_prof" }
      ],
      "recipes": [
        { "id": "burn_eu", "name": "Burn EU", "time": 1.0, "machines": ["gen"],
          "in": [["fuel", 1.0]], "out": [["eu", 100.0]] },
        { "id": "smelt_ore", "name": "Smelt Ore", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] },
        { "id": "make_heavy", "name": "Make Heavy", "time": 1.0, "machines": ["heavy_m"],
          "in": [["ore", 1.0]], "out": [["heavy", 1.0]] },
        { "id": "make_side", "name": "Make Side", "time": 1.0, "machines": ["mega_m", "small_m"],
          "in": [["ore", 1.0]], "out": [["side_out", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. rate_invariant EU fallback keeps Balanced at LV instead of gratuitous 4x HV overclock
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"ore", true, true});
        req.inputs.push_back({"fuel", true, true});
        req.targets.push_back({"ingot", "2", gamedata::RateUnit::PerSecond, 2.0});
        req.objective = GeneratorObjectiveKind::Balanced;
        req.auto_enum_params.insert("tier");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* sm = findActiveRecipe(res, "smelt_ore");
        ASSERT_NE(sm, nullptr);
        ASSERT_NE(res.preview_graph, nullptr);
        const Node* smNode = res.preview_graph->getNode(sm->graph_node_id);
        ASSERT_NE(smNode, nullptr);
        const auto* smEval = res.preview_graph->getNodeEval(sm->graph_node_id);
        ASSERT_NE(smEval, nullptr);
        ASSERT_TRUE(smEval->resolved_params.count("tier") > 0);
        EXPECT_EQ(smEval->resolved_params.at("tier").asString(), "lv");
        EXPECT_NEAR(findUsedInputRate(res, "fuel"), 0.2, 1e-4);
    }

    // 2. Stage 3c downsizes 0.0001 mega_m (with extra aux_fuel port) to 0.1 small_m on a
    //    10,000 W factory since the +1.99 W delta is negligible (< 0.1% of factory power)
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"ore", true, true});
        req.inputs.push_back({"aux_fuel", true, true});
        req.targets.push_back({"heavy", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.targets.push_back({"side_out", "0.1", gamedata::RateUnit::PerSecond, 0.1});
        req.objective = GeneratorObjectiveKind::Balanced;
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* side = findActiveRecipe(res, "make_side");
        ASSERT_NE(side, nullptr);
        EXPECT_EQ(side->machine_id, "small_m");
        EXPECT_NEAR(side->machine_count, 0.1, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "aux_fuel"), 0.0, 1e-6);
    }
}

TEST(ProductionGeneratorTest, DefaultParamOverridesDiscoverConditionalExtraPortOutputInStrictMode) {
    // Regression test for GTNH Eye of Harmony failed craft: a recipe with `in: []`, non-ambient
    // `extra_in`, and a conditional `extra_port` output gated on `param.mode == 'failed'` must be
    // discovered and solved in Strict mode when `req.default_param_overrides["mode"] = "failed"`.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "param_override_eoh", "name": "Param Override Extra Port Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "modes": {
          "options": [
            { "key": "normal", "label": "Normal" },
            { "key": "failed", "label": "Failed" }
          ]
        }
      },
      "parameters": {
        "mode": { "type": "enum", "label": "Mode", "option_set": "modes", "default": "normal" }
      },
      "profiles": {
        "eoh_prof": {
          "params": ["mode"],
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "h_in", "dir": "in", "resource": "hydrogen", "amount": "100" },
            { "id": "st_out", "dir": "out", "resource": "spacetime", "amount": "10",
              "enabled": "param.mode == 'failed'" }
          ]
        }
      },
      "resources": [
        { "id": "hydrogen",  "name": "Hydrogen" },
        { "id": "planet",    "name": "Planet Output" },
        { "id": "spacetime", "name": "Molten SpaceTime" }
      ],
      "machines": [
        { "id": "eoh", "name": "Eye of Harmony", "profile": "eoh_prof" }
      ],
      "recipes": [
        { "id": "sim_planet", "name": "Simulate Planet", "time": 1.0, "machines": ["eoh"],
          "in": [], "out": [["planet", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Without param override, spacetime is unreachable
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"hydrogen", true, true});
        req.targets.push_back({"spacetime", "20", gamedata::RateUnit::PerSecond, 20.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
    }

    // With default_param_overrides["mode"] = "failed", Strict mode discovers and solves it cleanly
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"hydrogen", true, true});
        req.targets.push_back({"spacetime", "20", gamedata::RateUnit::PerSecond, 20.0});
        req.default_param_overrides["mode"] = gamedata::ParamValue::string("failed");
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* sim = findActiveRecipe(res, "sim_planet");
        ASSERT_NE(sim, nullptr);
        EXPECT_NEAR(sim->machine_count, 2.0, 1e-4);
        EXPECT_NEAR(findUsedInputRate(res, "hydrogen"), 200.0, 1e-4);
    }
}

TEST(ProductionGeneratorTest, BalancedOutlierPowerCapRemainsWellConditioned) {
    // Regression test for GTNH UMV Dyson cone conditioning: an unused 1e18 W outlier recipe in
    // the cone must not divide real Stage 0b/1/2/3 objective coefficients below GLOP's 1e-7
    // dual tolerance or cause ABNORMAL failure.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "outlier_power_cond", "name": "Outlier Power Conditioning" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "cheap_prof":   { "craft_time": "recipe.time", "metrics": { "power": { "per_machine": "10.0" } } },
        "mid_prof":     { "craft_time": "recipe.time", "metrics": { "power": { "per_machine": "500.0" } } },
        "outlier_prof": { "craft_time": "recipe.time", "metrics": { "power": { "per_machine": "1e18" } } }
      },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "machines": [
        { "id": "cheap_m",   "name": "Cheap",   "profile": "cheap_prof" },
        { "id": "mid_m",     "name": "Mid",     "profile": "mid_prof" },
        { "id": "outlier_m", "name": "Outlier", "profile": "outlier_prof" }
      ],
      "recipes": [
        { "id": "r_cheap",   "name": "Cheap",   "time": 1.0, "machines": ["cheap_m"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] },
        { "id": "r_mid",     "name": "Mid",     "time": 1.0, "machines": ["mid_m"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] },
        { "id": "r_outlier", "name": "Outlier", "time": 1.0, "machines": ["outlier_m"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"ore", true, true});
    req.targets.push_back({"ingot", "5", gamedata::RateUnit::PerSecond, 5.0});
    req.objective = GeneratorObjectiveKind::Balanced;
    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NE(findActiveRecipe(res, "r_cheap"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "r_mid"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "r_outlier"), nullptr);
}

TEST(ProductionGeneratorTest, CatalyzedWorldExtractorCostAndFarkasMilpBanEnforcement) {
    // Part A: A catalyzed world extractor (in=[], extra_ports=[water, fert]) outputting raw biomass
    //         and fertilizer_item must carry a mild world-extraction raw cost so it does not undercut
    //         explicit external water/fert inputs via a free internal fertilizer-to-water loop.
    // Part B: A static perpetual-motion cell loop (cell -> air_cell -> cell + gas) whose recipes can
    //         run on EITHER a steam machine (adding an optional fluid-steam extra_port) OR an electric
    //         machine (no extra_port) must be caught by Farkas despite the steam fuel port, and
    //         Stage 3b MILP must strictly honor strictPerpetualBanRecs (never resurrecting it).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "farkas_and_world_ext", "name": "Farkas & World Extractor" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",  "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L", "display_scale": 1 }
      },
      "resources": [
        { "id": "water",     "name": "Water",     "kind": "fluid", "raw": true },
        { "id": "fert_liq",  "name": "Liq Fert",  "kind": "fluid" },
        { "id": "fert_item", "name": "Fert Item", "kind": "item" },
        { "id": "biomass",   "name": "Biomass",   "kind": "item" },
        { "id": "gas",       "name": "Gas",       "kind": "fluid" },
        { "id": "steam",     "name": "Steam",     "kind": "fluid" },
        { "id": "cell",      "name": "Empty Cell","kind": "item" },
        { "id": "air_cell",  "name": "Air Cell",  "kind": "item" },
        { "id": "product",   "name": "Product",   "kind": "fluid" }
      ],
      "profiles": {
        "farm_prof": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "w_in", "dir": "in", "resource": "water",    "amount": "100" },
            { "id": "f_in", "dir": "in", "resource": "fert_liq", "amount": "100" }
          ]
        },
        "steam_prof": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "s_in", "dir": "in", "resource": "steam", "amount": "10" }
          ]
        },
        "elec_prof": {
          "craft_time": "recipe.time"
        }
      },
      "machines": [
        { "id": "farm",   "name": "Farm",     "profile": "farm_prof" },
        { "id": "steam_m","name": "Steam M",  "profile": "steam_prof" },
        { "id": "elec_m", "name": "Elec M",   "profile": "elec_prof" }
      ],
      "recipes": [
        { "id": "grow_fert", "name": "Grow Fert", "time": 10.0, "machines": ["farm"],
          "in": [], "out": [["fert_item", 50.0]] },
        { "id": "grow_bio",  "name": "Grow Bio",  "time": 5.0,  "machines": ["farm"],
          "in": [], "out": [["biomass", 20.0]] },
        { "id": "fert_to_water", "name": "Fert->Water", "time": 1.0, "machines": ["elec_m"],
          "in": [["fert_item", 1.0]], "out": [["water", 1000.0]] },
        { "id": "fert_to_liq",   "name": "Fert->Liq",   "time": 1.0, "machines": ["elec_m"],
          "in": [["fert_item", 1.0]], "out": [["fert_liq", 200.0]] },
        { "id": "make_steam", "name": "Boiler", "time": 1.0, "machines": ["elec_m"],
          "in": [["water", 10.0]], "out": [["steam", 1000.0]] },
        { "id": "compress_air", "name": "Compress Air", "time": 0.5, "machines": ["steam_m", "elec_m"],
          "in": [["cell", 1.0]], "out": [["air_cell", 1.0]] },
        { "id": "split_air", "name": "Split Air", "time": 0.5, "machines": ["steam_m", "elec_m"],
          "in": [["air_cell", 1.0]], "out": [["cell", 1.0], ["gas", 500.0]] },
        { "id": "cell_seed", "name": "Cell Seed", "time": 1.0, "machines": ["elec_m"],
          "in": [["biomass", 1.0], ["cell", 1.0]], "out": [["cell", 1.0], ["biomass", 1.0]] },
        { "id": "make_product", "name": "Make Product", "time": 1.0, "machines": ["elec_m"],
          "in": [["biomass", 2.0], ["gas", 500.0]], "out": [["product", 100.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.include_extractor_nodes = true;
    req.inputs.push_back({"water", true, true});
    req.inputs.push_back({"fert_liq", true, true});
    req.inputs.push_back({"gas", true, true});
    req.inputs.push_back({"cell", true, true});
    req.targets.push_back({"product", "100", gamedata::RateUnit::PerSecond, 100.0});
    req.objective = GeneratorObjectiveKind::Balanced;
    req.simplicity_tolerance = 0.05;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    // Must draw external water, fert_liq, and gas (NOT synthesize them via grow_fert or air-cell loop!)
    EXPECT_GT(findUsedInputRate(res, "water"), 1.0);
    EXPECT_GT(findUsedInputRate(res, "fert_liq"), 1.0);
    EXPECT_GT(findUsedInputRate(res, "gas"), 100.0);
    EXPECT_EQ(findActiveRecipe(res, "grow_fert"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "compress_air"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "split_air"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "grow_bio"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "make_product"), nullptr);
}

TEST(ProductionGeneratorTest, Stage3cSevereTinySingleDownsizesWithinSimplicityBudgetAndIsOrderIndependent) {
    // Models GTNH PTFE Stage 3c tick-truncation downsizing:
    //   - Main load draws 200 EU/t (1.0 machine).
    //   - Side step at 0.006 machines on mega_m draws 10.67 EU/t (simulating floor-tick batching),
    //     while single_m runs at 0.556 machines (92x jump, <= 1 built) for 16.67 EU/t (+6.0 EU/t =
    //     +2.85% of factory power, 1.56x node power <= 1.65x), and mid_2x_m runs at 0.278 machines
    //     for 33.33 EU/t (3.12x node power > 1.65x, must be rejected).
    auto makeManifest = [](const std::string& machineListJson) {
        return std::string(R"JSON({
          "schema_version": 4,
          "game": { "id": "stage3c_severe_tiny", "name": "Stage 3c Severe Tiny" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resource_kinds": { "item": { "label": "Item", "display_unit": "", "display_scale": 1 } },
          "resources": [
            { "id": "ore",   "name": "Ore" },
            { "id": "main",  "name": "Main" },
            { "id": "side",  "name": "Side" }
          ],
          "metrics": {
            "power": { "label": "Power", "unit": "EU/t", "aggregate": "sum", "display": ["totals"] }
          },
          "profiles": {
            "p_base":   { "craft_time": "recipe.time",         "metrics": { "power": { "per_machine": "200.0" } } },
            "p_mega":   { "craft_time": "recipe.time * 0.006", "metrics": { "power": { "per_machine": "1778.333333" } } },
            "p_mid2x":  { "craft_time": "recipe.time * 0.278", "metrics": { "power": { "per_machine": "119.892086" } } },
            "p_single": { "craft_time": "recipe.time * 0.556", "metrics": { "power": { "per_machine": "29.982014" } } }
          },
          "machines": [
            { "id": "base_m",   "name": "Base",   "profile": "p_base" },
            { "id": "mega_m",   "name": "Mega",   "profile": "p_mega" },
            { "id": "mid_2x_m", "name": "Mid2x",  "profile": "p_mid2x" },
            { "id": "single_m", "name": "Single", "profile": "p_single" }
          ],
          "recipes": [
            { "id": "r_main", "name": "Main", "time": 1.0, "machines": ["base_m"],
              "in": [["ore", 1.0]], "out": [["main", 1.0]] },
            { "id": "r_side", "name": "Side", "time": 1.0, "machines": )JSON") + machineListJson + R"JSON(,
              "in": [["ore", 1.0]], "out": [["side", 1.0]] }
          ]
        })JSON";
    };

    for (const std::string& order : {
             std::string(R"(["mega_m", "mid_2x_m", "single_m"])"),
             std::string(R"(["single_m", "mid_2x_m", "mega_m"])")}) {
        auto pkg = loadPackageFromJson(makeManifest(order));
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        const auto index = CatalogIncidenceIndex::build(*pkg, globals);

        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.inputs.push_back({"ore", true, true});
        req.targets.push_back({"main", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.targets.push_back({"side", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.objective = GeneratorObjectiveKind::Balanced;
        req.simplicity_tolerance = 0.05;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        const auto* side = findActiveRecipe(res, "r_side");
        ASSERT_NE(side, nullptr);
        EXPECT_EQ(side->machine_id, "single_m");
        EXPECT_NEAR(side->machine_count, 0.556, 1e-3);

        // With simplicity_tolerance == 0, severe-tiny power budget is disabled -> stays on mega_m.
        req.simplicity_tolerance = 0.0;
        const auto resStrict = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(resStrict);
        const auto* sideStrict = findActiveRecipe(resStrict, "r_side");
        ASSERT_NE(sideStrict, nullptr);
        EXPECT_EQ(sideStrict->machine_id, "mega_m");
    }
}

TEST(ProductionGeneratorTest, MaterializedUpperBoundScalingSurvivesExtremeUnusedOutlier) {
    // An unused 1e12-cost outlier candidate in the cone must NOT crush active SCIP primaryRow
    // coefficients or inflate primaryAbsTol via global cost.maxAbsCoeff().
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "mat_ub_scaling", "name": "Materialized UB Scaling" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": { "item": { "label": "Item", "display_unit": "", "display_scale": 1 } },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "s1",    "name": "S1" },
        { "id": "s2",    "name": "S2" },
        { "id": "s3",    "name": "S3" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "machines": [{ "id": "m", "name": "Machine" }],
      "recipes": [
        { "id": "c1", "name": "C1", "time": 1.0, "machines": ["m"],
          "in": [["ore", 10.0]], "out": [["s1", 10.0]] },
        { "id": "c2", "name": "C2", "time": 1.0, "machines": ["m"],
          "in": [["s1", 10.0]], "out": [["s2", 10.0]] },
        { "id": "c3", "name": "C3", "time": 1.0, "machines": ["m"],
          "in": [["s2", 10.0]], "out": [["s3", 10.0]] },
        { "id": "c4", "name": "C4", "time": 1.0, "machines": ["m"],
          "in": [["s3", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "simple_direct", "name": "Simple", "time": 1.0, "machines": ["m"],
          "in": [["ore", 10.2]], "out": [["ingot", 10.0]] },
        { "id": "giant_outlier", "name": "Giant", "time": 1.0, "machines": ["m"],
          "in": [["ore", 1e12]], "out": [["ingot", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"ore", true, true});
    req.targets.push_back({"ingot", "10", gamedata::RateUnit::PerSecond, 10.0});
    req.objective = GeneratorObjectiveKind::MinimizeRawInputs;
    req.simplicity_tolerance = 0.05;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_EQ(res.stats.milp_status, GeneratorMilpStatus::Optimal);
    EXPECT_EQ(res.active_recipes.size(), 1u);
    EXPECT_NE(findActiveRecipe(res, "simple_direct"), nullptr);
    EXPECT_NEAR(res.primary_overhead_pct, 2.0, 0.2);
}

TEST(ProductionGeneratorTest, StageFWysiwygSuppressesPhantomDeficitSourcesOnClosedCycles) {
    // Closed catalyst loop with irrational-decimal stoichiometry (3 <-> 1/3) where IEEE-754
    // rounding can leave ~1e-13 residual deficit; Stage F must suppress phantom ResourceSource
    // terminals below relative gross-flow dust and preserve clean WYSIWYG parity.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "phantom_deficit_guard", "name": "Phantom Deficit Guard" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": { "item": { "label": "Item", "display_unit": "", "display_scale": 1 } },
      "resources": [
        { "id": "feed",  "name": "Feed" },
        { "id": "cat_a", "name": "Cat A" },
        { "id": "cat_b", "name": "Cat B" },
        { "id": "prod",  "name": "Prod" }
      ],
      "machines": [{ "id": "m", "name": "M" }],
      "recipes": [
        { "id": "step1", "name": "Step 1", "time": 1.0, "machines": ["m"],
          "in": [["feed", 7.0], ["cat_a", 3.0]], "out": [["cat_b", 7.0], ["prod", 7.0]] },
        { "id": "step2", "name": "Step 2", "time": 1.0, "machines": ["m"],
          "in": [["cat_b", 7.0]], "out": [["cat_a", 3.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.inputs.push_back({"feed", true, true});
    req.inputs.push_back({"cat_a", true, true});
    req.targets.push_back({"prod", "100", gamedata::RateUnit::PerSecond, 100.0});
    req.objective = GeneratorObjectiveKind::Balanced;

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NEAR(findUsedInputRate(res, "feed"), 100.0, 1e-4);
    EXPECT_DOUBLE_EQ(findUsedInputRate(res, "cat_a"), 0.0);
    // Verify no phantom ResourceSource node was spawned for cat_a
    ASSERT_NE(res.preview_graph, nullptr);
    for (const auto& node : res.preview_graph->getNodes()) {
        if (node.kind == NodeKind::ResourceSource) {
            EXPECT_NE(node.virtual_resource_key, "cat_a");
        }
    }
}

TEST(ProductionGeneratorTest, AutoRawCatalyzedWorldExtractorCostPreventsWaterSynthesisAndRawUndercut) {
    // In Auto-Raw mode, catalyzed world extractors (in: [] + non-energy extra_ports like crop farms)
    // must price their outputs at full world-extraction raw parity rather than discounted ready-intermediate
    // rates, so they neither undercut natural raws nor trigger zero-raw ambient-Water synthesis refineries.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "autoraw_world_ext_cost", "name": "AutoRaw World Extractor Cost" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",  "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L", "display_scale": 1 }
      },
      "resources": [
        { "id": "water",          "name": "Water",          "kind": "fluid", "raw": true },
        { "id": "ore",            "name": "Ore",            "kind": "item" },
        { "id": "quartz",         "name": "Quartz",         "kind": "item" },
        { "id": "fert",           "name": "Fertilizer",     "kind": "item" },
        { "id": "fert_liq",       "name": "Liquid Fert",    "kind": "fluid" },
        { "id": "oil_crop",       "name": "Oil Crop",       "kind": "item" },
        { "id": "bio_oil",        "name": "Bio Oil",        "kind": "fluid" },
        { "id": "target_product", "name": "Target Product", "kind": "item" }
      ],
      "profiles": {
        "farm_prof": {
          "craft_time": "recipe.time",
          "extra_ports": [
            { "id": "w_in", "dir": "in", "resource": "water",    "amount": "100" },
            { "id": "f_in", "dir": "in", "resource": "fert_liq", "amount": "100" }
          ]
        },
        "proc_prof": {
          "craft_time": "recipe.time"
        }
      },
      "machines": [
        { "id": "farm", "name": "Crop Farm", "profile": "farm_prof" },
        { "id": "proc", "name": "Processor", "profile": "proc_prof" }
      ],
      "recipes": [
        { "id": "ore_to_quartz", "name": "Ore->Quartz", "time": 2.0, "machines": ["proc"],
          "in": [["ore", 1.0]], "out": [["quartz", 1.0]] },
        { "id": "crop_farm", "name": "Quartz Crop Farm", "time": 1.0, "machines": ["farm"],
          "in": [], "out": [["quartz", 1.0]] },
        { "id": "fert_farm", "name": "Fert Crop Farm", "time": 1.0, "machines": ["farm"],
          "in": [], "out": [["fert", 20.0]] },
        { "id": "fert_to_liq", "name": "Fert->Liq", "time": 1.0, "machines": ["proc"],
          "in": [["fert", 1.0]], "out": [["fert_liq", 200.0]] },
        { "id": "oil_crop_farm", "name": "Oil Crop Farm", "time": 1.0, "machines": ["farm"],
          "in": [], "out": [["oil_crop", 1.0]] },
        { "id": "oil_press", "name": "Oil Press", "time": 1.0, "machines": ["proc"],
          "in": [["oil_crop", 1.0]], "out": [["bio_oil", 500.0]] },
        { "id": "oil_crack_water", "name": "Crack Oil->Water", "time": 1.0, "machines": ["proc"],
          "in": [["bio_oil", 500.0]], "out": [["water", 1000.0], ["fert_liq", 10.0]] },
        { "id": "make_target", "name": "Make Target", "time": 1.0, "machines": ["proc"],
          "in": [["quartz", 1.0]], "out": [["target_product", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // (a) When natural raw 'ore' is available in Auto-Raw mode, import 'ore' rather than
    //     building a self-sustaining crop_farm + oil_crop -> water zero-raw loop.
    for (GeneratorObjectiveKind obj :
         {GeneratorObjectiveKind::Balanced, GeneratorObjectiveKind::MinimizeRawInputs}) {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"target_product", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = obj;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "ore"), 10.0, 1e-3);
        EXPECT_NE(findActiveRecipe(res, "ore_to_quartz"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "crop_farm"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "oil_crop_farm"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "oil_crack_water"), nullptr);
    }

    // (b) When 'ore' is disabled so crop_farm is the sole producer of quartz, use crop_farm
    //     AND import ambient 'water' instead of building the oil_crop -> water synthesis loop.
    for (GeneratorObjectiveKind obj :
         {GeneratorObjectiveKind::Balanced, GeneratorObjectiveKind::MinimizeRawInputs}) {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.inputs.push_back({"ore", false, false});
        req.targets.push_back({"target_product", "10", gamedata::RateUnit::PerSecond, 10.0});
        req.objective = obj;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NE(findActiveRecipe(res, "crop_farm"), nullptr);
        EXPECT_GT(findUsedInputRate(res, "water"), 100.0);
        EXPECT_EQ(findActiveRecipe(res, "oil_crop_farm"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "oil_press"), nullptr);
        EXPECT_EQ(findActiveRecipe(res, "oil_crack_water"), nullptr);
    }
}

TEST(ProductionGeneratorTest, Tier1DiagnosticsRanksAndReportsMultipleBlockingPackFilters) {
    // Manifest order places "Max Tier" before "Bees" (even though "Bees" sorts earlier
    // alphabetically). When 3 direct recipes are blocked by "Max Tier" and 1 by "Bees",
    // Tier-1 diagnostics must rank "Max Tier" first and report both filters in plural form,
    // while preserving exact singular wording when only one filter blocks all recipes.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "tier1_multi_filter_diag", "name": "Tier-1 Multi-Filter Diag" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "recipe": {
          "tier": { "type": "number", "default": 1 },
          "is_bee": { "type": "bool", "default": false }
        }
      },
      "option_sets": {
        "tiers": {
          "attrs": { "t": { "type": "number", "default": 1 } },
          "options": [
            { "key": "ulv", "label": "ULV", "attrs": { "t": 0 } },
            { "key": "lv",  "label": "LV",  "attrs": { "t": 1 } },
            { "key": "hv",  "label": "HV",  "attrs": { "t": 3 } }
          ]
        }
      },
      "resource_kinds": {
        "item": { "label": "Item", "display_unit": "", "display_scale": 1 }
      },
      "recipe_picker": {
        "filters": [
          {
            "id": "max_tier", "label": "Max Tier", "type": "enum", "option_set": "tiers",
            "match": "recipe.tier <= option.t"
          },
          {
            "id": "bees", "label": "Bees", "type": "tristate",
            "match": "recipe.is_bee"
          }
        ]
      },
      "resources": [
        { "id": "raw_a",   "name": "Raw A",   "kind": "item" },
        { "id": "product", "name": "Product", "kind": "item" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler" }
      ],
      "recipes": [
        { "id": "r_hv_1", "name": "HV Craft 1", "time": 1.0, "machines": ["asm"],
          "in": [["raw_a", 1.0]], "out": [["product", 1.0]], "attrs": { "tier": 3, "is_bee": false } },
        { "id": "r_hv_2", "name": "HV Craft 2", "time": 2.0, "machines": ["asm"],
          "in": [["raw_a", 2.0]], "out": [["product", 1.0]], "attrs": { "tier": 3, "is_bee": false } },
        { "id": "r_hv_3", "name": "HV Craft 3", "time": 3.0, "machines": ["asm"],
          "in": [["raw_a", 3.0]], "out": [["product", 1.0]], "attrs": { "tier": 3, "is_bee": false } },
        { "id": "r_bee",  "name": "Bee Craft",  "time": 1.0, "machines": ["asm"],
          "in": [["raw_a", 1.0]], "out": [["product", 1.0]], "attrs": { "tier": 1, "is_bee": true } }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // (a) Single blocking filter (max_tier = ulv blocks all 4 recipes): singular wording preserved.
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"product", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.picker_filters.enum_filters["max_tier"] = "ulv";

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        ASSERT_FALSE(res.infeasibility.diagnostics.empty());
        EXPECT_EQ(res.infeasibility.diagnostics.front().summary,
                  "Target 'Product' is excluded by active pack filter (Max Tier).");
        EXPECT_NE(findFix(res.infeasibility, GeneratorFixKind::ClearPickerFilters), nullptr);
    }

    // (b) Multiple blocking filters (max_tier = lv blocks 3 at depth 0, bees = No blocks 1 at depth 0):
    //     plural wording, "Max Tier" ranked first, both listed, never falsely blaming only "Bees".
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"product", "1", gamedata::RateUnit::PerSecond, 1.0});
        req.picker_filters.enum_filters["max_tier"] = "lv";
        req.picker_filters.tristate_filters["bees"] = gamedata::RecipePickerTristate::No;

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::Infeasible);
        EXPECT_EQ(res.infeasibility.tier, 1);
        ASSERT_FALSE(res.infeasibility.diagnostics.empty());
        EXPECT_EQ(res.infeasibility.diagnostics.front().summary,
                  "Target 'Product' is excluded by active pack filters (Max Tier, Bees).");
        EXPECT_NE(findFix(res.infeasibility, GeneratorFixKind::ClearPickerFilters), nullptr);
    }
}

TEST(ProductionGeneratorTest, ComplexityWeightPrefersSimpleChainAndStage3cMachine) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "cw_gen_test", "name": "Complexity Weight Gen Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": {
        "tank": { "complexity_weight": 0.1 },
        "singleblock": { "complexity_weight": 1.0, "metrics": { "power": { "per_machine": "10" } } },
        "multiblock": { "complexity_weight": 6.0, "metrics": { "power": { "per_machine": "10" } } }
      },
      "resources": [
        { "id": "raw_f",  "name": "Raw Fluid",  "raw": true },
        { "id": "raw_c",  "name": "Raw Cell" },
        { "id": "prod_c", "name": "Prod Cell" },
        { "id": "prod_f", "name": "Prod Fluid" },
        { "id": "shared_out", "name": "Shared Out" }
      ],
      "machines": [
        { "id": "fluid_tank", "name": "Fluid Tank", "profile": "tank", "speed": 1.0 },
        { "id": "cr_sb",      "name": "CR SB",      "profile": "singleblock", "speed": 1.0 },
        { "id": "lcr_mb",     "name": "LCR MB",     "profile": "multiblock",  "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_direct_lcr", "name": "Direct LCR", "time": 1.0, "machines": ["lcr_mb"],
          "in": [["raw_f", 1.0]], "out": [["prod_f", 1.0]] },
        { "id": "r_can", "name": "Can Raw", "time": 0.1, "machines": ["fluid_tank"],
          "in": [["raw_f", 1.0]], "out": [["raw_c", 1.0]] },
        { "id": "r_cr_sb", "name": "CR SB", "time": 1.0, "machines": ["cr_sb"],
          "in": [["raw_c", 1.0]], "out": [["prod_c", 1.0]] },
        { "id": "r_uncan", "name": "Uncan Prod", "time": 0.1, "machines": ["fluid_tank"],
          "in": [["prod_c", 1.0]], "out": [["prod_f", 1.0]] },
        { "id": "r_shared", "name": "Shared Reaction", "time": 1.0, "machines": ["lcr_mb", "cr_sb"],
          "in": [["raw_f", 1.0]], "out": [["shared_out", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. Cross-recipe MILP: 1x cr_sb (1.0) + 2x fluid_tank (0.1 each) = 1.2 < 1x lcr_mb (6.0)
    {
        GeneratorRequest req;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.auto_raw_inputs = true;
        req.objective_metric_id = "power";
        req.targets.push_back({"prod_f", "0.05", gamedata::RateUnit::PerSecond, 0.05});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Success);
        bool usedCrSb = false;
        bool usedLcr = false;
        for (const auto& ar : res.active_recipes) {
            if (ar.machine_id == "cr_sb") usedCrSb = true;
            if (ar.machine_id == "lcr_mb") usedLcr = true;
        }
        EXPECT_TRUE(usedCrSb);
        EXPECT_FALSE(usedLcr);
    }

    // 2. Same-recipe Stage 3c / Pareto: both lcr_mb and cr_sb have identical speed & power,
    //    so Balanced picks lower complexity_weight (cr_sb).
    {
        GeneratorRequest req;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.auto_raw_inputs = true;
        req.objective_metric_id = "power";
        req.targets.push_back({"shared_out", "0.05", gamedata::RateUnit::PerSecond, 0.05});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Success);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes.front().machine_id, "cr_sb");
    }
}

TEST(ProductionGeneratorTest, Stage3cReusesStageDCandidatesAndRightsizesEnumTier) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "s3c_reuse_test", "name": "Stage 3c Reuse Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "tiers": {
          "attrs": { "t": { "type": "number", "default": 1 } },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1 } },
            { "key": "mv", "label": "MV", "attrs": { "t": 2 } },
            { "key": "hv", "label": "HV", "attrs": { "t": 3 } },
            { "key": "ev", "label": "EV", "attrs": { "t": 4 } }
          ]
        }
      },
      "globals": {
        "max_tier": { "type": "enum", "option_set": "tiers", "default": "ev" }
      },
      "parameters": {
        "vtier": { "type": "enum", "option_set": "tiers", "default": "ev",
                   "allowed_if": "option.t <= global.max_tier.t" }
      },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
      },
      "profiles": {
        "tiered": {
          "params": ["vtier"],
          "craft_time": "recipe.time / pow(2, param.vtier.t - 1)",
          "metrics": { "power": { "per_machine": "30 * pow(4, param.vtier.t - 1)" } }
        }
      },
      "resources": [
        { "id": "raw_a", "name": "Raw A", "raw": true },
        { "id": "out_b", "name": "Out B" }
      ],
      "machines": [
        { "id": "mach", "name": "Tiered Mach", "profile": "tiered", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_tiered", "name": "Tiered Craft", "time": 4.0, "machines": ["mach"],
          "in": [["raw_a", 1.0]], "out": [["out_b", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.auto_enum_params.insert("vtier");
    req.targets.push_back({"out_b", "0.2", gamedata::RateUnit::PerSecond, 0.2});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    ASSERT_EQ(res.active_recipes.size(), 1u);
    // 0.2/s * 4s = 0.8 LV machine (fits in 1 built machine at lowest power)
    const auto* nodeEval = res.preview_graph->getNodeEval(res.active_recipes.front().graph_node_id);
    ASSERT_NE(nodeEval, nullptr);
    auto it = nodeEval->resolved_params.find("vtier");
    ASSERT_NE(it, nodeEval->resolved_params.end());
    EXPECT_EQ(it->second.asString(), "lv");
    EXPECT_NEAR(res.active_recipes.front().machine_count, 0.8, 1e-5);
}

TEST(ProductionGeneratorTest, WideRatioStage23AndMilpRemainWysiwygValid) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wide_stage23_test", "name": "Wide Ratio Stage 2/3 Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
      },
      "profiles": {
        "gen": {
          "metrics": { "power": { "per_machine": "-10" } }
        },
        "proc": {
          "metrics": { "power": { "per_machine": "100" } }
        }
      },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",   "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "fuel",     "name": "Fuel",     "kind": "item",  "raw": true },
        { "id": "depleted", "name": "Depleted", "kind": "item" },
        { "id": "eu",       "name": "EU",       "kind": "power" }
      ],
      "machines": [
        { "id": "reactor",  "name": "Reactor",  "profile": "gen",  "speed": 1.0 },
        { "id": "reproc",   "name": "Reproc",   "profile": "proc", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_burn", "name": "Burn Fuel", "time": 1.0, "machines": ["reactor"],
          "in": [["fuel", 1.0]], "out": [["eu", 100000000.0], ["depleted", 0.5]] },
        { "id": "r_recycle", "name": "Recycle Depleted", "time": 1.0, "machines": ["reproc"],
          "in": [["depleted", 1.0]], "out": [["fuel", 0.8]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    req.auto_raw_inputs = true;
    req.enable_milp = true;
    req.targets.push_back({"eu", "100000000", gamedata::RateUnit::PerSecond, 100000000.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
}

TEST(ProductionGeneratorTest, HugeBatchSubNanomachineRecipeDoesNotSpawnGhostNode) {
    // Reproduces the GTNH UMV mega-reactor shape: a fast huge-batch alternate with a secondary
    // byproduct/trace recipe whose machine_count <= 1e-9 (zero in FactorySolver) must not
    // leave 0-built ghost nodes or break WYSIWYG verification on a normal-scale target.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sub_nano_ghost_test", "name": "Sub-Nanomachine Ghost Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
      },
      "profiles": {
        "std":  { "metrics": { "power": { "per_machine": "30" } } },
        "mega": { "complexity_weight": 10.0, "metrics": { "power": { "per_machine": "1" } } }
      },
      "resources": [
        { "id": "raw_a", "name": "Raw A", "raw": true },
        { "id": "side",  "name": "Side" },
        { "id": "prod",  "name": "Prod" }
      ],
      "machines": [
        { "id": "sb",   "name": "Singleblock", "profile": "std",  "speed": 1.0 },
        { "id": "mega", "name": "Mega",        "profile": "mega", "speed": 1000000.0 }
      ],
      "recipes": [
        { "id": "r_main", "name": "Main", "time": 1.0, "machines": ["sb"],
          "in": [["raw_a", 1.0]], "out": [["prod", 1.0]] },
        { "id": "r_side_mega", "name": "Mega Side", "time": 10.0, "machines": ["mega"],
          "in": [["raw_a", 10000.0]], "out": [["side", 10000.0], ["prod", 1e-5]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.targets.push_back({"prod", "10", gamedata::RateUnit::PerSecond, 10.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    for (const auto& ar : res.active_recipes) {
        EXPECT_GT(ar.machine_count, 1e-9) << "Ghost recipe emitted: " << ar.recipe_id;
    }
}

TEST(ProductionGeneratorTest, FreeAndAbundantPriorityDoNotCancelOutOnSingleInput) {
    // Reproduces Strict Cobblestone -> PolySilicon: a single-input factory has a simple direct
    // route (more raw, 1 machine, low power) and a bloated recycling route (less raw, 6 machines,
    // high power). Setting that sole input to Abundant (0.1x) or Free (0x) must steer Balanced
    // onto the simple direct route instead of cancelling out inside Stage 0b's rRef/mStar anchor.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "single_free_in_test", "name": "Single Free Input Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": {
        "p_direct": { "metrics": { "power": { "per_machine": "10" } } },
        "p_bloat":  { "metrics": { "power": { "per_machine": "2" } } }
      },
      "resources": [
        { "id": "cobble", "name": "Cobblestone" },
        { "id": "prod",   "name": "Product" }
      ],
      "machines": [
        { "id": "m_direct", "name": "Direct", "profile": "p_direct", "speed": 1.0 },
        { "id": "m_bloat",  "name": "Bloat",  "profile": "p_bloat",  "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_direct", "name": "Direct", "time": 1.0, "machines": ["m_direct"],
          "in": [["cobble", 1.0]], "out": [["prod", 1.0]] },
        { "id": "r_bloat", "name": "Bloat", "time": 6.0, "machines": ["m_bloat"],
          "in": [["cobble", 0.5]], "out": [["prod", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    auto runWithPrio = [&](GeneratorInputPriority prio) {
        GeneratorRequest req;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.auto_raw_inputs = false;
        req.targets.push_back({"prod", "1", gamedata::RateUnit::PerSecond, 1.0});
        GeneratorInputSpec inp;
        inp.resource_id = "cobble";
        inp.enabled = true;
        inp.unlimited = true;
        inp.priority = prio;
        req.inputs.push_back(inp);
        return ProductionGenerator::generate(pkg, req, index, globals);
    };

    // Normal (1x): raw-dominated (0.5 + 0.025*6 + 0.004*12 = 0.698 < 1.0 + 0.025 + 0.04 = 1.065)
    // -> picks bloated 0.5x-raw route (6 machines)
    const auto resNormal = runWithPrio(GeneratorInputPriority::Normal);
    ASSERT_EQ(resNormal.status, GeneratorStatus::Success);
    ASSERT_EQ(resNormal.active_recipes.size(), 1u);
    EXPECT_EQ(resNormal.active_recipes.front().recipe_id, "r_bloat");

    // Abundant (0.1x) on the ONLY input: rRef stays unshifted at 1.0, so priority does NOT cancel
    // out (0.1 + 0.025 + 0.04 = 0.165 < 0.05 + 0.15 + 0.048 = 0.248) -> picks direct 1-machine route
    const auto resAbund = runWithPrio(GeneratorInputPriority::Abundant);
    ASSERT_EQ(resAbund.status, GeneratorStatus::Success);
    ASSERT_EQ(resAbund.active_recipes.size(), 1u);
    EXPECT_EQ(resAbund.active_recipes.front().recipe_id, "r_direct");

    // Free (0x) on the ONLY input: raw cost is 0 -> optimizes machines + power -> direct route
    const auto resFree = runWithPrio(GeneratorInputPriority::Free);
    ASSERT_EQ(resFree.status, GeneratorStatus::Success);
    ASSERT_EQ(resFree.active_recipes.size(), 1u);
    EXPECT_EQ(resFree.active_recipes.front().recipe_id, "r_direct");
}

TEST(ProductionGeneratorTest, MilpBudgetRowAndBigMActRowPreventPostMilpPolishMismatch) {
    // Reproduces the naqfuel_mk3_eu failure mode: a small primary objective budget (~3.5)
    // alongside a huge-cost outlier candidate (cost ~1e7) and a fewer-node shortcut that
    // exceeds the 5% simplicity budget (+15%). With RHS==1.0 budget normalization and
    // tightened xUbK, SCIP respects the primary budget and Post-MILP Polish succeeds.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_budget_scale_test", "name": "MILP Budget Scale Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
      },
      "profiles": {
        "p_std":   { "metrics": { "power": { "per_machine": "10" } } },
        "p_giant": { "metrics": { "power": { "per_machine": "1e8" } } }
      },
      "resources": [
        { "id": "raw_good",    "name": "Raw Good",    "raw": true },
        { "id": "raw_mid",     "name": "Raw Mid",     "raw": true },
        { "id": "raw_outlier", "name": "Raw Outlier", "raw": true },
        { "id": "inter",       "name": "Intermediate" },
        { "id": "prod",        "name": "Product" }
      ],
      "machines": [
        { "id": "m_std",   "name": "Std",   "profile": "p_std",   "speed": 1.0 },
        { "id": "m_giant", "name": "Giant", "profile": "p_giant", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_step1", "name": "Step1", "time": 1.0, "machines": ["m_std"],
          "in": [["raw_good", 1.0]], "out": [["inter", 1.0]] },
        { "id": "r_step2", "name": "Step2", "time": 1.0, "machines": ["m_std"],
          "in": [["inter", 1.0]], "out": [["prod", 1.0]] },
        { "id": "r_over_budget_1node", "name": "OverBudget1Node", "time": 1.0, "machines": ["m_std"],
          "in": [["raw_mid", 1.15]], "out": [["prod", 1.0]] },
        { "id": "r_outlier", "name": "Outlier", "time": 1.0, "machines": ["m_giant"],
          "in": [["raw_outlier", 1e7]], "out": [["prod", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.simplicity_tolerance = 0.05;
    req.auto_raw_inputs = true;
    req.targets.push_back({"prod", "3", gamedata::RateUnit::PerSecond, 3.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    EXPECT_LE(res.primary_overhead_pct, 5.5);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
}

TEST(ProductionGeneratorTest, LocalMilpRowScalingAndScaledZeroEpsSupportPreventFalseInfeasible) {
    // Reproduces the wide-ratio Dyson failure mode: a large cone with a tiny-rate sub-chain
    // (~1e-6) alongside bulk flow (~1e4) must not falsely prove INFEASIBLE inside SCIP.
    std::string recipesJson;
    recipesJson += R"({"id":"r_main","name":"Main","time":1.0,"machines":["m_std"],)"
                   R"("in":[["bulk_in",1000.0],["trace_mid",1e-5]],"out":[["prod",1.0]]},)";
    recipesJson += R"({"id":"r_trace","name":"Trace","time":1.0,"machines":["m_std"],)"
                   R"("in":[["trace_in",1.0]],"out":[["trace_mid",1.0]]})";
    for (int i = 0; i < 260; ++i) {
        recipesJson += R"(,{"id":"r_alt_)" + std::to_string(i) +
                       R"(","name":"Alt","time":1.0,"machines":["m_std"],)"
                       R"("in":[["bulk_in",1200.0],["trace_in",)" + std::to_string(1e-4 + i * 1e-6) +
                       R"(]],"out":[["prod",1.0]]})";
    }
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "local_row_scale_test", "name": "Local Row Scale Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": { "p_std": { "metrics": { "power": { "per_machine": "10" } } } },
      "resources": [
        { "id": "bulk_in",   "name": "Bulk In",   "raw": true },
        { "id": "trace_in",  "name": "Trace In",  "raw": true },
        { "id": "trace_mid", "name": "Trace Mid" },
        { "id": "prod",      "name": "Prod" }
      ],
      "machines": [
        { "id": "m_std", "name": "Std", "profile": "p_std", "speed": 1.0 }
      ],
      "recipes": [)JSON" + recipesJson + R"JSON(]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.targets.push_back({"prod", "10", gamedata::RateUnit::PerSecond, 10.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
}

TEST(ProductionGeneratorTest, Pass3bRoundRobinAndActiveCoProductEnrichmentPreferSimpleAdapterOverDetour) {
    // Reproduces the ilmenite_ore_hv_ti_ingot pattern: a busy byproduct co_busy has many
    // multi-input feedback recipes that would starve a greedy Pass 3b budget before reaching
    // co_cell, whose simple 1-input adapter must beat a multi-input expensive cycle.
    std::string recipesJson;
    recipesJson += R"({"id":"r_main","name":"Main","time":1.0,"machines":["m_std"],)"
                   R"("in":[["ore",1.0],["cl_gas",1.0]],"out":[["prod",1.0],["co_busy",1.0],["co_cell",1.0]]},)";
    recipesJson += R"({"id":"r_detour","name":"Detour","time":10.0,"machines":["m_hot"],)"
                   R"("in":[["co_cell",1.0],["co_busy",1.0],["aux",1.0]],"out":[["cl_gas",1.0]]},)";
    recipesJson += R"({"id":"r_uncan_simple","name":"UncanSimple","time":0.5,"machines":["m_std"],)"
                   R"("in":[["co_cell",1.0]],"out":[["cl_gas",1.0]]})";
    for (int i = 0; i < 60; ++i) {
        recipesJson += R"(,{"id":"r_busy_)" + std::to_string(i) +
                       R"(","name":"Busy","time":2.0,"machines":["m_std"],)"
                       R"("in":[["co_busy",1.0],["aux",)" + std::to_string(1.0 + i * 0.1) +
                       R"(]],"out":[["cl_gas",0.1]]})";
    }
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "pass3b_rr_test", "name": "Pass 3b Round-Robin Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": {
        "p_std": { "metrics": { "power": { "per_machine": "10" } } },
        "p_hot": { "metrics": { "power": { "per_machine": "500" } } }
      },
      "resources": [
        { "id": "ore",     "name": "Ore",     "raw": true },
        { "id": "aux",     "name": "Aux",     "raw": true },
        { "id": "cl_gas",  "name": "Cl Gas",  "raw": true },
        { "id": "co_busy", "name": "Co Busy" },
        { "id": "co_cell", "name": "Co Cell" },
        { "id": "prod",    "name": "Prod" }
      ],
      "machines": [
        { "id": "m_std", "name": "Std", "profile": "p_std", "speed": 1.0 },
        { "id": "m_hot", "name": "Hot", "profile": "p_hot", "speed": 1.0 }
      ],
      "recipes": [)JSON" + recipesJson + R"JSON(]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = false;
    for (const char* inp : {"ore", "aux", "cl_gas"}) {
        GeneratorInputSpec is;
        is.resource_id = inp;
        is.enabled = true;
        is.unlimited = true;
        req.inputs.push_back(is);
    }
    req.targets.push_back({"prod", "2", gamedata::RateUnit::PerSecond, 2.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    bool usedSimple = false;
    bool usedDetour = false;
    for (const auto& ar : res.active_recipes) {
        if (ar.recipe_id == "r_uncan_simple") usedSimple = true;
        if (ar.recipe_id == "r_detour") usedDetour = true;
    }
    EXPECT_TRUE(usedSimple);
    EXPECT_FALSE(usedDetour);
    EXPECT_TRUE(res.wysiwyg_verified);
}

TEST(ProductionGeneratorTest, AllowWithPenaltyTamesByproductVoidingLoopWhileMinimizeStrictStillMinimizes) {
    // Reproduces the tungstate Nitrogen-voiding ABS loop: a zero-net-product cycle burns
    // huge machines and power solely to consume an excess byproduct n2.
    // Under AllowWithPenalty (Balanced and MinimizeRawInputs), Stage 2 must NOT activate it.
    // Under MinimizeStrict, Stage 1 minimizes excess byproducts and MUST activate it.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "byp_void_loop_test", "name": "Byproduct Voiding Loop Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
      },
      "profiles": {
        "p_std":  { "metrics": { "power": { "per_machine": "100" } } },
        "p_void": { "metrics": { "power": { "per_machine": "50000" } } }
      },
      "resources": [
        { "id": "ore",  "name": "Ore",  "raw": true },
        { "id": "n2",   "name": "N2" },
        { "id": "mid",  "name": "Mid" },
        { "id": "prod", "name": "Prod" }
      ],
      "machines": [
        { "id": "m_std",  "name": "Std",  "profile": "p_std",  "speed": 1.0 },
        { "id": "m_void", "name": "Void", "profile": "p_void", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_main", "name": "Main", "time": 1.0, "machines": ["m_std"],
          "in": [["ore", 1.0]], "out": [["prod", 1.0], ["n2", 1.0]] },
        { "id": "r_void_a", "name": "VoidA", "time": 100.0, "machines": ["m_void"],
          "in": [["n2", 1.0], ["ore", 1.0]], "out": [["mid", 1.0]] },
        { "id": "r_void_b", "name": "VoidB", "time": 100.0, "machines": ["m_void"],
          "in": [["mid", 1.0]], "out": [["ore", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    auto runCase = [&](GeneratorObjectiveKind obj, GeneratorByproductPolicy byp) {
        GeneratorRequest req;
        req.objective = obj;
        req.byproduct_policy = byp;
        req.auto_raw_inputs = true;
        req.targets.push_back({"prod", "1", gamedata::RateUnit::PerSecond, 1.0});
        return ProductionGenerator::generate(pkg, req, index, globals);
    };
    auto hasVoid = [](const GeneratorResult& res) {
        for (const auto& ar : res.active_recipes) {
            if (ar.recipe_id == "r_void_a" || ar.recipe_id == "r_void_b") return true;
        }
        return false;
    };

    const auto resBalAllow = runCase(GeneratorObjectiveKind::Balanced, GeneratorByproductPolicy::AllowWithPenalty);
    ASSERT_EQ(resBalAllow.status, GeneratorStatus::Success);
    EXPECT_FALSE(hasVoid(resBalAllow));
    EXPECT_TRUE(resBalAllow.wysiwyg_verified);

    const auto resRawAllow = runCase(GeneratorObjectiveKind::MinimizeRawInputs, GeneratorByproductPolicy::AllowWithPenalty);
    ASSERT_EQ(resRawAllow.status, GeneratorStatus::Success);
    EXPECT_FALSE(hasVoid(resRawAllow));
    EXPECT_TRUE(resRawAllow.wysiwyg_verified);

    const auto resStrict = runCase(GeneratorObjectiveKind::Balanced, GeneratorByproductPolicy::MinimizeStrict);
    ASSERT_EQ(resStrict.status, GeneratorStatus::Success);
    EXPECT_TRUE(hasVoid(resStrict));
    EXPECT_TRUE(resStrict.wysiwyg_verified);
}

TEST(ProductionGeneratorTest, Stage3cRightsizesSubNanomachineBatchAndBoundedRateInvariantTickTruncation) {
    // Part A: A 0-built sub-nanomachine mega reactor (curMach <= 1e-9) should still be
    // downsized by Stage 3c into a normal singleblock with real utilization.
    {
        const std::string manifest = R"JSON({
          "schema_version": 4,
          "game": { "id": "stage3c_subnano_test", "name": "Stage 3c Sub-Nano Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "metrics": {
            "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "EU/t" }
          },
          "profiles": {
            "p_sb":   { "complexity_weight": 1.0, "metrics": { "power": { "per_machine": "10" } } },
            "p_mega": { "complexity_weight": 5.0, "metrics": { "power": { "per_machine": "100" } } }
          },
          "resources": [
            { "id": "in_a", "name": "In A", "raw": true },
            { "id": "prod", "name": "Prod" }
          ],
          "machines": [
            { "id": "sb",   "name": "Singleblock", "profile": "p_sb",   "speed": 1.0 },
            { "id": "mega", "name": "Mega",        "profile": "p_mega", "speed": 1e12 }
          ],
          "recipes": [
            { "id": "r_a", "name": "A", "time": 1.0, "machines": ["mega", "sb"],
              "in": [["in_a", 1.0]], "out": [["prod", 1.0]] }
          ]
        })JSON";

        auto pkg = loadPackageFromJson(manifest);
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        const auto index = CatalogIncidenceIndex::build(*pkg, globals);

        GeneratorRequest req;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.auto_raw_inputs = true;
        req.targets.push_back({"prod", "0.1", gamedata::RateUnit::PerSecond, 0.1});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Success);
        ASSERT_EQ(res.active_recipes.size(), 1u);
        EXPECT_EQ(res.active_recipes.front().machine_id, "sb");
        EXPECT_TRUE(res.wysiwyg_verified);
    }

    // Part B: Bounded rate_invariant increase (1.80x, inside [1.65, 1.95]) for severe tiny single
    // (< 0.05) with >= 4x utilization jump in Balanced mode when total factory power budget permits.
    {
        const std::string manifest = R"JSON({
          "schema_version": 4,
          "game": { "id": "stage3c_rateinv_inc_test", "name": "Stage 3c RateInv Inc Test" },
          "units": { "recipe_time": "s", "default_rate": "s" },
          "resource_kinds": {
            "item":   { "label": "Item",   "display_unit": "",     "display_scale": 1 },
            "energy": { "label": "Energy", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
          },
          "resources": [
            { "id": "eu",      "name": "EU",      "kind": "energy" },
            { "id": "fuel",    "name": "Fuel",    "raw": true },
            { "id": "raw_a",   "name": "Raw A",   "raw": true },
            { "id": "raw_b",   "name": "Raw B",   "raw": true },
            { "id": "mid_a",   "name": "Mid A" },
            { "id": "prod",    "name": "Prod" }
          ],
          "profiles": {
            "p_gen":   {},
            "p_heavy": { "complexity_weight": 5.0 },
            "p_small": { "complexity_weight": 1.0 }
          },
          "machines": [
            { "id": "gen",   "name": "Generator", "profile": "p_gen",   "speed": 1.0 },
            { "id": "heavy", "name": "Heavy",     "profile": "p_heavy", "speed": 1.0 },
            { "id": "small", "name": "Small",     "profile": "p_small", "speed": 1.0 }
          ],
          "recipes": [
            { "id": "r_gen", "name": "Gen", "time": 1.0, "machines": ["gen"],
              "in": [["fuel", 1.0]], "out": [["eu", 100.0]] },
            { "id": "r_main", "name": "Main", "time": 1.0, "machines": ["small"],
              "in": [["raw_b", 1.0], ["mid_a", 0.01], ["eu", 5000.0]], "out": [["prod", 1.0]] },
            { "id": "r_mid_heavy", "name": "Mid", "time": 1.0, "machines": ["heavy"],
              "in": [["raw_a", 1.0], ["eu", 1000.0]], "out": [["mid_a", 1.0]] },
            { "id": "r_mid_small", "name": "Mid", "time": 50.0, "machines": ["small"],
              "in": [["raw_a", 1.0], ["eu", 1800.0]], "out": [["mid_a", 1.0]] }
          ]
        })JSON";

        auto pkg = loadPackageFromJson(manifest);
        const auto globals = gamedata::resolveProjectGlobals(*pkg);
        const auto index = CatalogIncidenceIndex::build(*pkg, globals);

        GeneratorRequest req;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.simplicity_tolerance = 0.05;
        req.auto_raw_inputs = true;
        req.targets.push_back({"prod", "1", gamedata::RateUnit::PerSecond, 1.0});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Success);
        EXPECT_TRUE(res.wysiwyg_verified);
        EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    }
}

TEST(ProductionGeneratorTest, MilpLocalEquilibratedHintRemainsFeasibleWithTraceByproduct) {
    // Wide-ratio chain combining a massive energy output (1e8/s) with a tiny trace byproduct
    // (1e-6/s) ensures solveMilpSubset's local-scaled hint snap handles trace-row equilibration
    // cleanly without falling back to LP.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_trace_hint_test", "name": "MILP Trace Hint Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":   { "label": "Item",   "display_unit": "",   "display_scale": 1 },
        "energy": { "label": "Energy", "display_unit": "EU", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "fuel",  "name": "Fuel", "raw": true },
        { "id": "mid",   "name": "Mid" },
        { "id": "trace", "name": "Trace" },
        { "id": "eu",    "name": "EU",   "kind": "energy" }
      ],
      "machines": [
        { "id": "m1", "name": "M1", "speed": 1.0 },
        { "id": "m2", "name": "M2", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_prep", "name": "Prep", "time": 1.0, "machines": ["m1"],
          "in": [["fuel", 1.0]], "out": [["mid", 1.0], ["trace", 1e-6]] },
        { "id": "r_burn", "name": "Burn", "time": 1.0, "machines": ["m2"],
          "in": [["mid", 1.0]], "out": [["eu", 1e8]] },
        { "id": "r_burn_alt", "name": "Burn Alt", "time": 2.0, "machines": ["m2"],
          "in": [["mid", 1.1]], "out": [["eu", 1e8]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.enable_milp = true;
    req.targets.push_back({"eu", "1e8", gamedata::RateUnit::PerSecond, 1e8});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    EXPECT_EQ(res.active_recipes.size(), 2u);
}

TEST(ProductionGeneratorTest, StrictFarkasPeelsDeadEndVolumeExpandersToBanTruePerpetualCycle) {
    // In Strict mode, a 2-step matter-duplicating cycle (a -> b, b -> 2 a) feeds a huge
    // volume-expanding dead-end converter (1 a -> 1000 vapor). The Farkas core peel must
    // strip the dead-end converter so it bans a recipe inside the true perpetual cycle and
    // forces real consumption of the listed feedstock.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "farkas_peel_test", "name": "Farkas Peel Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "feed",  "name": "Feed" },
        { "id": "a",     "name": "A" },
        { "id": "b",     "name": "B" },
        { "id": "vapor", "name": "Vapor" }
      ],
      "machines": [
        { "id": "m1", "name": "M1", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_legit", "name": "Legit", "time": 1.0, "machines": ["m1"],
          "in": [["feed", 1.0]], "out": [["a", 1.0]] },
        { "id": "r_dup_1", "name": "Dup1", "time": 1.0, "machines": ["m1"],
          "in": [["a", 1.0]], "out": [["b", 1.0]] },
        { "id": "r_dup_2", "name": "Dup2", "time": 1.0, "machines": ["m1"],
          "in": [["b", 1.0]], "out": [["a", 2.0]] },
        { "id": "r_expand", "name": "Expand", "time": 1.0, "machines": ["m1"],
          "in": [["a", 1.0]], "out": [["vapor", 1000.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = false;
    GeneratorInputSpec inp;
    inp.resource_id = "feed";
    inp.enabled = true;
    inp.unlimited = true;
    req.inputs.push_back(inp);
    req.targets.push_back({"vapor", "1000", gamedata::RateUnit::PerSecond, 1000.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    EXPECT_TRUE(res.wysiwyg_verified);
    double feedUsed = 0.0;
    for (const auto& ui : res.used_inputs) {
        if (ui.resource_id == "feed") feedUsed = ui.rate_per_s;
    }
    EXPECT_NEAR(feedUsed, 1.0, 1e-4);
}

TEST(ProductionGeneratorTest, BalancedMilpPowerWeightPreventsGratuitousOverclockForComplexityWeight) {
    // Two compatible machines for the same recipe: m_low (cw=3.0, 100 W, 0.5x speed) vs
    // m_high (cw=1.0, 200 W, 1.0x speed) on a single 1-node line. With balanced power weight
    // scaled by max(1, lpEff/avg, 0.5*lambda*lpActiveNodes), Balanced MILP should not spend
    // +100% power merely to win a small complexity_weight difference.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "bal_milp_pwr_cw_test", "name": "Balanced MILP Power CW Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": {
        "p_low":  { "complexity_weight": 3.0, "metrics": { "power": { "per_machine": "100" } } },
        "p_high": { "complexity_weight": 1.0, "metrics": { "power": { "per_machine": "400" } } }
      },
      "resources": [
        { "id": "ore",  "name": "Ore", "raw": true },
        { "id": "prod", "name": "Prod" }
      ],
      "machines": [
        { "id": "m_low",  "name": "Low Power",  "profile": "p_low",  "speed": 1.0 },
        { "id": "m_high", "name": "High Power", "profile": "p_high", "speed": 2.0 }
      ],
      "recipes": [
        { "id": "r_make", "name": "Make", "time": 1.0, "machines": ["m_low", "m_high"],
          "in": [["ore", 1.0]], "out": [["prod", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.enable_milp = true;
    req.targets.push_back({"prod", "1", gamedata::RateUnit::PerSecond, 1.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    ASSERT_EQ(res.active_recipes.size(), 1u);
    EXPECT_EQ(res.active_recipes.front().machine_id, "m_low");
    EXPECT_TRUE(res.wysiwyg_verified);
}

TEST(ProductionGeneratorTest, Stage3cDownsizesWhenOmittedOutputsArePureUnusedExcess) {
    // Recipe runs on a profile whose extra_port emits an unused byproduct ("junk") only on the
    // oversized machine. When 100% of "junk" is pure unconsumed excess, Stage 3c should allow
    // downsizing to the smaller machine that omits that extra output.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "stage3c_omit_excess_test", "name": "Stage 3c Omit Excess Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "metrics": {
        "power": { "label": "Power", "aggregate": "sum", "display": ["totals"], "unit": "W" }
      },
      "profiles": {
        "p_big": {
          "complexity_weight": 5.0,
          "metrics": { "power": { "per_machine": "1000" } },
          "extra_ports": [
            { "id": "junk_out", "dir": "out", "resource": "junk", "amount": "1" }
          ]
        },
        "p_small": {
          "complexity_weight": 1.0,
          "metrics": { "power": { "per_machine": "10" } }
        }
      },
      "resources": [
        { "id": "ore",  "name": "Ore", "raw": true },
        { "id": "prod", "name": "Prod" },
        { "id": "junk", "name": "Junk" }
      ],
      "machines": [
        { "id": "m_big",   "name": "Big",   "profile": "p_big",   "speed": 100.0 },
        { "id": "m_small", "name": "Small", "profile": "p_small", "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_make", "name": "Make", "time": 1.0, "machines": ["m_big", "m_small"],
          "in": [["ore", 1.0]], "out": [["prod", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.auto_raw_inputs = true;
    req.targets.push_back({"prod", "0.5", gamedata::RateUnit::PerSecond, 0.5});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success);
    ASSERT_EQ(res.active_recipes.size(), 1u);
    EXPECT_EQ(res.active_recipes.front().machine_id, "m_small");
    EXPECT_TRUE(res.wysiwyg_verified);
}

TEST(ProductionGeneratorTest, CoProductAutoRefinesIntermediateWithoutBuyingExtraPrimaryOre) {
    // Coupled primary + salt co-product:
    //   ore (1) -> primary (1) + salt (1)
    //   salt (1) + acid (0.2) -> coprod (1)
    // Plus an independent direct route (ore_b -> coprod) that must NOT be bought.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "coprod_refine_test", "name": "Co-product Refine Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",     "name": "Ore",     "raw": true },
        { "id": "acid",    "name": "Acid",    "raw": true },
        { "id": "ore_b",   "name": "Ore B",   "raw": true },
        { "id": "primary", "name": "Primary" },
        { "id": "salt",    "name": "Salt" },
        { "id": "coprod",  "name": "Co-product" }
      ],
      "machines": [
        { "id": "smelter", "name": "Smelter" },
        { "id": "refiner", "name": "Refiner" }
      ],
      "recipes": [
        { "id": "smelt_ore", "name": "Smelt Ore", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 1.0]], "out": [["primary", 1.0], ["salt", 1.0]] },
        { "id": "refine_salt", "name": "Refine Salt", "time": 1.0, "machines": ["refiner"],
          "in": [["salt", 1.0], ["acid", 0.2]], "out": [["coprod", 1.0]] },
        { "id": "direct_coprod", "name": "Direct Co-product", "time": 1.0, "machines": ["smelter"],
          "in": [["ore_b", 1.0]], "out": [["coprod", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = true;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.targets.push_back({"primary", "1", gamedata::RateUnit::PerSecond, 1.0, GeneratorTargetMode::Fixed});
    req.targets.push_back({"coprod", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    EXPECT_NEAR(findUsedInputRate(res, "ore"), 1.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "acid"), 0.2, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "ore_b"), 0.0, 1e-6);
    EXPECT_NE(findActiveRecipe(res, "refine_salt"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "direct_coprod"), nullptr);

    bool foundCoProd = false;
    for (const auto& pt : res.produced_targets) {
        if (pt.resource_id == "coprod") {
            foundCoProd = true;
            EXPECT_TRUE(pt.is_coproduct);
            EXPECT_NEAR(pt.rate_per_s, 1.0, 1e-4);
        }
    }
    EXPECT_TRUE(foundCoProd);
    for (const auto& ex : res.excess_byproducts) {
        if (ex.resource_id == "salt") {
            EXPECT_LT(ex.rate_per_s, 1e-5);
        }
        EXPECT_NE(ex.resource_id, "coprod");
    }
}

TEST(ProductionGeneratorTest, MultipleCoProductsStayStrictlyBoundedAgainstJointYieldRay) {
    // Joint-yield multi-co-product hazard:
    //   ore (1) -> primary (1) + salt_a (1) + salt_b (1)
    //   raw_x (1) -> salt_a (1) + salt_b (1)   (cheap combined route that would create an
    //                                           unbounded ray if credits weren't jointly scaled!)
    //   salt_a + acid (0.1) -> prod_a (1)
    //   salt_b + acid (0.1) -> prod_b (1)
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "coprod_joint_ray_test", "name": "Co-product Joint Ray Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",     "name": "Ore",     "raw": true },
        { "id": "raw_x",   "name": "Raw X",   "raw": true },
        { "id": "acid",    "name": "Acid",    "raw": true },
        { "id": "primary", "name": "Primary" },
        { "id": "salt_a",  "name": "Salt A" },
        { "id": "salt_b",  "name": "Salt B" },
        { "id": "prod_a",  "name": "Prod A" },
        { "id": "prod_b",  "name": "Prod B" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "smelt_ore", "name": "Smelt Ore", "time": 1.0, "machines": ["m"],
          "in": [["ore", 1.0]], "out": [["primary", 1.0], ["salt_a", 1.0], ["salt_b", 1.0]] },
        { "id": "cheap_joint", "name": "Cheap Joint", "time": 1.0, "machines": ["m"],
          "in": [["raw_x", 1.0]], "out": [["salt_a", 1.0], ["salt_b", 1.0]] },
        { "id": "ref_a", "name": "Refine A", "time": 1.0, "machines": ["m"],
          "in": [["salt_a", 1.0], ["acid", 0.1]], "out": [["prod_a", 1.0]] },
        { "id": "ref_b", "name": "Refine B", "time": 1.0, "machines": ["m"],
          "in": [["salt_b", 1.0], ["acid", 0.1]], "out": [["prod_b", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = true;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.targets.push_back({"primary", "1", gamedata::RateUnit::PerSecond, 1.0, GeneratorTargetMode::Fixed});
    req.targets.push_back({"prod_a", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});
    req.targets.push_back({"prod_b", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    EXPECT_NEAR(findUsedInputRate(res, "ore"), 1.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "raw_x"), 0.0, 1e-6);
    EXPECT_EQ(findActiveRecipe(res, "cheap_joint"), nullptr);

    double gotA = 0.0, gotB = 0.0;
    for (const auto& pt : res.produced_targets) {
        if (pt.resource_id == "prod_a") gotA = pt.rate_per_s;
        if (pt.resource_id == "prod_b") gotB = pt.rate_per_s;
    }
    EXPECT_NEAR(gotA, 1.0, 1e-4);
    EXPECT_NEAR(gotB, 1.0, 1e-4);
}

TEST(ProductionGeneratorTest, CoProductAutoPreservesRefiningChainThroughMilp) {
    // 2-step downstream refining chain with MILP enabled & high node weight (default 4.0):
    // MILP must keep the refining sub-chain alive rather than stripping it to save 2 nodes.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "coprod_milp_chain_test", "name": "Co-product MILP Chain Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",      "name": "Ore",      "raw": true },
        { "id": "acid",     "name": "Acid",     "raw": true },
        { "id": "primary",  "name": "Primary" },
        { "id": "salt",     "name": "Salt" },
        { "id": "crude_pd", "name": "Crude Pd" },
        { "id": "pd_dust",  "name": "Pd Dust" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "smelt_ore", "name": "Smelt Ore", "time": 1.0, "machines": ["m"],
          "in": [["ore", 1.0]], "out": [["primary", 1.0], ["salt", 1.0]] },
        { "id": "step1", "name": "Salt->Crude", "time": 1.0, "machines": ["m"],
          "in": [["salt", 1.0], ["acid", 0.1]], "out": [["crude_pd", 1.0]] },
        { "id": "step2", "name": "Crude->Pd", "time": 1.0, "machines": ["m"],
          "in": [["crude_pd", 1.0]], "out": [["pd_dust", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = true;
    req.enable_milp = true;
    req.milp_node_weight = 4.0;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.targets.push_back({"primary", "1", gamedata::RateUnit::PerSecond, 1.0, GeneratorTargetMode::Fixed});
    req.targets.push_back({"pd_dust", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);

    EXPECT_NE(findActiveRecipe(res, "step1"), nullptr);
    EXPECT_NE(findActiveRecipe(res, "step2"), nullptr);
    EXPECT_NEAR(findUsedInputRate(res, "ore"), 1.0, 1e-4);

    double gotPd = 0.0;
    for (const auto& pt : res.produced_targets) {
        if (pt.resource_id == "pd_dust") gotPd = pt.rate_per_s;
    }
    EXPECT_NEAR(gotPd, 1.0, 1e-4);
}

TEST(ProductionGeneratorTest, InputCappedAutoOnlyTargetsMaximizeOutputsCleanly) {
    // Zero Fixed targets + finite capped ore (<= 10/s) + two Auto targets.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "coprod_auto_only_test", "name": "Auto-Only Capped Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",    "name": "Ore",    "raw": true },
        { "id": "prod_a", "name": "Prod A" },
        { "id": "prod_b", "name": "Prod B" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "crush", "name": "Crush Ore", "time": 1.0, "machines": ["m"],
          "in": [["ore", 2.0]], "out": [["prod_a", 1.0], ["prod_b", 2.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // 1. Finite input cap -> maximizes outputs cleanly
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.inputs.push_back({"ore", true, false, "10", gamedata::RateUnit::PerSecond, 10.0});
        req.targets.push_back({"prod_a", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});
        req.targets.push_back({"prod_b", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});

        EXPECT_TRUE(hasValidGeneratorTargetsAndAnchors(req));
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);

        EXPECT_NEAR(findUsedInputRate(res, "ore"), 10.0, 1e-4);
        double gotA = 0.0, gotB = 0.0;
        for (const auto& pt : res.produced_targets) {
            EXPECT_TRUE(pt.is_coproduct);
            if (pt.resource_id == "prod_a") gotA = pt.rate_per_s;
            if (pt.resource_id == "prod_b") gotB = pt.rate_per_s;
        }
        EXPECT_NEAR(gotA, 5.0, 1e-3);
        EXPECT_NEAR(gotB, 10.0, 1e-3);
    }

    // 2. Auto-only with NO finite input cap -> InvalidRequest
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.targets.push_back({"prod_a", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});
        EXPECT_FALSE(hasValidGeneratorTargetsAndAnchors(req));
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        EXPECT_EQ(res.status, GeneratorStatus::InvalidRequest);
    }
}


TEST(ProductionGeneratorTest, MilpPerRecipeExclusivityBreaksVariantSymmetryWhilePreservingMultiResourceChoice) {
    // Part 1: A single recipe with two competing tier/machine variants produces clean single-variant output.
    // Part 2: A ResourceChoice template recipe with two distinct inputs legitimately co-activates both variants.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "milp_excl_test", "name": "MILP Exclusivity Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "tiers": {
          "attrs": { "t": { "type": "number", "default": 1 } },
          "options": [
            { "key": "lv", "label": "LV", "attrs": { "t": 1 } },
            { "key": "mv", "label": "MV", "attrs": { "t": 2 } }
          ]
        }
      },
      "parameters": {
        "vtier": { "label": "Tier", "type": "enum", "option_set": "tiers", "allowed_if": true },
        "fuel_res": { "label": "Fuel", "type": "resource_choice", "resources": ["fuel_a", "fuel_b"], "allow_none": false }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum" }
      },
      "profiles": {
        "tiered_prof": {
          "params": ["vtier"],
          "craft_time": "recipe.time / if(param.vtier.t == 2, 2, 1)",
          "metrics": { "power": { "per_machine": "if(param.vtier.t == 2, 120, 30)" } }
        },
        "rc_prof": {
          "params": ["fuel_res"]
        }
      },
      "resources": [
        { "id": "ore",   "name": "Ore",   "raw": true },
        { "id": "fuel_a","name": "Fuel A","raw": true },
        { "id": "fuel_b","name": "Fuel B","raw": true },
        { "id": "ingot", "name": "Ingot" },
        { "id": "ash",   "name": "Ash" }
      ],
      "machines": [
        { "id": "m_tier", "name": "Tiered Machine", "profile": "tiered_prof" },
        { "id": "m_rc",   "name": "RC Burner",      "profile": "rc_prof" }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["m_tier"],
          "in": [["ore", 1.0]], "out": [["ingot", 1.0]] },
        { "id": "burn", "name": "Burn", "time": 1.0, "machines": ["m_rc"],
          "in": [{ "resource_param": "fuel_res", "amount": 1.0 }],
          "out": [["ash", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Part 1: Single recipe with multiple auto-enum tier variants must pick strictly <= 1 variant
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.targets.push_back({"ingot", "", gamedata::RateUnit::PerSecond, 3.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        size_t smeltCount = 0;
        for (const auto& ar : res.active_recipes) {
            if (ar.recipe_id == "smelt") ++smeltCount;
        }
        EXPECT_EQ(smeltCount, 1u);
    }

    // Part 2: ResourceChoice recipe with capped fuel_a and unlimited fuel_b co-activates both
    {
        GeneratorRequest req;
        req.auto_raw_inputs = false;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.inputs.push_back({"fuel_a", true, false, "2", gamedata::RateUnit::PerSecond, 2.0, std::nullopt, false, GeneratorInputPriority::Abundant});
        req.inputs.push_back({"fuel_b", true, true, "", gamedata::RateUnit::PerSecond, 0.0, std::nullopt, false, GeneratorInputPriority::Normal});
        req.targets.push_back({"ash", "", gamedata::RateUnit::PerSecond, 5.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "fuel_a"), 2.0, 1e-3);
        EXPECT_NEAR(findUsedInputRate(res, "fuel_b"), 3.0, 1e-3);
    }
}

TEST(ProductionGeneratorTest, MinimalSupportFarkasExoneratesPassiveConverterPiggybackingOnCreatingCycle) {
    // Models GTNH purple rocket fuel:
    //   - Legitimate chain: water -> (steam -> distilled_water) -> target (Wait: steam converter is volume-expanding 1->160!)
    //   - True matter-creating cycle: fake_a + 1 water -> fake_b, fake_b -> fake_a + 8 water
    // Minimal-support Farkas must ban a recipe inside {fake_a <-> fake_b} and keep the
    // innocent volume-expanding passive converter (water -> 160 steam -> 1 distilled_water) intact!
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "min_farkas_test", "name": "Minimal Farkas Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "fluid": { "label": "Fluids", "display_unit": "L" }
      },
      "resources": [
        { "id": "feed",        "name": "Feed",        "kind": "item",  "raw": true },
        { "id": "water",       "name": "Water",       "kind": "fluid", "raw": true },
        { "id": "steam",       "name": "Steam",       "kind": "fluid" },
        { "id": "distilled",   "name": "Distilled",   "kind": "fluid" },
        { "id": "fake_a",      "name": "Fake A",      "kind": "item" },
        { "id": "fake_b",      "name": "Fake B",      "kind": "item" },
        { "id": "product",     "name": "Product",     "kind": "item" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "boil",     "name": "Boil",     "time": 1.0, "machines": ["m"],
          "in": [["water", 1.0]], "out": [["steam", 160.0]] },
        { "id": "condense", "name": "Condense", "time": 1.0, "machines": ["m"],
          "in": [["steam", 160.0]], "out": [["distilled", 1.0]] },
        { "id": "make_prod","name": "Make Prod","time": 1.0, "machines": ["m"],
          "in": [["feed", 1.0], ["distilled", 10.0]], "out": [["product", 1.0]] },
        { "id": "cyc_1",    "name": "Cycle 1",  "time": 1.0, "machines": ["m"],
          "in": [["fake_a", 1.0], ["water", 1.0]], "out": [["fake_b", 1.0]] },
        { "id": "cyc_2",    "name": "Cycle 2",  "time": 1.0, "machines": ["m"],
          "in": [["fake_b", 1.0]], "out": [["fake_a", 1.0], ["water", 8.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.inputs.push_back({"feed", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.inputs.push_back({"water", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.targets.push_back({"product", "", gamedata::RateUnit::PerSecond, 1.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    assertWysiwygAndLayout(res);
    EXPECT_NEAR(findUsedInputRate(res, "feed"), 1.0, 1e-4);
    EXPECT_NEAR(findUsedInputRate(res, "water"), 10.0, 1e-3);
    bool usedBoil = false, usedCondense = false, usedCyc = false;
    for (const auto& ar : res.active_recipes) {
        if (ar.recipe_id == "boil") usedBoil = true;
        if (ar.recipe_id == "condense") usedCondense = true;
        if (ar.recipe_id == "cyc_1" || ar.recipe_id == "cyc_2") usedCyc = true;
    }
    EXPECT_TRUE(usedBoil);
    EXPECT_TRUE(usedCondense);
    EXPECT_FALSE(usedCyc);
}

TEST(ProductionGeneratorTest, AutoRawAvoidDuplicationLoopsBansDuplicationWhileKeepingEnergyToMatterAndCatalysts) {
    // 1. Duplication loop: 2 glass_dust -> 1 tube, 1 tube -> 3 glass_dust (+1 net glass_dust!)
    // 2. Energy-to-matter recipe: 100 power (rate_invariant) -> 1 uu_matter (0 non-energy inputs)
    // 3. Legitimate chain: sand -> silicon, silicon + glass_dust -> lens
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "autoraw_dup_test", "name": "AutoRaw Dup Loop Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "power": { "label": "Power", "display_unit": "W", "rate_invariant": true }
      },
      "resources": [
        { "id": "sand",       "name": "Sand",       "kind": "item", "raw": true },
        { "id": "glass_dust", "name": "Glass Dust", "kind": "item" },
        { "id": "tube",       "name": "Glass Tube", "kind": "item" },
        { "id": "uu",         "name": "UU Matter",  "kind": "item" },
        { "id": "eu",         "name": "Energy",     "kind": "power", "raw": true },
        { "id": "lens",       "name": "Lens",       "kind": "item" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "grind_sand", "name": "Grind Sand", "time": 1.0, "machines": ["m"],
          "in": [["sand", 1.0]], "out": [["glass_dust", 1.0]] },
        { "id": "make_tube",  "name": "Make Tube",  "time": 1.0, "machines": ["m"],
          "in": [["glass_dust", 2.0]], "out": [["tube", 1.0]] },
        { "id": "crush_tube", "name": "Crush Tube", "time": 1.0, "machines": ["m"],
          "in": [["tube", 1.0]], "out": [["glass_dust", 3.0]] },
        { "id": "make_uu",    "name": "Make UU",    "time": 1.0, "machines": ["m"],
          "in": [["eu", 100.0]], "out": [["uu", 1.0]] },
        { "id": "make_lens",  "name": "Make Lens",  "time": 1.0, "machines": ["m"],
          "in": [["glass_dust", 1.0], ["uu", 1.0]], "out": [["lens", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    // Default (avoid_duplication_loops = false): exploits Glass Dust loop -> 0 sand
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.avoid_duplication_loops = false;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.targets.push_back({"lens", "", gamedata::RateUnit::PerSecond, 2.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "sand"), 0.0, 1e-4);
    }

    // Opt-in guard (avoid_duplication_loops = true): bans Glass Dust loop, consumes 2.0 sand,
    // AND keeps energy-to-matter recipe `make_uu` active!
    {
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.avoid_duplication_loops = true;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.targets.push_back({"lens", "", gamedata::RateUnit::PerSecond, 2.0});
        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        assertWysiwygAndLayout(res);
        EXPECT_NEAR(findUsedInputRate(res, "sand"), 2.0, 1e-3);
        bool usedUu = false, usedTube = false;
        for (const auto& ar : res.active_recipes) {
            if (ar.recipe_id == "make_uu") usedUu = true;
            if (ar.recipe_id == "make_tube" || ar.recipe_id == "crush_tube") usedTube = true;
        }
        EXPECT_TRUE(usedUu);
        EXPECT_FALSE(usedTube);
    }
}

TEST(ProductionGeneratorTest, WideDynamicRangeStage2AndMilpScalingAvoidWarningsAndErrors) {
    // Models endgame dynamic range (~1e10 power alongside 1e-4 trace byproducts) to guard
    // lockMinimizeStage tightening, post-colLocalScale objective capping, and actRow/bound scaling.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wide_scale_m2_test", "name": "Wide Scale M2 Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "fluid": { "label": "Fluids", "display_unit": "L" },
        "power": { "label": "Power",  "display_unit": "W", "rate_invariant": true }
      },
      "resources": [
        { "id": "fuel",     "name": "Fuel",     "kind": "fluid", "raw": true },
        { "id": "trace",    "name": "Trace",    "kind": "item" },
        { "id": "waste",    "name": "Waste",    "kind": "fluid" },
        { "id": "energy",   "name": "Energy",   "kind": "power" },
        { "id": "catalyst", "name": "Catalyst", "kind": "item",  "raw": true }
      ],
      "machines": [
        { "id": "core", "name": "Endgame Core" },
        { "id": "aux",  "name": "Aux" }
      ],
      "recipes": [
        { "id": "burn_main", "name": "Burn Main", "time": 1.0, "machines": ["core"],
          "in": [["fuel", 1.0], ["catalyst", 1e-4]],
          "out": [["energy", 1e9], ["trace", 1e-4], ["waste", 100.0]] },
        { "id": "burn_alt",  "name": "Burn Alt",  "time": 1.0, "machines": ["core"],
          "in": [["fuel", 1.2], ["catalyst", 1e-4]],
          "out": [["energy", 1e9], ["trace", 2e-4], ["waste", 200.0]] },
        { "id": "refine_trace", "name": "Refine Trace", "time": 1.0, "machines": ["aux"],
          "in": [["trace", 1e-3]], "out": [["waste", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    req.inputs.push_back({"fuel", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.inputs.push_back({"catalyst", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.targets.push_back({"energy", "", gamedata::RateUnit::PerSecond, 1e10});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    EXPECT_NEAR(findUsedInputRate(res, "fuel"), 10.0, 1e-2);
}

TEST(ProductionGeneratorTest, TraceByproductAndExtremeParsimonyOutlierSolveCleanlyThroughStage3) {
    // Regression test for Milestone 1:
    // - High-throughput target (energy = 1e10, rate_invariant) with a 1e-11 trace dust byproduct
    //   (ensures reduced-cost fixing never fixes singleton sVars and creates forcing constraints).
    // - Two equal-raw/equal-power variants of the same recipe (preferred faster vs slower) plus an
    //   unused 1e11 s outlier recipe (ensures costPars median/active normalization never underflows).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "trace_pars_outlier_test", "name": "Trace Byproduct & Parsimony Outlier Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "fluid": { "label": "Fluids", "display_unit": "L" },
        "power": { "label": "Power",  "display_unit": "W", "rate_invariant": true }
      },
      "resources": [
        { "id": "fuel",       "name": "Fuel",       "kind": "fluid", "raw": true },
        { "id": "fish",       "name": "Fish",       "kind": "item",  "raw": true },
        { "id": "trace_dust", "name": "Trace Dust", "kind": "item" },
        { "id": "energy",     "name": "Energy",     "kind": "power" }
      ],
      "machines": [
        { "id": "gen_slow", "name": "Slow Gen" },
        { "id": "gen_fast", "name": "Fast Gen" },
        { "id": "outlier_m", "name": "Outlier Machine" }
      ],
      "recipes": [
        { "id": "burn_main", "name": "Burn Main", "time": 2.0, "machines": ["gen_slow", "gen_fast"],
          "in": [["fuel", 1.0]],
          "out": [["energy", 1e9], ["trace_dust", 1e-11]] },
        { "id": "slow_outlier", "name": "Slow Outlier", "time": 1e11, "machines": ["outlier_m"],
          "in": [["fish", 1.0]],
          "out": [["fuel", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    const std::vector<std::string> preferredMachines = {"gen_fast"};
    req.inputs.push_back({"fuel", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.inputs.push_back({"fish", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.targets.push_back({"energy", "", gamedata::RateUnit::PerSecond, 1e10});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals, preferredMachines);
    ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    EXPECT_NEAR(findUsedInputRate(res, "fuel"), 10.0, 1e-2);
    EXPECT_NEAR(findUsedInputRate(res, "fish"), 0.0, 1e-6);
    const auto* burnNode = findActiveRecipe(res, "burn_main");
    ASSERT_NE(burnNode, nullptr);
    EXPECT_EQ(burnNode->machine_id, "gen_fast");
    for (const auto& ar : res.active_recipes) {
        EXPECT_GT(ar.machine_count, 1e-5) << "Ghost node found: " << ar.recipe_id;
    }
}

TEST(ProductionGeneratorTest, WideRatioMultiStageLocksRecoverOptimalWithoutDegradingPrimary) {
    // Regression test for Milestone 1:
    // Multi-order-of-magnitude Balanced factory (1e9 power/fluid ratio, competing recycling
    // branches with trace byproducts, Stage 2 byproduct tie-break + Stage 3 parsimony tie-break)
    // exercising monotonic StageLockHandle relaxation and NOT_SOLVED retry guards.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wide_multistage_lock_test", "name": "Wide Multi-Stage Lock Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "fluid": { "label": "Fluids", "display_unit": "L" },
        "power": { "label": "Power",  "display_unit": "W", "rate_invariant": true }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum" }
      },
      "profiles": {
        "fast_p": { "craft_time": "recipe.time * 0.5", "metrics": { "power": { "per_machine": 100.0 } } },
        "slow_p": { "craft_time": "recipe.time * 1.0", "metrics": { "power": { "per_machine": 100.0 } } }
      },
      "resources": [
        { "id": "feed",       "name": "Feed",       "kind": "fluid", "raw": true },
        { "id": "byp_a",      "name": "Byp A",      "kind": "fluid" },
        { "id": "byp_b",      "name": "Byp B",      "kind": "item" },
        { "id": "trace",      "name": "Trace",      "kind": "item" },
        { "id": "energy_out", "name": "Energy Out", "kind": "power" }
      ],
      "machines": [
        { "id": "core_fast", "name": "Core Fast", "profile": "fast_p" },
        { "id": "core_slow", "name": "Core Slow", "profile": "slow_p" },
        { "id": "recyc",     "name": "Recycler" }
      ],
      "recipes": [
        { "id": "main_a", "name": "Main A", "time": 2.0, "machines": ["core_fast", "core_slow"],
          "in": [["feed", 2.0]],
          "out": [["energy_out", 1e9], ["byp_a", 10.0], ["trace", 1e-10]] },
        { "id": "main_b", "name": "Main B", "time": 2.0, "machines": ["core_slow"],
          "in": [["feed", 2.0]],
          "out": [["energy_out", 1e9], ["byp_b", 10.0], ["trace", 1e-10]] },
        { "id": "rec_a", "name": "Recycle A", "time": 1.0, "machines": ["recyc"],
          "in": [["byp_a", 10.0]],
          "out": [["feed", 1.0]] },
        { "id": "rec_b", "name": "Recycle B", "time": 1.0, "machines": ["recyc"],
          "in": [["byp_b", 10.0]],
          "out": [["feed", 0.5]] },
        { "id": "rec_a_lossy", "name": "Recycle A Lossy", "time": 1.0, "machines": ["recyc"],
          "in": [["byp_a", 10.0]],
          "out": [["feed", 0.9]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = false;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    const std::vector<std::string> preferredMachines = {"core_fast"};
    req.inputs.push_back({"feed", true, true, "", gamedata::RateUnit::PerSecond, 0.0});
    req.targets.push_back({"energy_out", "", gamedata::RateUnit::PerSecond, 1e10});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals, preferredMachines);
    ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_LE(res.wysiwyg_max_rel_error, 1e-4);
    EXPECT_NE(res.stats.milp_status, GeneratorMilpStatus::FallbackToLp);
    // Net optimal feed for 1e10 energy is 10 * (2.0 - 1.0) = 10.0/s via main_a + rec_a
    EXPECT_NEAR(findUsedInputRate(res, "feed"), 10.0, 1e-2);
    const auto* mainA = findActiveRecipe(res, "main_a");
    ASSERT_NE(mainA, nullptr);
    EXPECT_EQ(mainA->machine_id, "core_fast");
    EXPECT_NE(findActiveRecipe(res, "rec_a"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "main_b"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "rec_a_lossy"), nullptr);
    for (const auto& ar : res.active_recipes) {
        EXPECT_GT(ar.machine_count, 1e-5) << "Ghost node found: " << ar.recipe_id;
    }
}

TEST(ProductionGeneratorTest, ObbtAndDeterministicMilpConvergeIdenticallyAcrossRepeatedRuns) {
    // Multi-route, multi-tier synthetic factory with fractional-machine side branches and
    // competing recipe chains exercising OBBT Big-M tightening and deterministic SCIP limits.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "obbt_det_milp_test", "name": "OBBT Det MILP Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Items" },
        "fluid": { "label": "Fluids", "display_unit": "L" }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum" }
      },
      "profiles": {
        "fast_p": { "craft_time": "recipe.time * 0.25", "metrics": { "power": { "per_machine": 120.0 } } },
        "std_p":  { "craft_time": "recipe.time * 1.0",  "metrics": { "power": { "per_machine": 40.0 } } }
      },
      "resources": [
        { "id": "ore_a",  "name": "Ore A",  "kind": "item",  "raw": true },
        { "id": "ore_b",  "name": "Ore B",  "kind": "item",  "raw": true },
        { "id": "mid_1",  "name": "Mid 1",  "kind": "item" },
        { "id": "mid_2",  "name": "Mid 2",  "kind": "item" },
        { "id": "mid_3",  "name": "Mid 3",  "kind": "item" },
        { "id": "byp",    "name": "Byp",    "kind": "fluid" },
        { "id": "target", "name": "Target", "kind": "item" }
      ],
      "machines": [
        { "id": "m_fast", "name": "Fast", "profile": "fast_p" },
        { "id": "m_std",  "name": "Std",  "profile": "std_p" }
      ],
      "recipes": [
        { "id": "r_direct", "name": "Direct", "time": 2.0, "machines": ["m_fast", "m_std"],
          "in": [["ore_a", 1.015]], "out": [["target", 1.0]] },
        { "id": "r_m1", "name": "M1", "time": 1.0, "machines": ["m_fast", "m_std"],
          "in": [["ore_a", 1.0]], "out": [["mid_1", 1.0], ["byp", 0.5]] },
        { "id": "r_m2", "name": "M2", "time": 1.0, "machines": ["m_std"],
          "in": [["mid_1", 1.0]], "out": [["mid_2", 1.0]] },
        { "id": "r_m3", "name": "M3", "time": 1.0, "machines": ["m_std"],
          "in": [["mid_2", 1.0]], "out": [["target", 1.0]] },
        { "id": "r_alt_b1", "name": "Alt B1", "time": 1.0, "machines": ["m_fast", "m_std"],
          "in": [["ore_b", 0.99]], "out": [["mid_3", 1.0]] },
        { "id": "r_alt_b2", "name": "Alt B2", "time": 1.0, "machines": ["m_std"],
          "in": [["mid_3", 1.0], ["byp", 0.1]], "out": [["target", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = true;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    req.targets.push_back({"target", "", gamedata::RateUnit::PerSecond, 2.0});

    const auto r0 = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(r0.status, GeneratorStatus::Success) << r0.error_message;
    EXPECT_TRUE(r0.wysiwyg_verified);
    EXPECT_EQ(r0.stats.milp_status, GeneratorMilpStatus::Optimal);
    for (const auto& ar : r0.active_recipes) {
        EXPECT_GT(ar.machine_count, 1e-6) << "Ghost node found: " << ar.recipe_id;
    }

    for (int run = 0; run < 2; ++run) {
        const auto rk = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(rk.status, GeneratorStatus::Success) << rk.error_message;
        EXPECT_EQ(rk.stats.milp_status, GeneratorMilpStatus::Optimal);
        ASSERT_EQ(rk.active_recipes.size(), r0.active_recipes.size());
        for (size_t i = 0; i < r0.active_recipes.size(); ++i) {
            EXPECT_EQ(rk.active_recipes[i].recipe_id, r0.active_recipes[i].recipe_id);
            EXPECT_EQ(rk.active_recipes[i].machine_id, r0.active_recipes[i].machine_id);
            EXPECT_DOUBLE_EQ(rk.active_recipes[i].machine_count, r0.active_recipes[i].machine_count);
            EXPECT_DOUBLE_EQ(rk.active_recipes[i].crafts_per_s, r0.active_recipes[i].crafts_per_s);
        }
        EXPECT_EQ(rk.total_metrics.size(), r0.total_metrics.size());
        for (size_t m = 0; m < r0.total_metrics.size(); ++m) {
            EXPECT_EQ(rk.total_metrics[m].metric_id, r0.total_metrics[m].metric_id);
            EXPECT_DOUBLE_EQ(rk.total_metrics[m].value, r0.total_metrics[m].value);
        }
    }
}

TEST(ProductionGeneratorTest, SubtreeAwareSupportPruningEliminatesRedundantSideChain) {
    // Primary 1-step route uses 2% more raw (within default 5% simplicity_tolerance) than a
    // 3-step side-chain whose internal nodes each have single producer/consumer counts.
    // The subtree-aware pruner / MILP must drop the entire 3-step chain cleanly.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "subtree_prune_test", "name": "Subtree Prune Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": { "item": { "label": "Items" } },
      "metrics": { "power": { "label": "Power", "unit": "W", "aggregate": "sum" } },
      "profiles": {
        "p": { "craft_time": "recipe.time", "metrics": { "power": { "per_machine": 10.0 } } }
      },
      "resources": [
        { "id": "raw",    "name": "Raw",    "kind": "item", "raw": true },
        { "id": "mid1",   "name": "Mid 1",  "kind": "item" },
        { "id": "mid2",   "name": "Mid 2",  "kind": "item" },
        { "id": "target", "name": "Target", "kind": "item" }
      ],
      "machines": [
        { "id": "asm", "name": "Assembler", "profile": "p" }
      ],
      "recipes": [
        { "id": "direct", "name": "Direct", "time": 1.0, "machines": ["asm"],
          "in": [["raw", 1.02]], "out": [["target", 1.0]] },
        { "id": "chain1", "name": "Chain 1", "time": 1.0, "machines": ["asm"],
          "in": [["raw", 1.0]], "out": [["mid1", 1.0]] },
        { "id": "chain2", "name": "Chain 2", "time": 1.0, "machines": ["asm"],
          "in": [["mid1", 1.0]], "out": [["mid2", 1.0]] },
        { "id": "chain3", "name": "Chain 3", "time": 1.0, "machines": ["asm"],
          "in": [["mid2", 1.0]], "out": [["target", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    GeneratorRequest req;
    req.auto_raw_inputs = true;
    req.objective = GeneratorObjectiveKind::Balanced;
    req.simplicity_tolerance = 0.05;
    req.targets.push_back({"target", "", gamedata::RateUnit::PerSecond, 1.0});

    const auto res = ProductionGenerator::generate(pkg, req, index, globals);
    ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
    EXPECT_TRUE(res.wysiwyg_verified);
    EXPECT_EQ(res.active_recipes.size(), 1u);
    EXPECT_NE(findActiveRecipe(res, "direct"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "chain1"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "chain2"), nullptr);
    EXPECT_EQ(findActiveRecipe(res, "chain3"), nullptr);
    for (const auto& ar : res.active_recipes) {
        EXPECT_GT(ar.machine_count, 1e-6);
    }
}

TEST(ProductionGeneratorTest, Stage3cSecondaryEnumDownsizesUnderUtilizedSingleMachine) {
    // Profile has a non-tier Enum parameter `speed_mode`: "fast" (4x speed default) vs
    // "normal" (1x speed) with identical energy per craft (per_craft constant).
    // Stage 3c must downsize an under-utilized single machine power-neutrally to "normal",
    // while honoring explicit default_param_overrides["speed_mode"] = "fast".
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sec_enum_stage3c_test", "name": "Sec Enum Stage3c Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": { "item": { "label": "Items" } },
      "option_sets": {
        "speed_modes": {
          "attrs": { "mult": { "type": "number", "default": 1 } },
          "options": [
            { "key": "normal", "label": "Normal", "attrs": { "mult": 1 } },
            { "key": "fast",   "label": "Fast",   "attrs": { "mult": 4 } }
          ]
        }
      },
      "parameters": {
        "speed_mode": {
          "label": "Speed Mode",
          "type": "enum",
          "option_set": "speed_modes",
          "default": "fast"
        }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum" }
      },
      "profiles": {
        "multi_p": {
          "params": ["speed_mode"],
          "craft_time": "recipe.time / param.speed_mode.mult",
          "metrics": {
            "power": { "per_craft": 100.0 }
          }
        }
      },
      "resources": [
        { "id": "raw",    "name": "Raw",    "kind": "item", "raw": true },
        { "id": "target", "name": "Target", "kind": "item" }
      ],
      "machines": [
        { "id": "multi_m", "name": "Multi Machine", "profile": "multi_p" }
      ],
      "recipes": [
        { "id": "make_t", "name": "Make Target", "time": 1.0, "machines": ["multi_m"],
          "in": [["raw", 1.0]], "out": [["target", 1.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    auto findMetricTotal = [](const GeneratorResult& res, std::string_view metricId) -> double {
        for (const auto& mt : res.total_metrics) {
            if (mt.metric_id == metricId) return mt.value;
        }
        return -1.0;
    };

    // Default: "fast" gives 0.0005 machines; Stage 3c downsizes power-neutrally to "normal" (0.002).
    GeneratorRequest reqAuto;
    reqAuto.auto_raw_inputs = true;
    reqAuto.objective = GeneratorObjectiveKind::Balanced;
    reqAuto.targets.push_back({"target", "", gamedata::RateUnit::PerSecond, 0.002});
    const auto resAuto = ProductionGenerator::generate(pkg, reqAuto, index, globals);
    ASSERT_EQ(resAuto.status, GeneratorStatus::Success) << resAuto.error_message;
    EXPECT_TRUE(resAuto.wysiwyg_verified);
    const auto* nodeAuto = findActiveRecipe(resAuto, "make_t");
    ASSERT_NE(nodeAuto, nullptr);
    ASSERT_NE(resAuto.preview_graph, nullptr);
    const auto* evalAuto = resAuto.preview_graph->getNodeEval(nodeAuto->graph_node_id);
    ASSERT_NE(evalAuto, nullptr);
    ASSERT_TRUE(evalAuto->resolved_params.count("speed_mode") > 0);
    EXPECT_EQ(evalAuto->resolved_params.at("speed_mode").asString(), "normal");
    EXPECT_NEAR(nodeAuto->machine_count, 0.002, 1e-6);
    EXPECT_NEAR(findMetricTotal(resAuto, "power"), 0.2, 1e-5);

    // Explicit override: user locks speed_mode = "fast", Stage 3c must preserve it.
    GeneratorRequest reqLocked = reqAuto;
    reqLocked.default_param_overrides["speed_mode"] = gamedata::ParamValue::string("fast");
    const auto resLocked = ProductionGenerator::generate(pkg, reqLocked, index, globals);
    ASSERT_EQ(resLocked.status, GeneratorStatus::Success) << resLocked.error_message;
    const auto* nodeLocked = findActiveRecipe(resLocked, "make_t");
    ASSERT_NE(nodeLocked, nullptr);
    ASSERT_NE(resLocked.preview_graph, nullptr);
    const auto* evalLocked = resLocked.preview_graph->getNodeEval(nodeLocked->graph_node_id);
    ASSERT_NE(evalLocked, nullptr);
    ASSERT_TRUE(evalLocked->resolved_params.count("speed_mode") > 0);
    EXPECT_EQ(evalLocked->resolved_params.at("speed_mode").asString(), "fast");
    EXPECT_NEAR(nodeLocked->machine_count, 0.0005, 1e-6);
    EXPECT_NEAR(findMetricTotal(resLocked, "power"), 0.2, 1e-5);
}

TEST(ProductionGeneratorTest, RegimeACoProductPolishEliminatesIntermediateResidual) {
    // Regime A oil-cracking-style graph: Fixed target `heavy_prod` + CoProduct `gas_coprod`.
    // Cracking `mid_oil + water -> gas_coprod` has positive raw/machine cost, which previously
    // slammed `gas_coprod` onto its 1e-6 relaxed floor and spilled a ~1e-4/s `mid_oil` residual.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "regime_a_polish_test", "name": "Regime A Polish Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": { "fluid": { "label": "Fluids", "display_unit": "L" } },
      "metrics": { "power": { "label": "Power", "unit": "MW", "aggregate": "sum" } },
      "profiles": {
        "ref_p": { "craft_time": "recipe.time", "metrics": { "power": { "per_machine": 1.0 } } }
      },
      "resources": [
        { "id": "crude",      "name": "Crude",      "kind": "fluid", "raw": true },
        { "id": "water",      "name": "Water",      "kind": "fluid", "raw": true },
        { "id": "mid_oil",    "name": "Mid Oil",    "kind": "fluid" },
        { "id": "heavy_prod", "name": "Heavy Prod", "kind": "fluid" },
        { "id": "gas_coprod", "name": "Gas Coprod", "kind": "fluid" }
      ],
      "machines": [
        { "id": "refinery", "name": "Refinery", "profile": "ref_p" }
      ],
      "recipes": [
        { "id": "distill", "name": "Distill", "time": 1.0, "machines": ["refinery"],
          "in": [["crude", 10.0]],
          "out": [["heavy_prod", 2.0], ["mid_oil", 4.0], ["gas_coprod", 4.0]] },
        { "id": "crack", "name": "Crack", "time": 1.0, "machines": ["refinery"],
          "in": [["mid_oil", 4.0], ["water", 2.0]],
          "out": [["gas_coprod", 6.0]] }
      ]
    })JSON";

    auto pkg = loadPackageFromJson(manifest);
    const auto globals = gamedata::resolveProjectGlobals(*pkg);
    const auto index = CatalogIncidenceIndex::build(*pkg, globals);

    for (double tau : {0.05, 0.0}) {
        SCOPED_TRACE(testing::Message() << "tau=" << tau);
        GeneratorRequest req;
        req.auto_raw_inputs = true;
        req.objective = GeneratorObjectiveKind::Balanced;
        req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
        req.simplicity_tolerance = tau;
        req.targets.push_back({"heavy_prod", "", gamedata::RateUnit::PerSecond, 20.0, GeneratorTargetMode::Fixed});
        req.targets.push_back({"gas_coprod", "", gamedata::RateUnit::PerSecond, 0.0, GeneratorTargetMode::CoProduct});

        const auto res = ProductionGenerator::generate(pkg, req, index, globals);
        ASSERT_EQ(res.status, GeneratorStatus::Success) << res.error_message;
        EXPECT_TRUE(res.wysiwyg_verified);
        EXPECT_LE(res.wysiwyg_max_rel_error, 1e-6);
        EXPECT_NEAR(findExcessRate(res, "mid_oil"), 0.0, 1e-8);
        double gotGas = 0.0;
        for (const auto& pt : res.produced_targets) {
            if (pt.resource_id == "gas_coprod") gotGas = pt.rate_per_s;
        }
        EXPECT_NEAR(gotGas, 100.0, 1e-4);
        EXPECT_NE(findActiveRecipe(res, "crack"), nullptr);
    }
}
