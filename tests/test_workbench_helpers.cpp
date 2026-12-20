#include <gtest/gtest.h>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/ScopedTotals.h"
#include "services/BulkEdit.h"
#include "services/UndoRedoSystem.h"

namespace {

gamedata::GamePackage loadTestPackage(const std::string& manifestJson) {
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifestJson, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

const char* kRichWorkbenchManifest = R"JSON({
  "schema_version": 4,
  "game": { "id": "workbench_test", "name": "Workbench Test", "data_version": "1.0" },
  "units": { "recipe_time": "s", "default_rate": "s" },
  "attributes": {
    "machine": {
      "tier": { "type": "number", "default": 1 },
      "module_slots": { "type": "number", "default": 2 }
    },
    "recipe": {
      "min_tier": { "type": "number", "default": 1 }
    }
  },
  "resources": [
    { "id": "iron_ore", "name": "Iron Ore" },
    { "id": "iron_ingot", "name": "Iron Ingot" },
    { "id": "copper_ore", "name": "Copper Ore" },
    { "id": "copper_ingot", "name": "Copper Ingot" },
    { "id": "sand", "name": "Sand" },
    { "id": "gravel", "name": "Gravel" }
  ],
  "option_sets": {
    "tiers": {
      "attrs": { "v": { "type": "number", "default": 1 } },
      "options": [
        { "key": "lv", "label": "LV", "attrs": { "v": 1 } },
        { "key": "mv", "label": "MV", "attrs": { "v": 2 } },
        { "key": "hv", "label": "HV", "attrs": { "v": 3 } }
      ]
    },
    "modules": {
      "options": [
        { "key": "speed1", "label": "Speed 1" },
        { "key": "prod1", "label": "Prod 1" }
      ]
    }
  },
  "globals": {
    "global_mult": {
      "label": "Global Multiplier", "type": "number", "min": "0.1", "max": "10", "default": 1.0
    }
  },
  "parameters": {
    "overclock": {
      "label": "Overclock", "type": "number", "min": "1", "max": "250", "default": 100
    },
    "voltage_tier": {
      "label": "Voltage Tier", "type": "enum", "option_set": "tiers", "default": "lv"
    },
    "boost": {
      "label": "Boost", "type": "bool", "default": false
    },
    "medium": {
      "label": "Medium", "type": "resource_choice", "resources": ["sand", "gravel"], "default": "sand"
    },
    "modules": {
      "label": "Modules", "type": "slots", "option_set": "modules", "count": "machine.module_slots", "allow_empty": true
    },
    "only_smelter_param": {
      "label": "Smelter Only", "type": "number", "min": "0", "max": "10", "default": 1
    }
  },
  "metrics": {
    "power": {
      "label": "Power", "unit": "MW", "display": ["body", "totals"], "aggregate": "sum"
    },
    "eff": {
      "label": "Efficiency", "unit": "%", "display": ["tooltip"], "aggregate": "min"
    }
  },
  "profiles": {
    "shared_prof": {
      "params": ["overclock", "voltage_tier", "boost", "medium", "modules"],
      "icon_param": "voltage_tier",
      "requires": [
        { "expr": "param.voltage_tier.v >= recipe.min_tier", "message": "Machine tier too low" }
      ],
      "craft_time": "recipe.time / ((param.overclock / 100) * machine.speed * global.global_mult)",
      "output_amount": "port.amount * if(param.boost, 2, 1)",
      "metrics": {
        "power": { "per_machine": "10 * param.voltage_tier.v" },
        "eff": { "value": "if(node.machines > 0, 100, 100 / node.machines)" }
      }
    },
    "smelter_ext": {
      "extends": "shared_prof",
      "params": ["overclock", "voltage_tier", "boost", "medium", "modules", "only_smelter_param"]
    }
  },
  "machines": [
    { "id": "furnace_mk1", "name": "Furnace Mk1", "profile": "shared_prof", "speed": 1.0, "categories": ["smelt"], "attrs": { "tier": 1, "module_slots": 2 } },
    { "id": "furnace_mk2", "name": "Furnace Mk2", "profile": "smelter_ext", "speed": 2.0, "categories": ["smelt"], "attrs": { "tier": 2, "module_slots": 2 } },
    { "id": "miner", "name": "Miner", "profile": "shared_prof", "speed": 1.0, "categories": ["mine"], "attrs": { "tier": 1, "module_slots": 2 } }
  ],
  "recipes": [
    {
      "id": "mine_iron", "name": "Mine Iron", "category": "mine", "time": 1.0,
      "in": [], "out": [["iron_ore", 10]]
    },
    {
      "id": "smelt_iron", "name": "Smelt Iron", "category": "smelt", "time": 1.0,
      "attrs": { "min_tier": 1 },
      "in": [["iron_ore", 10], { "res": "sand", "resource_param": "medium", "amount": 1 }],
      "out": [["iron_ingot", 10]]
    },
    {
      "id": "smelt_copper", "name": "Smelt Copper", "category": "smelt", "time": 1.0,
      "attrs": { "min_tier": 2 },
      "in": [["copper_ore", 10]],
      "out": [["copper_ingot", 10]]
    }
  ]
})JSON";

} // namespace

TEST(WorkbenchHelpersTest, CollectProblems_CleanGraphHasZeroProblems) {
    auto pkg = loadTestPackage(kRichWorkbenchManifest);
    FactoryGraph graph(pkg);
    FactorySolver solver;

    const uint64_t nMine = graph.addNode("Mine Iron", "mine_iron");
    const uint64_t nSmelt = graph.addNode("Smelt Iron", "smelt_iron", "furnace_mk1");
    ASSERT_NE(graph.addConnection(graph.getPortBySlot(nMine, "out:0")->id,
                                  graph.getPortBySlot(nSmelt, "in:0")->id),
              static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph.setPortConstraintExpr(graph.getPortBySlot(nSmelt, "out:0")->id,
                                            "10", gamedata::RateUnit::PerSecond, ConstraintMode::TARGET));
    (void)solver.solve(graph);

    const auto problems = collectProblems(graph, solver);
    const ProblemCounts counts = countProblems(problems);
    EXPECT_TRUE(problems.empty());
    EXPECT_EQ(counts.total(), 0u);
}

TEST(WorkbenchHelpersTest, CollectProblems_AggregatesAllCategoriesAndExcludesMutedNodes) {
    auto pkg = loadTestPackage(kRichWorkbenchManifest);
    FactoryGraph graph(pkg);
    FactorySolver solver;

    // 1. Blocked node (smelt_copper requires min_tier 2, default voltage_tier is lv=1)
    const uint64_t nBlocked = graph.addNode("Smelt Copper", "smelt_copper", "furnace_mk1");

    // 2. Bottlenecked chain: Miner capped at 5/s feeding Smelter targeting 20/s (25% saturation)
    const uint64_t nMine = graph.addNode("Mine Iron", "mine_iron");
    const uint64_t nSmelt = graph.addNode("Smelt Iron", "smelt_iron", "furnace_mk1");
    const uint64_t mineOut = graph.getPortBySlot(nMine, "out:0")->id;
    const uint64_t smeltIn = graph.getPortBySlot(nSmelt, "in:0")->id;
    const uint64_t smeltOut = graph.getPortBySlot(nSmelt, "out:0")->id;
    ASSERT_NE(graph.addConnection(mineOut, smeltIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph.setPortConstraintExpr(mineOut, "5", gamedata::RateUnit::PerSecond, ConstraintMode::LIMIT));
    ASSERT_TRUE(graph.setPortConstraintExpr(smeltOut, "20", gamedata::RateUnit::PerSecond, ConstraintMode::TARGET));

    // 3. Invalid formula on project global + invalid formula on node machine constraint
    graph.setGlobalParamExpr("global_mult", std::string("1 + * 2"));
    graph.setNodeMachineConstraintExpr(nMine, "bad_fn(1)");

    // 4. Invalid wire created by changing resource_param (`medium` sand -> gravel) on a wired port
    const uint64_t nProducer = graph.addNode("Smelt Sand Wire", "smelt_iron", "furnace_mk1");
    // Wire nProducer's iron_ore input? Better: connect two ports directly and mark invalid via resource_param
    const uint64_t nSandSink = graph.addNode("Sink", "smelt_iron", "furnace_mk1");
    const uint64_t sandPortId = graph.getPortBySlot(nSandSink, "in:1")->id;
    // Restore a connection with mismatched resource_key to simulate invalid wire
    Connection badWire(9999, mineOut, sandPortId, "iron_ore", WireState::INVALID);
    graph.restoreConnection(badWire);
    graph.updateWireStates();

    // 5. Unresolved node
    Node unresolved("Missing Recipe Node", 5000);
    unresolved.selected_recipe_key = "nonexistent_recipe";
    unresolved.machine_key = "nonexistent_machine";
    unresolved.is_unresolved = true;
    graph.restoreNode(unresolved, {});

    (void)solver.solve(graph);

    const auto problems = collectProblems(graph, solver);
    const ProblemCounts counts = countProblems(problems);

    EXPECT_GT(counts.errors, 0u);
    EXPECT_GT(counts.bottlenecks, 0u);
    EXPECT_EQ(counts.total(), problems.size());

    auto hasProblem = [&](const std::string& tag, ProblemTargetKind kind, uint64_t nodeId) {
        return std::any_of(problems.begin(), problems.end(), [&](const GraphProblem& p) {
            return p.tag == tag && p.target_kind == kind &&
                   (nodeId == static_cast<uint64_t>(-1) || p.node_id == nodeId);
        });
    };

    EXPECT_TRUE(hasProblem("INVALID FORMULA", ProblemTargetKind::ProjectGlobal, static_cast<uint64_t>(-1)));
    EXPECT_TRUE(hasProblem("INVALID FORMULA", ProblemTargetKind::Node, nMine));
    EXPECT_TRUE(hasProblem("BLOCKED", ProblemTargetKind::Node, nBlocked));
    EXPECT_TRUE(hasProblem("UNRESOLVED", ProblemTargetKind::Node, 5000));
    EXPECT_TRUE(hasProblem("INVALID WIRE", ProblemTargetKind::Connection, static_cast<uint64_t>(-1)));
    EXPECT_TRUE(hasProblem("BOTTLENECK", ProblemTargetKind::Port, nSmelt));

    // Verify deterministic canonical ordering: all Errors come before Warnings, which come before Bottlenecks.
    int lastRank = -1;
    for (const auto& p : problems) {
        const int rank = (p.severity == ProblemSeverity::Error) ? 0
                       : (p.severity == ProblemSeverity::Warning ? 1 : 2);
        EXPECT_GE(rank, lastRank);
        lastRank = rank;
    }

    // Muting nBlocked and nSmelt must exclude both from Problems per ADD-5!
    ASSERT_TRUE(graph.setNodeMuted(nBlocked, true));
    ASSERT_TRUE(graph.setNodeMuted(nSmelt, true));
    (void)solver.solve(graph);
    const auto afterMute = collectProblems(graph, solver);
    for (const auto& p : afterMute) {
        EXPECT_NE(p.node_id, nBlocked);
        EXPECT_NE(p.node_id, nSmelt);
    }
    (void)nProducer;
}

TEST(WorkbenchHelpersTest, FilterExplorerNodes_MultiTokenSearchHealthAndVariantIcon) {
    auto pkg = loadTestPackage(kRichWorkbenchManifest);
    FactoryGraph graph(pkg);
    FactorySolver solver;

    const uint64_t nMine = graph.addNode("Mine Iron", "mine_iron");
    const uint64_t nSmelt = graph.addNode("Smelt Iron", "smelt_iron", "furnace_mk2");
    const uint64_t nCopper = graph.addNode("Smelt Copper", "smelt_copper", "furnace_mk1");
    ASSERT_TRUE(graph.setNodeParam(nSmelt, "voltage_tier", gamedata::ParamValue::string("hv")));
    ASSERT_TRUE(graph.setNodeMuted(nMine, true));
    ASSERT_TRUE(graph.setPortConstraintExpr(graph.getPortBySlot(nSmelt, "out:0")->id,
                                            "20", gamedata::RateUnit::PerSecond, ConstraintMode::TARGET));
    (void)solver.solve(graph);

    // Dynamic `icon_param` resolution
    EXPECT_EQ(resolveNodeMachineVariantIconId(graph, *graph.getNode(nSmelt)), "furnace_mk2_hv");
    EXPECT_EQ(resolveNodeMachineVariantIconId(graph, *graph.getNode(nCopper)), "furnace_mk1_lv");

    // Empty query returns all 3 nodes with expected health states
    const auto allRows = filterExplorerNodes(graph, solver, "");
    ASSERT_EQ(allRows.size(), 3u);
    EXPECT_EQ(allRows[0].node_id, nMine);
    EXPECT_EQ(allRows[0].health, ExplorerNodeHealth::Muted);
    EXPECT_EQ(allRows[1].node_id, nSmelt);
    EXPECT_EQ(allRows[1].health, ExplorerNodeHealth::Ok);
    EXPECT_EQ(allRows[1].variant_icon_id, "furnace_mk2_hv");
    EXPECT_EQ(allRows[2].node_id, nCopper);
    EXPECT_EQ(allRows[2].health, ExplorerNodeHealth::Error); // Blocked

    // Multi-token search across machine + resource name ("mk2 sand")
    const auto filtered = filterExplorerNodes(graph, solver, "mk2 sand");
    ASSERT_EQ(filtered.size(), 1u);
    EXPECT_EQ(filtered[0].node_id, nSmelt);

    // Search by resource name ("copper ingot")
    const auto copperRows = filterExplorerNodes(graph, solver, "copper ingot");
    ASSERT_EQ(copperRows.size(), 1u);
    EXPECT_EQ(copperRows[0].node_id, nCopper);
}

TEST(WorkbenchHelpersTest, BulkEdit_SharedInspectorDataAndCompositeUndoRedoSymmetry) {
    auto pkg = loadTestPackage(kRichWorkbenchManifest);
    FactoryGraph graph(pkg);
    UndoRedoManager undoMgr(100);

    const uint64_t n1 = graph.addNode("Smelt 1", "smelt_iron", "furnace_mk1");
    const uint64_t n2 = graph.addNode("Smelt 2", "smelt_iron", "furnace_mk2");
    const uint64_t n3 = graph.addNode("Copper 1", "smelt_copper", "furnace_mk1");

    // Give each node distinct initial parameter states
    ASSERT_TRUE(graph.setNodeParamExpr(n1, "overclock", std::string("100+25")));
    // n2 keeps default (no stored param_expr)
    ASSERT_TRUE(graph.setNodeParamExpr(n3, "overclock", std::string("200")));
    ASSERT_TRUE(graph.setNodeParam(n1, "voltage_tier", gamedata::ParamValue::string("lv")));
    ASSERT_TRUE(graph.setNodeParam(n2, "voltage_tier", gamedata::ParamValue::string("mv")));
    ASSERT_TRUE(graph.setNodeParam(n3, "voltage_tier", gamedata::ParamValue::string("hv")));
    ASSERT_TRUE(graph.setNodeParam(n1, "boost", gamedata::ParamValue::boolean(true)));
    ASSERT_TRUE(graph.setNodeParam(n2, "boost", gamedata::ParamValue::boolean(false)));

    const std::vector<uint64_t> sel = {n1, n2, n3};
    const SharedInspectorData shared = computeSharedInspectorData(graph, sel);

    EXPECT_EQ(shared.valid_node_ids.size(), 3u);
    EXPECT_TRUE(shared.any_unmuted);
    EXPECT_FALSE(shared.all_muted);
    // Common compatible machines across all 3 recipes: furnace_mk1 and furnace_mk2
    EXPECT_EQ(shared.common_machines, (std::vector<std::string>{"furnace_mk1", "furnace_mk2"}));
    EXPECT_FALSE(shared.machine_is_uniform);

    // `only_smelter_param` is only on furnace_mk2's `smelter_ext` profile, so it MUST NOT be in shared_params!
    auto findShared = [&](const std::string& pid) -> const SharedParamInfo* {
        for (const auto& sp : shared.shared_params) {
            if (sp.def && sp.def->id == pid) return &sp;
        }
        return nullptr;
    };
    EXPECT_EQ(findShared("only_smelter_param"), nullptr);
    ASSERT_NE(findShared("overclock"), nullptr);
    EXPECT_FALSE(findShared("overclock")->is_uniform);
    ASSERT_NE(findShared("voltage_tier"), nullptr);
    EXPECT_FALSE(findShared("voltage_tier")->is_uniform);
    ASSERT_NE(findShared("modules"), nullptr);
    EXPECT_EQ(findShared("modules")->common_slot_count, 2);

    // 1. Bulk machine change -> furnace_mk2 (single CompositeCommand undo/redo)
    {
        auto cmd = buildBulkChangeMachineCommand(graph, sel, "furnace_mk2");
        ASSERT_NE(cmd, nullptr);
        undoMgr.executeCommand(std::move(cmd), graph);
        EXPECT_EQ(graph.getNode(n1)->machine_key, "furnace_mk2");
        EXPECT_EQ(graph.getNode(n2)->machine_key, "furnace_mk2");
        EXPECT_EQ(graph.getNode(n3)->machine_key, "furnace_mk2");

        // Re-running same machine produces nullptr (no-op)
        EXPECT_EQ(buildBulkChangeMachineCommand(graph, sel, "furnace_mk2"), nullptr);

        // Single undo restores distinct prior machines
        undoMgr.undo(graph);
        EXPECT_EQ(graph.getNode(n1)->machine_key, "furnace_mk1");
        EXPECT_EQ(graph.getNode(n2)->machine_key, "furnace_mk2");
        EXPECT_EQ(graph.getNode(n3)->machine_key, "furnace_mk1");

        undoMgr.redo(graph);
        EXPECT_EQ(graph.getNode(n1)->machine_key, "furnace_mk2");
        EXPECT_EQ(graph.getNode(n3)->machine_key, "furnace_mk2");
    }

    // 2. Bulk formula edit on `overclock` -> "50*3" (single CompositeCommand restores distinct prior formulas!)
    {
        auto cmd = buildBulkChangeParamFormulaCommand(graph, sel, "overclock", std::string("50*3"));
        ASSERT_NE(cmd, nullptr);
        undoMgr.executeCommand(std::move(cmd), graph);
        for (uint64_t nid : sel) {
            EXPECT_EQ(graph.getNodeParamExpr(nid, "overclock"), std::optional<std::string>("50*3"));
            EXPECT_NEAR(graph.getNodeParam(nid, "overclock")->asNumber(), 150.0, 1e-9);
        }

        const SharedInspectorData afterUniform = computeSharedInspectorData(graph, sel);
        bool foundUniformOc = false;
        for (const auto& sp : afterUniform.shared_params) {
            if (sp.def && sp.def->id == "overclock") {
                foundUniformOc = true;
                EXPECT_TRUE(sp.is_uniform);
                EXPECT_TRUE(sp.has_uniform_formula);
                EXPECT_EQ(sp.uniform_formula, "50*3");
            }
        }
        EXPECT_TRUE(foundUniformOc);

        undoMgr.undo(graph);
        EXPECT_EQ(graph.getNodeParamExpr(n1, "overclock"), std::optional<std::string>("100+25"));
        EXPECT_NEAR(graph.getNodeParam(n2, "overclock")->asNumber(), 100.0, 1e-9);
        EXPECT_EQ(graph.getNodeParamExpr(n3, "overclock"), std::optional<std::string>("200"));

        undoMgr.redo(graph);
        EXPECT_EQ(graph.getNodeParamExpr(n2, "overclock"), std::optional<std::string>("50*3"));
    }

    // 3. Bulk Enum (`voltage_tier` -> "hv") + Bool (`boost` -> true) + Slots (`modules[0]` -> "prod1")
    {
        auto enumCmd = buildBulkChangeParamCommand(graph, sel, "voltage_tier", gamedata::ParamValue::string("hv"));
        ASSERT_NE(enumCmd, nullptr);
        undoMgr.executeCommand(std::move(enumCmd), graph);
        for (uint64_t nid : sel) {
            EXPECT_EQ(graph.getNodeParam(nid, "voltage_tier")->asString(), "hv");
        }
        undoMgr.undo(graph);
        EXPECT_EQ(graph.getNodeParam(n1, "voltage_tier")->asString(), "lv");
        EXPECT_EQ(graph.getNodeParam(n2, "voltage_tier")->asString(), "mv");
        EXPECT_EQ(graph.getNodeParam(n3, "voltage_tier")->asString(), "hv");
    }
    {
        auto slotCmd = buildBulkChangeSlotCommand(graph, sel, "modules", 0, std::string("prod1"));
        ASSERT_NE(slotCmd, nullptr);
        undoMgr.executeCommand(std::move(slotCmd), graph);
        for (uint64_t nid : sel) {
            ASSERT_TRUE(graph.getNodeParam(nid, "modules").has_value());
            EXPECT_EQ(graph.getNodeParam(nid, "modules")->asSlots()[0], std::optional<std::string>("prod1"));
        }
        undoMgr.undo(graph);
        ASSERT_TRUE(graph.getNodeParam(n1, "modules").has_value());
        EXPECT_FALSE(graph.getNodeParam(n1, "modules")->asSlots()[0].has_value());
    }
}

TEST(WorkbenchHelpersTest, FactoryGraph_TopologyGenAdvancesOnStructuralMutations) {
    auto pkg = loadTestPackage(kRichWorkbenchManifest);
    FactoryGraph graph(pkg);

    const uint64_t g0 = graph.getTopologyGen();
    const uint64_t n1 = graph.addNode("Mine", "mine_iron");
    const uint64_t g1 = graph.getTopologyGen();
    EXPECT_GT(g1, g0);

    const uint64_t n2 = graph.addNode("Smelt", "smelt_iron", "furnace_mk1");
    const uint64_t g2 = graph.getTopologyGen();
    EXPECT_GT(g2, g1);

    const uint64_t connId = graph.addConnection(graph.getPortBySlot(n1, "out:0")->id,
                                                graph.getPortBySlot(n2, "in:0")->id);
    ASSERT_NE(connId, static_cast<uint64_t>(-1));
    const uint64_t g3 = graph.getTopologyGen();
    EXPECT_GT(g3, g2);

    ASSERT_TRUE(graph.changeMachine(n2, "furnace_mk2"));
    const uint64_t g4 = graph.getTopologyGen();
    EXPECT_GT(g4, g3);

    ASSERT_TRUE(graph.removeConnection(connId));
    const uint64_t g5 = graph.getTopologyGen();
    EXPECT_GT(g5, g4);

    ASSERT_TRUE(graph.removeNode(n2));
    const uint64_t g6 = graph.getTopologyGen();
    EXPECT_GT(g6, g5);

    graph.clear();
    EXPECT_GT(graph.getTopologyGen(), g6);
}

const char* kScopedTotalsManifest = R"JSON({
  "schema_version": 4,
  "game": { "id": "gtnh_totals_test", "name": "GTNH Totals Test", "data_version": "1.0" },
  "units": { "recipe_time": "s", "default_rate": "s" },
  "resource_kinds": {
    "item": { "display_unit": "" },
    "fluid": { "display_unit": "L", "color": "#4EA1FF" }
  },
  "attributes": {
    "recipe": { "cleanroom": { "type": "bool", "default": false } }
  },
  "option_sets": {
    "tiers": {
      "attrs": { "v": { "type": "number", "default": 32 } },
      "options": [
        { "key": "lv", "label": "Low Voltage", "badge_label": "LV", "badge_color": "#DCDCDC", "attrs": { "v": 32 } },
        { "key": "hv", "label": "High Voltage", "badge_label": "HV", "badge_color": "#FF9800", "attrs": { "v": 512 } }
      ]
    }
  },
  "parameters": {
    "voltage_tier": { "type": "enum", "option_set": "tiers", "default": "lv" }
  },
  "metrics": {
    "eut": { "label": "EU/t", "unit": "EU/t", "display": ["body", "totals"], "aggregate": "sum", "split_sign": true },
    "pollution": { "label": "Pollution", "unit": "gibbl/s", "display": ["totals"], "aggregate": "sum" }
  },
  "profiles": {
    "electric": {
      "params": ["voltage_tier"],
      "icon_param": "voltage_tier",
      "metrics": {
        "eut": { "per_machine": "param.voltage_tier.v" },
        "pollution": { "per_machine": "10" }
      }
    },
    "steam": {
      "params": [],
      "metrics": {
        "eut": { "per_machine": "-20" },
        "pollution": { "per_machine": "5" }
      }
    }
  },
  "resources": [
    { "id": "iron_ore", "name": "Iron Ore", "kind": "item" },
    { "id": "iron_ingot", "name": "Iron Ingot", "kind": "item" },
    { "id": "steel_plate", "name": "Steel Plate", "kind": "item" },
    { "id": "slag", "name": "Slag", "kind": "item" },
    { "id": "water", "name": "Water", "kind": "fluid" }
  ],
  "machines": [
    { "id": "macerator", "name": "Macerator", "profile": "electric", "categories": ["macerate"], "speed": 1.0 },
    { "id": "press", "name": "Plate Press", "profile": "electric", "categories": ["press"], "speed": 1.0 },
    { "id": "recycler", "name": "Slag Recycler", "profile": "electric", "categories": ["recycle"], "speed": 1.0 },
    { "id": "boiler", "name": "Steam Boiler", "profile": "steam", "categories": ["steam"], "speed": 1.0 }
  ],
  "recipes": [
    {
      "id": "smelt_with_slag", "name": "Smelt + Slag", "category": "macerate", "time": 1,
      "in": [["iron_ore", 10], ["water", 20]],
      "out": [["iron_ingot", 10], ["slag", 5]],
      "attrs": { "cleanroom": true }
    },
    {
      "id": "press_steel", "name": "Press Steel", "category": "press", "time": 1,
      "in": [["iron_ingot", 10]],
      "out": [["steel_plate", 5]],
      "attrs": { "cleanroom": false }
    },
    {
      "id": "recycle_slag", "name": "Recycle Slag", "category": "recycle", "time": 1,
      "in": [["slag", 2]],
      "out": [["iron_ore", 1]],
      "attrs": { "cleanroom": false }
    },
    {
      "id": "steam_gen", "name": "Steam Gen", "category": "steam", "time": 1,
      "in": [["water", 5]],
      "out": [["iron_ingot", 1]],
      "attrs": { "cleanroom": false }
    }
  ],
  "totals_sections": [
    { "kind": "metrics_summary", "title": "Metrics" },
    { "kind": "resource_balance", "title": "All Balance" },
    { "kind": "resource_balance", "title": "Fluids Only", "resource_kinds": ["fluid"] },
    {
      "kind": "group_breakdown",
      "title": "Machines (sum_ceil)",
      "group_by": ["machine.id", "param.voltage_tier"],
      "count_rounding": "sum_ceil",
      "row": {
        "icon": "node_icon",
        "label": "machine.name",
        "badge": "param.voltage_tier",
        "inline_metric": "eut"
      },
      "tooltip": { "metrics": "all", "show_nodes": true },
      "sort": "rounded_desc"
    },
    {
      "kind": "group_breakdown",
      "title": "Machines (ceil_sum)",
      "group_by": ["machine.id", "param.voltage_tier"],
      "count_rounding": "ceil_sum",
      "row": {
        "icon": "node_icon",
        "label": "machine.name",
        "badge": "param.voltage_tier",
        "inline_metric": "eut"
      },
      "tooltip": { "metrics": "all", "show_nodes": true },
      "sort": "metric_desc"
    },
    {
      "kind": "node_list",
      "title": "HV or Cleanroom",
      "filter": "param.voltage_tier == 'hv' || recipe.cleanroom",
      "columns": ["machine_count", "eut"]
    }
  ],
  "panels": [
    {
      "id": "cleanroom_panel",
      "title": "Cleanroom Overview",
      "default_open": true,
      "sections": [
        { "kind": "node_list", "title": "Cleanroom Only", "filter": "recipe.cleanroom", "columns": ["machine_count", "eut"] }
      ]
    }
  ]
})JSON";

TEST(WorkbenchHelpersTest, ScopedTotals_ResourceIOBalance_ProjectSelectionExcessAndMuted) {
    auto pkg = loadTestPackage(kScopedTotalsManifest);
    FactoryGraph graph(pkg);
    FactorySolver solver;

    // Chain: Macerator (smelt_with_slag) -> Press (press_steel, target 5/s -> 1.0 press, 1.0 macerator)
    // Slag (5/s) -> Recycler (capped at 2/s -> 3/s excess on Macerator's slag output!)
    const uint64_t nMac = graph.addNode("Mac 1", "smelt_with_slag", "macerator");
    const uint64_t nPress = graph.addNode("Press 1", "press_steel", "press");
    const uint64_t nRec = graph.addNode("Recycle 1", "recycle_slag", "recycler");
    const uint64_t nMuted = graph.addNode("Muted Mac", "smelt_with_slag", "macerator");

    ASSERT_NE(graph.addConnection(graph.getPortBySlot(nMac, "out:0")->id,
                                  graph.getPortBySlot(nPress, "in:0")->id),
              static_cast<uint64_t>(-1));
    ASSERT_NE(graph.addConnection(graph.getPortBySlot(nMac, "out:1")->id,
                                  graph.getPortBySlot(nRec, "in:0")->id),
              static_cast<uint64_t>(-1));

    // Target 5 steel_plate/s on Press; Limit 2 slag/s on Recycler -> 3 slag/s excess on Mac
    ASSERT_TRUE(graph.setPortConstraint(graph.getPortBySlot(nPress, "out:0")->id, 5.0, ConstraintMode::TARGET));
    ASSERT_TRUE(graph.setPortConstraint(graph.getPortBySlot(nRec, "in:0")->id, 2.0, ConstraintMode::LIMIT));

    // Muted node with a huge target must NOT contribute to Project totals or I/O balance
    ASSERT_TRUE(graph.setPortConstraint(graph.getPortBySlot(nMuted, "out:0")->id, 999.0, ConstraintMode::TARGET));
    ASSERT_TRUE(graph.setNodeMuted(nMuted, true));

    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    auto findResRow = [](const std::vector<ResourceBalanceRow>& rows, std::string_view key)
        -> const ResourceBalanceRow* {
        for (const auto& r : rows) {
            if (r.resource_key == key) return &r;
        }
        return nullptr;
    };

    // 1. Project Scope
    const ScopedTotalsResult proj = computeScopedTotals(graph, solver, TotalsScope::Project);
    EXPECT_EQ(proj.scoped_node_count, 3u); // nMuted excluded
    ASSERT_GE(proj.sections.size(), 3u);

    const ResourceBalanceResult& allBal = proj.sections[1].balance;
    // Inputs: iron_ore (10/s from nMac) + water (20/s from nMac). Internal iron_ingot & slag consumed are cancelled!
    ASSERT_NE(findResRow(allBal.inputs, "iron_ore"), nullptr);
    EXPECT_NEAR(findResRow(allBal.inputs, "iron_ore")->rate_per_s, 10.0, 1e-6);
    EXPECT_EQ(findResRow(allBal.inputs, "iron_ore")->contributing_node_ids, (std::vector<uint64_t>{nMac}));
    ASSERT_NE(findResRow(allBal.inputs, "water"), nullptr);
    EXPECT_NEAR(findResRow(allBal.inputs, "water")->rate_per_s, 20.0, 1e-6);
    EXPECT_EQ(findResRow(allBal.inputs, "iron_ingot"), nullptr);

    // Outputs: steel_plate (5/s from nPress) + iron_ore (1/s unwired output from nRec)
    ASSERT_NE(findResRow(allBal.outputs, "steel_plate"), nullptr);
    EXPECT_NEAR(findResRow(allBal.outputs, "steel_plate")->rate_per_s, 5.0, 1e-6);
    ASSERT_NE(findResRow(allBal.outputs, "iron_ore"), nullptr);
    EXPECT_NEAR(findResRow(allBal.outputs, "iron_ore")->rate_per_s, 1.0, 1e-6);
    EXPECT_EQ(findResRow(allBal.outputs, "iron_ingot"), nullptr);

    // Excess: slag (3/s unconsumed on wired output of nMac)
    ASSERT_NE(findResRow(allBal.excess, "slag"), nullptr);
    EXPECT_NEAR(findResRow(allBal.excess, "slag")->rate_per_s, 3.0, 1e-6);
    EXPECT_EQ(findResRow(allBal.excess, "slag")->contributing_node_ids, (std::vector<uint64_t>{nMac}));

    // Fluids-only resource_balance section filters out items
    const ResourceBalanceResult& fluidBal = proj.sections[2].balance;
    ASSERT_EQ(fluidBal.inputs.size(), 1u);
    EXPECT_EQ(fluidBal.inputs[0].resource_key, "water");
    EXPECT_TRUE(fluidBal.outputs.empty());
    EXPECT_TRUE(fluidBal.excess.empty());

    // 2. Selection Scope on just {nPress}: boundary wire iron_ingot (10/s) becomes an Input!
    const std::vector<uint64_t> selPress = {nPress};
    const ScopedTotalsResult selRes = computeScopedTotals(graph, solver, TotalsScope::Selection, selPress);
    EXPECT_EQ(selRes.scoped_node_count, 1u);
    const ResourceBalanceResult& pressBal = selRes.sections[1].balance;
    ASSERT_EQ(pressBal.inputs.size(), 1u);
    EXPECT_EQ(pressBal.inputs[0].resource_key, "iron_ingot");
    EXPECT_NEAR(pressBal.inputs[0].rate_per_s, 10.0, 1e-6);
    ASSERT_EQ(pressBal.outputs.size(), 1u);
    EXPECT_EQ(pressBal.outputs[0].resource_key, "steel_plate");
    EXPECT_NEAR(pressBal.outputs[0].rate_per_s, 5.0, 1e-6);
    EXPECT_TRUE(pressBal.excess.empty());

    // 3. Selection Scope on just {nMac}: boundary wires out (10 iron_ingot, 2 slag) are Outputs + 3 slag Excess!
    const std::vector<uint64_t> selMac = {nMac};
    const ScopedTotalsResult macRes = computeScopedTotals(graph, solver, TotalsScope::Selection, selMac);
    const ResourceBalanceResult& macBal = macRes.sections[1].balance;
    ASSERT_NE(findResRow(macBal.outputs, "iron_ingot"), nullptr);
    EXPECT_NEAR(findResRow(macBal.outputs, "iron_ingot")->rate_per_s, 10.0, 1e-6);
    ASSERT_NE(findResRow(macBal.outputs, "slag"), nullptr);
    EXPECT_NEAR(findResRow(macBal.outputs, "slag")->rate_per_s, 2.0, 1e-6);
    ASSERT_NE(findResRow(macBal.excess, "slag"), nullptr);
    EXPECT_NEAR(findResRow(macBal.excess, "slag")->rate_per_s, 3.0, 1e-6);
}

TEST(WorkbenchHelpersTest, ScopedTotals_GroupBreakdownMultiKeyRoundingMetricsTooltipAndNodeList) {
    auto pkg = loadTestPackage(kScopedTotalsManifest);
    FactoryGraph graph(pkg);
    FactorySolver solver;

    // Two LV Macerators at 0.4 machines each (exact = 0.8 -> sum_ceil = 2, ceil_sum = 1)
    const uint64_t nLv1 = graph.addNode("LV Mac 1", "smelt_with_slag", "macerator");
    const uint64_t nLv2 = graph.addNode("LV Mac 2", "smelt_with_slag", "macerator");
    ASSERT_TRUE(graph.setNodeMachineConstraint(nLv1, 0.4, ConstraintMode::TARGET));
    ASSERT_TRUE(graph.setNodeMachineConstraint(nLv2, 0.4, ConstraintMode::TARGET));

    // One HV Macerator at 1.0000001 machines -> LP epsilon guard rounds to 1 (not 2!)
    const uint64_t nHv = graph.addNode("HV Mac", "smelt_with_slag", "macerator");
    ASSERT_TRUE(graph.setNodeParam(nHv, "voltage_tier", gamedata::ParamValue::string("hv")));
    ASSERT_TRUE(graph.setNodeMachineConstraint(nHv, 1.0000001, ConstraintMode::TARGET));

    // One Steam Boiler (profile WITHOUT voltage_tier) at 2.0 machines -> -40 EU/t (tests split_sign + missing param)
    const uint64_t nBoiler = graph.addNode("Boiler 1", "steam_gen", "boiler");
    ASSERT_TRUE(graph.setNodeMachineConstraint(nBoiler, 2.0, ConstraintMode::TARGET));

    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
    ASSERT_EQ(res.sections.size(), 6u);

    // 1. Metrics Summary (split_sign EU/t: LV 0.8*32=25.6 + HV 1.0*512=512.0 = +537.6, Boiler = -40.0, Net = 497.6)
    const auto& metricTotals = res.sections[0].metrics;
    ASSERT_EQ(metricTotals.size(), 2u);
    EXPECT_EQ(metricTotals[0].metric_id, "eut");
    EXPECT_NEAR(metricTotals[0].positive_sum, 0.8 * 32.0 + 1.0000001 * 512.0, 1e-3);
    EXPECT_NEAR(metricTotals[0].negative_sum, -40.0, 1e-3);
    EXPECT_NEAR(metricTotals[0].net_sum, 0.8 * 32.0 + 1.0000001 * 512.0 - 40.0, 1e-3);

    // 2. Group Breakdown with sum_ceil (section 3)
    const auto& sumCeilGroups = res.sections[3].groups;
    ASSERT_EQ(sumCeilGroups.size(), 3u); // Macerator LV, Macerator HV, Steam Boiler (empty tier)

    auto findGroup = [](const std::vector<GroupBreakdownRow>& rows,
                        std::string_view machKey,
                        std::string_view badge) -> const GroupBreakdownRow* {
        for (const auto& r : rows) {
            if (r.machine_key == machKey && r.badge_text == badge) return &r;
        }
        return nullptr;
    };

    const GroupBreakdownRow* lvRow = findGroup(sumCeilGroups, "macerator", "LV");
    const GroupBreakdownRow* hvRow = findGroup(sumCeilGroups, "macerator", "HV");
    const GroupBreakdownRow* boilerRow = findGroup(sumCeilGroups, "boiler", "");
    ASSERT_NE(lvRow, nullptr);
    ASSERT_NE(hvRow, nullptr);
    ASSERT_NE(boilerRow, nullptr);

    // Dynamic icon_param + badge_color resolved on HV/LV buckets
    EXPECT_EQ(lvRow->variant_icon_id, "macerator_lv");
    EXPECT_EQ(lvRow->badge_color, "#DCDCDC");
    EXPECT_NEAR(lvRow->exact_machines, 0.8, 1e-6);
    EXPECT_DOUBLE_EQ(lvRow->rounded_machines, 2.0); // sum_ceil: ceil(0.4) + ceil(0.4) = 2
    EXPECT_EQ(lvRow->node_ids, (std::vector<uint64_t>{nLv1, nLv2}));

    EXPECT_EQ(hvRow->variant_icon_id, "macerator_hv");
    EXPECT_EQ(hvRow->badge_color, "#FF9800");
    EXPECT_NEAR(hvRow->exact_machines, 1.0000001, 1e-6);
    EXPECT_DOUBLE_EQ(hvRow->rounded_machines, 1.0); // LP epsilon guard: 1.0000001 - 1e-6 < 1.0 -> ceil = 1
    ASSERT_TRUE(hvRow->has_inline_metric);
    EXPECT_NEAR(hvRow->inline_metric.net_sum, 1.0000001 * 512.0, 1e-3);

    // Steam boiler has no voltage_tier -> empty badge, no error
    EXPECT_EQ(boilerRow->variant_icon_id, "");
    EXPECT_DOUBLE_EQ(boilerRow->rounded_machines, 2.0);

    // 3. Group Breakdown with ceil_sum + metric_desc sort (section 4)
    const auto& ceilSumGroups = res.sections[4].groups;
    ASSERT_EQ(ceilSumGroups.size(), 3u);
    // Sorted by inline_metric (eut) desc -> HV (~512) > LV (~25.6) > Boiler (-40)
    EXPECT_EQ(ceilSumGroups[0].badge_text, "HV");
    EXPECT_EQ(ceilSumGroups[1].badge_text, "LV");
    EXPECT_DOUBLE_EQ(ceilSumGroups[1].rounded_machines, 1.0); // ceil_sum: ceil(0.8) = 1!
    EXPECT_EQ(ceilSumGroups[2].machine_key, "boiler");

    // 4. Group Hover Tooltip aggregates all group metrics via aggregateMetricTotals() + params + nodes
    const GroupBreakdownTooltipData lvTip = computeGroupBreakdownTooltip(
        graph, solver, pkg.totals_sections[3], *lvRow);
    EXPECT_EQ(lvTip.total_node_count, 2u);
    EXPECT_EQ(lvTip.overflow_node_count, 0u);
    ASSERT_EQ(lvTip.metrics.size(), 2u);
    EXPECT_EQ(lvTip.metrics[0].metric_id, "eut");
    EXPECT_NEAR(lvTip.metrics[0].net_sum, 0.8 * 32.0, 1e-4);
    EXPECT_EQ(lvTip.metrics[1].metric_id, "pollution");
    EXPECT_NEAR(lvTip.metrics[1].value, 0.8 * 10.0, 1e-4);
    ASSERT_EQ(lvTip.params.size(), 1u);
    EXPECT_EQ(lvTip.params[0].param_id, "voltage_tier");
    EXPECT_EQ(lvTip.params[0].value, "Low Voltage");
    EXPECT_EQ(lvTip.top_nodes.size(), 2u);

    // Verify top-10 overflow truncation when > 10 nodes share a bucket
    for (int i = 0; i < 10; ++i) {
        uint64_t extra = graph.addNode("Extra LV " + std::to_string(i), "smelt_with_slag", "macerator");
        ASSERT_TRUE(graph.setNodeMachineConstraint(extra, 0.1, ConstraintMode::TARGET));
    }
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    const ScopedTotalsResult bigRes = computeScopedTotals(graph, solver, TotalsScope::Project);
    const GroupBreakdownRow* bigLvRow = findGroup(bigRes.sections[3].groups, "macerator", "LV");
    ASSERT_NE(bigLvRow, nullptr);
    const GroupBreakdownTooltipData bigTip = computeGroupBreakdownTooltip(
        graph, solver, pkg.totals_sections[3], *bigLvRow, /*maxListedNodes=*/10);
    EXPECT_EQ(bigTip.total_node_count, 12u);
    EXPECT_EQ(bigTip.top_nodes.size(), 10u);
    EXPECT_EQ(bigTip.overflow_node_count, 2u);

    // 5. Node List with cross-profile PanelNodeFilter (`param.voltage_tier == 'hv' || recipe.cleanroom`)
    const auto& nodeListRows = res.sections[5].nodes;
    ASSERT_EQ(nodeListRows.size(), 3u); // nHv + nLv1 + nLv2 (cleanroom==true); nBoiler excluded cleanly
    for (const auto& nr : nodeListRows) {
        EXPECT_NE(nr.node_id, nBoiler);
        ASSERT_EQ(nr.cells.size(), 2u);
        EXPECT_EQ(nr.cells[0].column_id, "machine_count");
        EXPECT_EQ(nr.cells[1].column_id, "eut");
        EXPECT_TRUE(nr.cells[1].has_value);
    }

    // 6. Stable pack custom panel key and ImGui window ID formatting
    ASSERT_EQ(pkg.panels.size(), 1u);
    EXPECT_EQ(formatPackPanelKey(pkg.game.id, pkg.panels[0].id), "gtnh_totals_test:cleanroom_panel");
    EXPECT_EQ(formatPackPanelWindowName(pkg.game.id, pkg.panels[0]),
              "Cleanroom Overview###pack_panel:gtnh_totals_test:cleanroom_panel");
}

TEST(ScopedTotalsTest, MultiKeyGroupByInheritsBadgeColorFromFirstNonEmptySecondaryKey) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gtnh_multi_tier_badge_test", "name": "GTNH Multi-Tier Badge Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "tiers": {
          "options": [
            { "key": "lv", "label": "Low Voltage", "badge_label": "LV", "badge_color": "#BDBDBD" },
            { "key": "ev", "label": "Extreme Voltage", "badge_label": "EV", "badge_color": "#A855F7" }
          ]
        }
      },
      "parameters": {
        "voltage_tier": { "type": "enum", "option_set": "tiers", "default": "lv" },
        "multi_voltage_tier": { "type": "enum", "option_set": "tiers", "default": "ev" }
      },
      "profiles": {
        "singleblock": { "params": ["voltage_tier"] },
        "multiblock":  { "params": ["multi_voltage_tier"] }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "machines": [
        { "id": "macerator", "name": "Macerator", "profile": "singleblock", "categories": ["crush"], "speed": 1.0 },
        { "id": "ebf",       "name": "Electric Blast Furnace", "profile": "multiblock", "categories": ["smelt"], "speed": 1.0 }
      ],
      "recipes": [
        { "id": "r_crush", "name": "Crush", "category": "crush", "time": 1.0,
          "in": [["ore", 1]], "out": [["ingot", 1]] },
        { "id": "r_smelt", "name": "Smelt", "category": "smelt", "time": 1.0,
          "in": [["ore", 1]], "out": [["ingot", 1]] }
      ],
      "totals_sections": [
        {
          "kind": "group_breakdown",
          "title": "Machines",
          "group_by": ["machine.id", "param.voltage_tier", "param.multi_voltage_tier"],
          "row": { "icon": "machine", "label": "machine.name" }
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph graph(pkg);
    const uint64_t nSb = graph.addNode("SB", "r_crush", "macerator");
    const uint64_t nMb = graph.addNode("MB", "r_smelt", "ebf");
    ASSERT_TRUE(graph.setNodeMachineConstraint(nSb, 1.0, ConstraintMode::TARGET));
    ASSERT_TRUE(graph.setNodeMachineConstraint(nMb, 2.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
    ASSERT_EQ(res.sections.size(), 1u);
    const auto& groups = res.sections[0].groups;
    ASSERT_EQ(groups.size(), 2u);

    const GroupBreakdownRow* sbRow = nullptr;
    const GroupBreakdownRow* mbRow = nullptr;
    for (const auto& r : groups) {
        if (r.machine_key == "macerator") sbRow = &r;
        if (r.machine_key == "ebf") mbRow = &r;
    }
    ASSERT_NE(sbRow, nullptr);
    ASSERT_NE(mbRow, nullptr);

    EXPECT_EQ(sbRow->badge_text, "LV");
    EXPECT_EQ(sbRow->badge_color, "#BDBDBD");
    EXPECT_EQ(sbRow->badge_option_set, "tiers");
    EXPECT_EQ(sbRow->badge_option_key, "lv");

    // Multiblock lacks param.voltage_tier (ki == 1) and matches param.multi_voltage_tier (ki == 2):
    // it must still inherit badge_color and option metadata from the first non-empty secondary key.
    EXPECT_EQ(mbRow->badge_text, "EV");
    EXPECT_EQ(mbRow->badge_color, "#A855F7");
    EXPECT_EQ(mbRow->badge_option_set, "tiers");
    EXPECT_EQ(mbRow->badge_option_key, "ev");
}

TEST(ScopedTotalsTest, InactiveSumMetricsHiddenInMetricsSummaryAndGroupTooltip) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "inactive_metrics_totals_test", "name": "Inactive Metrics Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "globals": {
        "enable_pollution": { "type": "bool", "default": false }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "EU/t", "aggregate": "sum", "display": ["totals"] },
        "pollution": { "label": "Pollution", "unit": "gibbl/s", "aggregate": "sum", "display": ["totals"] },
        "computation": { "label": "Computation", "unit": "", "aggregate": "sum", "display": ["totals"] }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "ingot", "name": "Ingot" }
      ],
      "profiles": {
        "ebf_prof": {
          "metrics": {
            "power": { "per_machine": "120.0" },
            "pollution": { "enabled": "global.enable_pollution", "per_machine": "300.0" },
            "computation": { "enabled": false, "per_machine": "4.0" }
          }
        }
      },
      "machines": [
        { "id": "ebf", "name": "EBF", "profile": "ebf_prof" }
      ],
      "recipes": [
        { "id": "r_smelt", "name": "Smelt", "time": 1.0, "machines": ["ebf"],
          "in": [["ore", 1]], "out": [["ingot", 1]] }
      ],
      "totals_sections": [
        {
          "kind": "metrics_summary",
          "title": "Summary",
          "metrics": ["power", "pollution", "computation"]
        },
        {
          "kind": "group_breakdown",
          "title": "Machines",
          "group_by": ["machine.id"],
          "row": { "icon": "machine", "label": "machine.name" },
          "tooltip": { "metrics": ["power", "pollution", "computation"], "show_nodes": true }
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph graph(pkg);
    const uint64_t n = graph.addNode("EBF 1", "r_smelt", "ebf");
    ASSERT_TRUE(graph.setNodeMachineConstraint(n, 2.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Pollution & computation are disabled -> both are omitted from metrics_summary and group tooltip
    {
        const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
        ASSERT_EQ(res.sections.size(), 2u);
        ASSERT_EQ(res.sections[0].metrics.size(), 1u);
        EXPECT_EQ(res.sections[0].metrics[0].metric_id, "power");
        EXPECT_NEAR(res.sections[0].metrics[0].value, 240.0, 1e-4);

        ASSERT_EQ(res.sections[1].groups.size(), 1u);
        const GroupBreakdownTooltipData tip = computeGroupBreakdownTooltip(
            graph, solver, pkg.totals_sections[1], res.sections[1].groups[0]);
        ASSERT_EQ(tip.metrics.size(), 1u);
        EXPECT_EQ(tip.metrics[0].metric_id, "power");
    }

    // Enabling pollution makes it appear in both metrics_summary and group tooltip, while computation stays hidden
    ASSERT_TRUE(graph.setGlobalParam("enable_pollution", gamedata::ParamValue::boolean(true)));
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    {
        const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
        ASSERT_EQ(res.sections[0].metrics.size(), 2u);
        EXPECT_EQ(res.sections[0].metrics[0].metric_id, "power");
        EXPECT_EQ(res.sections[0].metrics[1].metric_id, "pollution");
        EXPECT_NEAR(res.sections[0].metrics[1].value, 600.0, 1e-4);

        ASSERT_EQ(res.sections[1].groups.size(), 1u);
        const GroupBreakdownTooltipData tip = computeGroupBreakdownTooltip(
            graph, solver, pkg.totals_sections[1], res.sections[1].groups[0]);
        ASSERT_EQ(tip.metrics.size(), 2u);
        EXPECT_EQ(tip.metrics[0].metric_id, "power");
        EXPECT_EQ(tip.metrics[1].metric_id, "pollution");
    }
}

TEST(ScopedTotalsTest, PanelSectionVisibleIfAndNodeListParamColumns) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "nodelist_param_test", "name": "NodeList Param Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "globals": {
        "show_list": { "label": "Show List", "type": "bool", "default": false }
      },
      "option_sets": {
        "tiers": {
          "options": [
            { "key": "hv", "label": "High Voltage", "badge_label": "HV", "badge_color": "#FFFF1E" }
          ]
        }
      },
      "parameters": {
        "tier": { "label": "Tier", "type": "enum", "option_set": "tiers", "default": "hv" },
        "clock": { "label": "Clock", "type": "number", "default": 150, "min": "1", "max": "250", "unit": "%" },
        "hidden_p": { "label": "Hidden", "type": "int", "default": 5, "visible_if": "false" }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "W", "aggregate": "sum", "display": ["totals"] }
      },
      "profiles": {
        "p": {
          "params": ["tier", "clock", "hidden_p"],
          "metrics": { "power": { "per_machine": "100" } }
        }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "plate", "name": "Plate" }
      ],
      "machines": [
        { "id": "m1", "name": "M1", "profile": "p" }
      ],
      "recipes": [
        { "id": "r1", "name": "R1", "machines": ["m1"], "time": 1, "in": [["ore", 1]], "out": [["plate", 1]] }
      ],
      "totals_sections": [
        { "kind": "metrics_summary", "title": "Always" },
        {
          "kind": "node_list",
          "title": "Configured Nodes",
          "visible_if": "global.show_list",
          "columns": ["machine_count", "param.tier", "param.clock", "param.hidden_p", "power"]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryGraph graph(pkg);
    const uint64_t n1 = graph.addNode("Node 1", "r1", "m1");
    ASSERT_NE(graph.getNode(n1), nullptr);
    ASSERT_TRUE(graph.setNodeMachineConstraint(n1, 2.0, ConstraintMode::TARGET));

    FactorySolver solver;
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Initially global.show_list == false -> section[1] is hidden and skipped
    {
        const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
        ASSERT_EQ(res.sections.size(), 2u);
        EXPECT_TRUE(res.sections[0].visible);
        EXPECT_FALSE(res.sections[1].visible);
        EXPECT_TRUE(res.sections[1].nodes.empty());
    }

    // Toggle global.show_list == true -> section[1] becomes visible and populates param.<id> cells
    ASSERT_TRUE(graph.setGlobalParam("show_list", gamedata::ParamValue::boolean(true)));
    ASSERT_EQ(solver.solve(graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    {
        const ScopedTotalsResult res = computeScopedTotals(graph, solver, TotalsScope::Project);
        ASSERT_EQ(res.sections.size(), 2u);
        EXPECT_TRUE(res.sections[1].visible);
        ASSERT_EQ(res.sections[1].nodes.size(), 1u);
        const auto& cells = res.sections[1].nodes[0].cells;
        ASSERT_EQ(cells.size(), 5u);

        EXPECT_EQ(cells[0].column_id, "machine_count");
        EXPECT_NEAR(cells[0].value, 2.0, 1e-6);

        EXPECT_TRUE(cells[1].is_param);
        EXPECT_TRUE(cells[1].has_value);
        EXPECT_EQ(cells[1].display_text, "HV");
        EXPECT_EQ(cells[1].badge_color, "#FFFF1E");
        EXPECT_EQ(cells[1].option_set, "tiers");
        EXPECT_EQ(cells[1].option_key, "hv");

        EXPECT_TRUE(cells[2].is_param);
        EXPECT_TRUE(cells[2].has_value);
        EXPECT_EQ(cells[2].display_text, "150%");

        EXPECT_TRUE(cells[3].is_param);
        EXPECT_FALSE(cells[3].has_value); // hidden_p has visible_if: false

        EXPECT_FALSE(cells[4].is_param);
        EXPECT_TRUE(cells[4].has_value);
        EXPECT_NEAR(cells[4].value, 200.0, 1e-6);
    }
}
