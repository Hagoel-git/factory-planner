#include <gtest/gtest.h>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/GraphDiagnostics.h"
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
