#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include "core/data/GameDataLoader.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/ProjectMigrator.h"
#include "services/UndoRedoSystem.h"

namespace fs = std::filesystem;

namespace {

std::shared_ptr<const GameData> loadPackFromJson(const std::string& jsonStr) {
    auto gd = std::make_shared<GameData>();
    gamedata::LoadReport report;
    const bool loaded = gamedata::loadGamePackageFromMemory(jsonStr, {}, *gd, report, /*ignore_errors=*/false);
    if (!loaded) {
        std::string errs;
        for (const auto& e : report.errors) errs += e.formatted + "\n";
        ADD_FAILURE() << "Failed to load test pack:\n" << errs;
        return nullptr;
    }
    gamedata::ensureBuiltInDefaultProfile(*gd);
    return gd;
}

std::string makeBasePackV1() {
    return R"JSON({
        "schema_version": 4,
        "game": { "id": "test_game", "name": "Test Game", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "globals": {
            "tech_level": { "type": "int", "label": "Tech", "default": 1, "min": "1", "max": "5" },
            "legacy_global": { "type": "bool", "label": "Legacy", "default": true }
        },
        "parameters": {
            "clock": { "type": "number", "label": "Clock", "default": 1.0, "min": "0.1", "max": "2.5" },
            "legacy_param": { "type": "int", "label": "Old Param", "default": 2, "min": "0", "max": "10" }
        },
        "profiles": {
            "std": {
                "params": ["clock", "legacy_param"],
                "craft_time": "recipe.time / (machine.speed * param.clock)"
            }
        },
        "resources": [
            { "id": "iron",   "name": "Iron Ore",     "kind": "item" },
            { "id": "copper", "name": "Copper Ore",   "kind": "item" },
            { "id": "wood",   "name": "Wood",         "kind": "item" },
            { "id": "alloy",  "name": "Bronze Alloy", "kind": "item" },
            { "id": "plate",  "name": "Alloy Plate",  "kind": "item" },
            { "id": "gold",   "name": "Gold Ore",     "kind": "item" },
            { "id": "stone",  "name": "Stone",        "kind": "item" }
        ],
        "machines": [
            { "id": "smelter_mk1", "name": "Smelter Mk1", "speed": 1.0, "profile": "std" },
            { "id": "smelter_mk2", "name": "Smelter Mk2", "speed": 2.0, "profile": "std" },
            { "id": "press_mk1",   "name": "Press Mk1",   "speed": 1.0, "profile": "std" }
        ],
        "recipes": [
            {
                "id": "make_iron",
                "name": "Mine Iron",
                "time": 1.0,
                "machines": ["smelter_mk1"],
                "in": [],
                "out": [["iron", 1.0]]
            },
            {
                "id": "make_copper",
                "name": "Mine Copper",
                "time": 1.0,
                "machines": ["smelter_mk1"],
                "in": [],
                "out": [["copper", 1.0]]
            },
            {
                "id": "make_wood",
                "name": "Chop Wood",
                "time": 1.0,
                "machines": ["smelter_mk1"],
                "in": [],
                "out": [["wood", 1.0]]
            },
            {
                "id": "make_alloy",
                "name": "Smelt Alloy",
                "time": 2.0,
                "machines": ["smelter_mk1", "smelter_mk2"],
                "in": [["iron", 2.0], ["copper", 1.0]],
                "out": [["alloy", 2.0]]
            },
            {
                "id": "make_plate",
                "name": "Press Plate",
                "time": 1.0,
                "machines": ["press_mk1"],
                "in": [["alloy", 1.0]],
                "out": [["plate", 1.0]]
            },
            {
                "id": "make_wood_alloy",
                "name": "Charcoal Alloy",
                "time": 2.0,
                "machines": ["smelter_mk1"],
                "in": [["iron", 1.0], ["wood", 1.0]],
                "out": [["alloy", 1.0]]
            },
            {
                "id": "removed_recipe",
                "name": "Deprecated Recipe",
                "time": 1.0,
                "machines": ["smelter_mk1"],
                "in": [["iron", 1.0]],
                "out": [["plate", 1.0]]
            }
        ]
    })JSON";
}

} // namespace

TEST(PackMigrationTest, CleanVersionBumpPreservesGraphAndSubgraphs) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    std::string v2Json = makeBasePackV1();
    const size_t pos = v2Json.find("\"1.0\"");
    ASSERT_NE(pos, std::string::npos);
    v2Json.replace(pos, 5, "\"2.0\"");
    auto v2 = loadPackFromJson(v2Json);
    ASSERT_NE(v2, nullptr);

    FactoryGraph src(v1);
    src.setGlobalParam("tech_level", gamedata::ParamValue::number(3.0));
    src.setMachinePreferred("smelter_mk2", true);

    const uint64_t sgId = src.addSubgraph("Smelting", kRootSubgraphId, Vec2{100.0f, 50.0f});
    const uint64_t nIron = src.addNode("Mine Iron", "make_iron");
    const uint64_t nCopper = src.addNode("Mine Copper", "make_copper");
    const uint64_t nAlloy = src.addNode("Smelt Alloy", "make_alloy", "smelter_mk2");
    src.setNodeSubgraph(nAlloy, sgId);
    src.setNodeParam(nAlloy, "clock", gamedata::ParamValue::number(1.5));

    const uint64_t pIronOut = src.getNode(nIron)->output_ports[0];
    const uint64_t pCopperOut = src.getNode(nCopper)->output_ports[0];
    const uint64_t pAlloyIn0 = src.getNode(nAlloy)->input_ports[0];
    const uint64_t pAlloyIn1 = src.getNode(nAlloy)->input_ports[1];
    src.addConnection(pIronOut, pAlloyIn0);
    src.addConnection(pCopperOut, pAlloyIn1);
    src.setPortConstraint(src.getNode(nAlloy)->output_ports[0], 10.0, ConstraintMode::TARGET);

    const MigrationResult res = ProjectMigrator::migrate(src, v2);
    ASSERT_TRUE(res.ok) << res.error;
    ASSERT_NE(res.migrated_graph, nullptr);

    EXPECT_EQ(res.report.source_data_version, "1.0");
    EXPECT_EQ(res.report.target_data_version, "2.0");
    EXPECT_FALSE(res.report.hasErrors());
    EXPECT_EQ(res.report.total_nodes, 3u);
    EXPECT_EQ(res.report.resolved_unchanged, 3u);
    EXPECT_EQ(res.report.newly_unresolved_nodes, 0u);
    EXPECT_TRUE(res.report.remapped_ports.empty());
    EXPECT_TRUE(res.report.broken_wires.empty());

    const FactoryGraph& dst = *res.migrated_graph;
    EXPECT_EQ(dst.getGameData().game.data_version, "2.0");
    ASSERT_NE(dst.getSubgraph(sgId), nullptr);
    ASSERT_NE(dst.getNode(nAlloy), nullptr);
    EXPECT_EQ(dst.getNode(nAlloy)->subgraph_id, sgId);
    EXPECT_EQ(dst.getNode(nAlloy)->machine_key, "smelter_mk2");
    ASSERT_TRUE(dst.getNodeParam(nAlloy, "clock").has_value());
    EXPECT_DOUBLE_EQ(dst.getNodeParam(nAlloy, "clock")->asNumber(), 1.5);
    EXPECT_EQ(dst.getConnections().size(), 2u);
    EXPECT_TRUE(dst.isMachinePreferred("smelter_mk2"));
}

TEST(PackMigrationTest, ResolvesAliasesAcrossNodesPreferredMachinesAndVirtualTerminals) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    auto v2 = loadPackFromJson(R"JSON({
        "schema_version": 4,
        "game": { "id": "test_game", "name": "Test Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "id_aliases": {
            "rec@make_alloy": "smelt_bronze_v2",
            "mac@smelter_mk2": "blast_furnace_v2",
            "res@iron": "iron_ore_v2",
            "res@copper": "copper_ore_v2",
            "res@alloy": "bronze_v2"
        },
        "profiles": {
            "std": { "craft_time": "recipe.time / machine.speed" }
        },
        "resources": [
            { "id": "iron_ore_v2",   "name": "Iron Ore v2",   "kind": "item" },
            { "id": "copper_ore_v2", "name": "Copper Ore v2", "kind": "item" },
            { "id": "bronze_v2",     "name": "Bronze v2",     "kind": "item" }
        ],
        "machines": [
            { "id": "smelter_mk1",      "name": "Smelter Mk1",   "speed": 1.0, "profile": "std" },
            { "id": "blast_furnace_v2", "name": "Blast Furnace", "speed": 3.0, "profile": "std" }
        ],
        "recipes": [
            {
                "id": "smelt_bronze_v2",
                "name": "Smelt Bronze v2",
                "time": 2.0,
                "machines": ["smelter_mk1", "blast_furnace_v2"],
                "in": [["iron_ore_v2", 2.0], ["copper_ore_v2", 1.0]],
                "out": [["bronze_v2", 2.0]]
            }
        ]
    })JSON");
    ASSERT_NE(v2, nullptr);

    FactoryGraph src(v1);
    src.setMachinePreferred("smelter_mk2", true);
    src.setMachinePreferred("press_mk1", true); // Removed in v2

    const uint64_t nImp = src.addVirtualNode(NodeKind::ResourceSource, "iron", "Iron In");
    const uint64_t nAlloy = src.addNode("Smelt Alloy", "make_alloy", "smelter_mk2");
    src.addConnection(src.getNode(nImp)->output_ports[0], src.getNode(nAlloy)->input_ports[0]);

    const MigrationResult res = ProjectMigrator::migrate(src, v2);
    ASSERT_TRUE(res.ok) << res.error;
    EXPECT_FALSE(res.report.hasErrors());
    EXPECT_EQ(res.report.resolved_via_alias, 2u);
    EXPECT_EQ(res.report.preferred_machines_aliased, 1u);
    EXPECT_EQ(res.report.preferred_machines_dropped, 1u);

    const FactoryGraph& dst = *res.migrated_graph;
    EXPECT_EQ(dst.getNode(nImp)->virtual_resource_key, "iron_ore_v2");
    EXPECT_EQ(dst.getNode(nAlloy)->selected_recipe_key, "smelt_bronze_v2");
    EXPECT_EQ(dst.getNode(nAlloy)->machine_key, "blast_furnace_v2");
    EXPECT_TRUE(dst.isMachinePreferred("blast_furnace_v2"));
    EXPECT_FALSE(dst.isMachinePreferred("press_mk1"));
    ASSERT_EQ(dst.getConnections().size(), 1u);
    EXPECT_EQ(dst.getConnections()[0].state, WireState::OK);
}

TEST(PackMigrationTest, RemapsSwappedAndShiftedPortsWithoutBreakingWires) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    // v2 swaps make_alloy inputs [copper, iron] and shifts make_wood_alloy inputs [wood, stone] (iron removed!)
    auto v2 = loadPackFromJson(R"JSON({
        "schema_version": 4,
        "game": { "id": "test_game", "name": "Test Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "profiles": {
            "std": { "craft_time": "recipe.time / machine.speed" }
        },
        "resources": [
            { "id": "iron",   "name": "Iron Ore",     "kind": "item" },
            { "id": "copper", "name": "Copper Ore",   "kind": "item" },
            { "id": "wood",   "name": "Wood",         "kind": "item" },
            { "id": "stone",  "name": "Stone",        "kind": "item" },
            { "id": "alloy",  "name": "Bronze Alloy", "kind": "item" },
            { "id": "plate",  "name": "Alloy Plate",  "kind": "item" },
            { "id": "gold",   "name": "Gold Ore",     "kind": "item" }
        ],
        "machines": [
            { "id": "smelter_mk1", "name": "Smelter Mk1", "speed": 1.0, "profile": "std" },
            { "id": "smelter_mk2", "name": "Smelter Mk2", "speed": 2.0, "profile": "std" }
        ],
        "recipes": [
            { "id": "make_iron",   "name": "Mine Iron",   "time": 1.0, "machines": ["smelter_mk1"], "in": [], "out": [["iron", 1.0]] },
            { "id": "make_copper", "name": "Mine Copper", "time": 1.0, "machines": ["smelter_mk1"], "in": [], "out": [["copper", 1.0]] },
            { "id": "make_wood",   "name": "Chop Wood",   "time": 1.0, "machines": ["smelter_mk1"], "in": [], "out": [["wood", 1.0]] },
            {
                "id": "make_alloy",
                "name": "Smelt Alloy",
                "time": 2.0,
                "machines": ["smelter_mk1", "smelter_mk2"],
                "in": [["copper", 1.0], ["iron", 2.0]],
                "out": [["alloy", 2.0]]
            },
            {
                "id": "make_wood_alloy",
                "name": "Charcoal Alloy",
                "time": 2.0,
                "machines": ["smelter_mk1"],
                "in": [["wood", 1.0], ["stone", 1.0]],
                "out": [["alloy", 1.0]]
            }
        ]
    })JSON");
    ASSERT_NE(v2, nullptr);

    FactoryGraph src(v1);
    const uint64_t nIron = src.addNode("Mine Iron", "make_iron");
    const uint64_t nCopper = src.addNode("Mine Copper", "make_copper");
    const uint64_t nWood = src.addNode("Chop Wood", "make_wood");
    const uint64_t nAlloy = src.addNode("Smelt Alloy", "make_alloy");
    const uint64_t nWoodAlloy = src.addNode("Charcoal Alloy", "make_wood_alloy");

    const uint64_t alloyInIron = src.getNode(nAlloy)->input_ports[0];   // in:0 = iron
    const uint64_t alloyInCopper = src.getNode(nAlloy)->input_ports[1]; // in:1 = copper
    src.setPortConstraint(alloyInIron, 12.0, ConstraintMode::LIMIT);
    const uint64_t cAlloyIron = src.addConnection(src.getNode(nIron)->output_ports[0], alloyInIron);
    const uint64_t cAlloyCopper = src.addConnection(src.getNode(nCopper)->output_ports[0], alloyInCopper);

    const uint64_t woodAlloyInIron = src.getNode(nWoodAlloy)->input_ports[0]; // in:0 = iron (removed in v2)
    const uint64_t woodAlloyInWood = src.getNode(nWoodAlloy)->input_ports[1]; // in:1 = wood (moved to in:0 in v2)
    const uint64_t cWoodIron = src.addConnection(src.getNode(nIron)->output_ports[0], woodAlloyInIron);
    const uint64_t cWoodWood = src.addConnection(src.getNode(nWood)->output_ports[0], woodAlloyInWood);

    const MigrationResult res = ProjectMigrator::migrate(src, v2);
    ASSERT_TRUE(res.ok) << res.error;
    const FactoryGraph& dst = *res.migrated_graph;

    // 3 ports remapped: alloy(in:0->in:1, in:1->in:0) and wood_alloy(in:1->in:0)
    EXPECT_EQ(res.report.remapped_ports.size(), 3u);

    // Swapped alloy wires are both OK and preserved port IDs + constraint!
    ASSERT_NE(dst.getConnection(cAlloyIron), nullptr);
    ASSERT_NE(dst.getConnection(cAlloyCopper), nullptr);
    EXPECT_EQ(dst.getConnection(cAlloyIron)->state, WireState::OK);
    EXPECT_EQ(dst.getConnection(cAlloyCopper)->state, WireState::OK);
    EXPECT_EQ(dst.getPort(alloyInIron)->slot_key, "in:1");
    EXPECT_EQ(dst.getPort(alloyInIron)->resource_key, "iron");
    EXPECT_DOUBLE_EQ(dst.getPort(alloyInIron)->user_constraint, 12.0);
    EXPECT_EQ(dst.getPort(alloyInCopper)->slot_key, "in:0");
    EXPECT_EQ(dst.getPort(alloyInCopper)->resource_key, "copper");

    // Shifted wood port rescued to in:0 (wire OK), while removed iron port became inactive unresolved without colliding!
    ASSERT_NE(dst.getConnection(cWoodWood), nullptr);
    EXPECT_EQ(dst.getConnection(cWoodWood)->state, WireState::OK);
    EXPECT_EQ(dst.getPort(woodAlloyInWood)->slot_key, "in:0");
    ASSERT_NE(dst.getPort(woodAlloyInIron), nullptr);
    EXPECT_TRUE(dst.getPort(woodAlloyInIron)->is_unresolved);
    ASSERT_NE(dst.getConnection(cWoodIron), nullptr);
    EXPECT_EQ(dst.getConnection(cWoodIron)->state, WireState::INACTIVE);
}

TEST(PackMigrationTest, UnresolvedNodeLifecycleMutedRoundTripAndRecovery) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    // v2 drops removed_recipe and legacy_param/legacy_global, and makes smelter_mk1 incompatible with make_alloy
    auto v2 = loadPackFromJson(R"JSON({
        "schema_version": 4,
        "game": { "id": "test_game", "name": "Test Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "globals": {
            "tech_level": { "type": "int", "label": "Tech", "default": 1, "min": "1", "max": "5" }
        },
        "parameters": {
            "clock": { "type": "number", "label": "Clock", "default": 1.0, "min": "0.1", "max": "2.5" }
        },
        "profiles": {
            "std": { "params": ["clock"], "craft_time": "recipe.time / (machine.speed * param.clock)" }
        },
        "resources": [
            { "id": "iron",   "name": "Iron Ore",     "kind": "item" },
            { "id": "copper", "name": "Copper Ore",   "kind": "item" },
            { "id": "alloy",  "name": "Bronze Alloy", "kind": "item" },
            { "id": "plate",  "name": "Alloy Plate",  "kind": "item" }
        ],
        "machines": [
            { "id": "smelter_mk1", "name": "Smelter Mk1", "speed": 1.0, "profile": "std" },
            { "id": "smelter_mk2", "name": "Smelter Mk2", "speed": 2.0, "profile": "std" }
        ],
        "recipes": [
            { "id": "make_iron", "name": "Mine Iron", "time": 1.0, "machines": ["smelter_mk1"], "in": [], "out": [["iron", 1.0]] },
            {
                "id": "make_alloy",
                "name": "Smelt Alloy",
                "time": 2.0,
                "machines": ["smelter_mk2"],
                "in": [["iron", 2.0], ["copper", 1.0]],
                "out": [["alloy", 2.0]]
            }
        ]
    })JSON");
    ASSERT_NE(v2, nullptr);

    FactoryGraph src(v1);
    src.setGlobalParam("legacy_global", gamedata::ParamValue::boolean(false));
    const uint64_t nIron = src.addNode("Mine Iron", "make_iron");
    const uint64_t nRemoved = src.addNode("Deprecated Recipe", "removed_recipe");
    src.setNodeMuted(nRemoved, true); // Verify muted survives unresolved serialize/deserialize!
    const uint64_t nAlloy = src.addNode("Smelt Alloy", "make_alloy", "smelter_mk1"); // Falls back to smelter_mk2 in v2
    src.setNodeParam(nAlloy, "legacy_param", gamedata::ParamValue::number(7.0));
    src.addConnection(src.getNode(nIron)->output_ports[0], src.getNode(nRemoved)->input_ports[0]);

    // Migrate v1 -> v2
    const MigrationResult res12 = ProjectMigrator::migrate(src, v2);
    ASSERT_TRUE(res12.ok) << res12.error;
    EXPECT_EQ(res12.report.newly_unresolved_nodes, 1u);
    ASSERT_EQ(res12.report.unresolved_nodes.size(), 1u);
    EXPECT_EQ(res12.report.unresolved_nodes[0].recipe_key, "removed_recipe");
    EXPECT_FALSE(res12.report.unresolved_nodes[0].was_already_unresolved);
    ASSERT_EQ(res12.report.machine_fallbacks.size(), 1u);
    EXPECT_EQ(res12.report.machine_fallbacks[0].old_machine_key, "smelter_mk1");
    EXPECT_EQ(res12.report.machine_fallbacks[0].new_machine_key, "smelter_mk2");
    EXPECT_EQ(res12.report.unknown_globals_preserved, 1u);
    EXPECT_EQ(res12.report.unknown_params_preserved, 2u); // Both nIron and nAlloy had legacy_param from v1's std profile

    const FactoryGraph& mid = *res12.migrated_graph;
    ASSERT_NE(mid.getNode(nRemoved), nullptr);
    EXPECT_TRUE(mid.getNode(nRemoved)->is_unresolved);
    EXPECT_TRUE(mid.getNode(nRemoved)->muted);

    // Re-migrate v2 -> v1: previously unresolved node recovers cleanly AND muted flag is preserved!
    MigrationResult res21 = ProjectMigrator::migrate(mid, v1);
    ASSERT_TRUE(res21.ok) << res21.error;
    EXPECT_EQ(res21.report.newly_resolved_nodes, 1u);
    EXPECT_EQ(res21.report.newly_unresolved_nodes, 0u);
    ASSERT_NE(res21.migrated_graph->getNode(nRemoved), nullptr);
    EXPECT_FALSE(res21.migrated_graph->getNode(nRemoved)->is_unresolved);
    EXPECT_TRUE(res21.migrated_graph->getNode(nRemoved)->muted);
    ASSERT_EQ(res21.migrated_graph->getConnections().size(), 1u);
    // Wire is INACTIVE while the recovered node remains muted; unmuting activates it to OK.
    EXPECT_EQ(res21.migrated_graph->getConnections()[0].state, WireState::INACTIVE);
    res21.migrated_graph->setNodeMuted(nRemoved, false);
    EXPECT_EQ(res21.migrated_graph->getConnections()[0].state, WireState::OK);
}

TEST(PackMigrationTest, CrossGameIdGuardHonorsOption) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    std::string otherJson = makeBasePackV1();
    const size_t pos = otherJson.find("\"test_game\"");
    ASSERT_NE(pos, std::string::npos);
    otherJson.replace(pos, 11, "\"other_game\"");
    auto other = loadPackFromJson(otherJson);
    ASSERT_NE(other, nullptr);

    FactoryGraph src(v1);
    src.addNode("Mine Iron", "make_iron");

    MigrationOptions strictOpts;
    strictOpts.allow_different_game_id = false;
    const MigrationResult blocked = ProjectMigrator::migrate(src, other, strictOpts);
    EXPECT_FALSE(blocked.ok);

    MigrationOptions allowOpts;
    allowOpts.allow_different_game_id = true;
    const MigrationResult allowed = ProjectMigrator::migrate(src, other, allowOpts);
    ASSERT_TRUE(allowed.ok) << allowed.error;
    EXPECT_TRUE(allowed.report.game_id_changed);
    EXPECT_EQ(allowed.migrated_graph->getGameData().game.id, "other_game");
}

TEST(PackMigrationTest, ReplaceNodeRecipeOnNormalAndUnresolvedNodesWithUndoRedo) {
    auto v1 = loadPackFromJson(makeBasePackV1());
    ASSERT_NE(v1, nullptr);

    auto v2 = loadPackFromJson(R"JSON({
        "schema_version": 4,
        "game": { "id": "test_game", "name": "Test Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "profiles": {
            "std": { "craft_time": "recipe.time / machine.speed" }
        },
        "resources": [
            { "id": "iron",   "name": "Iron Ore",     "kind": "item" },
            { "id": "copper", "name": "Copper Ore",   "kind": "item" },
            { "id": "wood",   "name": "Wood",         "kind": "item" },
            { "id": "alloy",  "name": "Bronze Alloy", "kind": "item" },
            { "id": "plate",  "name": "Alloy Plate",  "kind": "item" }
        ],
        "machines": [
            { "id": "smelter_mk1", "name": "Smelter Mk1", "speed": 1.0, "profile": "std" },
            { "id": "smelter_mk2", "name": "Smelter Mk2", "speed": 2.0, "profile": "std" }
        ],
        "recipes": [
            { "id": "make_iron", "name": "Mine Iron", "time": 1.0, "machines": ["smelter_mk1"], "in": [], "out": [["iron", 1.0]] },
            {
                "id": "make_alloy",
                "name": "Smelt Alloy",
                "time": 2.0,
                "machines": ["smelter_mk1", "smelter_mk2"],
                "in": [["iron", 2.0], ["copper", 1.0]],
                "out": [["alloy", 2.0]]
            },
            {
                "id": "make_plate_direct",
                "name": "Direct Iron Plate",
                "time": 1.0,
                "machines": ["smelter_mk1", "smelter_mk2"],
                "in": [["iron", 2.0]],
                "out": [["plate", 1.0]]
            },
            { "id": "use_plate", "name": "Consume Plate", "time": 1.0, "machines": ["smelter_mk1"], "in": [["plate", 1.0]], "out": [] }
        ]
    })JSON");
    ASSERT_NE(v2, nullptr);

    // Create graph in v1: Mine Iron -> Deprecated Recipe (iron -> plate) -> Export Plate
    FactoryGraph src(v1);
    const uint64_t nIron = src.addNode("Mine Iron", "make_iron");
    const uint64_t nUnres = src.addNode("Deprecated Recipe", "removed_recipe");
    const uint64_t nExport = src.addVirtualNode(NodeKind::ResourceSink, "plate", "Plate Export");
    const uint64_t pUnresIn = src.getNode(nUnres)->input_ports[0];
    const uint64_t pUnresOut = src.getNode(nUnres)->output_ports[0];
    src.setPortConstraint(pUnresOut, 5.0, ConstraintMode::TARGET);
    const uint64_t cIn = src.addConnection(src.getNode(nIron)->output_ports[0], pUnresIn);
    const uint64_t cOut = src.addConnection(pUnresOut, src.getNode(nExport)->input_ports[0]);

    // Migrate to v2 -> nUnres becomes UNRESOLVED (ports have empty resource_key!)
    MigrationResult mig = ProjectMigrator::migrate(src, v2);
    ASSERT_TRUE(mig.ok);
    FactoryGraph& g = *mig.migrated_graph;
    ASSERT_TRUE(g.getNode(nUnres)->is_unresolved);
    EXPECT_TRUE(g.getPort(pUnresIn)->resource_key.empty());

    // Repair nUnres via ChangeRecipeCommand -> Direct Iron Plate (preferred machine smelter_mk2)
    UndoRedoManager undoMgr(50);
    auto cmd = std::make_unique<ChangeRecipeCommand>(nUnres, "removed_recipe", "make_plate_direct", "smelter_mk2");
    const ChangeRecipeCommand* cmdPtr = cmd.get();
    undoMgr.executeCommand(std::move(cmd), g);

    ASSERT_TRUE(cmdPtr->getLastResult().ok);
    EXPECT_EQ(cmdPtr->getLastResult().preserved_ports, 2u);
    EXPECT_EQ(cmdPtr->getLastResult().preserved_connections, 2u);
    EXPECT_EQ(cmdPtr->getLastResult().dropped_connections, 0u);

    EXPECT_FALSE(g.getNode(nUnres)->is_unresolved);
    EXPECT_EQ(g.getNode(nUnres)->selected_recipe_key, "make_plate_direct");
    EXPECT_EQ(g.getNode(nUnres)->machine_key, "smelter_mk2");
    EXPECT_EQ(g.getNode(nUnres)->name, "Direct Iron Plate");
    ASSERT_NE(g.getConnection(cIn), nullptr);
    ASSERT_NE(g.getConnection(cOut), nullptr);
    EXPECT_EQ(g.getConnection(cIn)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(cOut)->state, WireState::OK);
    EXPECT_DOUBLE_EQ(g.getPort(pUnresOut)->user_constraint, 5.0);

    // Undo restores UNRESOLVED state, old name, and ports cleanly
    undoMgr.undo(g);
    EXPECT_TRUE(g.getNode(nUnres)->is_unresolved);
    EXPECT_EQ(g.getNode(nUnres)->selected_recipe_key, "removed_recipe");
    EXPECT_EQ(g.getNode(nUnres)->name, "Deprecated Recipe");
    EXPECT_NE(g.getConnection(cIn), nullptr);
    EXPECT_NE(g.getConnection(cOut), nullptr);

    // Redo re-applies cleanly with identical machine & wires
    undoMgr.redo(g);
    EXPECT_FALSE(g.getNode(nUnres)->is_unresolved);
    EXPECT_EQ(g.getNode(nUnres)->selected_recipe_key, "make_plate_direct");
    EXPECT_EQ(g.getNode(nUnres)->machine_key, "smelter_mk2");
    EXPECT_EQ(g.getConnection(cIn)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(cOut)->state, WireState::OK);

    // Now test replacing a custom-named normal node where one wire is incompatible (plate out -> alloy out)
    g.getNode(nUnres)->name = "My Custom Stage";
    auto cmd2 = std::make_unique<ChangeRecipeCommand>(nUnres, "make_plate_direct", "make_alloy", "smelter_mk1");
    const ChangeRecipeCommand* cmd2Ptr = cmd2.get();
    undoMgr.executeCommand(std::move(cmd2), g);

    ASSERT_TRUE(cmd2Ptr->getLastResult().ok);
    EXPECT_EQ(cmd2Ptr->getLastResult().preserved_ports, 1u); // iron input kept
    EXPECT_EQ(cmd2Ptr->getLastResult().preserved_connections, 1u);
    EXPECT_EQ(cmd2Ptr->getLastResult().dropped_connections, 1u); // plate output wire dropped
    EXPECT_EQ(g.getNode(nUnres)->name, "My Custom Stage"); // custom name preserved!
    EXPECT_NE(g.getConnection(cIn), nullptr);
    EXPECT_EQ(g.getConnection(cOut), nullptr);

    // Undo restores the dropped plate output wire
    undoMgr.undo(g);
    EXPECT_EQ(g.getNode(nUnres)->selected_recipe_key, "make_plate_direct");
    EXPECT_EQ(g.getNode(nUnres)->name, "My Custom Stage");
    EXPECT_NE(g.getConnection(cIn), nullptr);
    EXPECT_NE(g.getConnection(cOut), nullptr);
}

TEST(PackMigrationTest, FilenameHelpersSanitizeAndAvoidClobbering) {
    EXPECT_EQ(ProjectMigrator::sanitizeFilenameToken("2.9.2"), "2.9.2");
    EXPECT_EQ(ProjectMigrator::sanitizeFilenameToken("GTNH 2.9.3 / beta:1"), "GTNH_2.9.3_beta_1");

    const fs::path tmpDir = fs::temp_directory_path() /
        ("fp_bak_test_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmpDir);
    const fs::path projPath = tmpDir / "Factory_14.fpp";

    const fs::path bak1 = ProjectMigrator::buildBackupPath(projPath, "2.9.2");
    EXPECT_EQ(bak1.filename().string(), "Factory_14.2.9.2.fpp.bak");

    // Touch bak1 -> next call returns .1
    {
        std::ofstream ofs(bak1);
        ofs << "old backup";
    }
    const fs::path bak2 = ProjectMigrator::buildBackupPath(projPath, "2.9.2");
    EXPECT_EQ(bak2.filename().string(), "Factory_14.2.9.2.fpp.bak.1");

    const fs::path copyPath = ProjectMigrator::buildCopyDefaultPath(projPath, "2.9.3");
    EXPECT_EQ(copyPath.filename().string(), "Factory_14_2.9.3.fpp");

    std::error_code ec;
    fs::remove_all(tmpDir, ec);
}
