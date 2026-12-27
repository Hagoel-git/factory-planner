#include <gtest/gtest.h>
#include "core/graph/FactorySolver.h"
#include "core/graph/FactoryGraph.h"
#include "core/data/GameData.h"
#include "core/data/GameDataLoader.h"

class FactorySolverTest : public ::testing::Test {
protected:
    GameData testGameData;
    std::unique_ptr<FactoryGraph> graph;
    std::unique_ptr<FactorySolver> solver;

    static void defResource(GameData& pkg, const std::string& id, const std::string& name) {
        gamedata::upsertResource(pkg, id, name);
    }

    static void defMachine(GameData& pkg, const std::string& id, const std::string& name, double speed = 1.0) {
        gamedata::upsertMachine(pkg, id, name, speed, "v3_compat");
    }

    static void defRecipe(
        GameData& pkg,
        const std::string& id,
        const std::string& name,
        std::vector<std::string> machines,
        const std::vector<std::pair<std::string, double>>& inputs,
        const std::vector<std::pair<std::string, double>>& outputs,
        double time = 1.0) {
        gamedata::upsertRecipe(pkg, id, name, time, std::move(machines), inputs, outputs);
    }

    void SetUp() override {
        testGameData = GameData{};
        testGameData.game.id = "test_game";
        testGameData.game.name = "TestGame";
        testGameData.game.data_version = "1.0.0";
        testGameData.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
        testGameData.units.default_rate = gamedata::RateUnit::PerSec;
        gamedata::ensureV3CompatProfile(testGameData);

        defResource(testGameData, "iron_ore", "Iron Ore");
        defResource(testGameData, "iron_ingot", "Iron Ingot");
        defResource(testGameData, "iron_plate", "Iron Plate");
        defResource(testGameData, "screw", "Screw");
        defResource(testGameData, "reinforced_plate", "Reinforced Plate");
        defResource(testGameData, "copper_ore", "Copper Ore");
        defResource(testGameData, "copper_ingot", "Copper Ingot");
        defResource(testGameData, "wire", "Wire");

        defMachine(testGameData, "miner", "Miner", 1.0);
        defMachine(testGameData, "smelter", "Smelter", 1.0);
        defMachine(testGameData, "constructor", "Constructor", 1.0);
        defMachine(testGameData, "assembler", "Assembler", 1.0);
        defMachine(testGameData, "sink", "AWESOME Sink", 1.0);

        defRecipe(testGameData, "mine_ore", "Mine Iron Ore", {"miner"},
                  {}, {{"iron_ore", 30.0}}, 1.0);
        defRecipe(testGameData, "smelt_ingot", "Smelt Iron Ingot", {"smelter"},
                  {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}}, 1.0);
        defRecipe(testGameData, "sink_ingot", "Sink Iron Ingot", {"sink"},
                  {{"iron_ingot", 1.0}}, {}, 1.0);
        defRecipe(testGameData, "make_plates", "Make Iron Plates", {"constructor"},
                  {{"iron_ingot", 30.0}}, {{"iron_plate", 20.0}}, 1.0);
        defRecipe(testGameData, "make_screws", "Make Screws", {"constructor"},
                  {{"iron_ingot", 10.0}}, {{"screw", 40.0}}, 1.0);
        defRecipe(testGameData, "make_reinforced", "Make Reinforced Plates", {"assembler"},
                  {{"iron_plate", 30.0}, {"screw", 60.0}}, {{"reinforced_plate", 5.0}}, 1.0);

        graph = std::make_unique<FactoryGraph>(testGameData);
        solver = std::make_unique<FactorySolver>();
    }

    void TearDown() override {
        solver.reset();
        graph.reset();
    }

    uint64_t addNode(const std::string& recipeKey) {
        const auto* rec = testGameData.findRecipe(recipeKey);
        std::string nodeName = rec ? rec->name : recipeKey;
        return graph->addNode(nodeName, recipeKey);
    }

    Port* getPort(uint64_t nodeId, const std::string& resourceKey, bool isInput) {
        Node* node = graph->getNode(nodeId);
        if (!node) return nullptr;
        const auto& port_ids = isInput ? node->input_ports : node->output_ports;
        for (uint64_t portId : port_ids) {
            Port* port = graph->getPort(portId);
            if (port && port->resource_key == resourceKey) {
                return port;
            }
        }
        return nullptr;
    }

    uint64_t addConnection(Port* from, Port* to) {
        if (!from || !to) return -1;
        return graph->addConnection(from->id, to->id);
    }

    void setClockSpeed(uint64_t nodeId, double clockPct) {
        graph->setNodeParam(nodeId, "clock", gamedata::ParamValue::number(clockPct));
    }

    void setProductionMultiplier(uint64_t nodeId, double multPct) {
        graph->setNodeParam(nodeId, "output_mult", gamedata::ParamValue::number(multPct));
    }

    void defResource(const std::string& id, const std::string& name) {
        gamedata::upsertResource(testGameData, id, name);
    }

    void defRecipe(
        const std::string& id,
        const std::string& name,
        double time,
        std::vector<std::string> machines,
        const std::vector<std::pair<std::string, double>>& inputs,
        const std::vector<std::pair<std::string, double>>& outputs) {
        gamedata::upsertRecipe(testGameData, id, name, time, std::move(machines), inputs, outputs);
    }
};

TEST_F(FactorySolverTest, EmptyGraph) {
    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
}

TEST_F(FactorySolverTest, SimpleChain) {
    uint64_t n_miner = addNode("mine_ore"); // 30 ore/s
    uint64_t n_smelter = addNode("smelt_ingot"); // 30 ore/s -> 30 ingot/s

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);

    addConnection(p_miner_out, p_smelter_in);

    graph->setPortConstraint(p_smelter_out->id, 60.0);
    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_smelter_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_smelter_in->rate, 60.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 60.0, 0.001);

    EXPECT_NEAR(graph->getNode(n_miner)->machine_count, 2.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 2.0, 0.001);
}

TEST_F(FactorySolverTest, SimpleSplit) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter1 = addNode("smelt_ingot");
    uint64_t n_smelter2 = addNode("smelt_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter1_in = getPort(n_smelter1, "iron_ore", true);
    Port* p_smelter2_in = getPort(n_smelter2, "iron_ore", true);
    Port* p_smelter1_out = getPort(n_smelter1, "iron_ingot", false);
    Port* p_smelter2_out = getPort(n_smelter2, "iron_ingot", false);

    addConnection(p_miner_out, p_smelter1_in);
    addConnection(p_miner_out, p_smelter2_in);

    graph->setPortConstraint(p_smelter1_out->id, 30.0);
    graph->setPortConstraint(p_smelter2_out->id, 60.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_smelter1_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_smelter1_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_smelter2_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_smelter2_in->rate, 60.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 90.0, 0.001);

    EXPECT_NEAR(graph->getNode(n_miner)->machine_count, 3.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter1)->machine_count, 1.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter2)->machine_count, 2.0, 0.001);
}

TEST_F(FactorySolverTest, SimpleMerge) {
    uint64_t n_miner1 = addNode("mine_ore");
    uint64_t n_miner2 = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");

    Port* p_miner1_out = getPort(n_miner1, "iron_ore", false);
    Port* p_miner2_out = getPort(n_miner2, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);

    addConnection(p_miner1_out, p_smelter_in);
    addConnection(p_miner2_out, p_smelter_in);

    graph->setPortConstraint(p_smelter_out->id, 60.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_smelter_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_smelter_in->rate, 60.0, 0.001);

    // The solver doesn't guarantee an even split, just that the sum is correct.
    EXPECT_NEAR(p_miner1_out->rate + p_miner2_out->rate, 60.0, 0.001);

    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 2.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_miner1)->machine_count + graph->getNode(n_miner2)->machine_count, 2.0, 0.001);
}

TEST_F(FactorySolverTest, MultiInputRecipe) {
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_screws = addNode("make_screws");
    uint64_t n_plates = addNode("make_plates");
    uint64_t n_rfp = addNode("make_reinforced");

    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_screws_in = getPort(n_screws, "iron_ingot", true);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_screws_out = getPort(n_screws, "screw", false);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);
    Port* p_rfp_in_screws = getPort(n_rfp, "screw", true);
    Port* p_rfp_in_plates = getPort(n_rfp, "iron_plate", true);
    Port* p_rfp_out = getPort(n_rfp, "reinforced_plate", false);

    addConnection(p_smelter_out, p_screws_in);
    addConnection(p_smelter_out, p_plates_in);
    addConnection(p_screws_out, p_rfp_in_screws);
    addConnection(p_plates_out, p_rfp_in_plates);

    graph->setPortConstraint(p_rfp_out->id, 10.0); // Want 10 RFP/s

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // RFP (5/s base): 10 / 5 = 2 machines
    // Inputs: 30 plate/s, 60 screw/s (base)
    EXPECT_NEAR(p_rfp_out->rate, 10.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_rfp)->machine_count, 2.0, 0.001);
    EXPECT_NEAR(p_rfp_in_plates->rate, 60.0, 0.001); // 30 * 2
    EXPECT_NEAR(p_rfp_in_screws->rate, 120.0, 0.001); // 60 * 2

    // Plates (20/s base): 60 / 20 = 3 machines
    // Inputs: 30 ingot/s (base)
    EXPECT_NEAR(p_plates_out->rate, 60.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_plates)->machine_count, 3.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 90.0, 0.001); // 30 * 3

    // Screws (40/s base): 120 / 40 = 3 machines
    // Inputs: 10 ingot/s (base)
    EXPECT_NEAR(p_screws_out->rate, 120.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_screws)->machine_count, 3.0, 0.001);
    EXPECT_NEAR(p_screws_in->rate, 30.0, 0.001); // 10 * 3

    // Smelter (30/s base): (90 + 30) / 30 = 4 machines
    EXPECT_NEAR(p_smelter_out->rate, 120.0, 0.001); // 90 + 30
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 4.0, 0.001);
}

TEST_F(FactorySolverTest, ChainWithDifferentRatios) {
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");

    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);

    addConnection(p_smelter_out, p_plates_in);

    // Want 20 plates/s. Recipe is 30 ingots -> 20 plates (3:2)
    graph->setPortConstraint(p_plates_out->id, 20.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Plates
    EXPECT_NEAR(p_plates_out->rate, 20.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 30.0, 0.001); // Should be 30
    EXPECT_NEAR(graph->getNode(n_plates)->machine_count, 1.0, 0.001);

    // Smelter
    EXPECT_NEAR(p_smelter_out->rate, 30.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 1.0, 0.001);
}

TEST_F(FactorySolverTest, InfeasibleSolution) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);

    addConnection(p_miner_out, p_smelter_in);

    // Constrain producer: Miner can only output 30 ore/s (1 machine)
    graph->setPortConstraint(p_miner_out->id, 30.0);

    // Constrain consumer: Smelter *wants* 60 ingots/s
    graph->setPortConstraint(p_smelter_out->id, 60.0);

    FactorySolver::SolverResult result = solver->solve(*graph);

    // The solver will *succeed* by finding the *optimal* solution,
    // which is to run at the maximum possible (30).
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // All rates should be capped at 30, not 60.
    EXPECT_NEAR(p_smelter_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_smelter_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);

    EXPECT_NEAR(graph->getNode(n_miner)->machine_count, 1.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 1.0, 0.001);
}

TEST_F(FactorySolverTest, UnconstrainedGraph) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    addConnection(
        getPort(n_miner, "iron_ore", false),
        getPort(n_smelter, "iron_ore", true)
    );

    // No constraints are set.
    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // Without constraints, the objective is to maximize leaf nodes.
    // The leaf node (smelter output) is maximized, but since there's
    // no upper bound, it could be anything.
    // The current solver implementation will default to 0.
    EXPECT_NEAR(getPort(n_smelter, "iron_ingot", false)->rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, RobustnessInvalidRecipeOrMachine) {
    uint64_t n1 = addNode("mine_ore");
    Node* node = graph->getNode(n1);
    ASSERT_NE(node, nullptr);

    // Corrupt recipe key
    node->selected_recipe_key = "non_existent_recipe";
    FactorySolver::SolverResult result = solver->solve(*graph);
    EXPECT_NEAR(node->machine_count, 0.0, 0.001);

    // Restore recipe, corrupt machine key
    node->selected_recipe_key = "mine_ore";
    node->machine_key = "non_existent_machine";
    result = solver->solve(*graph);
    EXPECT_NEAR(node->machine_count, 0.0, 0.001);
}

TEST_F(FactorySolverTest, RobustnessZeroOrNegativeClockSpeed) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    addConnection(getPort(n_miner, "iron_ore", false), getPort(n_smelter, "iron_ore", true));

    // Zero clock speed
    setClockSpeed(n_smelter, 0.0);
    graph->setPortConstraint(getPort(n_miner, "iron_ore", false)->id, 30.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 0.0, 0.001);

    // Negative clock speed
    setClockSpeed(n_smelter, -50.0);
    result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 0.0, 0.001);
}

TEST_F(FactorySolverTest, RobustnessZeroRecipeTime) {
    defRecipe(testGameData, "zero_time", "Zero Time Recipe", {"smelter"},
              {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}}, 0.0);

    graph = std::make_unique<FactoryGraph>(testGameData);

    uint64_t n_node = graph->addNode("Zero Time Node", "zero_time");
    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_node)->machine_count, 0.0, 0.001);
}

TEST_F(FactorySolverTest, RobustnessNodeFewerPortsThanRecipe) {
    uint64_t n_rfp = addNode("make_reinforced");
    Node* node = graph->getNode(n_rfp);
    ASSERT_NE(node, nullptr);

    // Case A: 0 input and 0 output ports
    node->input_ports.clear();
    node->output_ports.clear();
    FactorySolver::SolverResult result = solver->solve(*graph);
    EXPECT_NEAR(node->machine_count, 0.0, 0.001);

    // Case B: 1 input port (recipe has 2 input ports) and 0 output ports
    node->input_ports.push_back(999999); // non-existent port variable ID
    result = solver->solve(*graph);
    EXPECT_NEAR(node->machine_count, 0.0, 0.001);
}

TEST_F(FactorySolverTest, ZeroProductionMultiplierOrClockSpeed_ClampsToZeroAndNoConsumption) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);

    addConnection(p_miner_out, p_smelter_in);

    // Limit miner to 30
    graph->setPortConstraint(p_miner_out->id, 30.0);
    // Set smelter output_mult to 0
    setProductionMultiplier(n_smelter, 0.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // With output_mult = 0, output_ports[0] becomes inactive (amount_per_craft = 0).
    // Smelter now has 1 active input and 0 active outputs -> it acts as a sink in supply mode
    // unless clock is 0! Wait: when output_mult = 0 and miner is constrained in AUTO mode (PUSH 30),
    // wait: in v3, output_mult <= 0 forced all ports of the node to 0!
    // In v4, when clock_speed <= 0, craft_time is <= 0 / division by zero -> node status = ERROR -> all ports clamped to 0!
    setClockSpeed(n_smelter, 0.0);
    setProductionMultiplier(n_smelter, 100.0);

    result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_smelter_in->rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 0.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 0.0, 0.001);

    // Test negative production multiplier (causes negative port amount runtime ERROR -> all ports clamped to 0)
    setClockSpeed(n_smelter, 100.0);
    setProductionMultiplier(n_smelter, -50.0);
    result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_smelter_in->rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 0.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 0.0, 0.001);

    // Test negative clock speed
    setProductionMultiplier(n_smelter, 100.0);
    setClockSpeed(n_smelter, -25.0);
    result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_smelter_in->rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 0.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter)->machine_count, 0.0, 0.001);
}

TEST_F(FactorySolverTest, Stage3WasteMinimization_PrefersDownstreamLinkOverExcess) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_sink = addNode("sink_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_sink_in = getPort(n_sink, "iron_ingot", true);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_sink_in);

    // Capacity constraint on miner output of 30.0
    graph->setPortConstraint(p_miner_out->id, 30.0);

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 30.0, 0.001);
}

TEST_F(FactorySolverTest, Stage3WasteMinimization_ByproductRoutingPrefersDownstreamLinkOverExcess) {
    GameData gd = testGameData;
    defRecipe(gd, "split_recipe", "Split Production", {"constructor"},
              {{"iron_ingot", 30.0}}, {{"iron_plate", 20.0}, {"screw", 10.0}}, 1.0);
    defRecipe(gd, "sink_screw", "Sink Screws", {"sink"},
              {{"screw", 1.0}}, {}, 1.0);

    FactoryGraph g(gd);
    FactorySolver s;

    uint64_t n_miner = g.addNode("Miner", "mine_ore");
    uint64_t n_smelter = g.addNode("Smelter", "smelt_ingot");
    uint64_t n_split = g.addNode("Splitter", "split_recipe");
    uint64_t n_sink = g.addNode("Sink", "sink_screw");

    auto getP = [&](uint64_t node_id, const std::string& res, bool is_in) -> Port* {
        const Node* node = g.getNode(node_id);
        const auto& p_ids = is_in ? node->input_ports : node->output_ports;
        for (uint64_t pid : p_ids) {
            Port* port = g.getPort(pid);
            if (port && port->resource_key == res) return port;
        }
        return nullptr;
    };

    Port* p_miner_out = getP(n_miner, "iron_ore", false);
    Port* p_smelter_in = getP(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getP(n_smelter, "iron_ingot", false);
    Port* p_split_in = getP(n_split, "iron_ingot", true);
    Port* p_split_plate = getP(n_split, "iron_plate", false);
    Port* p_split_screw = getP(n_split, "screw", false);
    Port* p_sink_in = getP(n_sink, "screw", true);

    ASSERT_NE(p_miner_out, nullptr);
    ASSERT_NE(p_smelter_in, nullptr);
    ASSERT_NE(p_smelter_out, nullptr);
    ASSERT_NE(p_split_in, nullptr);
    ASSERT_NE(p_split_plate, nullptr);
    ASSERT_NE(p_split_screw, nullptr);
    ASSERT_NE(p_sink_in, nullptr);

    g.addConnection(p_miner_out->id, p_smelter_in->id);
    g.addConnection(p_smelter_out->id, p_split_in->id);
    g.addConnection(p_split_screw->id, p_sink_in->id);

    // Target constraint on main product: 20.0
    g.setPortConstraint(p_split_plate->id, 20.0);

    FactorySolver::SolverResult result = s.solve(g);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_split_plate->rate, 20.0, 0.001);
    EXPECT_NEAR(p_split_screw->rate, 10.0, 0.001);
    // Crucial: byproduct should be routed downstream into sink, NOT left as unconsumed excess
    EXPECT_NEAR(p_split_screw->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 10.0, 0.001);
}

TEST_F(FactorySolverTest, Phase1WaterFilling_CompetingTargetsSharingCapacityNotFalselyBottlenecked) {
    GameData gd = testGameData;
    defRecipe(gd, "mine_coal", "Mine Coal", {"miner"}, {}, {{"coal", 20.0}}, 1.0);
    defRecipe(gd, "process_coal", "Process Coal", {"constructor"}, {{"coal", 1.0}}, {{"coal_item", 1.0}}, 1.0);
    defRecipe(gd, "mine_ore_90", "Mine Raw Ore", {"miner"}, {}, {{"ore", 90.0}}, 1.0);
    defRecipe(gd, "make_item1", "Make Item 1", {"constructor"}, {{"ore", 1.0}}, {{"item1", 1.0}}, 1.0);
    defRecipe(gd, "make_item2", "Make Item 2", {"constructor"}, {{"ore", 2.0}}, {{"item2", 1.0}}, 1.0);

    FactoryGraph g(gd);
    FactorySolver s;

    // Target 3 chain
    uint64_t n_coal_mine = g.addNode("Mine Coal", "mine_coal");
    uint64_t n_coal_proc = g.addNode("Process Coal", "process_coal");

    // Targets 1 and 2 shared ore chain
    uint64_t n_ore_mine = g.addNode("Mine Ore", "mine_ore_90");
    uint64_t n_t1 = g.addNode("Make Item 1", "make_item1");
    uint64_t n_t2 = g.addNode("Make Item 2", "make_item2");

    constexpr uint64_t kInvalidPortId = static_cast<uint64_t>(-1);
    auto getPortId = [&](uint64_t node_id, const std::string& res, bool is_in) -> uint64_t {
        const Node* node = g.getNode(node_id);
        if (!node) return kInvalidPortId;
        const auto& p_ids = is_in ? node->input_ports : node->output_ports;
        for (uint64_t pid : p_ids) {
            const Port* p = g.getPort(pid);
            if (p && p->resource_key == res) return pid;
        }
        return kInvalidPortId;
    };

    uint64_t p_coal_mine_out = getPortId(n_coal_mine, "coal", false);
    uint64_t p_coal_proc_in = getPortId(n_coal_proc, "coal", true);
    uint64_t p_coal_proc_out = getPortId(n_coal_proc, "coal_item", false);

    ASSERT_NE(p_coal_mine_out, kInvalidPortId);
    ASSERT_NE(p_coal_proc_in, kInvalidPortId);
    ASSERT_NE(p_coal_proc_out, kInvalidPortId);

    g.addConnection(p_coal_mine_out, p_coal_proc_in);
    g.setPortConstraint(p_coal_mine_out, 20.0); // 20 coal/s supply limit
    g.setPortConstraint(p_coal_proc_out, 100.0); // 100 demand (Target 3)

    uint64_t p_ore_mine_out = getPortId(n_ore_mine, "ore", false);
    uint64_t p_t1_in = getPortId(n_t1, "ore", true);
    uint64_t p_t1_out = getPortId(n_t1, "item1", false);
    uint64_t p_t2_in = getPortId(n_t2, "ore", true);
    uint64_t p_t2_out = getPortId(n_t2, "item2", false);

    ASSERT_NE(p_ore_mine_out, kInvalidPortId);
    ASSERT_NE(p_t1_in, kInvalidPortId);
    ASSERT_NE(p_t1_out, kInvalidPortId);
    ASSERT_NE(p_t2_in, kInvalidPortId);
    ASSERT_NE(p_t2_out, kInvalidPortId);

    g.addConnection(p_ore_mine_out, p_t1_in);
    g.addConnection(p_ore_mine_out, p_t2_in);
    g.setPortConstraint(p_ore_mine_out, 90.0); // 90 ore/s supply limit
    g.setPortConstraint(p_t1_out, 100.0);      // 100 demand (Target 1)
    g.setPortConstraint(p_t2_out, 100.0);      // 100 demand (Target 2)

    FactorySolver::SolverResult result = s.solve(g);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(g.getPort(p_coal_proc_out)->rate, 20.0, 0.001);
    EXPECT_NEAR(g.getPort(p_t1_out)->rate, 30.0, 0.001);
    EXPECT_NEAR(g.getPort(p_t2_out)->rate, 30.0, 0.001);
}

TEST_F(FactorySolverTest, Phase2LeafThroughput_SupplyLimitDoesNotPushUnwantedOverproductionWhenTargetExists) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_const = addNode("make_plates");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_const_in = getPort(n_const, "iron_ingot", true);
    Port* p_const_out = getPort(n_const, "iron_plate", false);

    ASSERT_NE(p_miner_out, nullptr);
    ASSERT_NE(p_smelter_in, nullptr);
    ASSERT_NE(p_smelter_out, nullptr);
    ASSERT_NE(p_const_in, nullptr);
    ASSERT_NE(p_const_out, nullptr);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_const_in);

    graph->setPortConstraint(p_miner_out->id, 120.0); // Raw source limit (capacity)
    graph->setPortConstraint(p_const_out->id, 10.0);   // Target demand

    FactorySolver::SolverResult result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_const_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_const_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 15.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 15.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, MultiInputRecipeWithZeroAmountIngredientDerivesMachineCount) {
    defRecipe(testGameData, "cat_recipe", "Catalytic Smelting", {"smelter"},
              {{"copper_ingot", 0.0}, {"iron_ore", 30.0}}, {{"iron_ingot", 30.0}}, 1.0);

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_cat = graph->addNode("Cat Smelter", "cat_recipe");
    addConnection(getPort(n_miner, "iron_ore", false), getPort(n_cat, "iron_ore", true));
    graph->setPortConstraint(getPort(n_cat, "iron_ingot", false)->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_cat)->machine_count, 1.0, 0.001);
}

TEST_F(FactorySolverTest, MultiInputRecipeWithZeroAmountCatalystNothingDerivesMachineCount) {
    defRecipe(testGameData, "cat_recipe_nothing", "Catalytic Smelting With Nothing", {"smelter"},
              {{"nothing", 0.0}, {"iron_ore", 30.0}}, {{"iron_ingot", 30.0}}, 1.0);

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_cat = graph->addNode("Cat Smelter Nothing", "cat_recipe_nothing");
    addConnection(getPort(n_miner, "iron_ore", false), getPort(n_cat, "iron_ore", true));
    graph->setPortConstraint(getPort(n_cat, "iron_ingot", false)->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_cat)->machine_count, 1.0, 0.001);
}

TEST_F(FactorySolverTest, AllZeroAmountInputsFallBackToOutputForMachineCount) {
    defRecipe(testGameData, "zero_in_recipe", "Zero Input Recipe", {"smelter"},
              {{"copper_ingot", 0.0}}, {{"iron_ingot", 30.0}}, 1.0);

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_node = graph->addNode("Zero In Smelter", "zero_in_recipe");
    graph->setPortConstraint(getPort(n_node, "iron_ingot", false)->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(n_node)->machine_count, 1.0, 0.001);
}

TEST_F(FactorySolverTest, UnboundedPhase2FailureNotMaskedByPhase3) {
    defRecipe(testGameData, "amp_a", "Amp A", {"smelter"},
              {{"iron_ore", 1.0}}, {{"iron_ingot", 2.0}}, 1.0);
    defRecipe(testGameData, "amp_b", "Amp B", {"smelter"},
              {{"iron_ingot", 1.0}}, {{"iron_ore", 2.0}, {"screw", 1.0}}, 1.0);

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_a = graph->addNode("Amp Node A", "amp_a");
    uint64_t n_b = graph->addNode("Amp Node B", "amp_b");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_a_in = getPort(n_a, "iron_ore", true);
    Port* p_a_out = getPort(n_a, "iron_ingot", false);
    Port* p_b_in = getPort(n_b, "iron_ingot", true);
    Port* p_b_out_ore = getPort(n_b, "iron_ore", false);
    Port* p_b_out_screw = getPort(n_b, "screw", false);

    addConnection(p_miner_out, p_a_in);
    addConnection(p_a_out, p_b_in);
    addConnection(p_b_out_ore, p_a_in);

    // Under v3 (P2), there is no unbounded leaf throughput maximization stage:
    // an unconstrained amplifying loop stabilizes cleanly at 0.0 with SUCCESS.
    graph->setPortConstraint(p_miner_out->id, 10.0);

    auto result = solver->solve(*graph);
    EXPECT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_miner_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_b_out_screw->rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, StaleMachineCountsResetOnFailedSolve) {
    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    addConnection(p_miner_out, p_smelter_in);
    graph->setPortConstraint(p_miner_out->id, 30.0);

    auto result1 = solver->solve(*graph);
    ASSERT_EQ(result1.status, FactorySolver::SolverResultStatus::SUCCESS);
    ASSERT_NEAR(graph->getNode(n_smelter)->machine_count, 1.0, 0.001);
    ASSERT_NEAR(graph->getNode(n_miner)->machine_count, 1.0, 0.001);

    // Inject a non-finite constraint to trigger a genuine component solve failure
    graph->setPortConstraint(p_miner_out->id, std::numeric_limits<double>::quiet_NaN());

    auto result2 = solver->solve(*graph);
    EXPECT_NE(result2.status, FactorySolver::SolverResultStatus::SUCCESS);
    // When solve fails on the component, machine counts and rates in that component must be reset to 0.0.
    EXPECT_DOUBLE_EQ(graph->getNode(n_smelter)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(graph->getNode(n_miner)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(p_miner_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_smelter_in->rate, 0.0);
}

// ============================================================================
// Solver v3 Rework Tests (T1, T2 Scenarios 1-11, T3)
// ============================================================================

TEST_F(FactorySolverTest, V3_Scenario1_SupplyDrivenFactory_PushesDownstreamWithoutOverflow) {
    // Miner (60 ore/s) -> Smelter (1:1) -> Constructor (30 ingot -> 20 plate)
    // No targets set: Miner's AUTO constraint resolves to PUSH 60, E_p = 0 on all wired outputs.
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(solver->getGoalSaturation(p_miner_out->id), 1.0, 1e-6);
    EXPECT_FALSE(solver->isGoalBottlenecked(p_miner_out->id));

    EXPECT_NEAR(p_miner_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_smelter_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_plates_out->rate, 40.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario2_DemandDrivenFactoryWithSupplyCap_PullsMinimumNeeded) {
    // Miner (60 ore/s) -> Smelter (1:1) -> Constructor (30 ingot -> 20 plate, TARGET 20)
    // Miner's AUTO constraint resolves to LIMIT 60; Miner produces only 30 ore/s.
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);
    graph->setPortConstraint(p_plates_out->id, 20.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_plates_out->id), ConstraintMode::TARGET);
    EXPECT_NEAR(p_plates_out->rate, 20.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->excess_rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario3_ByproductOverflowIntoSinkAndTargetConsumer) {
    defRecipe(testGameData, "refine", "Refine", {"assembler"},
              {{"iron_ore", 30.0}}, {{"iron_plate", 60.0}, {"screw", 40.0}}, 1.0);
    defRecipe(testGameData, "make_plastic", "Make Plastic", {"constructor"},
              {{"screw", 10.0}}, {{"wire", 10.0}}, 1.0);
    defRecipe(testGameData, "sink_screw", "Sink Screw", {"sink"},
              {{"screw", 1.0}}, {}, 1.0);

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_ref = addNode("refine");
    uint64_t n_plas = addNode("make_plastic");
    uint64_t n_sink = addNode("sink_screw");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_ref_in = getPort(n_ref, "iron_ore", true);
    Port* p_fuel_out = getPort(n_ref, "iron_plate", false);
    Port* p_resin_out = getPort(n_ref, "screw", false);
    Port* p_plas_in = getPort(n_plas, "screw", true);
    Port* p_plas_out = getPort(n_plas, "wire", false);
    Port* p_sink_in = getPort(n_sink, "screw", true);

    addConnection(p_miner_out, p_ref_in);
    addConnection(p_resin_out, p_plas_in);
    addConnection(p_resin_out, p_sink_in);

    graph->setPortConstraint(p_fuel_out->id, 60.0);
    graph->setPortConstraint(p_plas_out->id, 10.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_fuel_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_plas_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_plas_in->rate, 10.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_resin_out->excess_rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario4_MixedSplitterSinkBypassGuard_PrefersNonSinkBranch) {
    // Miner (60) -> Smelter (60) -> splits to Constructor (make_plates, unconstrained export) and Sink (sink_ingot).
    // Stage 2c.1 mixed-splitter sink-branch minimization ensures 0 goes to Sink when Constructor is uncapped,
    // and only overflow (30) goes to Sink when Constructor input is capped at 30.
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");
    uint64_t n_sink = addNode("sink_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);
    Port* p_sink_in = getPort(n_sink, "iron_ingot", true);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);
    addConnection(p_smelter_out, p_sink_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_miner_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 60.0, 0.001);
    EXPECT_NEAR(p_plates_out->rate, 40.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 0.0, 0.001);

    // Now cap Constructor input at 30: remaining 30 must overflow into the Sink
    graph->setPortConstraint(p_plates_in->id, 30.0);
    result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_miner_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_plates_out->rate, 20.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 30.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario5_DisconnectedComponents_IndependentModeResolutionAndFailureIsolation) {
    // Component K1: Supply-driven chain (Miner 1 = 60 -> Smelter 1, no targets)
    uint64_t n_miner1 = addNode("mine_ore");
    uint64_t n_smelter1 = addNode("smelt_ingot");
    // Component K2: Demand-driven chain (Miner 2 = 60 -> Smelter 2 with Target = 30)
    uint64_t n_miner2 = addNode("mine_ore");
    uint64_t n_smelter2 = addNode("smelt_ingot");

    Port* p_m1_out = getPort(n_miner1, "iron_ore", false);
    Port* p_s1_in = getPort(n_smelter1, "iron_ore", true);
    Port* p_s1_out = getPort(n_smelter1, "iron_ingot", false);
    addConnection(p_m1_out, p_s1_in);
    graph->setPortConstraint(p_m1_out->id, 60.0);

    Port* p_m2_out = getPort(n_miner2, "iron_ore", false);
    Port* p_s2_in = getPort(n_smelter2, "iron_ore", true);
    Port* p_s2_out = getPort(n_smelter2, "iron_ingot", false);
    addConnection(p_m2_out, p_s2_in);
    graph->setPortConstraint(p_m2_out->id, 60.0);
    graph->setPortConstraint(p_s2_out->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    // K1 is supply-driven (PUSH 60 -> 60)
    EXPECT_EQ(solver->getResolvedConstraintMode(p_m1_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_m1_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_s1_out->rate, 60.0, 0.001);

    // K2 is demand-driven (LIMIT 60 + TARGET 30 -> 30)
    EXPECT_EQ(solver->getResolvedConstraintMode(p_m2_out->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_s2_out->id), ConstraintMode::TARGET);
    EXPECT_NEAR(p_m2_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_s2_out->rate, 30.0, 0.001);

    // Now break K2 with NaN constraint: K1 must still solve to 60 while K2 is zeroed!
    graph->setPortConstraint(p_s2_out->id, std::numeric_limits<double>::quiet_NaN());
    auto result2 = solver->solve(*graph);
    EXPECT_EQ(result2.status, FactorySolver::SolverResultStatus::ERROR_);
    EXPECT_NEAR(p_m1_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_s1_out->rate, 60.0, 0.001);
    EXPECT_NEAR(graph->getNode(n_smelter1)->machine_count, 2.0, 0.001);
    EXPECT_DOUBLE_EQ(p_m2_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_s2_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(graph->getNode(n_smelter2)->machine_count, 0.0);
}

TEST_F(FactorySolverTest, V3_Scenario6_EqualAndUnequalEfficiencyParallelSuppliers) {
    // Subcase A: Two identical Miner -> Smelter chains merging into Constructor (make_plates, TARGET 40 -> needs 60 ingots).
    // Equal efficiency: Stage 2a locks total machines, Stage 4 splits 50/50 (30 ingots from each branch).
    uint64_t n_m1 = addNode("mine_ore");
    uint64_t n_s1 = addNode("smelt_ingot");
    uint64_t n_m2 = addNode("mine_ore");
    uint64_t n_s2 = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");

    addConnection(getPort(n_m1, "iron_ore", false), getPort(n_s1, "iron_ore", true));
    addConnection(getPort(n_m2, "iron_ore", false), getPort(n_s2, "iron_ore", true));
    addConnection(getPort(n_s1, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));
    addConnection(getPort(n_s2, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));

    graph->setPortConstraint(getPort(n_plates, "iron_plate", false)->id, 40.0);

    auto resultA = solver->solve(*graph);
    ASSERT_EQ(resultA.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(getPort(n_s1, "iron_ingot", false)->rate, 30.0, 0.001);
    EXPECT_NEAR(getPort(n_s2, "iron_ingot", false)->rate, 30.0, 0.001);

    // Subcase B: Branch 2 uses an alternate recipe (30 ore -> 60 ingot in 1s, i.e. half the machines per ingot).
    // Stage 2a prefers the more machine-efficient Branch 2 (60 ingots from Branch 2, 0 from Branch 1).
    defRecipe("pure_ingot", "Pure Iron Ingot", 1.0, {"smelter"}, {{"iron_ore", 30.0}}, {{"iron_ingot", 60.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    n_m1 = addNode("mine_ore");
    n_s1 = addNode("smelt_ingot");
    n_m2 = addNode("mine_ore");
    n_s2 = graph->addNode("Pure Smelter", "pure_ingot");
    n_plates = addNode("make_plates");

    addConnection(getPort(n_m1, "iron_ore", false), getPort(n_s1, "iron_ore", true));
    addConnection(getPort(n_m2, "iron_ore", false), getPort(n_s2, "iron_ore", true));
    addConnection(getPort(n_s1, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));
    addConnection(getPort(n_s2, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));
    graph->setPortConstraint(getPort(n_plates, "iron_plate", false)->id, 40.0);

    auto resultB = solver->solve(*graph);
    ASSERT_EQ(resultB.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(getPort(n_s1, "iron_ingot", false)->rate, 0.0, 0.001);
    EXPECT_NEAR(getPort(n_s2, "iron_ingot", false)->rate, 60.0, 0.001);

    // Subcase C: Equal-efficiency parallel suppliers where both Miners are capped at 15 (s_val = 0.5 bottlenecked).
    graph = std::make_unique<FactoryGraph>(testGameData);
    n_m1 = addNode("mine_ore");
    n_s1 = addNode("smelt_ingot");
    n_m2 = addNode("mine_ore");
    n_s2 = addNode("smelt_ingot");
    n_plates = addNode("make_plates");

    addConnection(getPort(n_m1, "iron_ore", false), getPort(n_s1, "iron_ore", true));
    addConnection(getPort(n_m2, "iron_ore", false), getPort(n_s2, "iron_ore", true));
    addConnection(getPort(n_s1, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));
    addConnection(getPort(n_s2, "iron_ingot", false), getPort(n_plates, "iron_ingot", true));
    graph->setPortConstraint(getPort(n_m1, "iron_ore", false)->id, 15.0);
    graph->setPortConstraint(getPort(n_m2, "iron_ore", false)->id, 15.0);
    graph->setPortConstraint(getPort(n_plates, "iron_plate", false)->id, 40.0);

    auto resultC = solver->solve(*graph);
    ASSERT_EQ(resultC.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(getPort(n_s1, "iron_ingot", false)->rate, 15.0, 0.001);
    EXPECT_NEAR(getPort(n_s2, "iron_ingot", false)->rate, 15.0, 0.001);
    EXPECT_NEAR(getPort(n_plates, "iron_plate", false)->rate, 20.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario7_SelfSustainingAmplifyingLoopWithTarget) {
    // Amp A: 1 ore -> 2 ingot; Amp B: 1 ingot -> 2 ore + 1 screw.
    // Miner (iron_ore) + Amp B (iron_ore) -> Amp A (iron_ore).
    // Target = 10 on Amp B's screw output.
    // Loop produces 20 ore while Amp A only needs 5 ore, so Miner produces 0 and 15 excess ore is shed cleanly.
    defRecipe("amp_a", "Amp A", 1.0, {"smelter"}, {{"iron_ore", 1.0}}, {{"iron_ingot", 2.0}});
    defRecipe("amp_b", "Amp B", 1.0, {"smelter"}, {{"iron_ingot", 1.0}}, {{"iron_ore", 2.0}, {"screw", 1.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_a = graph->addNode("Amp A", "amp_a");
    uint64_t n_b = graph->addNode("Amp B", "amp_b");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_a_in = getPort(n_a, "iron_ore", true);
    Port* p_a_out = getPort(n_a, "iron_ingot", false);
    Port* p_b_in = getPort(n_b, "iron_ingot", true);
    Port* p_b_out_ore = getPort(n_b, "iron_ore", false);
    Port* p_b_out_screw = getPort(n_b, "screw", false);

    addConnection(p_miner_out, p_a_in);
    addConnection(p_a_out, p_b_in);
    addConnection(p_b_out_ore, p_a_in);

    graph->setPortConstraint(p_b_out_screw->id, 10.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_b_out_screw->rate, 10.0, 0.001);
    EXPECT_NEAR(p_b_in->rate, 10.0, 0.001);
    EXPECT_NEAR(p_a_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_a_in->rate, 5.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_b_out_ore->excess_rate, 15.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario8_MultipleCompetingTargets_WaterFillingFairnessAndSaturations) {
    // Miner (60 ore/s) -> Smelter (60 ingot/s) -> splits to:
    //  - Constructor 1 (make_plates: 30 ingot -> 20 plate), TARGET = 40 plates (needs 60 ingots)
    //  - Constructor 2 (1:1 iron_ingot -> wire), TARGET = 60 wire (needs 60 ingots)
    // Total ingots needed for 100% = 120, available = 60 -> S = 0.5 (20 plates, 30 wire).
    defRecipe("make_rods", "Make Rods", 1.0, {"constructor"}, {{"iron_ingot", 15.0}}, {{"wire", 15.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");
    uint64_t n_rods = addNode("make_rods");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_plates_out = getPort(n_plates, "iron_plate", false);
    Port* p_rods_in = getPort(n_rods, "iron_ingot", true);
    Port* p_rods_out = getPort(n_rods, "wire", false);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);
    addConnection(p_smelter_out, p_rods_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);
    graph->setPortConstraint(p_plates_out->id, 40.0);
    graph->setPortConstraint(p_rods_out->id, 60.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_plates_out->rate, 20.0, 0.001);
    EXPECT_NEAR(p_rods_out->rate, 30.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_plates_out->id), 0.5, 1e-4);
    EXPECT_NEAR(solver->getGoalSaturation(p_rods_out->id), 0.5, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_plates_out->id));
    EXPECT_TRUE(solver->isGoalBottlenecked(p_rods_out->id));
}

TEST_F(FactorySolverTest, V3_Scenario9_SupplyPushWithAsymmetricDownstreamBottleneck) {
    // Miner (100 ore/s, no targets -> PUSH 100) -> splits to Smelter A (input capped at 30) and Smelter B (uncapped).
    // Because E_p = 0 on Z_K, Miner pushes all 100 ore/s: 30 to Smelter A and 70 to Smelter B.
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_sA = addNode("smelt_ingot");
    uint64_t n_sB = addNode("smelt_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_sA_in = getPort(n_sA, "iron_ore", true);
    Port* p_sA_out = getPort(n_sA, "iron_ingot", false);
    Port* p_sB_in = getPort(n_sB, "iron_ore", true);
    Port* p_sB_out = getPort(n_sB, "iron_ingot", false);

    addConnection(p_miner_out, p_sA_in);
    addConnection(p_miner_out, p_sB_in);

    graph->setPortConstraint(p_miner_out->id, 100.0);
    graph->setPortConstraint(p_sA_in->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_miner_out->rate, 100.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_sA_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_sB_out->rate, 70.0, 0.001);
}

TEST_F(FactorySolverTest, V3_Scenario10_OverCapableSupplyPushThrottledByDownstreamBottleneck) {
    // Miner (60 ore/s -> PUSH 60) -> Smelter (input capped at 30).
    // Because p_miner_out is in Z_K, E_p = 0, so Miner throttles back to 30 (S = 0.5) instead of dumping 30 excess.
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);

    addConnection(p_miner_out, p_smelter_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);
    graph->setPortConstraint(p_smelter_in->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_miner_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 30.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_miner_out->id), 0.5, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_miner_out->id));
}

TEST_F(FactorySolverTest, V3_Scenario11_UnwiredImportPortSymmetry) {
    // Constructor (make_plates: 30 ingot -> 20 plate) with unwired input port constrained to 60.
    // Case A: No targets in component -> unwired import resolves to PUSH 60, producing 40 plates.
    uint64_t n_plates = addNode("make_plates");
    Port* p_in = getPort(n_plates, "iron_ingot", true);
    Port* p_out = getPort(n_plates, "iron_plate", false);

    graph->setPortConstraint(p_in->id, 60.0);

    auto resultA = solver->solve(*graph);
    ASSERT_EQ(resultA.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_in->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_in->rate, 60.0, 0.001);
    EXPECT_NEAR(p_out->rate, 40.0, 0.001);

    // Case B: Output port has TARGET = 20 -> unwired import resolves to LIMIT 60, pulling only 30 ingots.
    graph->setPortConstraint(p_out->id, 20.0);
    auto resultB = solver->solve(*graph);
    ASSERT_EQ(resultB.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_in->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_out->id), ConstraintMode::TARGET);
    EXPECT_NEAR(p_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_out->rate, 20.0, 0.001);
}

TEST_F(FactorySolverTest, V3_AuxiliarySinkSupplierDemotion_MultiInputSinkVsSharedInputPort) {
    // Multi-input sink consuming 1 screw + 1 wire -> nothing.
    // Main factory: Miner (30 ore/s) -> Smelter -> produces 30 iron_plate (export) + 10 screw (byproduct to Sink in_1).
    // Auxiliary supplier: Wire maker (unwired copper_ingot input = 60 -> 120 wire) connected to Sink in_2.
    // Because Auxiliary supplier is in S+_K and only reaches Sink via in_2 while Main factory reaches Sink via in_1,
    // Auxiliary supplier's 60 constraint is demoted to LIMIT (not PUSH), so Sink only consumes the 0/10 needed!
    defRecipe("main_prod", "Main Prod", 1.0, {"assembler"}, {}, {{"iron_plate", 30.0}, {"screw", 10.0}});
    defRecipe("aux_wire", "Aux Wire", 1.0, {"constructor"}, {}, {{"wire", 10.0}});
    defRecipe("dual_sink", "Dual Sink", 1.0, {"sink"}, {{"screw", 1.0}, {"wire", 1.0}}, {});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_main = addNode("main_prod");
    uint64_t n_aux = addNode("aux_wire");
    uint64_t n_sink = addNode("dual_sink");

    Port* p_main_plate = getPort(n_main, "iron_plate", false);
    Port* p_main_screw = getPort(n_main, "screw", false);
    Port* p_aux_wire = getPort(n_aux, "wire", false);
    Port* p_sink_screw = getPort(n_sink, "screw", true);
    Port* p_sink_wire = getPort(n_sink, "wire", true);

    addConnection(p_main_screw, p_sink_screw);
    addConnection(p_aux_wire, p_sink_wire);

    // Supply-driven graph: main_prod pushes 10 screw, aux_wire has AUTO constraint 50.0.
    // aux_wire must be demoted to LIMIT so it only supplies the 10 wire required by the 10 screw from main_prod!
    graph->setPortConstraint(p_main_screw->id, 10.0, ConstraintMode::PUSH);
    graph->setPortConstraint(p_aux_wire->id, 50.0, ConstraintMode::AUTO);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_aux_wire->id), ConstraintMode::LIMIT);
    EXPECT_NEAR(p_main_plate->rate, 30.0, 0.001);
    EXPECT_NEAR(p_sink_screw->rate, 10.0, 0.001);
    EXPECT_NEAR(p_aux_wire->rate, 10.0, 0.001);
}

TEST_F(FactorySolverTest, V3_SharedSingleInputSink_DoesNotDemoteDedicatedSupplier) {
    // Both a main-factory node (with an unwired export) and a dedicated supplier merge into the SAME input port
    // of a single-input sink. The dedicated supplier's AUTO constraint must resolve to PUSH (not demoted to LIMIT).
    defRecipe("main_prod", "Main Prod", 1.0, {"assembler"}, {}, {{"iron_plate", 30.0}, {"iron_ingot", 10.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_main = addNode("main_prod");
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_sink = addNode("sink_ingot");

    addConnection(getPort(n_main, "iron_ingot", false), getPort(n_sink, "iron_ingot", true));
    addConnection(getPort(n_miner, "iron_ore", false), getPort(n_smelter, "iron_ore", true));
    addConnection(getPort(n_smelter, "iron_ingot", false), getPort(n_sink, "iron_ingot", true));

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    graph->setPortConstraint(p_miner_out->id, 30.0); // AUTO on dedicated supplier merging into shared sink input

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);
    EXPECT_NEAR(getPort(n_sink, "iron_ingot", true)->rate, 30.0, 0.001);
}

TEST_F(FactorySolverTest, V3_MissingRecipeWithPorts_ClampsPortsToZero) {
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    addConnection(p_miner_out, p_smelter_in);

    // Corrupt smelter's recipe key while keeping its ports intact
    graph->getNode(n_smelter)->selected_recipe_key = "missing_recipe_key";
    graph->setPortConstraint(p_smelter_out->id, 30.0);

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_smelter_in->rate, 0.0, 0.001);
    EXPECT_NEAR(p_smelter_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_miner_out->rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, V3_TargetZero_DoesNotSwitchComponentIntoDemandDrivenMode) {
    // Miner (60) -> Smelter -> splits to Constructor 1 (TARGET = 0) and Constructor 2 (unconstrained).
    // TARGET = 0 is only a zero cap, NOT an effective target (g > 0), so Miner still resolves to PUSH 60!
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_p1 = addNode("make_plates");
    uint64_t n_p2 = addNode("make_plates");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_p1_in = getPort(n_p1, "iron_ingot", true);
    Port* p_p1_out = getPort(n_p1, "iron_plate", false);
    Port* p_p2_in = getPort(n_p2, "iron_ingot", true);
    Port* p_p2_out = getPort(n_p2, "iron_plate", false);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_p1_in);
    addConnection(p_smelter_out, p_p2_in);

    graph->setPortConstraint(p_miner_out->id, 60.0);
    graph->setPortConstraint(p_p1_out->id, 0.0); // Zero cap

    auto result = solver->solve(*graph);
    ASSERT_EQ(result.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_p1_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_p2_out->rate, 40.0, 0.001);
}

TEST_F(FactorySolverTest, V3_T3_ExplicitConstraintModes_LimitTargetRatedAndUnratedPush) {
    // 1. Explicit LIMIT on a Miner in a targetless graph: stays at 0 (does not push).
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    addConnection(p_miner_out, p_smelter_in);

    graph->setPortConstraint(p_miner_out->id, 60.0, ConstraintMode::LIMIT);
    auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::LIMIT);
    EXPECT_NEAR(p_miner_out->rate, 0.0, 0.001);

    // 2. Explicit Rated PUSH on Miner alongside a smaller Target on Smelter:
    // Smelter output has TARGET 30 (which also caps Smelter output at 30), and Miner has explicit PUSH 60.
    // Because Miner is PUSH (E_p = 0 on Z_K) and Smelter output is capped at 30, Miner is throttled to 30.
    graph->setPortConstraint(p_miner_out->id, 60.0, ConstraintMode::PUSH);
    graph->setPortConstraint(p_smelter_out->id, 30.0, ConstraintMode::TARGET);
    auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_miner_out->rate, 30.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_miner_out->id), 0.5, 1e-4);
    EXPECT_NEAR(solver->getGoalSaturation(p_smelter_out->id), 1.0, 1e-4);

    // 3. Explicit Unrated PUSH (user_constraint = -1.0, ConstraintMode::PUSH) on a byproduct output port:
    // Refinery produces 60 iron_plate (TARGET 60) + 40 screw (wired to a consumer capped at 20 screw).
    // With AUTO on the screw output, Refinery produces 60 iron_plate and sheds 20 screw as excess_rate.
    // With Unrated PUSH on the screw output, E_p = 0 is enforced on the screw port, so Refinery is throttled to 30 iron_plate!
    defRecipe("split_rec", "Split", 1.0, {"assembler"}, {}, {{"iron_plate", 60.0}, {"screw", 40.0}});
    defRecipe("screw_user", "Screw User", 1.0, {"constructor"}, {{"screw", 20.0}}, {{"wire", 20.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_split = addNode("split_rec");
    uint64_t n_user = addNode("screw_user");
    Port* p_plate = getPort(n_split, "iron_plate", false);
    Port* p_screw = getPort(n_split, "screw", false);
    Port* p_user_in = getPort(n_user, "screw", true);
    addConnection(p_screw, p_user_in);

    graph->setPortConstraint(p_plate->id, 60.0, ConstraintMode::TARGET);
    graph->setPortConstraint(p_user_in->id, 20.0, ConstraintMode::LIMIT);

    // Default AUTO: 60 plate produced, 20 screw consumed, 20 screw excess
    auto res3a = solver->solve(*graph);
    ASSERT_EQ(res3a.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plate->rate, 60.0, 0.001);
    EXPECT_NEAR(p_screw->excess_rate, 20.0, 0.001);

    // Unrated PUSH on p_screw: E_screw = 0 -> throttles split_rec to 50% (30 plate, 20 screw, 0 excess)
    graph->setPortConstraintMode(p_screw->id, ConstraintMode::PUSH);
    auto res3b = solver->solve(*graph);
    ASSERT_EQ(res3b.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plate->rate, 30.0, 0.001);
    EXPECT_NEAR(p_screw->rate, 20.0, 0.001);
    EXPECT_NEAR(p_screw->excess_rate, 0.0, 0.001);

    // 4. Unrated PUSH feeding a 2-way splitter into two screw_user nodes (capped at 10 each):
    uint64_t n_user2 = addNode("screw_user");
    p_plate = getPort(n_split, "iron_plate", false);
    p_screw = getPort(n_split, "screw", false);
    p_user_in = getPort(n_user, "screw", true);
    Port* p_user2_in = getPort(n_user2, "screw", true);
    addConnection(p_screw, p_user2_in);
    graph->setPortConstraint(p_user_in->id, 10.0, ConstraintMode::LIMIT);
    graph->setPortConstraint(p_user2_in->id, 10.0, ConstraintMode::LIMIT);

    auto res4 = solver->solve(*graph);
    ASSERT_EQ(res4.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plate->rate, 30.0, 0.001);
    EXPECT_NEAR(p_screw->rate, 20.0, 0.001);
    EXPECT_NEAR(p_user_in->rate, 10.0, 0.001);
    EXPECT_NEAR(p_user2_in->rate, 10.0, 0.001);
    EXPECT_NEAR(p_screw->excess_rate, 0.0, 0.001);
}

// ============================================================================
// Explicit Scenario Table Coverage (docs/solver_v3_rework_plan.md §6)
// ============================================================================

TEST_F(FactorySolverTest, V3_SpecTable_Scenarios1_2_3a_3b_FoundryWithByproductAndGreenhouse) {
    // Setup from §6: Foundry: 1 Iron + 1 Coal -> 1 Steel + 1 CO2, Iron Miner (240) and Coal Miner (30).
    // Greenhouse: 1 CO2 -> 1 Wood.
    defResource("coal", "Coal");
    defResource("steel", "Steel");
    defResource("co2", "CO2");
    defResource("wood", "Wood");

    defRecipe("mine_coal", "Mine Coal", 1.0, {"miner"}, {}, {{"coal", 30.0}});
    defRecipe("foundry_steel", "Foundry Steel", 1.0, {"assembler"}, {{"iron_ore", 1.0}, {"coal", 1.0}}, {{"steel", 1.0}, {"co2", 1.0}});
    defRecipe("greenhouse_wood", "Greenhouse Wood", 1.0, {"constructor"}, {{"co2", 1.0}}, {{"wood", 1.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_iron = addNode("mine_ore");
    uint64_t n_coal = addNode("mine_coal");
    uint64_t n_foundry = addNode("foundry_steel");

    Port* p_iron_out = getPort(n_iron, "iron_ore", false);
    Port* p_coal_out = getPort(n_coal, "coal", false);
    Port* p_foundry_iron = getPort(n_foundry, "iron_ore", true);
    Port* p_foundry_coal = getPort(n_foundry, "coal", true);
    Port* p_steel_out = getPort(n_foundry, "steel", false);
    Port* p_co2_out = getPort(n_foundry, "co2", false);

    addConnection(p_iron_out, p_foundry_iron);
    addConnection(p_coal_out, p_foundry_coal);

    graph->setPortConstraint(p_iron_out->id, 240.0);
    graph->setPortConstraint(p_coal_out->id, 30.0);

    // --- Scenario 1: Pure Supply (Push) ---
    auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_iron_out->id), ConstraintMode::PUSH);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_coal_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_iron_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_coal_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_iron_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_coal_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_iron_out->id), 0.125, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_iron_out->id));
    EXPECT_NEAR(solver->getGoalSaturation(p_coal_out->id), 1.0, 1e-4);
    EXPECT_FALSE(solver->isGoalBottlenecked(p_coal_out->id));
    EXPECT_NEAR(p_steel_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_co2_out->rate, 30.0, 0.001);

    // --- Scenario 2: Pure Demand (Pull): Target(Steel) = 10, CO2 unwired ---
    graph->setPortConstraint(p_steel_out->id, 10.0);
    auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_steel_out->id), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_iron_out->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_coal_out->id), ConstraintMode::LIMIT);
    EXPECT_NEAR(p_steel_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_co2_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_iron_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_coal_out->rate, 10.0, 0.001);

    // --- Scenario 3a: Byproduct to Converter (Default AUTO), unconstrained then capped at LIMIT 4 ---
    uint64_t n_green = addNode("greenhouse_wood");
    p_co2_out = getPort(n_foundry, "co2", false);
    p_steel_out = getPort(n_foundry, "steel", false);
    Port* p_green_in = getPort(n_green, "co2", true);
    Port* p_wood_out = getPort(n_green, "wood", false);
    addConnection(p_co2_out, p_green_in);

    auto res3a_uncapped = solver->solve(*graph);
    ASSERT_EQ(res3a_uncapped.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_steel_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_co2_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_co2_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_wood_out->rate, 10.0, 0.001);

    // Cap Greenhouse input at LIMIT 4: Greenhouse runs at 4, CO2 shows 6 excess without throttling Steel = 10
    graph->setPortConstraint(p_green_in->id, 4.0);
    auto res3a_capped = solver->solve(*graph);
    ASSERT_EQ(res3a_capped.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_steel_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_co2_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_co2_out->excess_rate, 6.0, 0.001);
    EXPECT_NEAR(p_wood_out->rate, 4.0, 0.001);

    // --- Scenario 3b: Byproduct to Converter (Explicit Unrated PUSH on CO2) ---
    graph->setPortConstraint(p_co2_out->id, -1.0, ConstraintMode::PUSH);
    auto res3b = solver->solve(*graph);
    ASSERT_EQ(res3b.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_steel_out->rate, 4.0, 0.001);
    EXPECT_NEAR(p_co2_out->rate, 4.0, 0.001);
    EXPECT_NEAR(p_co2_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_wood_out->rate, 4.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_steel_out->id), 0.4, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_steel_out->id));
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenario4_ByproductToMultiInputGeneratorWithDedicatedWaterExtractor) {
    // Target(Plastic) = 30 produces 30 Coke wired to Coal Generator (1 Coke + 2 Water -> nothing),
    // also fed by dedicated Water Extractor (Limit 120 in AUTO mode).
    defResource("oil", "Oil");
    defResource("plastic", "Plastic");
    defResource("coke", "Coke");
    defResource("water", "Water");

    defRecipe("extract_oil", "Extract Oil", 1.0, {"miner"}, {}, {{"oil", 30.0}});
    defRecipe("extract_water", "Extract Water", 1.0, {"miner"}, {}, {{"water", 120.0}});
    defRecipe("make_plastic_coke", "Plastic & Coke", 1.0, {"assembler"}, {{"oil", 30.0}}, {{"plastic", 30.0}, {"coke", 30.0}});
    defRecipe("coal_gen", "Coal Generator", 1.0, {"sink"}, {{"coke", 15.0}, {"water", 45.0}}, {});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_oil = addNode("extract_oil");
    uint64_t n_ref = addNode("make_plastic_coke");
    uint64_t n_water = addNode("extract_water");
    uint64_t n_gen = addNode("coal_gen");

    Port* p_oil_out = getPort(n_oil, "oil", false);
    Port* p_ref_oil = getPort(n_ref, "oil", true);
    Port* p_plastic_out = getPort(n_ref, "plastic", false);
    Port* p_coke_out = getPort(n_ref, "coke", false);
    Port* p_water_out = getPort(n_water, "water", false);
    Port* p_gen_coke = getPort(n_gen, "coke", true);
    Port* p_gen_water = getPort(n_gen, "water", true);

    addConnection(p_oil_out, p_ref_oil);
    addConnection(p_coke_out, p_gen_coke);
    addConnection(p_water_out, p_gen_water);

    graph->setPortConstraint(p_plastic_out->id, 30.0); // Target(Plastic) = 30
    graph->setPortConstraint(p_water_out->id, 120.0);  // Water Extractor (Limit 120 in AUTO)

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_plastic_out->id), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_water_out->id), ConstraintMode::LIMIT);
    EXPECT_NEAR(p_plastic_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_coke_out->rate, 30.0, 0.001);
    EXPECT_NEAR(p_coke_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_gen_coke->rate, 30.0, 0.001);
    EXPECT_NEAR(p_gen_water->rate, 90.0, 0.001);
    EXPECT_NEAR(p_water_out->rate, 90.0, 0.001);
    EXPECT_NEAR(p_water_out->excess_rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenarios6a_6b_7_8_SharedMinerDownstreamClogAndSupplyCycle) {
    defResource("coal", "Coal");
    defResource("steel", "Steel");
    defResource("co2", "CO2");

    defRecipe("mine_coal", "Mine Coal", 1.0, {"miner"}, {}, {{"coal", 30.0}});
    defRecipe("foundry_steel", "Foundry Steel", 1.0, {"assembler"}, {{"iron_ore", 1.0}, {"coal", 1.0}}, {{"steel", 1.0}, {"co2", 1.0}});
    defRecipe("coal_gen", "Coal Generator", 1.0, {"sink"}, {{"coal", 1.0}}, {});
    defRecipe("steel_constructor", "Steel Constructor", 1.0, {"constructor"}, {{"steel", 1.0}}, {{"iron_plate", 1.0}});

    // --- Scenario 6a & 6b: Coal Miner (60) wired to both Foundry (Target(Steel) = 10) and Coal Generator ---
    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_iron = addNode("mine_ore");
    uint64_t n_coal = addNode("mine_coal");
    uint64_t n_foundry = addNode("foundry_steel");
    uint64_t n_gen = addNode("coal_gen");

    Port* p_iron_out = getPort(n_iron, "iron_ore", false);
    Port* p_coal_out = getPort(n_coal, "coal", false);
    Port* p_foundry_iron = getPort(n_foundry, "iron_ore", true);
    Port* p_foundry_coal = getPort(n_foundry, "coal", true);
    Port* p_steel_out = getPort(n_foundry, "steel", false);
    Port* p_gen_coal = getPort(n_gen, "coal", true);

    addConnection(p_iron_out, p_foundry_iron);
    addConnection(p_coal_out, p_foundry_coal);
    addConnection(p_coal_out, p_gen_coal);

    graph->setPortConstraint(p_coal_out->id, 60.0, ConstraintMode::AUTO);
    graph->setPortConstraint(p_steel_out->id, 10.0, ConstraintMode::AUTO);

    // 6a: AUTO (LIMIT 60) -> Mines 10 Coal for Foundry, Coal Generator = 0
    auto res6a = solver->solve(*graph);
    ASSERT_EQ(res6a.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_coal_out->id), ConstraintMode::LIMIT);
    EXPECT_NEAR(p_coal_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_foundry_coal->rate, 10.0, 0.001);
    EXPECT_NEAR(p_gen_coal->rate, 0.0, 0.001);

    // 6b: Explicit PUSH 60 -> Foundry takes 10 Coal, remaining 50 Coal pushes into Coal Generator
    graph->setPortConstraint(p_coal_out->id, 60.0, ConstraintMode::PUSH);
    auto res6b = solver->solve(*graph);
    ASSERT_EQ(res6b.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_coal_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_coal_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_coal_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_steel_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_foundry_coal->rate, 10.0, 0.001);
    EXPECT_NEAR(p_gen_coal->rate, 50.0, 0.001);

    // --- Scenario 7: Supply Mode With Downstream Clog (LIMIT 10 on Constructor input) ---
    graph = std::make_unique<FactoryGraph>(testGameData);
    n_iron = addNode("mine_ore");
    n_coal = addNode("mine_coal");
    n_foundry = addNode("foundry_steel");
    uint64_t n_const = addNode("steel_constructor");

    p_iron_out = getPort(n_iron, "iron_ore", false);
    p_coal_out = getPort(n_coal, "coal", false);
    p_foundry_iron = getPort(n_foundry, "iron_ore", true);
    p_foundry_coal = getPort(n_foundry, "coal", true);
    p_steel_out = getPort(n_foundry, "steel", false);
    Port* p_const_in = getPort(n_const, "steel", true);

    addConnection(p_iron_out, p_foundry_iron);
    addConnection(p_coal_out, p_foundry_coal);
    addConnection(p_steel_out, p_const_in);

    graph->setPortConstraint(p_iron_out->id, 240.0);
    graph->setPortConstraint(p_coal_out->id, 30.0);
    graph->setPortConstraint(p_const_in->id, 10.0);

    auto res7 = solver->solve(*graph);
    ASSERT_EQ(res7.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_steel_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_steel_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_coal_out->rate, 10.0, 0.001);
    EXPECT_NEAR(p_iron_out->rate, 10.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_coal_out->id), 10.0 / 30.0, 1e-4);
    EXPECT_NEAR(solver->getGoalSaturation(p_iron_out->id), 10.0 / 240.0, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_coal_out->id));
    EXPECT_TRUE(solver->isGoalBottlenecked(p_iron_out->id));

    // --- Scenario 8: Supply Mode With Amplifying Cycle (gain > 1) and no sink/export exit ---
    defRecipe("loop_a", "Loop A", 1.0, {"smelter"}, {{"iron_ore", 1.0}}, {{"iron_ingot", 2.0}});
    defRecipe("loop_b", "Loop B", 1.0, {"smelter"}, {{"iron_ingot", 1.0}}, {{"iron_ore", 2.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner8 = addNode("mine_ore");
    uint64_t n_la = addNode("loop_a");
    uint64_t n_lb = addNode("loop_b");
    Port* p_m8_out = getPort(n_miner8, "iron_ore", false);
    Port* p_la_in = getPort(n_la, "iron_ore", true);
    Port* p_la_out = getPort(n_la, "iron_ingot", false);
    Port* p_lb_in = getPort(n_lb, "iron_ingot", true);
    Port* p_lb_out = getPort(n_lb, "iron_ore", false);

    addConnection(p_m8_out, p_la_in);
    addConnection(p_la_out, p_lb_in);
    addConnection(p_lb_out, p_la_in);
    graph->setPortConstraint(p_m8_out->id, 10.0);

    auto res8 = solver->solve(*graph);
    ASSERT_EQ(res8.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_m8_out->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_m8_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_la_out->rate, 0.0, 0.001);
    EXPECT_NEAR(p_lb_out->rate, 0.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_m8_out->id), 0.0, 1e-4);
    EXPECT_TRUE(solver->isGoalBottlenecked(p_m8_out->id));
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenario9_ByproductRecyclingLoop_AluminumWaterLoop) {
    // Chain needs 100 Water total (Target on final product), produces 30 Water byproduct wired back to input
    // alongside Water Extractor (Limit 1000). Water Extractor pulls only the remaining 70 Water (0 excess).
    defResource("water", "Water");
    defResource("alumina", "Alumina");
    defResource("scrap", "Aluminum Scrap");

    defRecipe("extract_water", "Extract Water", 1.0, {"miner"}, {}, {{"water", 100.0}});
    defRecipe("make_alumina", "Alumina Solution", 1.0, {"assembler"}, {{"water", 100.0}}, {{"alumina", 100.0}});
    defRecipe("make_scrap", "Aluminum Scrap", 1.0, {"assembler"}, {{"alumina", 100.0}}, {{"scrap", 100.0}, {"water", 30.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_water = addNode("extract_water");
    uint64_t n_alumina = addNode("make_alumina");
    uint64_t n_scrap = addNode("make_scrap");

    Port* p_water_out = getPort(n_water, "water", false);
    Port* p_alumina_in = getPort(n_alumina, "water", true);
    Port* p_alumina_out = getPort(n_alumina, "alumina", false);
    Port* p_scrap_in = getPort(n_scrap, "alumina", true);
    Port* p_scrap_out = getPort(n_scrap, "scrap", false);
    Port* p_byproduct_water = getPort(n_scrap, "water", false);

    addConnection(p_water_out, p_alumina_in);
    addConnection(p_alumina_out, p_scrap_in);
    addConnection(p_byproduct_water, p_alumina_in);

    graph->setPortConstraint(p_water_out->id, 1000.0);
    graph->setPortConstraint(p_scrap_out->id, 100.0);

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_scrap_out->rate, 100.0, 0.001);
    EXPECT_NEAR(p_alumina_in->rate, 100.0, 0.001);
    EXPECT_NEAR(p_byproduct_water->rate, 30.0, 0.001);
    EXPECT_NEAR(p_byproduct_water->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_water_out->rate, 70.0, 0.001);
    EXPECT_NEAR(p_water_out->excess_rate, 0.0, 0.001);
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenario10_ParallelSplitterBranches_10a_10b_10c_And_Stage2c2ExcludesTK) {
    // make_plates: 30 iron_ingot -> 20 iron_plate in 1s (1/30 machines per ingot)
    // make_rods:   15 iron_ingot -> 15 wire in 1s       (1/15 machines per ingot — 2x machine density!)
    defRecipe("make_rods", "Make Rods", 1.0, {"constructor"}, {{"iron_ingot", 15.0}}, {{"wire", 15.0}});

    // --- 10a: Supply mode with different machine densities (Plates vs Rods) and with LIMIT 40 ---
    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_plates = addNode("make_plates");
    uint64_t n_rods = addNode("make_rods");

    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_plates_in = getPort(n_plates, "iron_ingot", true);
    Port* p_rods_in = getPort(n_rods, "iron_ingot", true);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);
    addConnection(p_smelter_out, p_rods_in);

    // Ore = 60, AUTO with Plates (LIMIT 40) and Rods (unconstrained): splits 30 / 30 despite 2x machine density difference
    graph->setPortConstraint(p_miner_out->id, 60.0);
    graph->setPortConstraint(p_plates_in->id, 40.0);

    auto res10a_60 = solver->solve(*graph);
    ASSERT_EQ(res10a_60.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plates_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_rods_in->rate, 30.0, 0.001);

    // Ore = 100, AUTO with Plates (LIMIT 40): splits 40 / 60
    graph->setPortConstraint(p_miner_out->id, 100.0);
    auto res10a_100 = solver->solve(*graph);
    ASSERT_EQ(res10a_100.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plates_in->rate, 40.0, 0.001);
    EXPECT_NEAR(p_rods_in->rate, 60.0, 0.001);

    // --- 10b: Mixed mode: Ore (PUSH 60) with Branch 1 (TARGET 40) and Branch 2 (unconstrained) splits 40 / 20 ---
    graph->setPortConstraint(p_miner_out->id, 60.0, ConstraintMode::PUSH);
    graph->setPortConstraint(p_plates_in->id, 40.0, ConstraintMode::TARGET);
    auto res10b = solver->solve(*graph);
    ASSERT_EQ(res10b.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_plates_in->rate, 40.0, 0.001);
    EXPECT_NEAR(p_rods_in->rate, 20.0, 0.001);

    // --- 10b (Stage 2c.2 excludes T_K wires):
    // Smelter (120 Ingots from Miner PUSH 120) splits 4 ways:
    //  - Target Branch 1 (in T_K, TARGET = 10 ingots)
    //  - Target Branch 2 (in T_K, TARGET = 50 ingots)
    //  - Unconstrained Plates (not in T_K, 1/30 machines/ingot)
    //  - Unconstrained Rods   (not in T_K, 1/15 machines/ingot)
    // Because Stage 2c.2 excludes T_K wires, the remaining 60 ingots must split 30 / 30 between Plates and Rods!
    uint64_t n_t1 = addNode("make_plates");
    uint64_t n_t2 = addNode("make_plates");
    p_miner_out = getPort(n_miner, "iron_ore", false);
    p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    p_plates_in = getPort(n_plates, "iron_ingot", true);
    p_rods_in = getPort(n_rods, "iron_ingot", true);
    Port* p_t1_in = getPort(n_t1, "iron_ingot", true);
    Port* p_t2_in = getPort(n_t2, "iron_ingot", true);

    addConnection(p_smelter_out, p_t1_in);
    addConnection(p_smelter_out, p_t2_in);

    graph->setPortConstraint(p_miner_out->id, 120.0, ConstraintMode::PUSH);
    graph->setPortConstraint(p_t1_in->id, 10.0, ConstraintMode::TARGET);
    graph->setPortConstraint(p_t2_in->id, 50.0, ConstraintMode::TARGET);
    graph->setPortConstraint(p_plates_in->id, -1.0, ConstraintMode::AUTO);
    graph->setPortConstraint(p_rods_in->id, -1.0, ConstraintMode::AUTO);

    auto res10b_4way = solver->solve(*graph);
    ASSERT_EQ(res10b_4way.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_t1_in->rate, 10.0, 0.001);
    EXPECT_NEAR(p_t2_in->rate, 50.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_rods_in->rate, 30.0, 0.001);

    // --- 10c: 60 on Smelter.out in AUTO mode (Ore -> Smelter (60, AUTO) -> Plates + Rods) ---
    // Locks Smelter = 60 in Stage 2a, pushes all 60 into Plates + Rods in Stage 2b (0 excess),
    // and splits 30 / 30 in Stage 2c.2 despite different machine densities!
    graph = std::make_unique<FactoryGraph>(testGameData);
    n_miner = addNode("mine_ore");
    n_smelter = addNode("smelt_ingot");
    n_plates = addNode("make_plates");
    n_rods = addNode("make_rods");

    p_miner_out = getPort(n_miner, "iron_ore", false);
    p_smelter_in = getPort(n_smelter, "iron_ore", true);
    p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    p_plates_in = getPort(n_plates, "iron_ingot", true);
    p_rods_in = getPort(n_rods, "iron_ingot", true);

    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_plates_in);
    addConnection(p_smelter_out, p_rods_in);

    graph->setPortConstraint(p_smelter_out->id, 60.0, ConstraintMode::AUTO);

    auto res10c = solver->solve(*graph);
    ASSERT_EQ(res10c.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_smelter_out->id), ConstraintMode::TARGET);
    EXPECT_NEAR(p_smelter_out->rate, 60.0, 0.001);
    EXPECT_NEAR(p_smelter_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_plates_in->rate, 30.0, 0.001);
    EXPECT_NEAR(p_rods_in->rate, 30.0, 0.001);
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenario11_BlockedDownstreamMultiInputWasteCompression_Factory1) {
    defResource("oil", "Crude Oil");
    defResource("fuel", "Fuel");
    defResource("rubber", "Rubber");
    defResource("plastic", "Plastic");
    defResource("coke", "Coke");
    defResource("circuit_board", "Circuit Board");
    defResource("rotor", "Rotor");
    defResource("motor", "Electric Motor");

    defRecipe("extract_oil", "Extract Oil", 1.0, {"miner"}, {}, {{"oil", 50.0}});
    defRecipe("ref_rubber", "Rubber Refinery", 1.0, {"assembler"}, {{"oil", 50.0}}, {{"fuel", 50.0}, {"rubber", 50.0}});
    defRecipe("recycled_plastic", "Recycled Plastic", 1.0, {"assembler"}, {{"rubber", 30.0}}, {{"plastic", 60.0}});
    defRecipe("ref_coke", "Coke Refinery", 1.0, {"assembler"}, {}, {{"coke", 120.0}});
    defRecipe("make_cb", "Electrode Circuit Board", 1.0, {"assembler"}, {{"rubber", 4.0}, {"coke", 8.0}}, {{"circuit_board", 1.0}});
    defRecipe("make_rotor", "Make Rotor", 1.0, {"constructor"}, {{"iron_ingot", 6.0}}, {{"rotor", 6.0}});
    defRecipe("make_motor", "Electric Motor", 1.0, {"assembler"}, {{"circuit_board", 1.0}, {"rotor", 4.0}}, {{"motor", 4.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_oil = addNode("extract_oil");
    uint64_t n_rub = addNode("ref_rubber");
    uint64_t n_plas = addNode("recycled_plastic");
    uint64_t n_coke = addNode("ref_coke");
    uint64_t n_cb = addNode("make_cb");
    uint64_t n_miner = addNode("mine_ore");
    uint64_t n_smelter = addNode("smelt_ingot");
    uint64_t n_rotor = addNode("make_rotor");
    uint64_t n_motor = addNode("make_motor");

    Port* p_oil_out = getPort(n_oil, "oil", false);
    Port* p_rub_oil = getPort(n_rub, "oil", true);
    Port* p_fuel_out = getPort(n_rub, "fuel", false);
    Port* p_rub_out = getPort(n_rub, "rubber", false);
    Port* p_plas_in = getPort(n_plas, "rubber", true);
    Port* p_plas_out = getPort(n_plas, "plastic", false);
    Port* p_coke_out = getPort(n_coke, "coke", false);
    Port* p_cb_rub = getPort(n_cb, "rubber", true);
    Port* p_cb_coke = getPort(n_cb, "coke", true);
    Port* p_cb_out = getPort(n_cb, "circuit_board", false);
    Port* p_miner_out = getPort(n_miner, "iron_ore", false);
    Port* p_smelter_in = getPort(n_smelter, "iron_ore", true);
    Port* p_smelter_out = getPort(n_smelter, "iron_ingot", false);
    Port* p_rotor_in = getPort(n_rotor, "iron_ingot", true);
    Port* p_rotor_out = getPort(n_rotor, "rotor", false);
    Port* p_motor_cb = getPort(n_motor, "circuit_board", true);
    Port* p_motor_rotor = getPort(n_motor, "rotor", true);
    Port* p_motor_out = getPort(n_motor, "motor", false);

    addConnection(p_oil_out, p_rub_oil);
    addConnection(p_rub_out, p_plas_in);
    addConnection(p_rub_out, p_cb_rub);
    addConnection(p_coke_out, p_cb_coke);
    addConnection(p_cb_out, p_motor_cb);
    addConnection(p_miner_out, p_smelter_in);
    addConnection(p_smelter_out, p_rotor_in);
    addConnection(p_rotor_out, p_motor_rotor);

    graph->setPortConstraint(p_fuel_out->id, 50.0);  // Target(Fuel) = 50 -> 50 Rubber produced
    graph->setPortConstraint(p_plas_out->id, 60.0);  // Target(Plastic) = 60 -> 30 Rubber consumed
    graph->setPortConstraint(p_coke_out->id, 120.0); // Coke limit 120
    graph->setPortConstraint(p_rotor_out->id, 6.0);  // Rotor = 6.0 -> caps Motor at 6.0 (1.5 CB = 6.0 Rubber)

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_cb_out->rate, 1.5, 0.001);
    EXPECT_NEAR(p_cb_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_cb_rub->rate, 6.0, 0.001);
    EXPECT_NEAR(p_cb_coke->rate, 12.0, 0.001);
    EXPECT_NEAR(p_motor_out->rate, 6.0, 0.001);
    EXPECT_NEAR(p_rub_out->rate, 50.0, 0.001);
    EXPECT_NEAR(p_rub_out->excess_rate, 14.0, 0.001);
}

TEST_F(FactorySolverTest, V3_SpecTable_Scenario5_TwoDisconnectedIslands_FoundryAndSmelter) {
    defResource("coal", "Coal");
    defResource("steel", "Steel");
    defResource("co2", "CO2");

    defRecipe("mine_coal", "Mine Coal", 1.0, {"miner"}, {}, {{"coal", 30.0}});
    defRecipe("foundry_steel", "Foundry Steel", 1.0, {"assembler"}, {{"iron_ore", 1.0}, {"coal", 1.0}}, {{"steel", 1.0}, {"co2", 1.0}});

    graph = std::make_unique<FactoryGraph>(testGameData);
    // Island A & Island B nodes
    uint64_t n_iron_a = addNode("mine_ore");
    uint64_t n_coal_a = addNode("mine_coal");
    uint64_t n_foundry_a = addNode("foundry_steel");
    uint64_t n_miner_b = addNode("mine_ore");
    uint64_t n_smelter_b = addNode("smelt_ingot");

    Port* p_iron_a = getPort(n_iron_a, "iron_ore", false);
    Port* p_coal_a = getPort(n_coal_a, "coal", false);
    Port* p_steel_a = getPort(n_foundry_a, "steel", false);
    addConnection(p_iron_a, getPort(n_foundry_a, "iron_ore", true));
    addConnection(p_coal_a, getPort(n_foundry_a, "coal", true));
    graph->setPortConstraint(p_iron_a->id, 240.0);
    graph->setPortConstraint(p_coal_a->id, 30.0);
    graph->setPortConstraint(p_steel_a->id, 10.0);

    Port* p_miner_b = getPort(n_miner_b, "iron_ore", false);
    Port* p_ingot_b = getPort(n_smelter_b, "iron_ingot", false);
    addConnection(p_miner_b, getPort(n_smelter_b, "iron_ore", true));
    graph->setPortConstraint(p_miner_b->id, 60.0);

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_EQ(solver->getResolvedConstraintMode(p_iron_a->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_coal_a->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(p_steel_a->id), ConstraintMode::TARGET);
    EXPECT_NEAR(p_steel_a->rate, 10.0, 0.001);

    EXPECT_EQ(solver->getResolvedConstraintMode(p_miner_b->id), ConstraintMode::PUSH);
    EXPECT_NEAR(p_miner_b->rate, 60.0, 0.001);
    EXPECT_NEAR(p_ingot_b->rate, 60.0, 0.001);
}

TEST_F(FactorySolverTest, V3_ComplexReconvergingUnratedPushByproductChains) {
    defResource("oil", "Oil");
    defResource("plastic", "Plastic");
    defResource("rubber", "Rubber");
    defResource("slag", "Slag");
    defResource("coke", "Coke");

    defRecipe("extract_oil", "Extract Oil", 1.0, {"miner"}, {}, {{"oil", 100.0}});
    defRecipe("ref_a", "Refinery A", 1.0, {"assembler"}, {{"oil", 20.0}}, {{"plastic", 20.0}, {"slag", 20.0}});
    defRecipe("ref_b", "Refinery B", 1.0, {"assembler"}, {{"oil", 20.0}}, {{"rubber", 20.0}, {"slag", 20.0}});
    defRecipe("slag_to_oil", "Slag Recycle", 1.0, {"constructor"}, {{"slag", 5.0}}, {{"oil", 5.0}});
    defRecipe("slag_to_coke", "Slag Converter", 1.0, {"constructor"}, {{"slag", 1.0}}, {{"coke", 1.0}});
    defRecipe("sink_coke", "Sink Coke", 1.0, {"sink"}, {{"coke", 1.0}}, {});

    graph = std::make_unique<FactoryGraph>(testGameData);
    uint64_t n_oil = addNode("extract_oil");
    uint64_t n_ra = addNode("ref_a");
    uint64_t n_rb = addNode("ref_b");
    uint64_t n_rec = addNode("slag_to_oil");
    uint64_t n_conv = addNode("slag_to_coke");
    uint64_t n_sink = addNode("sink_coke");

    Port* p_oil = getPort(n_oil, "oil", false);
    Port* p_ra_oil = getPort(n_ra, "oil", true);
    Port* p_ra_plas = getPort(n_ra, "plastic", false);
    Port* p_ra_slag = getPort(n_ra, "slag", false);
    Port* p_rb_oil = getPort(n_rb, "oil", true);
    Port* p_rb_rub = getPort(n_rb, "rubber", false);
    Port* p_rb_slag = getPort(n_rb, "slag", false);
    Port* p_rec_in = getPort(n_rec, "slag", true);
    Port* p_rec_out = getPort(n_rec, "oil", false);
    Port* p_conv_in = getPort(n_conv, "slag", true);
    Port* p_conv_out = getPort(n_conv, "coke", false);
    Port* p_sink_in = getPort(n_sink, "coke", true);

    addConnection(p_oil, p_ra_oil);
    addConnection(p_oil, p_rb_oil);
    addConnection(p_ra_slag, p_rec_in);
    addConnection(p_rec_out, p_ra_oil);
    addConnection(p_ra_slag, p_conv_in);
    addConnection(p_rb_slag, p_conv_in);
    addConnection(p_conv_out, p_sink_in);

    graph->setPortConstraint(p_ra_plas->id, 20.0, ConstraintMode::TARGET);
    graph->setPortConstraint(p_rb_rub->id, 20.0, ConstraintMode::TARGET);
    graph->setPortConstraint(p_ra_slag->id, -1.0, ConstraintMode::PUSH); // Unrated PUSH
    graph->setPortConstraint(p_rb_slag->id, -1.0, ConstraintMode::PUSH); // Unrated PUSH
    graph->setPortConstraint(p_rec_in->id, 5.0, ConstraintMode::LIMIT);  // Max 5 Slag recycled
    graph->setPortConstraint(p_sink_in->id, 25.0, ConstraintMode::LIMIT); // Max 25 Coke sunk

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_ra_plas->rate, 15.0, 0.001);
    EXPECT_NEAR(p_rb_rub->rate, 15.0, 0.001);
    EXPECT_NEAR(p_ra_slag->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_rb_slag->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_conv_out->excess_rate, 0.0, 0.001);
    EXPECT_NEAR(p_rec_in->rate, 5.0, 0.001);
    EXPECT_NEAR(p_sink_in->rate, 25.0, 0.001);
    EXPECT_NEAR(solver->getGoalSaturation(p_ra_plas->id), 0.75, 1e-4);
    EXPECT_NEAR(solver->getGoalSaturation(p_rb_rub->id), 0.75, 1e-4);
}

// ============================================================================
// GameData v4 Integration Tests (Formulas, Dynamic/Conditional/Extra Ports, Metrics)
// ============================================================================

TEST_F(FactorySolverTest, V4_PreSolveFormulas_ExtraPorts_ConditionalPorts_And_DynamicResourceWireStates) {
    // Load a v4 package with custom profile, extra ports, conditional ports, and dynamic resource ports
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "test_v4", "name": "Test V4", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "copper_ore", "name": "Copper Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" },
            { "id": "coal", "name": "Coal" },
            { "id": "slag", "name": "Slag" },
            { "id": "ash", "name": "Ash" }
        ],
        "parameters": {
            "clock": { "label": "Clock", "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 },
            "make_slag": { "label": "Make Slag", "type": "bool", "default": true },
            "ore_choice": {
                "label": "Ore Choice", "type": "resource_choice",
                "resources": ["iron_ore", "copper_ore"],
                "default": "iron_ore"
            }
        },
        "profiles": {
            "burner_prof": {
                "params": ["clock", "make_slag"],
                "let": { "speed_mult": "param.clock / 100.0" },
                "craft_time": "recipe.time / (machine.speed * speed_mult)",
                "input_amount": "port.amount",
                "output_amount": "port.amount * port.chance",
                "extra_ports": [
                    { "id": "fuel", "dir": "in", "resource": "coal", "amount": "0.5 * recipe.time" },
                    { "id": "ash", "dir": "out", "resource": "ash", "amount": "0.1 * recipe.time" }
                ]
            },
            "miner_prof": {
                "params": ["ore_choice"],
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            },
            "basic_prof": {
                "params": [],
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            }
        },
        "machines": [
            { "id": "miner_m", "name": "Miner", "profile": "miner_prof", "speed": 1.0 },
            { "id": "basic_m", "name": "Basic Machine", "profile": "basic_prof", "speed": 1.0 },
            { "id": "burner_smelter", "name": "Burner Smelter", "profile": "burner_prof", "speed": 2.0 }
        ],
        "recipes": [
            {
                "id": "mine_dynamic",
                "name": "Mine Dynamic",
                "time": 1.0,
                "machines": ["miner_m"],
                "in": [],
                "out": [
                    { "resource_param": "ore_choice", "amount": 10.0 }
                ]
            },
            {
                "id": "mine_coal",
                "name": "Mine Coal",
                "time": 1.0,
                "machines": ["basic_m"],
                "in": [],
                "out": [
                    { "res": "coal", "amount": 10.0 }
                ]
            },
            {
                "id": "smelt_with_slag",
                "name": "Smelt With Slag",
                "time": 2.0,
                "machines": ["burner_smelter"],
                "in": [
                    { "res": "iron_ore", "amount": 4.0 }
                ],
                "out": [
                    { "res": "iron_ingot", "amount": 4.0 },
                    { "res": "slag", "amount": 2.0, "enabled": "param.make_slag" }
                ]
            },
            {
                "id": "consume_slag",
                "name": "Consume Slag",
                "time": 1.0,
                "machines": ["basic_m"],
                "in": [
                    { "res": "slag", "amount": 1.0 }
                ],
                "out": []
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors[0].message);

    FactoryGraph g(pkg);
    uint64_t n_miner = g.addNode("Miner", "mine_dynamic");
    uint64_t n_coal = g.addNode("Coal Miner", "mine_coal");
    uint64_t n_smelter = g.addNode("Smelter", "smelt_with_slag");
    uint64_t n_slag_sink = g.addNode("Slag Sink", "consume_slag");

    Port* p_miner_out = g.getPortBySlot(n_miner, "out:0");
    Port* p_coal_out = g.getPortBySlot(n_coal, "out:0");
    Port* p_smelt_in = g.getPortBySlot(n_smelter, "in:0");
    Port* p_smelt_fuel = g.getPortBySlot(n_smelter, "xin:fuel");
    Port* p_smelt_ingot = g.getPortBySlot(n_smelter, "out:0");
    Port* p_smelt_slag = g.getPortBySlot(n_smelter, "out:1");
    Port* p_smelt_ash = g.getPortBySlot(n_smelter, "xout:ash");
    Port* p_slag_sink_in = g.getPortBySlot(n_slag_sink, "in:0");

    ASSERT_NE(p_miner_out, nullptr);
    ASSERT_NE(p_coal_out, nullptr);
    ASSERT_NE(p_smelt_in, nullptr);
    ASSERT_NE(p_smelt_fuel, nullptr);
    ASSERT_NE(p_smelt_ingot, nullptr);
    ASSERT_NE(p_smelt_slag, nullptr);
    ASSERT_NE(p_smelt_ash, nullptr);
    ASSERT_NE(p_slag_sink_in, nullptr);

    uint64_t c_ore = g.addConnection(p_miner_out->id, p_smelt_in->id);
    uint64_t c_fuel = g.addConnection(p_coal_out->id, p_smelt_fuel->id);
    uint64_t c_slag = g.addConnection(p_smelt_slag->id, p_slag_sink_in->id);
    ASSERT_NE(c_ore, static_cast<uint64_t>(-1));
    ASSERT_NE(c_fuel, static_cast<uint64_t>(-1));
    ASSERT_NE(c_slag, static_cast<uint64_t>(-1));

    // Target 8.0 iron_ingot/s -> crafts_n = 8.0 / 4.0 = 2.0 crafts/s.
    // Craft time = 2.0 / (2.0 * 1.0) = 1.0s -> machine_count = 2.0 * 1.0 = 2.0.
    // Extra fuel input: 0.5 * 2.0 = 1.0 coal/craft -> 2.0 coal/s.
    // Extra ash output: 0.1 * 2.0 = 0.2 ash/craft -> 0.4 ash/s.
    // Slag output (make_slag = true): 2.0 slag/craft -> 4.0 slag/s.
    g.setPortConstraint(p_smelt_ingot->id, 8.0, ConstraintMode::TARGET);

    auto res1 = solver->solve(g);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_smelt_ingot->rate, 8.0, 1e-4);
    EXPECT_NEAR(p_smelt_in->rate, 8.0, 1e-4);
    EXPECT_NEAR(p_smelt_fuel->rate, 2.0, 1e-4);
    EXPECT_NEAR(p_smelt_ash->rate, 0.4, 1e-4);
    EXPECT_NEAR(p_smelt_slag->rate, 4.0, 1e-4);
    EXPECT_NEAR(p_slag_sink_in->rate, 4.0, 1e-4);
    EXPECT_NEAR(g.getNode(n_smelter)->machine_count, 2.0, 1e-4);
    EXPECT_NEAR(g.getNode(n_smelter)->crafts, 2.0, 1e-4);

    // Disable conditional slag port via make_slag = false:
    // Slag port becomes inactive, wire c_slag becomes INACTIVE, rate = 0.0, without clamping Smelter!
    ASSERT_TRUE(g.setNodeParam(n_smelter, "make_slag", gamedata::ParamValue{false}));
    EXPECT_FALSE(p_smelt_slag->active);
    EXPECT_EQ(g.getConnection(c_slag)->state, WireState::INACTIVE);

    auto res2 = solver->solve(g);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_smelt_ingot->rate, 8.0, 1e-4);
    EXPECT_DOUBLE_EQ(p_smelt_slag->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getConnection(c_slag)->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_slag_sink_in->rate, 0.0);

    // Change miner's ore_choice to "copper_ore" -> p_miner_out resource becomes "copper_ore",
    // so wire c_ore to p_smelt_in ("iron_ore") becomes INVALID!
    // Wire c_ore is excluded from LP (rate = 0.0), and p_smelt_in becomes an unwired active input port
    // (free import in demand mode), while Miner (in its own targetless component with no constraints) is 0.
    ASSERT_TRUE(g.setNodeParam(n_miner, "ore_choice", gamedata::ParamValue::string("copper_ore")));
    EXPECT_EQ(p_miner_out->resource_key, "copper_ore");
    EXPECT_EQ(g.getConnection(c_ore)->state, WireState::INVALID);

    auto res3 = solver->solve(g);
    ASSERT_EQ(res3.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getConnection(c_ore)->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_miner_out->rate, 0.0);
}

TEST_F(FactorySolverTest, V4_PostSolveMetrics_NodeAndGraphTotals_And_ErrorNodeClamping) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "test_metrics", "name": "Test Metrics", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "attributes": {
            "machine": {
                "stress": { "type": "number", "default": 0.0 }
            }
        },
        "resources": [
            { "id": "ore", "name": "Ore" },
            { "id": "ingot", "name": "Ingot" }
        ],
        "parameters": {
            "clock": { "label": "Clock", "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 },
            "broken_div": { "label": "Broken Div", "type": "number", "default": 1.0, "min": 0.0, "max": 10.0 }
        },
        "metrics": {
            "power_mw": { "label": "Power", "unit": "MW", "aggregate": "sum", "split_sign": true },
            "heat_kw": { "label": "Heat", "unit": "kW", "aggregate": "sum", "split_sign": false },
            "peak_stress": { "label": "Peak Stress", "unit": "MPa", "aggregate": "max" },
            "min_eff": { "label": "Min Efficiency", "unit": "%", "aggregate": "min" },
            "pollution": { "label": "Pollution", "unit": "/s", "aggregate": "sum", "is_rate": true },
            "local_only": { "label": "Local Tag", "unit": "", "aggregate": "none" }
        },
        "profiles": {
            "gen_prof": {
                "params": ["clock"],
                "craft_time": "recipe.time / (param.clock / 100.0)",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "metrics": {
                    "power_mw": { "per_machine": "-50.0" },
                    "heat_kw": { "per_craft": "10.0" },
                    "peak_stress": { "value": "machine.stress" },
                    "min_eff": { "value": "90.0" },
                    "pollution": { "per_craft": "2.0" },
                    "local_only": { "value": "node.machines * 3.0" }
                }
            },
            "smelt_prof": {
                "params": ["clock", "broken_div"],
                "craft_time": "recipe.time / ((param.clock / 100.0) * param.broken_div)",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "metrics": {
                    "power_mw": { "per_machine": "15.0" },
                    "heat_kw": { "per_craft": "5.0" },
                    "peak_stress": { "value": "machine.stress" },
                    "min_eff": { "value": "75.0" },
                    "pollution": { "per_craft": "1.0" },
                    "local_only": { "value": "node.machines * 2.0" }
                }
            }
        },
        "machines": [
            { "id": "miner", "name": "Miner", "profile": "gen_prof", "attrs": { "stress": 20.0 } },
            { "id": "smelter", "name": "Smelter", "profile": "smelt_prof", "attrs": { "stress": 35.0 } }
        ],
        "recipes": [
            {
                "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                "in": [], "out": [{ "res": "ore", "amount": 10.0 }]
            },
            {
                "id": "smelt_ore", "name": "Smelt Ore", "time": 2.0, "machines": ["smelter"],
                "in": [{ "res": "ore", "amount": 10.0 }],
                "out": [{ "res": "ingot", "amount": 10.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report));

    FactoryGraph g(pkg);
    uint64_t n_miner = g.addNode("Miner", "mine_ore");
    uint64_t n_smelter = g.addNode("Smelter", "smelt_ore");
    Port* p_miner_out = g.getPortBySlot(n_miner, "out:0");
    Port* p_smelt_in = g.getPortBySlot(n_smelter, "in:0");
    Port* p_smelt_out = g.getPortBySlot(n_smelter, "out:0");
    g.addConnection(p_miner_out->id, p_smelt_in->id);

    // Target 20 ingot/s:
    // Miner: 20 ore/s -> crafts = 2.0/s, machine_count = 2.0
    //   power_mw = 2.0 * -50 = -100 MW
    //   heat_kw  = 2.0 * 10 = 20 kW
    //   peak_stress = 20
    //   min_eff = 90
    //   pollution = 2.0 * 2 = 4/s
    //   local_only = 6
    // Smelter: 20 ingot/s -> crafts = 2.0/s, machine_count = 2.0 * 2.0 = 4.0
    //   power_mw = 4.0 * 15 = +60 MW
    //   heat_kw  = 2.0 * 5 = 10 kW
    //   peak_stress = 35
    //   min_eff = 75
    //   pollution = 2.0 * 1 = 2/s
    //   local_only = 8
    g.setPortConstraint(p_smelt_out->id, 20.0, ConstraintMode::TARGET);

    auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    const auto* m_miner = solver->getNodeMetrics(n_miner);
    const auto* m_smelt = solver->getNodeMetrics(n_smelter);
    ASSERT_NE(m_miner, nullptr);
    ASSERT_NE(m_smelt, nullptr);

    const auto* m_miner_power = m_miner->findMetric("power_mw");
    const auto* m_smelt_power = m_smelt->findMetric("power_mw");
    const auto* m_miner_local = m_miner->findMetric("local_only");
    const auto* m_smelt_local = m_smelt->findMetric("local_only");
    ASSERT_NE(m_miner_power, nullptr);
    ASSERT_NE(m_smelt_power, nullptr);
    ASSERT_NE(m_miner_local, nullptr);
    ASSERT_NE(m_smelt_local, nullptr);
    EXPECT_NEAR(m_miner_power->value, -100.0, 1e-4);
    EXPECT_NEAR(m_smelt_power->value, 60.0, 1e-4);
    EXPECT_NEAR(m_miner_local->value, 6.0, 1e-4);
    EXPECT_NEAR(m_smelt_local->value, 8.0, 1e-4);

    auto findTotal = [&](const std::string& id) -> const gamedata::MetricTotal* {
        for (const auto& t : solver->getTotals()) {
            if (t.metric_id == id) return &t;
        }
        return nullptr;
    };

    const auto* t_power = findTotal("power_mw");
    const auto* t_heat = findTotal("heat_kw");
    const auto* t_stress = findTotal("peak_stress");
    const auto* t_eff = findTotal("min_eff");
    const auto* t_poll = findTotal("pollution");
    const auto* t_local = findTotal("local_only");

    ASSERT_NE(t_power, nullptr);
    EXPECT_TRUE(t_power->has_value);
    EXPECT_NEAR(t_power->positive_sum, 60.0, 1e-4);
    EXPECT_NEAR(t_power->negative_sum, -100.0, 1e-4);
    EXPECT_NEAR(t_power->net_sum, -40.0, 1e-4);

    ASSERT_NE(t_heat, nullptr);
    ASSERT_NE(t_stress, nullptr);
    ASSERT_NE(t_eff, nullptr);
    ASSERT_NE(t_poll, nullptr);
    EXPECT_NEAR(t_heat->value, 30.0, 1e-4);
    EXPECT_NEAR(t_stress->value, 35.0, 1e-4);
    EXPECT_NEAR(t_eff->value, 75.0, 1e-4);
    EXPECT_NEAR(t_poll->value, 6.0, 1e-4);
    EXPECT_TRUE(t_local == nullptr || !t_local->has_value);

    // Trigger EvalStatus::ERROR on Smelter by setting broken_div = 0.0 (division by zero in craft_time):
    // Smelter must be clamped to 0 (machine_count = 0, crafts = 0, rates = 0) and excluded from totals!
    ASSERT_TRUE(g.setNodeParam(n_smelter, "broken_div", gamedata::ParamValue{0.0}));
    EXPECT_EQ(g.getNodeEval(n_smelter)->status, gamedata::EvalStatus::ERROR);

    auto res_err = solver->solve(g);
    ASSERT_EQ(res_err.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getNode(n_smelter)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_smelter)->crafts, 0.0);
    EXPECT_DOUBLE_EQ(p_smelt_out->rate, 0.0);
}

TEST_F(FactorySolverTest, FailedComponentExcludedFromPostSolveMetricsAndTotals) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "failed_comp_metrics_test", "name": "FailedCompMetricsTest" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "ore", "name": "Ore" }
        ],
        "metrics": {
            "node_count": { "label": "Node Count", "aggregate": "sum", "display": ["totals"] },
            "min_power": { "label": "Min Power", "aggregate": "min", "display": ["body", "totals"] },
            "eff": { "label": "Efficiency", "aggregate": "min", "display": ["tooltip", "totals"] }
        },
        "profiles": {
            "p": {
                "craft_time": "recipe.time",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "metrics": {
                    "node_count": { "value": "1" },
                    "min_power": { "per_machine": 10.0 },
                    "eff": { "value": "100.0 / node.machines" }
                }
            }
        },
        "machines": [
            { "id": "miner", "name": "Miner", "profile": "p" }
        ],
        "recipes": [
            {
                "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                "in": [],
                "out": [{ "res": "ore", "amount": 10.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    uint64_t n_fail = g.addNode("Miner Fail", "mine_ore");
    uint64_t n_ok = g.addNode("Miner OK", "mine_ore");

    Port* p_fail_out = g.getPortBySlot(n_fail, "out:0");
    Port* p_ok_out = g.getPortBySlot(n_ok, "out:0");
    ASSERT_NE(p_fail_out, nullptr);
    ASSERT_NE(p_ok_out, nullptr);

    // Component A (n_fail): non-finite constraint triggers component solve failure.
    // Component B (n_ok): target 20 ore/s -> 2.0 machines, min_power = 20, eff = 50, node_count = 1.
    g.setPortConstraint(p_fail_out->id, std::numeric_limits<double>::quiet_NaN());
    g.setPortConstraint(p_ok_out->id, 20.0, ConstraintMode::TARGET);

    auto res = solver->solve(g);
    EXPECT_EQ(res.status, FactorySolver::SolverResultStatus::ERROR_);
    EXPECT_DOUBLE_EQ(g.getNode(n_fail)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_fail)->crafts, 0.0);
    EXPECT_NEAR(g.getNode(n_ok)->machine_count, 2.0, 1e-6);

    // Failed component nodes must not retain post-solve metrics or pollute totals.
    EXPECT_EQ(solver->getNodeMetrics(n_fail), nullptr);
    const auto* m_ok = solver->getNodeMetrics(n_ok);
    ASSERT_NE(m_ok, nullptr);
    EXPECT_NEAR(m_ok->findMetric("node_count")->value, 1.0, 1e-6);
    EXPECT_NEAR(m_ok->findMetric("min_power")->value, 20.0, 1e-6);
    EXPECT_NEAR(m_ok->findMetric("eff")->value, 50.0, 1e-6);

    auto findTotal = [&](const std::string& id) -> const gamedata::MetricTotal* {
        for (const auto& t : solver->getTotals()) {
            if (t.metric_id == id) return &t;
        }
        return nullptr;
    };

    const auto* t_count = findTotal("node_count");
    const auto* t_power = findTotal("min_power");
    const auto* t_eff = findTotal("eff");
    ASSERT_NE(t_count, nullptr);
    ASSERT_NE(t_power, nullptr);
    ASSERT_NE(t_eff, nullptr);

    EXPECT_TRUE(t_count->has_value);
    EXPECT_EQ(t_count->contributing_nodes, 1u);
    EXPECT_NEAR(t_count->value, 1.0, 1e-6);

    EXPECT_TRUE(t_power->has_value);
    EXPECT_EQ(t_power->contributing_nodes, 1u);
    EXPECT_NEAR(t_power->value, 20.0, 1e-6);

    EXPECT_TRUE(t_eff->has_value);
    EXPECT_EQ(t_eff->contributing_nodes, 1u);
    EXPECT_NEAR(t_eff->value, 50.0, 1e-6);
}

TEST_F(FactorySolverTest, MultiOutputRawSourceNonRefPortConstraintStability) {
    // Regression test for GLOP IMPRECISE/ABNORMAL when locking a single reference port
    // on a multi-output raw source whose non-reference output is constrained to >= 1200.
    defResource("part", "Part");
    defResource("heat", "Heat");
    defMachine(testGameData, "reactor", "Reactor", 1.0);
    defMachine(testGameData, "heat_sink", "Heat Sink", 1.0);
    defRecipe("make_part_and_heat", "Make Part and Heat", 1.0, {"reactor"},
              {}, {{"part", 1.0}, {"heat", 40.0}});
    defRecipe("sink_heat", "Sink Heat", 1.0, {"heat_sink"},
              {{"heat", 1.0}}, {});

    for (ConstraintMode mode : {ConstraintMode::TARGET, ConstraintMode::AUTO, ConstraintMode::PUSH}) {
        for (double goal : {1200.0, 10000.0, 1e6, 1e9}) {
            FactoryGraph g(testGameData);
            uint64_t n_reactor = g.addNode("Reactor", "make_part_and_heat");
            uint64_t n_sink = g.addNode("Sink", "sink_heat");
            Port* p_part = g.getPortBySlot(n_reactor, "out:0");
            Port* p_heat_out = g.getPortBySlot(n_reactor, "out:1");
            Port* p_heat_in = g.getPortBySlot(n_sink, "in:0");
            ASSERT_NE(p_part, nullptr);
            ASSERT_NE(p_heat_out, nullptr);
            ASSERT_NE(p_heat_in, nullptr);
            ASSERT_NE(g.addConnection(p_heat_out->id, p_heat_in->id), static_cast<uint64_t>(-1));

            g.setPortConstraint(p_heat_out->id, goal, mode);

            auto res = solver->solve(g);
            ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS)
                << "mode=" << static_cast<int>(mode) << " goal=" << goal;

            const double expected_part = goal / 40.0;
            EXPECT_NEAR(p_part->rate, expected_part, std::max(1e-6, 1e-6 * expected_part));
            EXPECT_NEAR(p_heat_out->rate, goal, std::max(1e-6, 1e-6 * goal));
            EXPECT_NEAR(p_heat_in->rate, goal, std::max(1e-6, 1e-6 * goal));
            EXPECT_NEAR(p_heat_out->excess_rate, 0.0, std::max(1e-6, 1e-9 * goal));
            EXPECT_NEAR(g.getNode(n_reactor)->machine_count, expected_part, std::max(1e-6, 1e-6 * expected_part));
        }
    }
}

TEST_F(FactorySolverTest, SingleNodeAndRatiosAcrossWideRateScales) {
    // Regression test for single-node TARGET components across tiny (1e-5) to huge (1e12) rates
    // and awkward stoichiometric ratios (1:1, 1:40, 40:1, 3:7).
    defResource("a", "A");
    defResource("b", "B");
    defMachine(testGameData, "proc", "Processor", 1.0);
    defMachine(testGameData, "disposal", "Disposal", 1.0);
    defRecipe("dispose_b", "Dispose B", 1.0, {"disposal"}, {{"b", 1.0}}, {});

    const std::vector<std::pair<double, double>> ratios = {
        {1.0, 1.0}, {1.0, 40.0}, {40.0, 1.0}, {3.0, 7.0}
    };
    const std::vector<double> goals = {1e-5, 1e-3, 1.0, 1200.0, 20000.0, 1e6, 1e9, 1e12};

    for (size_t ri = 0; ri < ratios.size(); ++ri) {
        const auto [a_in, a_out] = ratios[ri];
        const std::string rec_id = "proc_ratio_" + std::to_string(ri);
        defRecipe(rec_id, rec_id, 1.0, {"proc"}, {{"a", a_in}}, {{"b", a_out}});

        for (double goal : goals) {
            FactoryGraph g(testGameData);
            uint64_t n_proc = g.addNode("Proc", rec_id);
            uint64_t n_sink = g.addNode("Sink", "dispose_b");
            Port* p_in = g.getPortBySlot(n_proc, "in:0");
            Port* p_out = g.getPortBySlot(n_proc, "out:0");
            Port* p_sink_in = g.getPortBySlot(n_sink, "in:0");
            ASSERT_NE(g.addConnection(p_out->id, p_sink_in->id), static_cast<uint64_t>(-1));

            g.setPortConstraint(p_out->id, goal, ConstraintMode::TARGET);

            auto res = solver->solve(g);
            ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS)
                << "ratio=" << a_in << ":" << a_out << " goal=" << goal;

            const double expected_in = goal * a_in / a_out;
            const double expected_machines = goal / a_out;
            EXPECT_NEAR(p_out->rate, goal, std::max(1e-9, 1e-6 * goal));
            EXPECT_NEAR(p_in->rate, expected_in, std::max(1e-9, 1e-6 * expected_in));
            EXPECT_NEAR(p_sink_in->rate, goal, std::max(1e-9, 1e-6 * goal));
            EXPECT_NEAR(p_out->excess_rate, 0.0, std::max(1e-9, 1e-9 * goal));
            EXPECT_NEAR(g.getNode(n_proc)->machine_count, expected_machines, std::max(1e-9, 1e-6 * expected_machines));
        }
    }
}

TEST_F(FactorySolverTest, BottleneckedGoalsAndWaterFillingAcrossScales) {
    // Regression test covering:
    //  1) Single bottlenecked goal at scales from 1e-4 to 1e12 (previously ABNORMAL >= 20000, zero >= 1e9)
    //  2) Near-100% cap (cap = 1e9 - 0.1 vs goal = 1e9; previously INFEASIBLE)
    //  3) 3-goal water-filling with 2 shared-bottleneck goals (25%) and 1 free goal (100%)
    //     in the same component across 1e-4 .. 1e10 (previously ABNORMAL or stuck at 25% via grow_eps).
    defResource("fuel", "Fuel");
    defResource("out_a", "Out A");
    defResource("out_b", "Out B");
    defMachine(testGameData, "m_src", "Source", 1.0);
    defMachine(testGameData, "m_conv", "Converter", 1.0);
    defMachine(testGameData, "m_join", "Joiner", 1.0);
    defRecipe("src_fuel", "Source Fuel", 1.0, {"m_src"}, {}, {{"fuel", 1.0}});
    defRecipe("conv_a", "Conv A", 1.0, {"m_conv"}, {{"fuel", 1.0}}, {{"out_a", 1.0}});
    defRecipe("conv_40", "Conv 40", 1.0, {"m_conv"}, {{"fuel", 1.0}}, {{"out_a", 40.0}});
    defRecipe("conv_b", "Conv B", 1.0, {"m_conv"}, {{"fuel", 1.0}}, {{"out_b", 1.0}});
    defRecipe("join_sink", "Join Sink", 1.0, {"m_join"}, {{"out_a", 1.0}, {"out_b", 1.0}}, {});

    // Part 1: Single bottlenecked goal across scales (1:1 and 1:40)
    for (const std::string& conv_rec : {std::string("conv_a"), std::string("conv_40")}) {
        const double mult = (conv_rec == "conv_40") ? 40.0 : 1.0;
        for (double cap : {1e-4, 1.0, 1200.0, 20000.0, 1e6, 1e9, 1e12}) {
            FactoryGraph g(testGameData);
            uint64_t n_src = g.addNode("Src", "src_fuel");
            uint64_t n_conv = g.addNode("Conv", conv_rec);
            Port* p_src_out = g.getPortBySlot(n_src, "out:0");
            Port* p_conv_in = g.getPortBySlot(n_conv, "in:0");
            Port* p_conv_out = g.getPortBySlot(n_conv, "out:0");
            ASSERT_NE(g.addConnection(p_src_out->id, p_conv_in->id), static_cast<uint64_t>(-1));

            const double achieved = cap * mult;
            g.setPortConstraint(p_src_out->id, cap, ConstraintMode::LIMIT);
            g.setPortConstraint(p_conv_out->id, achieved * 2.0, ConstraintMode::TARGET);

            auto res = solver->solve(g);
            ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS)
                << "conv=" << conv_rec << " cap=" << cap;
            EXPECT_NEAR(p_conv_out->rate, achieved, std::max(1e-9, 1e-6 * achieved));
            EXPECT_NEAR(solver->getGoalSaturation(p_conv_out->id), 0.5, 1e-6);
        }
    }

    // Part 2: Near-100% cap at large scale (cap = 1e9 - 0.1 vs goal = 1e9)
    {
        FactoryGraph g(testGameData);
        uint64_t n_src = g.addNode("Src", "src_fuel");
        uint64_t n_conv = g.addNode("Conv", "conv_a");
        Port* p_src_out = g.getPortBySlot(n_src, "out:0");
        Port* p_conv_in = g.getPortBySlot(n_conv, "in:0");
        Port* p_conv_out = g.getPortBySlot(n_conv, "out:0");
        ASSERT_NE(g.addConnection(p_src_out->id, p_conv_in->id), static_cast<uint64_t>(-1));

        const double cap = 1e9 - 0.1;
        g.setPortConstraint(p_src_out->id, cap, ConstraintMode::LIMIT);
        g.setPortConstraint(p_conv_out->id, 1e9, ConstraintMode::TARGET);

        auto res = solver->solve(g);
        ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_LE(p_src_out->rate, cap + 1e-3);
        EXPECT_NEAR(p_conv_out->rate, cap, 1.0);
    }

    // Part 3: 3-goal water-filling inside one connected component across 1e-4 .. 1e10
    for (double cap : {1e-4, 1.0, 1200.0, 1e5, 1e8, 1e10}) {
        FactoryGraph g(testGameData);
        uint64_t n_src1 = g.addNode("Src1", "src_fuel");
        uint64_t n_c1 = g.addNode("C1", "conv_a");
        uint64_t n_c2 = g.addNode("C2", "conv_a");
        uint64_t n_src2 = g.addNode("Src2", "src_fuel");
        uint64_t n_c3 = g.addNode("C3", "conv_b");
        // Connect C1 and C3 into a shared sink so all 3 goals belong to the same component
        // without constraining C3's output (TARGET nodes may shed excess or feed sink).
        // Even simpler: wire Src1 -> C1, Src1 -> C2, and Src2 -> C3; tie component via an unused
        // splitter branch from C2 and C3 into a 2-input sink (join_sink).
        uint64_t n_join = g.addNode("Join", "join_sink");

        Port* p_src1 = g.getPortBySlot(n_src1, "out:0");
        Port* p_c1_in = g.getPortBySlot(n_c1, "in:0");
        Port* p_c1_out = g.getPortBySlot(n_c1, "out:0");
        Port* p_c2_in = g.getPortBySlot(n_c2, "in:0");
        Port* p_c2_out = g.getPortBySlot(n_c2, "out:0");
        Port* p_src2 = g.getPortBySlot(n_src2, "out:0");
        Port* p_c3_in = g.getPortBySlot(n_c3, "in:0");
        Port* p_c3_out = g.getPortBySlot(n_c3, "out:0");
        Port* p_join_a = g.getPortBySlot(n_join, "in:0");
        Port* p_join_b = g.getPortBySlot(n_join, "in:1");

        ASSERT_NE(g.addConnection(p_src1->id, p_c1_in->id), static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(p_src1->id, p_c2_in->id), static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(p_src2->id, p_c3_in->id), static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(p_c2_out->id, p_join_a->id), static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(p_c3_out->id, p_join_b->id), static_cast<uint64_t>(-1));

        g.setPortConstraint(p_src1->id, cap, ConstraintMode::LIMIT);
        g.setPortConstraint(p_c1_out->id, 2.0 * cap, ConstraintMode::TARGET);
        g.setPortConstraint(p_c2_out->id, 2.0 * cap, ConstraintMode::TARGET);
        g.setPortConstraint(p_c3_out->id, 2.0 * cap, ConstraintMode::TARGET);

        auto res = solver->solve(g);
        ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS) << "cap=" << cap;

        // C1 & C2 share cap -> 0.5*cap each (25% saturation); C3 has uncapped Src2 -> 2*cap (100% saturation).
        EXPECT_NEAR(solver->getGoalSaturation(p_c1_out->id), 0.25, 1e-5) << "cap=" << cap;
        EXPECT_NEAR(solver->getGoalSaturation(p_c2_out->id), 0.25, 1e-5) << "cap=" << cap;
        EXPECT_NEAR(solver->getGoalSaturation(p_c3_out->id), 1.0, 1e-5) << "cap=" << cap;
        EXPECT_NEAR(p_c1_out->rate, 0.5 * cap, std::max(1e-9, 1e-5 * cap)) << "cap=" << cap;
        EXPECT_NEAR(p_c2_out->rate, 0.5 * cap, std::max(1e-9, 1e-5 * cap)) << "cap=" << cap;
        EXPECT_NEAR(p_c3_out->rate, 2.0 * cap, std::max(1e-9, 1e-5 * cap)) << "cap=" << cap;
    }
}

TEST_F(FactorySolverTest, CyclicFeedbackAndMixedScaleStability) {
    // Stress test: catalyst feedback cycle with prime ratios (17:680, 3+1 -> 7+13+0.7),
    // splitter, merger, byproduct sinks, across scales 1e-5 .. 1e10 plus mixed-scale goals.
    defResource("ore", "Ore");
    defResource("heat", "Heat");
    defResource("cat", "Catalyst");
    defResource("prod", "Product");
    defResource("waste", "Waste");
    defMachine(testGameData, "m_mine", "Miner", 1.0);
    defMachine(testGameData, "m_react", "Reactor", 1.0);
    defMachine(testGameData, "m_fin", "Finisher", 1.0);
    defMachine(testGameData, "m_sink", "Sink", 1.0);

    defRecipe("mine_ore_heat", "Mine Ore+Heat", 1.0, {"m_mine"}, {}, {{"ore", 17.0}, {"heat", 680.0}});
    defRecipe("mine_cat", "Mine Catalyst", 1.0, {"m_mine"}, {}, {{"cat", 1.0}});
    defRecipe("react_cycle", "Catalytic Reaction", 1.0, {"m_react"},
              {{"ore", 3.0}, {"cat", 1.0}}, {{"prod", 7.0}, {"waste", 13.0}, {"cat", 0.7}});
    defRecipe("finish_a", "Finish A", 1.0, {"m_fin"}, {{"prod", 11.0}}, {{"prod", 11.0}});
    defRecipe("finish_b", "Finish B", 1.0, {"m_fin"}, {{"prod", 19.0}}, {{"prod", 19.0}});
    defRecipe("sink_heat", "Sink Heat", 1.0, {"m_sink"}, {{"heat", 1.0}}, {});
    defRecipe("sink_waste", "Sink Waste", 1.0, {"m_sink"}, {{"waste", 1.0}}, {});

    for (double scale : {1e-5, 1.0, 1200.0, 20000.0, 1e6, 1e9, 1e10}) {
        for (double cap_mult : {0.37, 2.0}) {
            FactoryGraph g(testGameData);
            uint64_t n_mine = g.addNode("Mine", "mine_ore_heat");
            uint64_t n_cat = g.addNode("CatSrc", "mine_cat");
            uint64_t n_react = g.addNode("React", "react_cycle");
            uint64_t n_fa = g.addNode("FinA", "finish_a");
            uint64_t n_fb = g.addNode("FinB", "finish_b");
            uint64_t n_sh = g.addNode("SinkH", "sink_heat");
            uint64_t n_sw = g.addNode("SinkW", "sink_waste");

            Port* p_mine_ore = g.getPortBySlot(n_mine, "out:0");
            Port* p_mine_heat = g.getPortBySlot(n_mine, "out:1");
            Port* p_cat_src = g.getPortBySlot(n_cat, "out:0");
            Port* p_r_ore = g.getPortBySlot(n_react, "in:0");
            Port* p_r_cat_in = g.getPortBySlot(n_react, "in:1");
            Port* p_r_prod = g.getPortBySlot(n_react, "out:0");
            Port* p_r_waste = g.getPortBySlot(n_react, "out:1");
            Port* p_r_cat_out = g.getPortBySlot(n_react, "out:2");
            Port* p_fa_in = g.getPortBySlot(n_fa, "in:0");
            Port* p_fa_out = g.getPortBySlot(n_fa, "out:0");
            Port* p_fb_in = g.getPortBySlot(n_fb, "in:0");
            Port* p_fb_out = g.getPortBySlot(n_fb, "out:0");
            Port* p_sh_in = g.getPortBySlot(n_sh, "in:0");
            Port* p_sw_in = g.getPortBySlot(n_sw, "in:0");

            ASSERT_NE(g.addConnection(p_mine_ore->id, p_r_ore->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_mine_heat->id, p_sh_in->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_cat_src->id, p_r_cat_in->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_r_cat_out->id, p_r_cat_in->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_r_prod->id, p_fa_in->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_r_prod->id, p_fb_in->id), static_cast<uint64_t>(-1));
            ASSERT_NE(g.addConnection(p_r_waste->id, p_sw_in->id), static_cast<uint64_t>(-1));

            const double g1 = scale;
            const double g2 = 0.73 * scale;
            const double cap_ore = cap_mult * ((g1 + g2) * 3.0 / 7.0);
            g.setPortConstraint(p_mine_ore->id, cap_ore, ConstraintMode::LIMIT);
            g.setPortConstraint(p_fa_out->id, g1, ConstraintMode::TARGET);
            g.setPortConstraint(p_fb_out->id, g2, ConstraintMode::TARGET);

            auto res = solver->solve(g);
            ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS)
                << "scale=" << scale << " cap_mult=" << cap_mult;

            const double expected_sat = std::min(1.0, cap_mult);
            EXPECT_NEAR(solver->getGoalSaturation(p_fa_out->id), expected_sat, 1e-5);
            EXPECT_NEAR(solver->getGoalSaturation(p_fb_out->id), expected_sat, 1e-5);
            // Fresh catalyst should be only 30% of reactor catalyst input (70% recycled).
            EXPECT_NEAR(p_cat_src->rate, 0.3 * p_r_cat_in->rate, std::max(1e-9, 1e-5 * p_r_cat_in->rate));
            EXPECT_NEAR(p_r_cat_out->excess_rate, 0.0, std::max(1e-9, 1e-8 * p_r_cat_out->rate));
        }
    }

    // Mixed-scale component: tiny item target (1e-3) alongside huge heat target (1e9) on the same raw source
    {
        defRecipe("mine_mixed", "Mine Mixed", 1.0, {"m_mine"}, {}, {{"ore", 1e-3}, {"heat", 1e6}});
        FactoryGraph g(testGameData);
        uint64_t n_mix = g.addNode("Mix", "mine_mixed");
        uint64_t n_sh = g.addNode("SinkH", "sink_heat");
        Port* p_ore = g.getPortBySlot(n_mix, "out:0");
        Port* p_heat = g.getPortBySlot(n_mix, "out:1");
        Port* p_sh_in = g.getPortBySlot(n_sh, "in:0");
        ASSERT_NE(g.addConnection(p_heat->id, p_sh_in->id), static_cast<uint64_t>(-1));

        g.setPortConstraint(p_ore->id, 1.0, ConstraintMode::TARGET);
        g.setPortConstraint(p_heat->id, 1e9, ConstraintMode::TARGET);

        auto res = solver->solve(g);
        ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_NEAR(p_ore->rate, 1.0, 1e-5);
        EXPECT_NEAR(p_heat->rate, 1e9, 1e3);
        EXPECT_NEAR(p_sh_in->rate, 1e9, 1e3);
        EXPECT_NEAR(p_heat->excess_rate, 0.0, 1e-3);
        EXPECT_NEAR(g.getNode(n_mix)->machine_count, 1000.0, 1e-3);
    }
}

TEST_F(FactorySolverTest, SharedTargetUpstreamSuppliesDownstreamTargetConsumer_Factory10) {
    // Reproduces Factory_10.fpp:
    //  - Electronic circuit (1 plate + 3 cable -> 1 green, t = 1s) splits to:
    //      1) Advanced circuit (2 green + 2 plastic + 4 cable -> 1 red, t = 12s) with 1.0 [AUTO -> TARGET]
    //      2) Flying robot frame (1 engine + 2 battery + 1 steel + 3 green -> 1 frame, t = 40s)
    //         -> Utility science pack (2 lds + 2 pu + 1 frame -> 3 util_sci, t = 42s)
    //         -> Research (1 auto_sci + 1 util_sci -> 1 research, t = 120s)
    //  - Automation science pack (1 copper + 1 gear -> 1 auto_sci, t = 10s) with 15.0 [AUTO -> TARGET]
    //    wired to Research.
    defResource("green_circuit", "Electronic circuit");
    defResource("red_circuit", "Advanced circuit");
    defResource("plastic", "Plastic");
    defResource("cable", "Copper cable");
    defResource("gear", "Iron gear");
    defResource("auto_sci", "Automation science pack");
    defResource("engine", "Electric engine");
    defResource("battery", "Battery");
    defResource("steel", "Steel");
    defResource("robot_frame", "Flying robot frame");
    defResource("lds", "Low density structure");
    defResource("proc_unit", "Processing unit");
    defResource("util_sci", "Utility science pack");
    defResource("research_unit", "Research");

    defMachine(testGameData, "am1", "Assembling machine 1", 1.0);
    defMachine(testGameData, "lab", "Lab", 1.0);

    defRecipe("elec_circuit", "Electronic circuit", 1.0, {"am1"},
              {{"iron_plate", 1.0}, {"cable", 3.0}}, {{"green_circuit", 1.0}});
    defRecipe("adv_circuit", "Advanced circuit", 12.0, {"am1"},
              {{"green_circuit", 2.0}, {"plastic", 2.0}, {"cable", 4.0}}, {{"red_circuit", 1.0}});
    defRecipe("auto_science", "Automation science pack", 10.0, {"am1"},
              {{"copper_ingot", 1.0}, {"gear", 1.0}}, {{"auto_sci", 1.0}});
    defRecipe("flying_frame", "Flying robot frame", 40.0, {"am1"},
              {{"engine", 1.0}, {"battery", 2.0}, {"steel", 1.0}, {"green_circuit", 3.0}}, {{"robot_frame", 1.0}});
    defRecipe("util_science", "Utility science pack", 42.0, {"am1"},
              {{"lds", 2.0}, {"proc_unit", 2.0}, {"robot_frame", 1.0}}, {{"util_sci", 3.0}});
    defRecipe("lab_research", "Research", 120.0, {"lab"},
              {{"auto_sci", 1.0}, {"util_sci", 1.0}}, {{"research_unit", 1.0}});

    FactoryGraph g(testGameData);
    uint64_t n_green = g.addNode("Green", "elec_circuit");
    uint64_t n_red = g.addNode("Red", "adv_circuit");
    uint64_t n_auto = g.addNode("AutoSci", "auto_science");
    uint64_t n_frame = g.addNode("Frame", "flying_frame");
    uint64_t n_util = g.addNode("UtilSci", "util_science");
    uint64_t n_lab = g.addNode("Lab", "lab_research");

    Port* p_green_out = g.getPortBySlot(n_green, "out:0");
    Port* p_red_green_in = g.getPortBySlot(n_red, "in:0");
    Port* p_red_out = g.getPortBySlot(n_red, "out:0");
    Port* p_auto_out = g.getPortBySlot(n_auto, "out:0");
    Port* p_frame_green_in = g.getPortBySlot(n_frame, "in:3");
    Port* p_frame_out = g.getPortBySlot(n_frame, "out:0");
    Port* p_util_frame_in = g.getPortBySlot(n_util, "in:2");
    Port* p_util_out = g.getPortBySlot(n_util, "out:0");
    Port* p_lab_auto_in = g.getPortBySlot(n_lab, "in:0");
    Port* p_lab_util_in = g.getPortBySlot(n_lab, "in:1");
    Port* p_lab_out = g.getPortBySlot(n_lab, "out:0");

    ASSERT_NE(g.addConnection(p_green_out->id, p_red_green_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_green_out->id, p_frame_green_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_frame_out->id, p_util_frame_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_util_out->id, p_lab_util_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_auto_out->id, p_lab_auto_in->id), static_cast<uint64_t>(-1));

    g.setPortConstraint(p_red_out->id, 1.0, ConstraintMode::AUTO);
    g.setPortConstraint(p_auto_out->id, 15.0, ConstraintMode::AUTO);

    // 1. Default AUTO (uncapped): Electronic circuit supplies 2 to Advanced circuit + 15 to Robot frame (17 total)
    // so Research consumes all 15 Automation science packs with 0 excess.
    auto res1 = solver->solve(g);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_red_out->rate, 1.0, 1e-6);
    EXPECT_NEAR(p_auto_out->rate, 15.0, 1e-6);
    EXPECT_DOUBLE_EQ(p_auto_out->excess_rate, 0.0);
    EXPECT_NEAR(p_green_out->rate, 17.0, 1e-6);
    EXPECT_DOUBLE_EQ(p_green_out->excess_rate, 0.0);
    EXPECT_NEAR(p_frame_out->rate, 5.0, 1e-6);
    EXPECT_NEAR(p_util_out->rate, 15.0, 1e-6);
    EXPECT_NEAR(p_lab_out->rate, 15.0, 1e-6);

    // 2. Electronic circuit capped at LIMIT 10: 2 go to Advanced circuit, remaining 8 drive Research = 8 (7 excess).
    g.setPortConstraint(p_green_out->id, 10.0, ConstraintMode::LIMIT);
    auto res2 = solver->solve(g);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_red_out->rate, 1.0, 1e-6);
    EXPECT_NEAR(p_green_out->rate, 10.0, 1e-6);
    EXPECT_NEAR(p_util_out->rate, 8.0, 1e-6);
    EXPECT_NEAR(p_lab_out->rate, 8.0, 1e-6);
    EXPECT_NEAR(p_auto_out->excess_rate, 7.0, 1e-6);

    // 3. Electronic circuit capped at LIMIT 2: all 2 go to Advanced circuit; Frame / UtilSci / Lab must be exact 0.0
    // (no ~1.3e-6 stage-lock tolerance leakage).
    g.setPortConstraint(p_green_out->id, 2.0, ConstraintMode::LIMIT);
    auto res3 = solver->solve(g);
    ASSERT_EQ(res3.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_red_out->rate, 1.0, 1e-6);
    EXPECT_NEAR(p_green_out->rate, 2.0, 1e-6);
    EXPECT_DOUBLE_EQ(p_frame_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_util_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_lab_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_frame)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_util)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_lab)->machine_count, 0.0);
    EXPECT_NEAR(p_auto_out->excess_rate, 15.0, 1e-6);
}

TEST_F(FactorySolverTest, TargetServingIntermediateDoesNotCompressWaste_SharedCircuitBoard) {
    // Extends Scenario 11 (Factory_1): Electrode Circuit Board (4 Rubber + 8 Coke -> 1 CB) feeds BOTH:
    //  - Computer (1 CB -> 1 Computer, TARGET = 1.0), which puts Electrode Circuit Board inside T_K, AND
    //  - Electric Motor (1 CB + 4 Rotor -> 4 Motor), fed by Rotor = 6.0 (TARGET = 6.0 -> needs 1.5 CB = 6 Rubber).
    // Rubber Refinery produces 50 Rubber (30 consumed by Recycled Plastic -> 20 left).
    // Expected: Computer = 1.0 (4 Rubber), Motor = 6.0 (6 Rubber, 0 Rotor excess), CB = 2.5 (0 CB excess),
    // and the remaining 10 Rubber stays on Rubber.out as excess instead of 4:1 compressing into 2.5 excess CB.
    defResource("oil", "Crude Oil");
    defResource("fuel", "Fuel");
    defResource("rubber", "Rubber");
    defResource("plastic", "Plastic");
    defResource("coke", "Coke");
    defResource("circuit_board", "Circuit Board");
    defResource("computer", "Computer");
    defResource("rotor", "Rotor");
    defResource("motor", "Electric Motor");

    defRecipe("extract_oil", "Extract Oil", 1.0, {"miner"}, {}, {{"oil", 50.0}});
    defRecipe("ref_rubber", "Rubber Refinery", 1.0, {"assembler"}, {{"oil", 50.0}}, {{"fuel", 50.0}, {"rubber", 50.0}});
    defRecipe("recycled_plastic", "Recycled Plastic", 1.0, {"assembler"}, {{"rubber", 30.0}}, {{"plastic", 60.0}});
    defRecipe("ref_coke", "Coke Refinery", 1.0, {"miner"}, {}, {{"coke", 120.0}});
    defRecipe("make_cb", "Electrode Circuit Board", 1.0, {"assembler"}, {{"rubber", 4.0}, {"coke", 8.0}}, {{"circuit_board", 1.0}});
    defRecipe("make_computer", "Make Computer", 1.0, {"assembler"}, {{"circuit_board", 1.0}}, {{"computer", 1.0}});
    defRecipe("make_rotor", "Make Rotor", 1.0, {"constructor"}, {{"iron_ingot", 6.0}}, {{"rotor", 6.0}});
    defRecipe("make_motor", "Electric Motor", 1.0, {"assembler"}, {{"circuit_board", 1.0}, {"rotor", 4.0}}, {{"motor", 4.0}});

    FactoryGraph g(testGameData);
    uint64_t n_oil = g.addNode("Oil", "extract_oil");
    uint64_t n_rub = g.addNode("RubRef", "ref_rubber");
    uint64_t n_plas = g.addNode("RecPlas", "recycled_plastic");
    uint64_t n_coke = g.addNode("Coke", "ref_coke");
    uint64_t n_cb = g.addNode("CB", "make_cb");
    uint64_t n_comp = g.addNode("Comp", "make_computer");
    uint64_t n_rotor = g.addNode("Rotor", "make_rotor");
    uint64_t n_motor = g.addNode("Motor", "make_motor");

    Port* p_rub_fuel = g.getPortBySlot(n_rub, "out:0");
    Port* p_rub_out = g.getPortBySlot(n_rub, "out:1");
    Port* p_plas_out = g.getPortBySlot(n_plas, "out:0");
    Port* p_coke_out = g.getPortBySlot(n_coke, "out:0");
    Port* p_cb_out = g.getPortBySlot(n_cb, "out:0");
    Port* p_comp_out = g.getPortBySlot(n_comp, "out:0");
    Port* p_rotor_out = g.getPortBySlot(n_rotor, "out:0");
    Port* p_motor_out = g.getPortBySlot(n_motor, "out:0");

    ASSERT_NE(g.addConnection(g.getPortBySlot(n_oil, "out:0")->id, g.getPortBySlot(n_rub, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_rub_out->id, g.getPortBySlot(n_plas, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_rub_out->id, g.getPortBySlot(n_cb, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_coke_out->id, g.getPortBySlot(n_cb, "in:1")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_cb_out->id, g.getPortBySlot(n_comp, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_cb_out->id, g.getPortBySlot(n_motor, "in:0")->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_rotor_out->id, g.getPortBySlot(n_motor, "in:1")->id), static_cast<uint64_t>(-1));

    g.setPortConstraint(p_rub_fuel->id, 50.0, ConstraintMode::AUTO);
    g.setPortConstraint(p_plas_out->id, 60.0, ConstraintMode::AUTO);
    g.setPortConstraint(p_coke_out->id, 120.0, ConstraintMode::AUTO);
    g.setPortConstraint(p_comp_out->id, 1.0, ConstraintMode::AUTO);
    g.setPortConstraint(p_rotor_out->id, 6.0, ConstraintMode::AUTO);

    auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(p_comp_out->rate, 1.0, 1e-6);
    EXPECT_NEAR(p_motor_out->rate, 6.0, 1e-6);
    EXPECT_DOUBLE_EQ(p_rotor_out->excess_rate, 0.0);
    EXPECT_NEAR(p_cb_out->rate, 2.5, 1e-6);
    EXPECT_DOUBLE_EQ(p_cb_out->excess_rate, 0.0);
    EXPECT_NEAR(p_rub_out->rate, 50.0, 1e-6);
    EXPECT_NEAR(p_rub_out->excess_rate, 10.0, 1e-6);
}

TEST_F(FactorySolverTest, StageLockReducedCostZeroFixing_NoPhantomSplitterLeakageIntoIdleBranches) {
    // Component has both a large Stage 2b T_K machine sum (500 machines) and a large Stage 3a residual machine sum
    // (200 machines on a byproduct converter), alongside a splitter on Electronic circuit feeding Advanced circuit
    // (2.0/s) and an unconstrained, undemanded idle branch (IdleConsumer).
    // Stage 4 (splitter balancing) must NOT exploit Stage 2b/3a lockTolerance to leak ~1e-6 flow into IdleConsumer.
    defResource("byprod", "Byproduct");
    defResource("treated", "Treated");
    defRecipe("heavy_target", "Heavy Target", 10.0, {"assembler"},
              {{"iron_plate", 1.0}}, {{"wire", 1.0}, {"byprod", 1.0}});
    defRecipe("treat_byprod", "Treat Byproduct", 4.0, {"constructor"},
              {{"byprod", 1.0}}, {{"treated", 1.0}});
    defRecipe("idle_consumer", "Idle Consumer", 20.0, {"assembler"},
              {{"iron_ingot", 1.0}}, {{"screw", 1.0}});

    FactoryGraph g(testGameData);
    uint64_t n_smelt = g.addNode("Smelt", "smelt_ingot");
    uint64_t n_plates = g.addNode("Plates", "make_plates");
    uint64_t n_idle = g.addNode("Idle", "idle_consumer");
    uint64_t n_heavy = g.addNode("Heavy", "heavy_target");
    uint64_t n_treat = g.addNode("Treat", "treat_byprod");

    Port* p_smelt_out = g.getPortBySlot(n_smelt, "out:0");
    Port* p_plates_in = g.getPortBySlot(n_plates, "in:0");
    Port* p_plates_out = g.getPortBySlot(n_plates, "out:0");
    Port* p_idle_in = g.getPortBySlot(n_idle, "in:0");
    Port* p_idle_out = g.getPortBySlot(n_idle, "out:0");
    Port* p_heavy_in = g.getPortBySlot(n_heavy, "in:0");
    Port* p_heavy_out = g.getPortBySlot(n_heavy, "out:0");
    Port* p_heavy_byprod = g.getPortBySlot(n_heavy, "out:1");
    Port* p_treat_in = g.getPortBySlot(n_treat, "in:0");

    ASSERT_NE(g.addConnection(p_smelt_out->id, p_plates_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_smelt_out->id, p_idle_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_plates_out->id, p_heavy_in->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(p_heavy_byprod->id, p_treat_in->id), static_cast<uint64_t>(-1));

    g.setPortConstraint(p_heavy_out->id, 50.0, ConstraintMode::TARGET); // 500 machines in T_K, 200 machines in 3a

    auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(p_heavy_out->rate, 50.0, 1e-5);
    EXPECT_NEAR(p_treat_in->rate, 50.0, 1e-5);
    EXPECT_DOUBLE_EQ(p_idle_in->rate, 0.0);
    EXPECT_DOUBLE_EQ(p_idle_out->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(n_idle)->machine_count, 0.0);
}

// ============================================================================
// Task 6.5 (ADD-5): LP Machine-Count Constraints & Node Mute
// ============================================================================

TEST_F(FactorySolverTest, MachineConstraint_AutoResolution_IntermediateAndDownstreamTargets) {
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmelt = addNode("smelt_ingot");
    uint64_t nPlate = addNode("make_plates");

    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmelt, "iron_ore", true));
    addConnection(getPort(nSmelt, "iron_ingot", false), getPort(nPlate, "iron_ingot", true));

    // A. Standalone intermediate AUTO machine constraint resolves to TARGET.
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSmelt, 4.0, ConstraintMode::AUTO));
    auto resA = solver->solve(*graph);
    ASSERT_EQ(resA.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmelt), ConstraintMode::TARGET);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 4.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 4.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 4.0, 1e-6);
    EXPECT_NEAR(solver->getNodeGoalSaturation(nSmelt), 1.0, 1e-6);
    EXPECT_FALSE(solver->isNodeGoalBottlenecked(nSmelt));

    // B. Adding a downstream port TARGET turns upstream intermediate AUTO into LIMIT (cap).
    Port* pPlateOut = getPort(nPlate, "iron_plate", false);
    ASSERT_TRUE(graph->setPortConstraint(pPlateOut->id, 200.0, ConstraintMode::AUTO)); // needs 10 smelters
    auto resB = solver->solve(*graph);
    ASSERT_EQ(resB.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmelt), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(pPlateOut->id), ConstraintMode::TARGET);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 4.0, 1e-6);
    EXPECT_NEAR(pPlateOut->rate, 80.0, 1e-6);
    EXPECT_TRUE(solver->isGoalBottlenecked(pPlateOut->id));
    EXPECT_NEAR(solver->getGoalSaturation(pPlateOut->id), 0.4, 1e-6);
    EXPECT_FALSE(solver->isNodeGoalBottlenecked(nSmelt));

    // C. Replacing downstream port target with downstream AUTO machine constraint:
    //    downstream resolves to TARGET, upstream intermediate AUTO resolves to LIMIT.
    ASSERT_TRUE(graph->setPortConstraint(pPlateOut->id, -1.0, ConstraintMode::AUTO));
    ASSERT_TRUE(graph->setNodeMachineConstraint(nPlate, 10.0, ConstraintMode::AUTO));
    auto resC = solver->solve(*graph);
    ASSERT_EQ(resC.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nPlate), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmelt), ConstraintMode::LIMIT);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 4.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 4.0, 1e-6);
    EXPECT_TRUE(solver->isNodeGoalBottlenecked(nPlate));
    EXPECT_NEAR(solver->getNodeGoalSaturation(nPlate), 0.4, 1e-6);
}

TEST_F(FactorySolverTest, MachineConstraint_AutoResolution_ParallelIntermediatesBothTarget) {
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmeltA = addNode("smelt_ingot");
    uint64_t nSmeltB = addNode("smelt_ingot");
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltA, "iron_ore", true));
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltB, "iron_ore", true));

    ASSERT_TRUE(graph->setNodeMachineConstraint(nSmeltA, 3.0, ConstraintMode::AUTO));
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSmeltB, 5.0, ConstraintMode::AUTO));

    auto res = solver->solve(*graph);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmeltA), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmeltB), ConstraintMode::TARGET);
    EXPECT_NEAR(graph->getNode(nSmeltA)->machine_count, 3.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nSmeltB)->machine_count, 5.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 8.0, 1e-6);
}

TEST_F(FactorySolverTest, MachineConstraint_AutoResolution_RawSourceDemandSupplyAndAuxDemotion) {
    // 1. Supply-driven: raw source AUTO resolves to PUSH and drives downstream sink.
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmelt = addNode("smelt_ingot");
    uint64_t nSink = addNode("sink_ingot");
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmelt, "iron_ore", true));
    addConnection(getPort(nSmelt, "iron_ingot", false), getPort(nSink, "iron_ingot", true));

    ASSERT_TRUE(graph->setNodeMachineConstraint(nMine, 2.0, ConstraintMode::AUTO));
    auto resSupply = solver->solve(*graph);
    ASSERT_EQ(resSupply.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nMine), ConstraintMode::PUSH);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 2.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 2.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nSink)->machine_count, 60.0, 1e-6);

    // 2. Demand-driven: adding a TARGET demotes raw source AUTO to LIMIT.
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSink, 30.0, ConstraintMode::TARGET));
    auto resDemand = solver->solve(*graph);
    ASSERT_EQ(resDemand.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nMine), ConstraintMode::LIMIT);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 1.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nSink)->machine_count, 30.0, 1e-6);

    // 3. Auxiliary sink-supplier demotion: a 2-input sink fed by an explicit PUSH source and an AUTO raw source.
    defRecipe(testGameData, "mine_copper", "Mine Copper", {"miner"}, {}, {{"copper_ore", 10.0}}, 1.0);
    defRecipe(testGameData, "dual_sink", "Dual Sink", {"sink"}, {{"iron_ore", 30.0}, {"copper_ore", 10.0}}, {}, 1.0);

    FactoryGraph g2(testGameData);
    uint64_t sIron = g2.addNode("Iron", "mine_ore");
    uint64_t sCopper = g2.addNode("Copper", "mine_copper");
    uint64_t sDual = g2.addNode("Dual", "dual_sink");
    g2.addConnection(g2.getPortBySlot(sIron, "out:0")->id, g2.getPortBySlot(sDual, "in:0")->id);
    g2.addConnection(g2.getPortBySlot(sCopper, "out:0")->id, g2.getPortBySlot(sDual, "in:1")->id);

    ASSERT_TRUE(g2.setNodeMachineConstraint(sIron, 1.0, ConstraintMode::PUSH));
    ASSERT_TRUE(g2.setNodeMachineConstraint(sCopper, 10.0, ConstraintMode::AUTO));

    auto resAux = solver->solve(g2);
    ASSERT_EQ(resAux.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(sIron), ConstraintMode::PUSH);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(sCopper), ConstraintMode::LIMIT);
    EXPECT_NEAR(g2.getNode(sIron)->machine_count, 1.0, 1e-6);
    EXPECT_NEAR(g2.getNode(sCopper)->machine_count, 1.0, 1e-6);
    EXPECT_DOUBLE_EQ(g2.getPortBySlot(sCopper, "out:0")->excess_rate, 0.0);
}

TEST_F(FactorySolverTest, MachineConstraint_AutoResolution_SinkNode) {
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmelt = addNode("smelt_ingot");
    uint64_t nSink = addNode("sink_ingot");
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmelt, "iron_ore", true));
    addConnection(getPort(nSmelt, "iron_ingot", false), getPort(nSink, "iron_ingot", true));

    // Standalone sink AUTO resolves to TARGET.
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSink, 30.0, ConstraintMode::AUTO));
    auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSink), ConstraintMode::TARGET);
    EXPECT_NEAR(graph->getNode(nSink)->machine_count, 30.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 1.0, 1e-6);

    // With explicit upstream PUSH, sink AUTO resolves to LIMIT.
    ASSERT_TRUE(graph->setNodeMachineConstraint(nMine, 0.5, ConstraintMode::PUSH));
    auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSink), ConstraintMode::LIMIT);
    EXPECT_NEAR(graph->getNode(nSink)->machine_count, 15.0, 1e-6);
    EXPECT_FALSE(solver->isNodeGoalBottlenecked(nSink));
}

TEST_F(FactorySolverTest, MachineConstraint_ExplicitModes_LimitTargetPushZeroAndUnratedPushIgnored) {
    defResource(testGameData, "oil", "Oil");
    defResource(testGameData, "fuel", "Fuel");
    defResource(testGameData, "rubber", "Rubber");
    defRecipe(testGameData, "split_oil", "Split Oil", {"assembler"},
              {}, {{"fuel", 10.0}, {"rubber", 20.0}}, 1.0);
    defRecipe(testGameData, "burn_fuel", "Burn Fuel", {"sink"}, {{"fuel", 10.0}}, {}, 1.0);
    defRecipe(testGameData, "use_rubber", "Use Rubber", {"sink"}, {{"rubber", 20.0}}, {}, 1.0);

    FactoryGraph g(testGameData);
    uint64_t nSplit = g.addNode("Split", "split_oil");
    uint64_t nBurn = g.addNode("Burn", "burn_fuel");
    uint64_t nUse = g.addNode("Use", "use_rubber");
    uint64_t c1 = g.addConnection(g.getPortBySlot(nSplit, "out:0")->id, g.getPortBySlot(nBurn, "in:0")->id);
    uint64_t c2 = g.addConnection(g.getPortBySlot(nSplit, "out:1")->id, g.getPortBySlot(nUse, "in:0")->id);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    ASSERT_NE(c2, static_cast<uint64_t>(-1));

    // 1. Explicit LIMIT standalone never pulls.
    ASSERT_TRUE(g.setNodeMachineConstraint(nSplit, 3.0, ConstraintMode::LIMIT));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getNode(nSplit)->machine_count, 0.0);

    // 2. Explicit PUSH on multi-output node seeds Z_K on ALL active outputs.
    ASSERT_TRUE(g.setNodeMachineConstraint(nSplit, 3.0, ConstraintMode::PUSH));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSplit), ConstraintMode::PUSH);
    EXPECT_NEAR(g.getNode(nSplit)->machine_count, 3.0, 1e-6);
    EXPECT_NEAR(g.getNode(nBurn)->machine_count, 3.0, 1e-6);
    EXPECT_NEAR(g.getNode(nUse)->machine_count, 3.0, 1e-6);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nSplit, "out:0")->excess_rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nSplit, "out:1")->excess_rate, 0.0);

    // 3. Unrated node PUSH (machine_constraint < 0) is ignored cleanly.
    ASSERT_TRUE(g.setNodeMachineConstraint(nSplit, -1.0, ConstraintMode::PUSH));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getNode(nSplit)->machine_count, 0.0);

    // 4. Zero machine constraint enforces M_n == 0 without muting wires.
    ASSERT_TRUE(g.setNodeMachineConstraint(nBurn, 2.0, ConstraintMode::TARGET));
    ASSERT_TRUE(g.setNodeMachineConstraint(nSplit, 0.0, ConstraintMode::AUTO));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSplit), ConstraintMode::LIMIT);
    EXPECT_DOUBLE_EQ(g.getNode(nSplit)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nBurn)->machine_count, 0.0);
    EXPECT_EQ(g.getConnection(c1)->state, WireState::OK);
    EXPECT_EQ(g.getConnection(c2)->state, WireState::OK);
}

TEST_F(FactorySolverTest, MachineConstraint_RateScalingConditioning) {
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmelt = addNode("smelt_ingot");
    uint64_t nPlate = addNode("make_plates");
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmelt, "iron_ore", true));
    addConnection(getPort(nSmelt, "iron_ingot", false), getPort(nPlate, "iron_ingot", true));

    // Tiny machine count (only constraint in component -> exercises sigma_K inclusion of g_n^ref)
    ASSERT_TRUE(graph->setNodeMachineConstraint(nPlate, 1e-5, ConstraintMode::TARGET));
    ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 1e-5, 1e-10);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 1e-5, 1e-10);

    // Huge machine count (only constraint in component)
    ASSERT_TRUE(graph->setNodeMachineConstraint(nPlate, 1e7, ConstraintMode::TARGET));
    ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 1e7, 1.0);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 1e7, 1.0);
}

TEST_F(FactorySolverTest, MachineConstraint_Rule3NoOverflowExcessShedding) {
    defResource(testGameData, "oil", "Oil");
    defResource(testGameData, "fuel", "Fuel");
    defResource(testGameData, "rubber", "Rubber");
    defRecipe(testGameData, "extract_oil", "Extract Oil", {"miner"}, {}, {{"oil", 50.0}}, 1.0);
    defRecipe(testGameData, "refine_oil", "Refine Oil", {"assembler"},
              {{"oil", 50.0}}, {{"fuel", 50.0}, {"rubber", 50.0}}, 1.0);
    defRecipe(testGameData, "burn_fuel", "Burn Fuel", {"sink"}, {{"fuel", 50.0}}, {}, 1.0);
    defRecipe(testGameData, "use_rubber", "Use Rubber", {"sink"}, {{"rubber", 50.0}}, {}, 1.0);

    FactoryGraph g(testGameData);
    uint64_t nOil = g.addNode("Oil", "extract_oil");
    uint64_t nRef = g.addNode("Ref", "refine_oil");
    uint64_t nBurn = g.addNode("Burn", "burn_fuel");
    uint64_t nUse = g.addNode("Use", "use_rubber");
    g.addConnection(g.getPortBySlot(nOil, "out:0")->id, g.getPortBySlot(nRef, "in:0")->id);
    g.addConnection(g.getPortBySlot(nRef, "out:0")->id, g.getPortBySlot(nBurn, "in:0")->id);
    g.addConnection(g.getPortBySlot(nRef, "out:1")->id, g.getPortBySlot(nUse, "in:0")->id);

    // Target 2 refineries (100 fuel/s + 100 rubber/s), but cap fuel burner to 40 fuel/s.
    // Rule 3 must allow shedding 60 fuel/s excess rather than stalling nRef at 0.8 machines.
    ASSERT_TRUE(g.setNodeMachineConstraint(nRef, 2.0, ConstraintMode::TARGET));
    ASSERT_TRUE(g.setPortConstraint(g.getPortBySlot(nBurn, "in:0")->id, 40.0, ConstraintMode::LIMIT));

    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(g.getNode(nRef)->machine_count, 2.0, 1e-6);
    EXPECT_NEAR(g.getPortBySlot(nBurn, "in:0")->rate, 40.0, 1e-6);
    EXPECT_NEAR(g.getPortBySlot(nRef, "out:0")->excess_rate, 60.0, 1e-6);
    EXPECT_NEAR(g.getPortBySlot(nUse, "in:0")->rate, 100.0, 1e-6);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nRef, "out:1")->excess_rate, 0.0);
}

TEST_F(FactorySolverTest, MachineConstraint_WaterFillingMixedPortAndSameNodeGoals) {
    // 1. Fair water-filling between a node machine TARGET and a port TARGET competing for a capped miner.
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmeltA = addNode("smelt_ingot");
    uint64_t nSmeltB = addNode("smelt_ingot");
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltA, "iron_ore", true));
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltB, "iron_ore", true));

    ASSERT_TRUE(graph->setNodeMachineConstraint(nMine, 1.0, ConstraintMode::LIMIT)); // 30 ore/s total
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSmeltA, 2.0, ConstraintMode::TARGET)); // wants 60 ore/s
    Port* pSmeltBOut = getPort(nSmeltB, "iron_ingot", false);
    ASSERT_TRUE(graph->setPortConstraint(pSmeltBOut->id, 60.0, ConstraintMode::TARGET)); // wants 60 ore/s

    ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(graph->getNode(nSmeltA)->machine_count, 0.5, 1e-6);
    EXPECT_NEAR(graph->getNode(nSmeltB)->machine_count, 0.5, 1e-6);
    EXPECT_NEAR(solver->getNodeGoalSaturation(nSmeltA), 0.25, 1e-6);
    EXPECT_TRUE(solver->isNodeGoalBottlenecked(nSmeltA));
    EXPECT_NEAR(solver->getGoalSaturation(pSmeltBOut->id), 0.25, 1e-6);
    EXPECT_TRUE(solver->isGoalBottlenecked(pSmeltBOut->id));

    // 2. Both a port TARGET AND a node machine TARGET on the SAME node sharing ref_port (no key collision).
    FactoryGraph gSame(testGameData);
    uint64_t nSolo = gSame.addNode("Smelt", "smelt_ingot");
    Port* pSoloOut = gSame.getPortBySlot(nSolo, "out:0");
    // Port target = 60 ingot/s (2 machines), node machine target = 4 machines -> stricter cap = 2 machines!
    ASSERT_TRUE(gSame.setPortConstraint(pSoloOut->id, 60.0, ConstraintMode::TARGET));
    ASSERT_TRUE(gSame.setNodeMachineConstraint(nSolo, 4.0, ConstraintMode::TARGET));
    ASSERT_EQ(solver->solve(gSame).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(gSame.getNode(nSolo)->machine_count, 2.0, 1e-6);
    EXPECT_NEAR(solver->getGoalSaturation(pSoloOut->id), 1.0, 1e-6);
    EXPECT_FALSE(solver->isGoalBottlenecked(pSoloOut->id));
    EXPECT_NEAR(solver->getNodeGoalSaturation(nSolo), 0.5, 1e-6);
    EXPECT_TRUE(solver->isNodeGoalBottlenecked(nSolo));
}

TEST_F(FactorySolverTest, MutedNode_ExactDeleteEquivalenceInvariant) {
    // Build a v4 package with a power metric so totals & node metrics are also checked.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "mute_inv_test", "name": "Mute Invariant Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_ingot", "name": "Iron Ingot" },
        { "id": "iron_plate", "name": "Iron Plate" },
        { "id": "screw", "name": "Screw" },
        { "id": "reinforced", "name": "Reinforced Plate" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": {
          "metrics": { "power": { "value": "node.machines * 10.0" } }
        }
      },
      "machines": [
        { "id": "miner", "name": "Miner", "profile": "powered" },
        { "id": "smelter", "name": "Smelter", "profile": "powered" },
        { "id": "constructor", "name": "Constructor", "profile": "powered" },
        { "id": "assembler", "name": "Assembler", "profile": "powered" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["iron_ore", 30.0]] },
        { "id": "smelt_ingot", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["iron_ore", 30.0]], "out": [["iron_ingot", 30.0]] },
        { "id": "make_plates", "name": "Plates", "time": 1.0, "machines": ["constructor"],
          "in": [["iron_ingot", 30.0]], "out": [["iron_plate", 20.0]] },
        { "id": "make_screws", "name": "Screws", "time": 1.0, "machines": ["constructor"],
          "in": [["iron_ingot", 10.0]], "out": [["screw", 40.0]] },
        { "id": "make_reinf", "name": "Reinf", "time": 1.0, "machines": ["assembler"],
          "in": [["iron_plate", 30.0], ["screw", 60.0]], "out": [["reinforced", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    auto buildScenario = [&]() {
        auto g = std::make_unique<FactoryGraph>(pkg);
        const uint64_t nMineA = g->addNode("MineA", "mine_ore");
        const uint64_t nMineB = g->addNode("MineB", "mine_ore");
        const uint64_t nSmeltA = g->addNode("SmeltA", "smelt_ingot");
        const uint64_t nSmeltB = g->addNode("SmeltB", "smelt_ingot");
        const uint64_t nPlates = g->addNode("Plates", "make_plates");
        const uint64_t nScrews = g->addNode("Screws", "make_screws");
        const uint64_t nReinf = g->addNode("Reinf", "make_reinf");

        g->addConnection(g->getPortBySlot(nMineA, "out:0")->id, g->getPortBySlot(nSmeltA, "in:0")->id);
        g->addConnection(g->getPortBySlot(nMineB, "out:0")->id, g->getPortBySlot(nSmeltB, "in:0")->id);
        g->addConnection(g->getPortBySlot(nSmeltA, "out:0")->id, g->getPortBySlot(nPlates, "in:0")->id);
        g->addConnection(g->getPortBySlot(nSmeltB, "out:0")->id, g->getPortBySlot(nPlates, "in:0")->id);
        g->addConnection(g->getPortBySlot(nSmeltB, "out:0")->id, g->getPortBySlot(nScrews, "in:0")->id);
        g->addConnection(g->getPortBySlot(nPlates, "out:0")->id, g->getPortBySlot(nReinf, "in:0")->id);
        g->addConnection(g->getPortBySlot(nScrews, "out:0")->id, g->getPortBySlot(nReinf, "in:1")->id);

        g->setNodeMachineConstraint(nSmeltA, 1.0, ConstraintMode::LIMIT);
        g->setPortConstraint(g->getPortBySlot(nReinf, "out:0")->id, 10.0, ConstraintMode::TARGET);
        return std::tuple{std::move(g), std::vector<uint64_t>{nMineA, nMineB, nSmeltA, nSmeltB, nPlates, nScrews, nReinf}};
    };

    auto [gMuted, idsMuted] = buildScenario();
    auto [gDeleted, idsDeleted] = buildScenario();
    const uint64_t targetIdx = 2; // nSmeltA (has both incoming and outgoing wires + machine constraint)
    const uint64_t mutedNodeId = idsMuted[targetIdx];
    const uint64_t deletedNodeId = idsDeleted[targetIdx];

    // Baseline solve before muting
    FactorySolver baselineSolver;
    ASSERT_EQ(baselineSolver.solve(*gMuted).status, FactorySolver::SolverResultStatus::SUCCESS);
    const double baselinePower = baselineSolver.getTotals()[0].value;
    const double baselineSmeltAMachines = gMuted->getNode(mutedNodeId)->machine_count;
    ASSERT_GT(baselineSmeltAMachines, 0.0);

    // Mute node in gMuted; delete node in gDeleted
    ASSERT_TRUE(gMuted->setNodeMuted(mutedNodeId, true));
    ASSERT_TRUE(gDeleted->removeNode(deletedNodeId));

    FactorySolver mutedSolver;
    FactorySolver deletedSolver;
    ASSERT_EQ(mutedSolver.solve(*gMuted).status, FactorySolver::SolverResultStatus::SUCCESS);
    ASSERT_EQ(deletedSolver.solve(*gDeleted).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Muted node itself is zeroed and incident wires are INACTIVE with zero flow
    const Node* mutedNode = gMuted->getNode(mutedNodeId);
    ASSERT_NE(mutedNode, nullptr);
    EXPECT_DOUBLE_EQ(mutedNode->machine_count, 0.0);
    for (uint64_t pid : mutedNode->input_ports) {
        EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->rate, 0.0);
        for (const Connection* c : gMuted->getConnectionsForPort(pid)) {
            EXPECT_EQ(c->state, WireState::INACTIVE);
            EXPECT_DOUBLE_EQ(c->rate, 0.0);
        }
    }
    for (uint64_t pid : mutedNode->output_ports) {
        EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->rate, 0.0);
        EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->excess_rate, 0.0);
        for (const Connection* c : gMuted->getConnectionsForPort(pid)) {
            EXPECT_EQ(c->state, WireState::INACTIVE);
            EXPECT_DOUBLE_EQ(c->rate, 0.0);
        }
    }

    // Surviving nodes, ports, and totals MUST match the deleted-node graph identically!
    for (size_t i = 0; i < idsMuted.size(); ++i) {
        if (i == targetIdx) continue;
        const Node* nm = gMuted->getNode(idsMuted[i]);
        const Node* nd = gDeleted->getNode(idsDeleted[i]);
        ASSERT_NE(nm, nullptr);
        ASSERT_NE(nd, nullptr);
        EXPECT_NEAR(nm->machine_count, nd->machine_count, 1e-9) << "node=" << nm->name;
        ASSERT_EQ(nm->input_ports.size(), nd->input_ports.size());
        for (size_t pi = 0; pi < nm->input_ports.size(); ++pi) {
            EXPECT_NEAR(gMuted->getPort(nm->input_ports[pi])->rate,
                        gDeleted->getPort(nd->input_ports[pi])->rate, 1e-9);
        }
        ASSERT_EQ(nm->output_ports.size(), nd->output_ports.size());
        for (size_t pi = 0; pi < nm->output_ports.size(); ++pi) {
            EXPECT_NEAR(gMuted->getPort(nm->output_ports[pi])->rate,
                        gDeleted->getPort(nd->output_ports[pi])->rate, 1e-9);
            EXPECT_NEAR(gMuted->getPort(nm->output_ports[pi])->excess_rate,
                        gDeleted->getPort(nd->output_ports[pi])->excess_rate, 1e-9);
        }
    }
    ASSERT_EQ(mutedSolver.getTotals().size(), deletedSolver.getTotals().size());
    for (size_t ti = 0; ti < mutedSolver.getTotals().size(); ++ti) {
        EXPECT_NEAR(mutedSolver.getTotals()[ti].value, deletedSolver.getTotals()[ti].value, 1e-9);
        EXPECT_EQ(mutedSolver.getTotals()[ti].contributing_nodes,
                  deletedSolver.getTotals()[ti].contributing_nodes);
    }

    // Unmuting restores exact baseline solution and preserves all wires/constraints!
    ASSERT_TRUE(gMuted->setNodeMuted(mutedNodeId, false));
    ASSERT_EQ(mutedSolver.solve(*gMuted).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(gMuted->getNode(mutedNodeId)->machine_count, baselineSmeltAMachines, 1e-9);
    EXPECT_NEAR(mutedSolver.getTotals()[0].value, baselinePower, 1e-9);
    EXPECT_DOUBLE_EQ(gMuted->getNode(mutedNodeId)->machine_constraint, 1.0);
    EXPECT_EQ(gMuted->getConnections().size(), 7u);
}

// ============================================================================
// Task 6.9 (ADD-10 + Bottleneck Attribution + Step 1c Refinement)
// ============================================================================

TEST_F(FactorySolverTest, VirtualTerminals_ResourceSinkSideExportAutoTarget) {
    // Polyethylene + side Ethylene Export (ADD-10 motivating example):
    // Upstream produces Ethylene (100/s per machine); downstream makes PE (100 Ethylene -> 100 PE);
    // a side ResourceSink taps Ethylene with AUTO=50 while PE targets AUTO=100.
    defResource(testGameData, "ethylene", "Ethylene");
    defResource(testGameData, "polyethylene", "Polyethylene");
    defRecipe(testGameData, "make_ethylene", "Make Ethylene", {"assembler"},
              {}, {{"ethylene", 100.0}}, 1.0);
    defRecipe(testGameData, "make_pe", "Make PE", {"assembler"},
              {{"ethylene", 100.0}}, {{"polyethylene", 100.0}}, 1.0);

    FactoryGraph g(testGameData);
    uint64_t nEth = g.addNode("Make Ethylene", "make_ethylene");
    uint64_t nPe = g.addNode("Make PE", "make_pe");
    uint64_t nExport = g.addVirtualNode(NodeKind::ResourceSink, "ethylene", "Ethylene Export");
    ASSERT_NE(nExport, static_cast<uint64_t>(-1));

    Port* pEthOut = g.getPortBySlot(nEth, "out:0");
    Port* pPeIn = g.getPortBySlot(nPe, "in:0");
    Port* pPeOut = g.getPortBySlot(nPe, "out:0");
    Port* pExpIn = g.getPortBySlot(nExport, "in:0");
    ASSERT_NE(pEthOut, nullptr);
    ASSERT_NE(pPeIn, nullptr);
    ASSERT_NE(pPeOut, nullptr);
    ASSERT_NE(pExpIn, nullptr);

    ASSERT_NE(g.addConnection(pEthOut->id, pPeIn->id), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pEthOut->id, pExpIn->id), static_cast<uint64_t>(-1));

    ASSERT_TRUE(g.setPortConstraint(pPeOut->id, 100.0, ConstraintMode::AUTO));
    ASSERT_TRUE(g.setPortConstraint(pExpIn->id, 50.0, ConstraintMode::AUTO));

    auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_EQ(solver->getResolvedConstraintMode(pPeOut->id), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedConstraintMode(pExpIn->id), ConstraintMode::TARGET);
    EXPECT_NEAR(pPeOut->rate, 100.0, 1e-6);
    EXPECT_NEAR(pExpIn->rate, 50.0, 1e-6);
    EXPECT_NEAR(pEthOut->rate, 150.0, 1e-6);
    EXPECT_NEAR(pEthOut->excess_rate, 0.0, 1e-6);
    EXPECT_NEAR(g.getNode(nEth)->machine_count, 1.5, 1e-6);
    EXPECT_NEAR(g.getNode(nPe)->machine_count, 1.0, 1e-6);
    EXPECT_DOUBLE_EQ(g.getNode(nExport)->machine_count, 0.0);
    EXPECT_FALSE(solver->isGoalBottlenecked(pPeOut->id));
    EXPECT_FALSE(solver->isGoalBottlenecked(pExpIn->id));
}

TEST_F(FactorySolverTest, VirtualTerminals_ResourceSourceAutoCapPushAndZeroWeightPreference) {
    // 1. Demand-driven preference: ResourceSource (w_n = 0) supplies up to its AUTO cap
    //    before real Mine Ore machines run.
    uint64_t nImport = graph->addVirtualNode(NodeKind::ResourceSource, "iron_ore", "Ore Import");
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmelt = addNode("smelt_ingot");
    ASSERT_NE(nImport, static_cast<uint64_t>(-1));

    Port* pImpOut = graph->getPortBySlot(nImport, "out:0");
    Port* pMineOut = getPort(nMine, "iron_ore", false);
    Port* pSmeltIn = getPort(nSmelt, "iron_ore", true);
    Port* pSmeltOut = getPort(nSmelt, "iron_ingot", false);
    addConnection(pImpOut, pSmeltIn);
    addConnection(pMineOut, pSmeltIn);

    ASSERT_TRUE(graph->setPortConstraint(pImpOut->id, 30.0, ConstraintMode::AUTO));
    ASSERT_TRUE(graph->setPortConstraint(pSmeltOut->id, 90.0, ConstraintMode::AUTO));

    auto resDemand = solver->solve(*graph);
    ASSERT_EQ(resDemand.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pImpOut->id), ConstraintMode::LIMIT);
    EXPECT_EQ(solver->getResolvedConstraintMode(pSmeltOut->id), ConstraintMode::TARGET);
    EXPECT_NEAR(pImpOut->rate, 30.0, 1e-6);
    EXPECT_NEAR(pMineOut->rate, 60.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 2.0, 1e-6);
    EXPECT_DOUBLE_EQ(graph->getNode(nImport)->machine_count, 0.0);
    EXPECT_EQ(solver->getNodeMetrics(nImport), nullptr);

    // 2. Supply-driven: standalone ResourceSource with AUTO constraint resolves to PUSH
    //    and drives downstream chain.
    FactoryGraph gSupply(testGameData);
    uint64_t sImp = gSupply.addVirtualNode(NodeKind::ResourceSource, "iron_ore");
    uint64_t sSmelt = gSupply.addNode("Smelt", "smelt_ingot");
    uint64_t sExp = gSupply.addVirtualNode(NodeKind::ResourceSink, "iron_ingot");
    Port* pSImp = gSupply.getPortBySlot(sImp, "out:0");
    Port* pSExp = gSupply.getPortBySlot(sExp, "in:0");
    gSupply.addConnection(pSImp->id, gSupply.getPortBySlot(sSmelt, "in:0")->id);
    gSupply.addConnection(gSupply.getPortBySlot(sSmelt, "out:0")->id, pSExp->id);
    ASSERT_TRUE(gSupply.setPortConstraint(pSImp->id, 60.0, ConstraintMode::AUTO));

    auto resSupply = solver->solve(gSupply);
    ASSERT_EQ(resSupply.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pSImp->id), ConstraintMode::PUSH);
    EXPECT_NEAR(pSImp->rate, 60.0, 1e-6);
    EXPECT_NEAR(gSupply.getNode(sSmelt)->machine_count, 2.0, 1e-6);
    EXPECT_NEAR(pSExp->rate, 60.0, 1e-6);
}

TEST_F(FactorySolverTest, VirtualTerminals_PassiveAbsorptionZeroCapAndMuteEquivalence) {
    defResource(testGameData, "feed_oil", "Feed Oil");
    defResource(testGameData, "main_prod", "Main Product");
    defResource(testGameData, "byprod", "Byproduct");
    defRecipe(testGameData, "coprod", "Coproduct Recipe", {"assembler"},
              {{"feed_oil", 10.0}}, {{"main_prod", 10.0}, {"byprod", 5.0}}, 1.0);

    // 1. Unconstrained ResourceSink absorbs coproduct surplus cleanly (excess == 0),
    //    and zero-constrained ResourceSink blocks flow without pulling.
    FactoryGraph g(testGameData);
    uint64_t nCoprod = g.addNode("Coprod", "coprod");
    uint64_t nBySink = g.addVirtualNode(NodeKind::ResourceSink, "byprod");
    Port* pMain = g.getPortBySlot(nCoprod, "out:0");
    Port* pBy = g.getPortBySlot(nCoprod, "out:1");
    Port* pBySinkIn = g.getPortBySlot(nBySink, "in:0");
    g.addConnection(pBy->id, pBySinkIn->id);

    // Unconstrained component -> zero flow (passive sink never pulls)
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(pBySinkIn->rate, 0.0);

    // Demand on main_prod -> passive sink absorbs byproduct surplus cleanly
    ASSERT_TRUE(g.setPortConstraint(pMain->id, 20.0, ConstraintMode::AUTO));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pMain->id), ConstraintMode::TARGET);
    EXPECT_NEAR(pMain->rate, 20.0, 1e-6);
    EXPECT_NEAR(pBy->rate, 10.0, 1e-6);
    EXPECT_NEAR(pBySinkIn->rate, 10.0, 1e-6);
    EXPECT_NEAR(pBy->excess_rate, 0.0, 1e-6);

    // Zero-constrained sink resolves to LIMIT 0 (blocks sink absorption; surplus sheds as excess)
    ASSERT_TRUE(g.setPortConstraint(pBySinkIn->id, 0.0, ConstraintMode::AUTO));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pBySinkIn->id), ConstraintMode::LIMIT);
    EXPECT_DOUBLE_EQ(pBySinkIn->rate, 0.0);
    EXPECT_NEAR(pMain->rate, 20.0, 1e-6);
    EXPECT_NEAR(pBy->excess_rate, 10.0, 1e-6);

    // 2. Muting a positively constrained virtual ResourceSink matches deleting it exactly
    ASSERT_TRUE(g.setPortConstraint(pMain->id, -1.0, ConstraintMode::AUTO));
    ASSERT_TRUE(g.setPortConstraint(pBySinkIn->id, 15.0, ConstraintMode::AUTO));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pBySinkIn->id), ConstraintMode::TARGET);
    ASSERT_NEAR(pBySinkIn->rate, 15.0, 1e-6);
    ASSERT_NEAR(pMain->rate, 30.0, 1e-6);

    ASSERT_TRUE(g.setNodeMuted(nBySink, true));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(pBySinkIn->rate, 0.0);
    EXPECT_DOUBLE_EQ(pMain->rate, 0.0);

    ASSERT_TRUE(g.setNodeMuted(nBySink, false));
    ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(pBySinkIn->rate, 15.0, 1e-6);
    EXPECT_NEAR(pMain->rate, 30.0, 1e-6);
}

TEST_F(FactorySolverTest, MachineConstraint_AutoStep1c_ParallelNonUpstreamBranchRemainsTarget) {
    // Fork: Mine -> SmeltA -> PlateA (port TARGET 60/s = 3 machines)
    //       Mine -> SmeltB -> PlateB (SmeltB has AUTO machine constraint 5.0)
    // SmeltB is NOT upstream of PlateA, so SmeltB MUST resolve to TARGET (not demoted to LIMIT).
    uint64_t nMine = addNode("mine_ore");
    uint64_t nSmeltA = addNode("smelt_ingot");
    uint64_t nPlateA = addNode("make_plates");
    uint64_t nSmeltB = addNode("smelt_ingot");
    uint64_t nPlateB = addNode("make_plates");

    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltA, "iron_ore", true));
    addConnection(getPort(nSmeltA, "iron_ingot", false), getPort(nPlateA, "iron_ingot", true));
    addConnection(getPort(nMine, "iron_ore", false), getPort(nSmeltB, "iron_ore", true));
    addConnection(getPort(nSmeltB, "iron_ingot", false), getPort(nPlateB, "iron_ingot", true));

    Port* pPlateAOut = getPort(nPlateA, "iron_plate", false);
    Port* pPlateBOut = getPort(nPlateB, "iron_plate", false);
    ASSERT_TRUE(graph->setPortConstraint(pPlateAOut->id, 60.0, ConstraintMode::AUTO));
    ASSERT_TRUE(graph->setNodeMachineConstraint(nSmeltB, 5.0, ConstraintMode::AUTO));

    auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pPlateAOut->id), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmeltB), ConstraintMode::TARGET);
    EXPECT_NEAR(pPlateAOut->rate, 60.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nSmeltB)->machine_count, 5.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nPlateB)->machine_count, 5.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 8.0, 1e-6);

    // Adding a strictly downstream port TARGET on PlateB turns SmeltB AUTO into LIMIT!
    ASSERT_TRUE(graph->setPortConstraint(pPlateBOut->id, 200.0, ConstraintMode::AUTO));
    auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedConstraintMode(pPlateBOut->id), ConstraintMode::TARGET);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmeltB), ConstraintMode::LIMIT);
    EXPECT_NEAR(graph->getNode(nSmeltB)->machine_count, 5.0, 1e-6);
    EXPECT_TRUE(solver->isGoalBottlenecked(pPlateBOut->id));

    // Removing PlateB port target and placing a same-node port TARGET on SmeltB itself turns SmeltB machine AUTO into LIMIT!
    ASSERT_TRUE(graph->setPortConstraint(pPlateBOut->id, -1.0, ConstraintMode::AUTO));
    Port* pSmeltBOut = getPort(nSmeltB, "iron_ingot", false);
    ASSERT_TRUE(graph->setPortConstraint(pSmeltBOut->id, 300.0, ConstraintMode::TARGET));
    auto res3 = solver->solve(*graph);
    ASSERT_EQ(res3.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(solver->getResolvedNodeConstraintMode(nSmeltB), ConstraintMode::LIMIT);
    EXPECT_TRUE(solver->isGoalBottlenecked(pSmeltBOut->id));
    EXPECT_TRUE(solver->isNodeMachineBindingCap(nSmeltB));
}

TEST_F(FactorySolverTest, BottleneckAttribution_PortCapMachineCapNoOverflowAndClosedCycle) {
    using CauseKind = FactorySolver::BottleneckCauseKind;

    // A. Binding PortCap (plus slack cap verification & unbottlenecked empty causes)
    {
        uint64_t nMine = addNode("mine_ore");
        uint64_t nSmelt = addNode("smelt_ingot");
        uint64_t nPlate = addNode("make_plates");
        Port* pMineOut = getPort(nMine, "iron_ore", false);
        Port* pSmeltOut = getPort(nSmelt, "iron_ingot", false);
        Port* pPlateOut = getPort(nPlate, "iron_plate", false);
        addConnection(pMineOut, getPort(nSmelt, "iron_ore", true));
        addConnection(pSmeltOut, getPort(nPlate, "iron_ingot", true));

        // Unbottlenecked baseline -> empty causes
        ASSERT_TRUE(graph->setPortConstraint(pPlateOut->id, 20.0, ConstraintMode::TARGET));
        ASSERT_TRUE(graph->setPortConstraint(pMineOut->id, 30.0, ConstraintMode::LIMIT));
        ASSERT_TRUE(graph->setPortConstraint(pSmeltOut->id, 500.0, ConstraintMode::LIMIT)); // slack
        ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_FALSE(solver->isGoalBottlenecked(pPlateOut->id));
        EXPECT_TRUE(solver->getPortBottleneckCauses(pPlateOut->id).empty());
        EXPECT_FALSE(solver->isPortBindingCap(pMineOut->id));
        EXPECT_FALSE(solver->isPortBindingCap(pSmeltOut->id));

        // Bottlenecked by pMineOut LIMIT 30 (yields 20 plates/s vs 60 target)
        ASSERT_TRUE(graph->setPortConstraint(pPlateOut->id, 60.0, ConstraintMode::TARGET));
        ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_TRUE(solver->isGoalBottlenecked(pPlateOut->id));
        const auto& causes = solver->getPortBottleneckCauses(pPlateOut->id);
        ASSERT_FALSE(causes.empty());
        EXPECT_EQ(causes[0].kind, CauseKind::PortCap);
        EXPECT_EQ(causes[0].node_id, nMine);
        EXPECT_EQ(causes[0].port_id, pMineOut->id);
        EXPECT_TRUE(solver->isPortBindingCap(pMineOut->id));
        EXPECT_FALSE(solver->isPortBindingCap(pSmeltOut->id));

        // LIMIT 0 cap attributes cleanly with 0% saturation
        ASSERT_TRUE(graph->setPortConstraint(pMineOut->id, 0.0, ConstraintMode::LIMIT));
        ASSERT_EQ(solver->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_TRUE(solver->isGoalBottlenecked(pPlateOut->id));
        EXPECT_NEAR(solver->getGoalSaturation(pPlateOut->id), 0.0, 1e-6);
        ASSERT_FALSE(solver->getPortBottleneckCauses(pPlateOut->id).empty());
        EXPECT_EQ(solver->getPortBottleneckCauses(pPlateOut->id)[0].kind, CauseKind::PortCap);
        EXPECT_EQ(solver->getPortBottleneckCauses(pPlateOut->id)[0].port_id, pMineOut->id);
    }

    // B. Binding MachineCap
    {
        FactoryGraph g(testGameData);
        uint64_t nMine = g.addNode("Mine", "mine_ore");
        uint64_t nSmelt = g.addNode("Smelt", "smelt_ingot");
        uint64_t nPlate = g.addNode("Plate", "make_plates");
        g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nSmelt, "in:0")->id);
        g.addConnection(g.getPortBySlot(nSmelt, "out:0")->id, g.getPortBySlot(nPlate, "in:0")->id);

        ASSERT_TRUE(g.setNodeMachineConstraint(nMine, 1.0, ConstraintMode::LIMIT));
        ASSERT_TRUE(g.setNodeMachineConstraint(nPlate, 5.0, ConstraintMode::TARGET));
        ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

        EXPECT_TRUE(solver->isNodeGoalBottlenecked(nPlate));
        const auto& causes = solver->getNodeBottleneckCauses(nPlate);
        ASSERT_FALSE(causes.empty());
        EXPECT_EQ(causes[0].kind, CauseKind::MachineCap);
        EXPECT_EQ(causes[0].node_id, nMine);
        EXPECT_TRUE(solver->isNodeMachineBindingCap(nMine));
        EXPECT_FALSE(solver->isNodeMachineBindingCap(nPlate));
    }

    // C. Shared upstream cap across two competing water-filled targets
    {
        FactoryGraph g(testGameData);
        uint64_t nMine = g.addNode("Mine", "mine_ore");
        uint64_t nSmeltA = g.addNode("SmeltA", "smelt_ingot");
        uint64_t nSmeltB = g.addNode("SmeltB", "smelt_ingot");
        Port* pMineOut = g.getPortBySlot(nMine, "out:0");
        Port* pOutA = g.getPortBySlot(nSmeltA, "out:0");
        Port* pOutB = g.getPortBySlot(nSmeltB, "out:0");
        g.addConnection(pMineOut->id, g.getPortBySlot(nSmeltA, "in:0")->id);
        g.addConnection(pMineOut->id, g.getPortBySlot(nSmeltB, "in:0")->id);

        ASSERT_TRUE(g.setPortConstraint(pMineOut->id, 60.0, ConstraintMode::LIMIT));
        ASSERT_TRUE(g.setPortConstraint(pOutA->id, 60.0, ConstraintMode::TARGET));
        ASSERT_TRUE(g.setPortConstraint(pOutB->id, 60.0, ConstraintMode::TARGET));
        ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

        EXPECT_NEAR(pOutA->rate, 30.0, 1e-6);
        EXPECT_NEAR(pOutB->rate, 30.0, 1e-6);
        EXPECT_TRUE(solver->isGoalBottlenecked(pOutA->id));
        EXPECT_TRUE(solver->isGoalBottlenecked(pOutB->id));
        EXPECT_TRUE(solver->isPortBindingCap(pMineOut->id));

        const auto& causesA = solver->getPortBottleneckCauses(pOutA->id);
        const auto& causesB = solver->getPortBottleneckCauses(pOutB->id);
        ASSERT_FALSE(causesA.empty());
        ASSERT_FALSE(causesB.empty());
        EXPECT_EQ(causesA[0].port_id, pMineOut->id);
        EXPECT_EQ(causesB[0].port_id, pMineOut->id);
    }

    // D. NoOverflow attribution (wired explicit PUSH byproduct into capped consumer blocking main TARGET)
    {
        defResource(testGameData, "feed_x", "Feed X");
        defResource(testGameData, "fuel_x", "Fuel X");
        defResource(testGameData, "slag_x", "Slag X");
        defRecipe(testGameData, "refine_x", "Refine X", {"assembler"},
                  {{"feed_x", 10.0}}, {{"fuel_x", 10.0}, {"slag_x", 10.0}}, 1.0);
        defRecipe(testGameData, "burn_slag_x", "Burn Slag X", {"sink"},
                  {{"slag_x", 10.0}}, {}, 1.0);

        FactoryGraph g(testGameData);
        uint64_t nRef = g.addNode("Refine", "refine_x");
        uint64_t nBurn = g.addNode("Burn Slag", "burn_slag_x");
        Port* pFuel = g.getPortBySlot(nRef, "out:0");
        Port* pSlag = g.getPortBySlot(nRef, "out:1");
        Port* pBurnIn = g.getPortBySlot(nBurn, "in:0");
        g.addConnection(pSlag->id, pBurnIn->id);

        ASSERT_TRUE(g.setPortConstraint(pFuel->id, 50.0, ConstraintMode::TARGET));
        ASSERT_TRUE(g.setPortConstraint(pSlag->id, -1.0, ConstraintMode::PUSH)); // wired unrated PUSH => E_slag == 0
        ASSERT_TRUE(g.setPortConstraint(pBurnIn->id, 20.0, ConstraintMode::LIMIT));
        ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);

        EXPECT_NEAR(pFuel->rate, 20.0, 1e-6);
        EXPECT_TRUE(solver->isGoalBottlenecked(pFuel->id));
        const auto& causes = solver->getPortBottleneckCauses(pFuel->id);
        ASSERT_FALSE(causes.empty());
        bool sawPortCap = false;
        bool sawNoOverflow = false;
        for (const auto& c : causes) {
            if (c.kind == CauseKind::PortCap && c.port_id == pBurnIn->id) sawPortCap = true;
            if (c.kind == CauseKind::NoOverflow && c.port_id == pSlag->id) sawNoOverflow = true;
        }
        EXPECT_TRUE(sawPortCap);
        EXPECT_TRUE(sawNoOverflow);
    }

    // E. Closed-Cycle Starvation (net-consuming 2 X -> 1 X wired to itself)
    {
        defResource(testGameData, "loop_res", "Loop Resource");
        defRecipe(testGameData, "consume_loop", "Consume Loop", {"assembler"},
                  {{"loop_res", 2.0}}, {{"loop_res", 1.0}}, 1.0);

        FactoryGraph g(testGameData);
        uint64_t nLoop = g.addNode("Loop", "consume_loop");
        Port* pIn = g.getPortBySlot(nLoop, "in:0");
        Port* pOut = g.getPortBySlot(nLoop, "out:0");
        g.addConnection(pOut->id, pIn->id);
        ASSERT_TRUE(g.setPortConstraint(pOut->id, 10.0, ConstraintMode::TARGET));

        ASSERT_EQ(solver->solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_DOUBLE_EQ(pOut->rate, 0.0);
        EXPECT_TRUE(solver->isGoalBottlenecked(pOut->id));
        const auto& causes = solver->getPortBottleneckCauses(pOut->id);
        ASSERT_FALSE(causes.empty());
        EXPECT_EQ(causes[0].kind, CauseKind::ClosedCycleStarvation);
    }
}

// ============================================================================
// Subgraphs Task S.1: Mandatory Solver Invariants (INV-SOLVE-1 .. INV-SOLVE-4)
// ============================================================================

namespace {

gamedata::GamePackage makeSubgraphSolverTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_solver_inv", "name": "Subgraph Solver Invariance" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "bauxite", "name": "Bauxite" },
        { "id": "water", "name": "Water" },
        { "id": "coal", "name": "Coal" },
        { "id": "alumina", "name": "Alumina Solution" },
        { "id": "silica", "name": "Silica" },
        { "id": "scrap", "name": "Aluminum Scrap" },
        { "id": "ingot", "name": "Aluminum Ingot" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": {
          "metrics": { "power": { "value": "node.machines * 15.0" } }
        }
      },
      "machines": [
        { "id": "extractor", "name": "Extractor", "profile": "powered" },
        { "id": "refinery", "name": "Refinery", "profile": "powered" },
        { "id": "foundry", "name": "Foundry", "profile": "powered" }
      ],
      "recipes": [
        { "id": "mine_bauxite", "name": "Mine Bauxite", "time": 1.0, "machines": ["extractor"],
          "in": [], "out": [["bauxite", 10.0]] },
        { "id": "pump_water", "name": "Pump Water", "time": 1.0, "machines": ["extractor"],
          "in": [], "out": [["water", 10.0]] },
        { "id": "mine_coal", "name": "Mine Coal", "time": 1.0, "machines": ["extractor"],
          "in": [], "out": [["coal", 10.0]] },
        { "id": "make_alumina", "name": "Alumina", "time": 2.0, "machines": ["refinery"],
          "in": [["bauxite", 12.0], ["water", 18.0]], "out": [["alumina", 12.0], ["silica", 5.0]] },
        { "id": "make_scrap", "name": "Scrap", "time": 1.0, "machines": ["refinery"],
          "in": [["alumina", 4.0], ["coal", 2.0]], "out": [["scrap", 6.0], ["water", 2.0]] },
        { "id": "smelt_ingot", "name": "Ingot", "time": 1.0, "machines": ["foundry"],
          "in": [["scrap", 6.0], ["silica", 5.0]], "out": [["ingot", 4.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

struct SolverSnapshot {
    std::unordered_map<uint64_t, double> nodeMachines;
    std::unordered_map<uint64_t, double> nodeCrafts;
    std::unordered_map<uint64_t, double> nodePower;
    std::unordered_map<uint64_t, double> portRates;
    std::unordered_map<uint64_t, double> portExcess;
    std::unordered_map<uint64_t, double> connRates;
    double totalPower = 0.0;
    size_t totalPowerContributors = 0;
};

SolverSnapshot captureSnapshot(const FactoryGraph& g, const FactorySolver& s) {
    SolverSnapshot snap;
    for (const Node& n : g.getNodes()) {
        snap.nodeMachines[n.id] = n.machine_count;
        snap.nodeCrafts[n.id] = n.crafts;
        if (const auto* nm = s.getNodeMetrics(n.id)) {
            if (const auto* pw = nm->findMetric("power")) {
                snap.nodePower[n.id] = pw->value;
            }
        }
    }
    for (const Port& p : g.getPorts()) {
        snap.portRates[p.id] = p.rate;
        snap.portExcess[p.id] = p.excess_rate;
    }
    for (const Connection& c : g.getConnections()) {
        snap.connRates[c.id] = c.rate;
    }
    for (const auto& mt : s.getTotals()) {
        if (mt.metric_id == "power") {
            snap.totalPower = mt.value;
            snap.totalPowerContributors = mt.contributing_nodes;
        }
    }
    return snap;
}

void expectSnapshotsEqual(const SolverSnapshot& a, const SolverSnapshot& b, const char* context) {
    ASSERT_EQ(a.nodeMachines.size(), b.nodeMachines.size()) << context;
    for (const auto& [id, val] : a.nodeMachines) {
        ASSERT_TRUE(b.nodeMachines.contains(id)) << context << " node=" << id;
        EXPECT_NEAR(val, b.nodeMachines.at(id), 1e-9) << context << " node machines=" << id;
        EXPECT_NEAR(a.nodeCrafts.at(id), b.nodeCrafts.at(id), 1e-9) << context << " node crafts=" << id;
        const double powA = a.nodePower.contains(id) ? a.nodePower.at(id) : 0.0;
        const double powB = b.nodePower.contains(id) ? b.nodePower.at(id) : 0.0;
        EXPECT_NEAR(powA, powB, 1e-9) << context << " node power=" << id;
    }
    ASSERT_EQ(a.portRates.size(), b.portRates.size()) << context;
    for (const auto& [id, val] : a.portRates) {
        ASSERT_TRUE(b.portRates.contains(id)) << context << " port=" << id;
        EXPECT_NEAR(val, b.portRates.at(id), 1e-9) << context << " port rate=" << id;
        EXPECT_NEAR(a.portExcess.at(id), b.portExcess.at(id), 1e-9) << context << " port excess=" << id;
    }
    ASSERT_EQ(a.connRates.size(), b.connRates.size()) << context;
    for (const auto& [id, val] : a.connRates) {
        ASSERT_TRUE(b.connRates.contains(id)) << context << " conn=" << id;
        EXPECT_NEAR(val, b.connRates.at(id), 1e-9) << context << " conn rate=" << id;
    }
    EXPECT_NEAR(a.totalPower, b.totalPower, 1e-9) << context;
    EXPECT_EQ(a.totalPowerContributors, b.totalPowerContributors) << context;
}

} // namespace

TEST_F(FactorySolverTest, Subgraph_INV_SOLVE_1_GroupingInvariance) {
    // Complex multi-goal + byproduct + closed water feedback cycle graph.
    const auto pkg = makeSubgraphSolverTestPackage();
    FactoryGraph g(pkg);

    const uint64_t nBaux = g.addNode("Bauxite", "mine_bauxite");
    const uint64_t nWater = g.addNode("FreshWater", "pump_water");
    const uint64_t nCoal = g.addNode("Coal", "mine_coal");
    const uint64_t nAlumina = g.addNode("Alumina", "make_alumina");
    const uint64_t nScrap = g.addNode("Scrap", "make_scrap");
    const uint64_t nIngotA = g.addNode("IngotA", "smelt_ingot");
    const uint64_t nIngotB = g.addNode("IngotB", "smelt_ingot");

    g.addConnection(g.getPortBySlot(nBaux, "out:0")->id, g.getPortBySlot(nAlumina, "in:0")->id);
    g.addConnection(g.getPortBySlot(nWater, "out:0")->id, g.getPortBySlot(nAlumina, "in:1")->id);
    g.addConnection(g.getPortBySlot(nAlumina, "out:0")->id, g.getPortBySlot(nScrap, "in:0")->id);
    g.addConnection(g.getPortBySlot(nCoal, "out:0")->id, g.getPortBySlot(nScrap, "in:1")->id);
    // Recycled water loop
    g.addConnection(g.getPortBySlot(nScrap, "out:1")->id, g.getPortBySlot(nAlumina, "in:1")->id);
    // Fan-out scrap & silica to two multi-goal foundries
    g.addConnection(g.getPortBySlot(nScrap, "out:0")->id, g.getPortBySlot(nIngotA, "in:0")->id);
    g.addConnection(g.getPortBySlot(nScrap, "out:0")->id, g.getPortBySlot(nIngotB, "in:0")->id);
    g.addConnection(g.getPortBySlot(nAlumina, "out:1")->id, g.getPortBySlot(nIngotA, "in:1")->id);
    g.addConnection(g.getPortBySlot(nAlumina, "out:1")->id, g.getPortBySlot(nIngotB, "in:1")->id);

    g.setPortConstraint(g.getPortBySlot(nIngotA, "out:0")->id, 12.0, ConstraintMode::TARGET);
    g.setPortConstraint(g.getPortBySlot(nIngotB, "out:0")->id, 8.0, ConstraintMode::TARGET);
    g.setNodeMachineConstraint(nBaux, 10.0, ConstraintMode::LIMIT);

    FactorySolver s1;
    ASSERT_EQ(s1.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    const SolverSnapshot flatSnap = captureSnapshot(g, s1);
    ASSERT_GT(flatSnap.totalPower, 0.0);

    // Group into nested multi-level subgraphs (splitting the feedback cycle across nested boundaries)
    const uint64_t sgOuter = g.addSubgraph("AluminumPlant");
    const uint64_t sgRefining = g.addSubgraph("Refining", sgOuter);
    const uint64_t sgRecycling = g.addSubgraph("ScrapLoop", sgRefining);
    const uint64_t sgSmelting = g.addSubgraph("Smelting", kRootSubgraphId);

    ASSERT_TRUE(g.setNodeSubgraph(nBaux, sgOuter));
    ASSERT_TRUE(g.setNodeSubgraph(nWater, sgOuter));
    ASSERT_TRUE(g.setNodeSubgraph(nAlumina, sgRefining));
    ASSERT_TRUE(g.setNodeSubgraph(nScrap, sgRecycling));
    ASSERT_TRUE(g.setNodeSubgraph(nCoal, sgRecycling));
    ASSERT_TRUE(g.setNodeSubgraph(nIngotA, sgSmelting));
    // Leave nIngotB at Root so sibling & root crossings all coexist

    FactorySolver s2;
    ASSERT_EQ(s2.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    const SolverSnapshot groupedSnap = captureSnapshot(g, s2);

    expectSnapshotsEqual(flatSnap, groupedSnap, "INV-SOLVE-1 grouping invariance");
}

TEST_F(FactorySolverTest, Subgraph_INV_SOLVE_2_UngroupingInvariance_UnmutedAndMuted) {
    const auto pkg = makeSubgraphSolverTestPackage();
    FactoryGraph g(pkg);

    const uint64_t nBaux = g.addNode("Bauxite", "mine_bauxite");
    const uint64_t nWater = g.addNode("Water", "pump_water");
    const uint64_t nCoal = g.addNode("Coal", "mine_coal");
    const uint64_t nAlumina = g.addNode("Alumina", "make_alumina");
    const uint64_t nScrap = g.addNode("Scrap", "make_scrap");
    const uint64_t nIngot = g.addNode("Ingot", "smelt_ingot");

    g.addConnection(g.getPortBySlot(nBaux, "out:0")->id, g.getPortBySlot(nAlumina, "in:0")->id);
    g.addConnection(g.getPortBySlot(nWater, "out:0")->id, g.getPortBySlot(nAlumina, "in:1")->id);
    g.addConnection(g.getPortBySlot(nAlumina, "out:0")->id, g.getPortBySlot(nScrap, "in:0")->id);
    g.addConnection(g.getPortBySlot(nCoal, "out:0")->id, g.getPortBySlot(nScrap, "in:1")->id);
    g.addConnection(g.getPortBySlot(nScrap, "out:0")->id, g.getPortBySlot(nIngot, "in:0")->id);
    g.addConnection(g.getPortBySlot(nAlumina, "out:1")->id, g.getPortBySlot(nIngot, "in:1")->id);
    g.setPortConstraint(g.getPortBySlot(nIngot, "out:0")->id, 16.0, ConstraintMode::TARGET);
    g.setPortConstraint(g.getPortBySlot(nBaux, "out:0")->id, 30.0, ConstraintMode::LIMIT);

    const uint64_t sgOuter = g.addSubgraph("Outer");
    const uint64_t sgInner = g.addSubgraph("Inner", sgOuter);
    ASSERT_TRUE(g.setNodeSubgraph(nAlumina, sgOuter));
    ASSERT_TRUE(g.setNodeSubgraph(nScrap, sgInner));

    // A. Ungrouping an unmuted subgraph preserves exact solution
    {
        FactorySolver sBefore;
        ASSERT_EQ(sBefore.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
        const SolverSnapshot beforeSnap = captureSnapshot(g, sBefore);

        const uint64_t parentId = g.getSubgraph(sgOuter)->parent_id;
        for (uint64_t nid : g.getDirectChildNodes(sgOuter)) {
            ASSERT_TRUE(g.setNodeSubgraph(nid, parentId));
        }
        for (uint64_t cid : g.getDirectChildSubgraphs(sgOuter)) {
            ASSERT_TRUE(g.setSubgraphParent(cid, parentId));
        }
        ASSERT_TRUE(g.removeSubgraph(sgOuter));

        FactorySolver sAfter;
        ASSERT_EQ(sAfter.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
        const SolverSnapshot afterSnap = captureSnapshot(g, sAfter);
        expectSnapshotsEqual(beforeSnap, afterSnap, "INV-SOLVE-2 unmuted ungroup");
    }

    // B. Ungrouping a MUTED subgraph with mute bake preserves exact solution
    {
        const uint64_t sgMutedOuter = g.addSubgraph("MutedOuter");
        ASSERT_TRUE(g.setNodeSubgraph(nAlumina, sgMutedOuter));
        ASSERT_TRUE(g.setSubgraphParent(sgInner, sgMutedOuter));
        ASSERT_TRUE(g.setSubgraphMuted(sgMutedOuter, true));

        FactorySolver sBefore;
        ASSERT_EQ(sBefore.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
        const SolverSnapshot beforeSnap = captureSnapshot(g, sBefore);
        EXPECT_DOUBLE_EQ(g.getNode(nAlumina)->machine_count, 0.0);
        EXPECT_DOUBLE_EQ(g.getNode(nScrap)->machine_count, 0.0);

        // Perform ungroup with mute bake per S9 / INV-SOLVE-2
        const Subgraph* sg = g.getSubgraph(sgMutedOuter);
        const uint64_t parentId = sg->parent_id;
        const bool wasMuted = sg->muted;
        const auto childNodes = g.getDirectChildNodes(sgMutedOuter);
        const auto childSgs = g.getDirectChildSubgraphs(sgMutedOuter);
        for (uint64_t nid : childNodes) {
            ASSERT_TRUE(g.setNodeSubgraph(nid, parentId));
            if (wasMuted) ASSERT_TRUE(g.setNodeMuted(nid, true));
        }
        for (uint64_t cid : childSgs) {
            ASSERT_TRUE(g.setSubgraphParent(cid, parentId));
            if (wasMuted) ASSERT_TRUE(g.setSubgraphMuted(cid, true));
        }
        ASSERT_TRUE(g.removeSubgraph(sgMutedOuter));

        FactorySolver sAfter;
        ASSERT_EQ(sAfter.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
        const SolverSnapshot afterSnap = captureSnapshot(g, sAfter);
        expectSnapshotsEqual(beforeSnap, afterSnap, "INV-SOLVE-2 muted ungroup with bake");
    }
}

TEST_F(FactorySolverTest, Subgraph_INV_SOLVE_3_InheritedMuteDeleteEquivalence) {
    const auto pkg = makeSubgraphSolverTestPackage();

    auto buildScenario = [&]() {
        auto g = std::make_unique<FactoryGraph>(pkg);
        const uint64_t nBauxA = g->addNode("BauxA", "mine_bauxite");
        const uint64_t nBauxB = g->addNode("BauxB", "mine_bauxite");
        const uint64_t nWater = g->addNode("Water", "pump_water");
        const uint64_t nCoal = g->addNode("Coal", "mine_coal");
        const uint64_t nAluminaA = g->addNode("AluminaA", "make_alumina");
        const uint64_t nAluminaB = g->addNode("AluminaB", "make_alumina");
        const uint64_t nScrap = g->addNode("Scrap", "make_scrap");

        g->addConnection(g->getPortBySlot(nBauxA, "out:0")->id, g->getPortBySlot(nAluminaA, "in:0")->id);
        g->addConnection(g->getPortBySlot(nBauxB, "out:0")->id, g->getPortBySlot(nAluminaB, "in:0")->id);
        g->addConnection(g->getPortBySlot(nWater, "out:0")->id, g->getPortBySlot(nAluminaA, "in:1")->id);
        g->addConnection(g->getPortBySlot(nWater, "out:0")->id, g->getPortBySlot(nAluminaB, "in:1")->id);
        g->addConnection(g->getPortBySlot(nAluminaA, "out:0")->id, g->getPortBySlot(nScrap, "in:0")->id);
        g->addConnection(g->getPortBySlot(nAluminaB, "out:0")->id, g->getPortBySlot(nScrap, "in:0")->id);
        g->addConnection(g->getPortBySlot(nCoal, "out:0")->id, g->getPortBySlot(nScrap, "in:1")->id);

        g->setNodeMachineConstraint(nAluminaA, 1.0, ConstraintMode::LIMIT);
        g->setPortConstraint(g->getPortBySlot(nScrap, "out:0")->id, 24.0, ConstraintMode::TARGET);

        const uint64_t sgOuter = g->addSubgraph("BranchA");
        const uint64_t sgInner = g->addSubgraph("BranchAInner", sgOuter);
        g->setNodeSubgraph(nBauxA, sgOuter);
        g->setNodeSubgraph(nAluminaA, sgInner);

        return std::tuple{
            std::move(g),
            sgOuter,
            std::vector<uint64_t>{nBauxA, nBauxB, nWater, nCoal, nAluminaA, nAluminaB, nScrap}
        };
    };

    auto [gMuted, sgOuterMuted, idsMuted] = buildScenario();
    auto [gDeleted, sgOuterDeleted, idsDeleted] = buildScenario();

    // Mute sgOuter in gMuted; delete all descendant nodes of sgOuter in gDeleted
    ASSERT_TRUE(gMuted->setSubgraphMuted(sgOuterMuted, true));
    const std::vector<uint64_t> descNodes = gDeleted->collectSubgraphDescendantNodes(sgOuterDeleted);
    ASSERT_EQ(descNodes.size(), 2u); // nBauxA and nAluminaA
    for (uint64_t nid : descNodes) {
        ASSERT_TRUE(gDeleted->removeNode(nid));
    }

    FactorySolver sMuted;
    FactorySolver sDeleted;
    ASSERT_EQ(sMuted.solve(*gMuted).status, FactorySolver::SolverResultStatus::SUCCESS);
    ASSERT_EQ(sDeleted.solve(*gDeleted).status, FactorySolver::SolverResultStatus::SUCCESS);

    // Every descendant node in muted subgraph is strictly zeroed and incident wires are INACTIVE
    for (uint64_t nid : gMuted->collectSubgraphDescendantNodes(sgOuterMuted)) {
        const Node* n = gMuted->getNode(nid);
        ASSERT_NE(n, nullptr);
        EXPECT_DOUBLE_EQ(n->machine_count, 0.0);
        EXPECT_DOUBLE_EQ(n->crafts, 0.0);
        for (uint64_t pid : n->input_ports) {
            EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->rate, 0.0);
            for (const Connection* c : gMuted->getConnectionsForPort(pid)) {
                EXPECT_EQ(c->state, WireState::INACTIVE);
                EXPECT_DOUBLE_EQ(c->rate, 0.0);
            }
        }
        for (uint64_t pid : n->output_ports) {
            EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->rate, 0.0);
            EXPECT_DOUBLE_EQ(gMuted->getPort(pid)->excess_rate, 0.0);
            for (const Connection* c : gMuted->getConnectionsForPort(pid)) {
                EXPECT_EQ(c->state, WireState::INACTIVE);
                EXPECT_DOUBLE_EQ(c->rate, 0.0);
            }
        }
    }

    // Outside nodes, ports, and project totals match the deleted-subtree graph identically
    for (size_t i = 0; i < idsMuted.size(); ++i) {
        if (gMuted->isNodeInSubgraphSubtree(idsMuted[i], sgOuterMuted)) continue;
        const Node* nm = gMuted->getNode(idsMuted[i]);
        const Node* nd = gDeleted->getNode(idsDeleted[i]);
        ASSERT_NE(nm, nullptr);
        ASSERT_NE(nd, nullptr);
        EXPECT_NEAR(nm->machine_count, nd->machine_count, 1e-9) << "node=" << nm->name;
        EXPECT_NEAR(nm->crafts, nd->crafts, 1e-9) << "node=" << nm->name;
        for (size_t pi = 0; pi < nm->input_ports.size(); ++pi) {
            EXPECT_NEAR(gMuted->getPort(nm->input_ports[pi])->rate,
                        gDeleted->getPort(nd->input_ports[pi])->rate, 1e-9);
        }
        for (size_t pi = 0; pi < nm->output_ports.size(); ++pi) {
            EXPECT_NEAR(gMuted->getPort(nm->output_ports[pi])->rate,
                        gDeleted->getPort(nd->output_ports[pi])->rate, 1e-9);
            EXPECT_NEAR(gMuted->getPort(nm->output_ports[pi])->excess_rate,
                        gDeleted->getPort(nd->output_ports[pi])->excess_rate, 1e-9);
        }
    }
    ASSERT_EQ(sMuted.getTotals().size(), sDeleted.getTotals().size());
    for (size_t ti = 0; ti < sMuted.getTotals().size(); ++ti) {
        EXPECT_NEAR(sMuted.getTotals()[ti].value, sDeleted.getTotals()[ti].value, 1e-9);
        EXPECT_EQ(sMuted.getTotals()[ti].contributing_nodes, sDeleted.getTotals()[ti].contributing_nodes);
    }
}

TEST_F(FactorySolverTest, Subgraph_INV_SOLVE_4_InnerMutePreservation) {
    const auto pkg = makeSubgraphSolverTestPackage();
    FactoryGraph g(pkg);

    const uint64_t nBauxA = g.addNode("BauxA", "mine_bauxite");
    const uint64_t nBauxB = g.addNode("BauxB", "mine_bauxite");
    const uint64_t nWater = g.addNode("Water", "pump_water");
    const uint64_t nAlumina = g.addNode("Alumina", "make_alumina");

    g.addConnection(g.getPortBySlot(nBauxA, "out:0")->id, g.getPortBySlot(nAlumina, "in:0")->id);
    g.addConnection(g.getPortBySlot(nBauxB, "out:0")->id, g.getPortBySlot(nAlumina, "in:0")->id);
    g.addConnection(g.getPortBySlot(nWater, "out:0")->id, g.getPortBySlot(nAlumina, "in:1")->id);
    g.setPortConstraint(g.getPortBySlot(nAlumina, "out:0")->id, 12.0, ConstraintMode::TARGET);

    const uint64_t sg = g.addSubgraph("Mining");
    ASSERT_TRUE(g.setNodeSubgraph(nBauxA, sg));
    ASSERT_TRUE(g.setNodeSubgraph(nBauxB, sg));

    // Pre-mute nBauxA individually, leave sibling nBauxB unmuted
    ASSERT_TRUE(g.setNodeMuted(nBauxA, true));
    ASSERT_FALSE(g.getNode(nBauxB)->muted);

    FactorySolver s;
    ASSERT_EQ(s.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    const double baselineBMachines = g.getNode(nBauxB)->machine_count;
    ASSERT_GT(baselineBMachines, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nBauxA)->machine_count, 0.0);

    // Mute parent subgraph -> both A and B become inactive
    ASSERT_TRUE(g.setSubgraphMuted(sg, true));
    ASSERT_EQ(s.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getNode(nBauxA)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nBauxB)->machine_count, 0.0);
    EXPECT_TRUE(g.getNode(nBauxA)->muted);
    EXPECT_FALSE(g.getNode(nBauxB)->muted);

    // Unmute parent subgraph -> A stays individually muted (0), B resumes exact baseline
    ASSERT_TRUE(g.setSubgraphMuted(sg, false));
    EXPECT_TRUE(g.getNode(nBauxA)->muted);
    EXPECT_FALSE(g.getNode(nBauxB)->muted);
    EXPECT_TRUE(g.isNodeEffectivelyMuted(nBauxA));
    EXPECT_FALSE(g.isNodeEffectivelyMuted(nBauxB));

    ASSERT_EQ(s.solve(g).status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_DOUBLE_EQ(g.getNode(nBauxA)->machine_count, 0.0);
    EXPECT_NEAR(g.getNode(nBauxB)->machine_count, baselineBMachines, 1e-9);
}

TEST_F(FactorySolverTest, Stage1ReducedCostZeroFixing_NoPhantomLeakageIntoInefficientBranchUnderPushAndTarget) {
    // Regression test: PUSH coal supply (5/s) splits into an efficient power chain (Heating Tower ->
    // Heat Exchanger -> Steam Turbine: 10 MW/coal) and an inefficient power chain (Boiler -> Steam Engine:
    // 4 MW/coal), both feeding a high-machine-count Steel consumer with a huge bottlenecked TARGET (99999/s).
    // Stage 1 must zero-fix the strictly suboptimal Boiler branch via reduced costs so Stage 2b cannot spend
    // Stage 1's lock-tolerance slack (3.36e-8 steel/s) to divert ~8.3e-9/s coal into Boilers to shave Steel
    // furnaces.
    defResource("coal", "Coal");
    defResource("water", "Water");
    defResource("heat", "Heat");
    defResource("steam500", "Steam 500C");
    defResource("steam165", "Steam 165C");
    defResource("elec", "Electricity");
    defResource("steel", "Steel");

    defRecipe("mine_coal", "Mine Coal", 2.0, {"miner"}, {}, {{"coal", 1.0}});
    defRecipe("heating_tower", "Heating Tower", 0.25, {"smelter"}, {{"coal", 1.0}}, {{"heat", 10.0e6}});
    defRecipe("heat_exchanger", "Heat Exchanger", 1.0, {"smelter"},
              {{"water", 10.309}, {"heat", 10.0e6}}, {{"steam500", 103.09}});
    defRecipe("steam_turbine", "Steam Turbine", 1.718, {"constructor"},
              {{"steam500", 103.09}}, {{"elec", 10.0e6}});
    defRecipe("boil_water", "Boil Water", 2.224, {"smelter"},
              {{"water", 13.33}, {"coal", 1.0}}, {{"steam165", 133.33}});
    defRecipe("steam_engine", "Steam Engine", 1.776, {"constructor"},
              {{"steam165", 133.33}}, {{"elec", 4.0e6}});
    defRecipe("make_steel", "Steel Plate", 8.0, {"assembler"},
              {{"iron_plate", 5.0}, {"elec", 1.488e6}}, {{"steel", 1.0}});

    FactoryGraph g(testGameData);
    const uint64_t nMine = g.addNode("Mine Coal", "mine_coal");
    const uint64_t nTower = g.addNode("Heating Tower", "heating_tower");
    const uint64_t nExch = g.addNode("Heat Exchanger", "heat_exchanger");
    const uint64_t nTurb = g.addNode("Steam Turbine", "steam_turbine");
    const uint64_t nBoil = g.addNode("Boil Water", "boil_water");
    const uint64_t nEng = g.addNode("Steam Engine", "steam_engine");
    const uint64_t nSteel = g.addNode("Steel Plate", "make_steel");

    const uint64_t cCoalTop = g.addConnection(
        g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nTower, "in:0")->id);
    const uint64_t cCoalBot = g.addConnection(
        g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nBoil, "in:1")->id);
    g.addConnection(g.getPortBySlot(nTower, "out:0")->id, g.getPortBySlot(nExch, "in:1")->id);
    g.addConnection(g.getPortBySlot(nExch, "out:0")->id, g.getPortBySlot(nTurb, "in:0")->id);
    const uint64_t cElecTop = g.addConnection(
        g.getPortBySlot(nTurb, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);
    const uint64_t cSteamBot = g.addConnection(
        g.getPortBySlot(nBoil, "out:0")->id, g.getPortBySlot(nEng, "in:0")->id);
    const uint64_t cElecBot = g.addConnection(
        g.getPortBySlot(nEng, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);

    const uint64_t pCoalOut = g.getPortBySlot(nMine, "out:0")->id;
    const uint64_t pSteelOut = g.getPortBySlot(nSteel, "out:0")->id;
    g.setPortConstraint(pCoalOut, 5.0, ConstraintMode::PUSH);
    g.setPortConstraint(pSteelOut, 99999.0, ConstraintMode::TARGET);

    const auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    const double expectedSteel = 50.0e6 / 1.488e6;
    EXPECT_NEAR(g.getConnection(cCoalTop)->rate, 5.0, 1e-6);
    EXPECT_NEAR(g.getConnection(cElecTop)->rate, 50.0e6, 1.0);
    EXPECT_NEAR(g.getPort(pSteelOut)->rate, expectedSteel, 1e-5);

    // Suboptimal boiler branch must be identically 0 (no ~8.3e-9/s coal or ~0.03 W phantom leakage).
    EXPECT_DOUBLE_EQ(g.getConnection(cCoalBot)->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getConnection(cSteamBot)->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getConnection(cElecBot)->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nBoil, "in:0")->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nBoil)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nEng)->machine_count, 0.0);

    // Bottleneck cause on Steel must still attribute Mine Coal's PUSH cap.
    EXPECT_TRUE(solver->isGoalBottlenecked(pSteelOut));
    EXPECT_TRUE(solver->isPortBindingCap(pCoalOut));
}

TEST_F(FactorySolverTest, Stage1ReducedCostZeroFixing_PreservesEqualEfficiencyParallelBalance) {
    // Two identical high-efficiency branches plus one strictly worse branch under PUSH + bottlenecked TARGET:
    // Stage 1 zero-fixing must pin ONLY the worse branch to 0 while leaving the two equal-efficiency branches
    // (reduced cost == 0) free for Stage 4 to balance 50/50.
    defResource("coal", "Coal");
    defResource("elec", "Electricity");
    defResource("steel", "Steel");

    defRecipe("mine_coal", "Mine Coal", 2.0, {"miner"}, {}, {{"coal", 1.0}});
    defRecipe("fast_gen", "Fast Gen", 1.0, {"smelter"}, {{"coal", 1.0}}, {{"elec", 10.0e6}});
    defRecipe("slow_gen", "Slow Gen", 1.0, {"smelter"}, {{"coal", 1.0}}, {{"elec", 4.0e6}});
    defRecipe("make_steel", "Steel Plate", 8.0, {"assembler"},
              {{"iron_plate", 5.0}, {"elec", 1.0e6}}, {{"steel", 1.0}});

    FactoryGraph g(testGameData);
    const uint64_t nMine = g.addNode("Mine Coal", "mine_coal");
    const uint64_t nFastA = g.addNode("Fast A", "fast_gen");
    const uint64_t nFastB = g.addNode("Fast B", "fast_gen");
    const uint64_t nSlow = g.addNode("Slow", "slow_gen");
    const uint64_t nSteel = g.addNode("Steel", "make_steel");

    const uint64_t cA = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nFastA, "in:0")->id);
    const uint64_t cB = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nFastB, "in:0")->id);
    const uint64_t cSlow = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nSlow, "in:0")->id);
    g.addConnection(g.getPortBySlot(nFastA, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);
    g.addConnection(g.getPortBySlot(nFastB, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);
    g.addConnection(g.getPortBySlot(nSlow, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);

    g.setPortConstraint(g.getPortBySlot(nMine, "out:0")->id, 5.0, ConstraintMode::PUSH);
    g.setPortConstraint(g.getPortBySlot(nSteel, "out:0")->id, 99999.0, ConstraintMode::TARGET);

    const auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(g.getPortBySlot(nSteel, "out:0")->rate, 50.0, 1e-5);
    EXPECT_NEAR(g.getConnection(cA)->rate, 2.5, 1e-5);
    EXPECT_NEAR(g.getConnection(cB)->rate, 2.5, 1e-5);
    EXPECT_DOUBLE_EQ(g.getConnection(cSlow)->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nSlow)->machine_count, 0.0);
}

TEST_F(FactorySolverTest, Stage1ReducedCostZeroFixing_SingleBottleneckedTargetWithLimitCap) {
    // Exercises the active_goal_indices.size() == 1 Stage 1 path (LIMIT supply + bottlenecked TARGET)
    // with an inefficient parallel branch and a high-machine-count downstream consumer.
    defResource("coal", "Coal");
    defResource("elec", "Electricity");
    defResource("steel", "Steel");

    defRecipe("mine_coal", "Mine Coal", 2.0, {"miner"}, {}, {{"coal", 1.0}});
    defRecipe("fast_gen", "Fast Gen", 1.0, {"smelter"}, {{"coal", 1.0}}, {{"elec", 10.0e6}});
    defRecipe("slow_gen", "Slow Gen", 1.0, {"smelter"}, {{"coal", 1.0}}, {{"elec", 4.0e6}});
    defRecipe("make_steel", "Steel Plate", 8.0, {"assembler"},
              {{"iron_plate", 5.0}, {"elec", 1.0e6}}, {{"steel", 1.0}});

    FactoryGraph g(testGameData);
    const uint64_t nMine = g.addNode("Mine Coal", "mine_coal");
    const uint64_t nFast = g.addNode("Fast", "fast_gen");
    const uint64_t nSlow = g.addNode("Slow", "slow_gen");
    const uint64_t nSteel = g.addNode("Steel", "make_steel");

    const uint64_t cFast = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nFast, "in:0")->id);
    const uint64_t cSlow = g.addConnection(g.getPortBySlot(nMine, "out:0")->id, g.getPortBySlot(nSlow, "in:0")->id);
    g.addConnection(g.getPortBySlot(nFast, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);
    g.addConnection(g.getPortBySlot(nSlow, "out:0")->id, g.getPortBySlot(nSteel, "in:1")->id);

    g.setPortConstraint(g.getPortBySlot(nMine, "out:0")->id, 5.0, ConstraintMode::LIMIT);
    g.setPortConstraint(g.getPortBySlot(nSteel, "out:0")->id, 99999.0, ConstraintMode::TARGET);

    const auto res = solver->solve(g);
    ASSERT_EQ(res.status, FactorySolver::SolverResultStatus::SUCCESS);

    EXPECT_NEAR(g.getPortBySlot(nSteel, "out:0")->rate, 50.0, 1e-5);
    EXPECT_NEAR(g.getConnection(cFast)->rate, 5.0, 1e-5);
    EXPECT_DOUBLE_EQ(g.getConnection(cSlow)->rate, 0.0);
    EXPECT_DOUBLE_EQ(g.getNode(nSlow)->machine_count, 0.0);
}

TEST_F(FactorySolverTest, IncrementalSolve_SkipsCleanNodeReevaluation) {
    const uint64_t nMine = addNode("mine_ore");
    const uint64_t nSmelt = addNode("smelt_ingot");
    const uint64_t nPlate = addNode("make_plates");

    Port* pMineOut = getPort(nMine, "iron_ore", false);
    Port* pSmeltIn = getPort(nSmelt, "iron_ore", true);
    Port* pSmeltOut = getPort(nSmelt, "iron_ingot", false);
    Port* pPlateIn = getPort(nPlate, "iron_ingot", true);
    Port* pPlateOut = getPort(nPlate, "iron_plate", false);
    ASSERT_NE(pMineOut, nullptr);
    ASSERT_NE(pSmeltIn, nullptr);
    ASSERT_NE(pSmeltOut, nullptr);
    ASSERT_NE(pPlateIn, nullptr);
    ASSERT_NE(pPlateOut, nullptr);

    addConnection(pMineOut, pSmeltIn);
    addConnection(pSmeltOut, pPlateIn);
    graph->setPortConstraint(pPlateOut->id, 20.0);

    // All nodes were evaluated upon creation: solve() must not re-evaluate any clean nodes.
    const uint64_t evalGenBeforeFirst = graph->getEvalGen();
    auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(graph->getEvalGen(), evalGenBeforeFirst);
    EXPECT_NEAR(pPlateOut->rate, 20.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 1.0, 1e-6);

    // Changing only a port constraint + re-solving must also skip node re-evaluation.
    graph->setPortConstraint(pPlateOut->id, 40.0);
    const uint64_t evalGenBeforeSecond = graph->getEvalGen();
    auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(graph->getEvalGen(), evalGenBeforeSecond);
    EXPECT_NEAR(pPlateOut->rate, 40.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nPlate)->machine_count, 2.0, 1e-6);

    // Marking one node dirty triggers incremental re-evaluation on the next solve.
    graph->markNodeDirty(nSmelt);
    EXPECT_TRUE(graph->hasDirtyNodes());
    auto res3 = solver->solve(*graph);
    ASSERT_EQ(res3.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_FALSE(graph->hasDirtyNodes());
    EXPECT_EQ(graph->getEvalGen(), evalGenBeforeSecond + 1);
    EXPECT_NEAR(pPlateOut->rate, 40.0, 1e-6);
}

TEST_F(FactorySolverTest, LargeFactory_SetupAndMultiComponentPartitioningPerformance) {
    // 110 disconnected components x 10 nodes each = 1,100 nodes & 2,640 connections.
    // Exercises O(1) component assignment in partitionComponents() and dirty-node skipping in solve().
    constexpr int kComponents = 110;
    std::vector<uint64_t> targetPorts;
    targetPorts.reserve(kComponents);

    for (int c = 0; c < kComponents; ++c) {
        uint64_t miners[2];
        uint64_t smelters[4];
        uint64_t plates[4];
        for (int i = 0; i < 2; ++i) miners[i] = addNode("mine_ore");
        for (int i = 0; i < 4; ++i) smelters[i] = addNode("smelt_ingot");
        for (int i = 0; i < 4; ++i) plates[i] = addNode("make_plates");

        for (int i = 0; i < 2; ++i) {
            Port* outP = getPort(miners[i], "iron_ore", false);
            for (int j = 0; j < 4; ++j) {
                addConnection(outP, getPort(smelters[j], "iron_ore", true));
            }
        }
        for (int i = 0; i < 4; ++i) {
            Port* outP = getPort(smelters[i], "iron_ingot", false);
            for (int j = 0; j < 4; ++j) {
                addConnection(outP, getPort(plates[j], "iron_ingot", true));
            }
        }
        Port* pTarget = getPort(plates[0], "iron_plate", false);
        ASSERT_NE(pTarget, nullptr);
        graph->setPortConstraint(pTarget->id, 20.0);
        targetPorts.push_back(pTarget->id);
    }

    ASSERT_EQ(graph->getNodes().size(), 1100u);
    ASSERT_EQ(graph->getConnections().size(), 2640u);

    const uint64_t evalGenBeforeFirst = graph->getEvalGen();
    const auto res1 = solver->solve(*graph);
    ASSERT_EQ(res1.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(graph->getEvalGen(), evalGenBeforeFirst);
    for (uint64_t pid : targetPorts) {
        EXPECT_NEAR(graph->getPort(pid)->rate, 20.0, 1e-4);
    }

    // Incremental constraint tweak on one component: zero node re-evaluations, fast setup.
    graph->setPortConstraint(targetPorts[0], 60.0);
    const uint64_t evalGenBeforeSecond = graph->getEvalGen();
    const auto res2 = solver->solve(*graph);
    ASSERT_EQ(res2.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_EQ(graph->getEvalGen(), evalGenBeforeSecond);
    EXPECT_NEAR(graph->getPort(targetPorts[0])->rate, 60.0, 1e-4);
    EXPECT_NEAR(graph->getPort(targetPorts[1])->rate, 20.0, 1e-4);
    EXPECT_LT(res2.setup_time_ms, 1000.0)
        << "Incremental solve setup on 1,100 nodes / 2,640 wires / 110 components took "
        << res2.setup_time_ms << " ms";
}

TEST_F(FactorySolverTest, WideDynamicRangeStoichiometrySolvesWithoutGlopDrift) {
    // Regression test for GTNH Godforge / trace-catalyst ratio spans (~1e9 dynamic range):
    // FactorySolver must recover cleanly via fresh-basis / presolve-off fallback instead of
    // reporting false INFEASIBLE on wide-range stoichiometry graphs.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wide_range_solver", "name": "Wide Range Solver" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "fuel",   "name": "Fuel" },
        { "id": "ore",    "name": "Ore" },
        { "id": "steel",  "name": "Steel" },
        { "id": "oil",    "name": "Oil" },
        { "id": "out",    "name": "Final" }
      ],
      "machines": [
        { "id": "mega",  "name": "Mega" },
        { "id": "small", "name": "Small" }
      ],
      "recipes": [
        { "id": "r_mega", "name": "Mega Smelt", "time": 0.001, "machines": ["mega"],
          "in": [["fuel", 0.00002], ["ore", 50000.0]], "out": [["steel", 50000.0]] },
        { "id": "r_mix",  "name": "Mix", "time": 200.0, "machines": ["small"],
          "in": [["steel", 0.001], ["oil", 1000.0]], "out": [["out", 1000.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport rep;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, rep));
    FactoryGraph g(pkg);
    const uint64_t nMega = g.addNode("Mega", "r_mega", "mega");
    const uint64_t nMix = g.addNode("Mix", "r_mix", "small");
    const Port* steelOut = g.getPortBySlot(nMega, "out:0");
    const Port* steelIn = g.getPortBySlot(nMix, "in:0");
    const Port* finalOut = g.getPortBySlot(nMix, "out:0");
    ASSERT_NE(steelOut, nullptr);
    ASSERT_NE(steelIn, nullptr);
    ASSERT_NE(finalOut, nullptr);
    ASSERT_NE(g.addConnection(steelOut->id, steelIn->id), static_cast<uint64_t>(-1));
    g.setPortConstraint(finalOut->id, 1000.0, ConstraintMode::TARGET);

    FactorySolver s;
    const auto sr = s.solve(g);
    ASSERT_EQ(sr.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(g.getPort(finalOut->id)->rate, 1000.0, 1e-4);
    EXPECT_NEAR(g.getPort(steelIn->id)->rate, 0.001, 1e-7);
}

TEST_F(FactorySolverTest, PerResourceScalingHandles14OrderStoichiometryAndTraceExcess) {
    // Regression test for per-resource BFS scaling, row-normalized lockStage tolerance, and
    // basic-aware zero-locking across 14+ orders of magnitude (e.g. 1e10 EU/t generator with
    // 4e-4 /s catalyst and unavoidable 1e-5 /s trace excess byproduct).
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "extreme_bfs_scaling", "name": "Extreme BFS Scaling" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",     "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "raw_cat", "name": "Raw Cat" },
        { "id": "cat",     "name": "Catalyst" },
        { "id": "fuel",    "name": "Fuel" },
        { "id": "eu",      "name": "EU", "kind": "power" },
        { "id": "trace",   "name": "Trace Waste" }
      ],
      "machines": [
        { "id": "synth",   "name": "Catalyst Synth" },
        { "id": "reactor", "name": "Power Reactor" },
        { "id": "sink",    "name": "Trace Sink" }
      ],
      "recipes": [
        { "id": "make_cat", "name": "Make Cat", "time": 1.0, "machines": ["synth"],
          "in": [["raw_cat", 4e-4]], "out": [["cat", 4e-4]] },
        { "id": "burn_fuel", "name": "Burn Fuel", "time": 1.0, "machines": ["reactor"],
          "in": [["fuel", 1.0], ["cat", 4e-4]],
          "out": [["eu", 1e10], ["trace", 1e-5]] },
        { "id": "sink_trace", "name": "Sink Trace", "time": 1.0, "machines": ["sink"],
          "in": [["trace", 1e-5]], "out": [] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport rep;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, rep));
    FactoryGraph g(pkg);
    const uint64_t nSynth = g.addNode("Synth", "make_cat", "synth");
    const uint64_t nReact = g.addNode("Reactor", "burn_fuel", "reactor");
    const uint64_t nSink = g.addNode("Sink", "sink_trace", "sink");
    ASSERT_NE(g.addConnection(g.getPortBySlot(nSynth, "out:0")->id,
                              g.getPortBySlot(nReact, "in:1")->id),
              static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getPortBySlot(nReact, "out:1")->id,
                              g.getPortBySlot(nSink, "in:0")->id),
              static_cast<uint64_t>(-1));
    const Port* euOut = g.getPortBySlot(nReact, "out:0");
    ASSERT_NE(euOut, nullptr);
    g.setPortConstraint(euOut->id, 1e10, ConstraintMode::TARGET);
    // Cap trace sink at half of trace output so 5e-6/s unavoidable wired excess exercises Stage 2a
    // basic-aware zero-locking across a 10^15 ratio gap vs EU.
    g.setPortConstraint(g.getPortBySlot(nSink, "in:0")->id, 5e-6, ConstraintMode::LIMIT);

    FactorySolver s;
    const auto sr = s.solve(g);
    ASSERT_EQ(sr.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(g.getPort(euOut->id)->rate, 1e10, 1e4);
    EXPECT_NEAR(g.getPortBySlot(nReact, "in:0")->rate, 1.0, 1e-6);
    EXPECT_NEAR(g.getPortBySlot(nReact, "in:1")->rate, 4e-4, 1e-9);
    EXPECT_NEAR(g.getPortBySlot(nSynth, "in:0")->rate, 4e-4, 1e-9);
    EXPECT_NEAR(g.getPortBySlot(nReact, "out:1")->rate, 1e-5, 1e-10);
    EXPECT_NEAR(g.getPortBySlot(nReact, "out:1")->excess_rate, 5e-6, 1e-10);
}

TEST_F(FactorySolverTest, WideDynamicRangeSplittersBalanceCleanlyAcrossStages) {
    // Regression test for dynamic-range clamping in excess (2a) and fairness (2c.2 / 4) stages
    // when a single component couples a 1e10-scale splitter with a 1e-3-scale splitter.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wide_splitter_balance", "name": "Wide Splitter Balance" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",     "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "eu",    "name": "EU", "kind": "power" },
        { "id": "trace", "name": "Trace" },
        { "id": "prod",  "name": "Product" }
      ],
      "machines": [
        { "id": "gen",  "name": "Generator" },
        { "id": "user", "name": "User" }
      ],
      "recipes": [
        { "id": "gen_both", "name": "Gen Both", "time": 1.0, "machines": ["gen"],
          "in": [], "out": [["eu", 1e10], ["trace", 2e-3]] },
        { "id": "use_both", "name": "Use Both", "time": 1.0, "machines": ["user"],
          "in": [["eu", 5e9], ["trace", 1e-3]], "out": [["prod", 1.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport rep;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, rep));
    FactoryGraph g(pkg);
    const uint64_t nGen = g.addNode("Gen", "gen_both", "gen");
    const uint64_t nU1 = g.addNode("U1", "use_both", "user");
    const uint64_t nU2 = g.addNode("U2", "use_both", "user");

    const uint64_t cEu1 = g.addConnection(g.getPortBySlot(nGen, "out:0")->id, g.getPortBySlot(nU1, "in:0")->id);
    const uint64_t cEu2 = g.addConnection(g.getPortBySlot(nGen, "out:0")->id, g.getPortBySlot(nU2, "in:0")->id);
    const uint64_t cTr1 = g.addConnection(g.getPortBySlot(nGen, "out:1")->id, g.getPortBySlot(nU1, "in:1")->id);
    const uint64_t cTr2 = g.addConnection(g.getPortBySlot(nGen, "out:1")->id, g.getPortBySlot(nU2, "in:1")->id);
    ASSERT_NE(cEu1, static_cast<uint64_t>(-1));
    ASSERT_NE(cEu2, static_cast<uint64_t>(-1));
    ASSERT_NE(cTr1, static_cast<uint64_t>(-1));
    ASSERT_NE(cTr2, static_cast<uint64_t>(-1));

    g.setPortConstraint(g.getPortBySlot(nGen, "out:0")->id, 1e10, ConstraintMode::PUSH);

    FactorySolver s;
    const auto sr = s.solve(g);
    ASSERT_EQ(sr.status, FactorySolver::SolverResultStatus::SUCCESS);
    EXPECT_NEAR(g.getConnection(cEu1)->rate, 5e9, 1e4);
    EXPECT_NEAR(g.getConnection(cEu2)->rate, 5e9, 1e4);
    EXPECT_NEAR(g.getConnection(cTr1)->rate, 1e-3, 1e-8);
    EXPECT_NEAR(g.getConnection(cTr2)->rate, 1e-3, 1e-8);
    EXPECT_NEAR(g.getPortBySlot(nU1, "out:0")->rate, 1.0, 1e-6);
    EXPECT_NEAR(g.getPortBySlot(nU2, "out:0")->rate, 1.0, 1e-6);
}

TEST_F(FactorySolverTest, PostStage1SnapshotRecoveryPreservesExtremeRangeAndUnboundedDetection) {
    // 1. Wide 14-order-of-magnitude component with coupled large/trace excess ports solves cleanly
    //    with Stage 1 goals 100% satisfied and Stage 2a excess minimized.
    const std::string wideManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "stage1_snapshot_wide", "name": "Stage 1 Snapshot Wide" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":  { "label": "Item",  "display_unit": "",     "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "L",    "display_scale": 1 },
        "power": { "label": "Power", "display_unit": "EU/t", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "gas",   "name": "Gas",   "kind": "fluid" },
        { "id": "dust",  "name": "Dust",  "kind": "item" },
        { "id": "eu",    "name": "EU",    "kind": "power" },
        { "id": "final", "name": "Final", "kind": "item" }
      ],
      "machines": [
        { "id": "mega", "name": "Mega" },
        { "id": "asm",  "name": "Assembler" }
      ],
      "recipes": [
        { "id": "mega_r", "name": "Mega", "time": 1.0, "machines": ["mega"],
          "in": [["gas", 1e10]], "out": [["eu", 1e10], ["dust", 1.0]] },
        { "id": "asm_r",  "name": "Asm",  "time": 1.0, "machines": ["asm"],
          "in": [["dust", 1e-4]], "out": [["final", 1e-4]] }
      ]
    })JSON";

    {
        gamedata::GamePackage pkg;
        gamedata::LoadReport rep;
        ASSERT_TRUE(gamedata::loadGamePackageFromMemory(wideManifest, {}, pkg, rep));
        FactoryGraph g(pkg);
        const uint64_t nSrc = g.addVirtualNode(NodeKind::ResourceSource, "gas");
        const uint64_t nMega = g.addNode("Mega", "mega_r", "mega");
        const uint64_t nAsm = g.addNode("Asm", "asm_r", "asm");
        const uint64_t nSink = g.addVirtualNode(NodeKind::ResourceSink, "final");

        ASSERT_NE(g.addConnection(g.getNode(nSrc)->output_ports[0], g.getPortBySlot(nMega, "in:0")->id),
                  static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(g.getPortBySlot(nMega, "out:1")->id, g.getPortBySlot(nAsm, "in:0")->id),
                  static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(g.getPortBySlot(nAsm, "out:0")->id, g.getNode(nSink)->input_ports[0]),
                  static_cast<uint64_t>(-1));

        g.setPortConstraint(g.getNode(nSink)->input_ports[0], 1e-4, ConstraintMode::TARGET);
        g.setPortConstraint(g.getPortBySlot(nMega, "out:0")->id, 1e10, ConstraintMode::TARGET);

        FactorySolver s;
        const auto sr = s.solve(g);
        ASSERT_EQ(sr.status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_NEAR(g.getPortBySlot(nMega, "out:0")->rate, 1e10, 1e5);
        EXPECT_NEAR(g.getPortBySlot(nAsm, "out:0")->rate, 1e-4, 1e-9);
    }

    // 2. Bottlenecked Stage 1 water-filling (LIMIT 5 capping TARGET 10) must still preserve exact
    //    Stage 1 saturation, bottleneck attribution, and zero excess after capturing Stage 1 snapshot.
    const std::string capManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "stage1_bottleneck_check", "name": "Bottleneck Check" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item": { "label": "Item", "display_unit": "", "display_scale": 1 }
      },
      "resources": [
        { "id": "a", "name": "A" },
        { "id": "b", "name": "B" }
      ],
      "machines": [{ "id": "m", "name": "M" }],
      "recipes": [
        { "id": "conv", "name": "Conv", "time": 1.0, "machines": ["m"],
          "in": [["a", 1.0]], "out": [["b", 1.0]] }
      ]
    })JSON";

    {
        gamedata::GamePackage pkg;
        gamedata::LoadReport rep;
        ASSERT_TRUE(gamedata::loadGamePackageFromMemory(capManifest, {}, pkg, rep));
        FactoryGraph g(pkg);
        const uint64_t nSrc = g.addVirtualNode(NodeKind::ResourceSource, "a");
        const uint64_t nConv = g.addNode("Conv", "conv", "m");
        const uint64_t nSink = g.addVirtualNode(NodeKind::ResourceSink, "b");
        ASSERT_NE(g.addConnection(g.getNode(nSrc)->output_ports[0], g.getPortBySlot(nConv, "in:0")->id),
                  static_cast<uint64_t>(-1));
        ASSERT_NE(g.addConnection(g.getPortBySlot(nConv, "out:0")->id, g.getNode(nSink)->input_ports[0]),
                  static_cast<uint64_t>(-1));
        g.setPortConstraint(g.getNode(nSrc)->output_ports[0], 5.0, ConstraintMode::LIMIT);
        g.setPortConstraint(g.getNode(nSink)->input_ports[0], 10.0, ConstraintMode::TARGET);

        FactorySolver s;
        const auto sr = s.solve(g);
        ASSERT_EQ(sr.status, FactorySolver::SolverResultStatus::SUCCESS);
        EXPECT_NEAR(g.getPort(g.getNode(nSink)->input_ports[0])->rate, 5.0, 1e-6);
        EXPECT_TRUE(s.isGoalBottlenecked(g.getNode(nSink)->input_ports[0]));
        EXPECT_NEAR(s.getGoalSaturation(g.getNode(nSink)->input_ports[0]), 0.5, 1e-6);
    }
}







