#include <gtest/gtest.h>
#include "services/UndoRedoSystem.h"
#include "core/graph/FactoryGraph.h" // Include the required FactoryGraph
#include "core/data/GameData.h"       // Include GameData for the graph
#include "common/IdUtils.h"
#include <imgui.h>
#include "imgui_node_editor.h"
#include <memory>

// A simple integer value that our commands will modify
struct TestState {
    int value = 0;
};

// A mock command that implements the *correct* Command interface
class ValueChangeCommand : public Command {
public:
    ValueChangeCommand(TestState& state, int newValue, std::string name = "ValueChangeCommand")
        : m_state(state), m_newValue(newValue), m_oldValue(state.value), m_name(std::move(name)) {}

    // Correctly implement the interface with (FactoryGraph& graph)
    void execute(FactoryGraph& graph) override {
        m_state.value = m_newValue;
    }

    void undo(FactoryGraph& graph) override {
        m_state.value = m_oldValue;
    }

    // Correctly implement getDescription
    std::string getDescription() const override { return m_name; }

private:
    TestState& m_state;
    int m_newValue;
    int m_oldValue;
    std::string m_name;
};

// Test fixture for the UndoRedoManager
class UndoRedoTest : public ::testing::Test {
protected:
    TestState state;
    std::unique_ptr<UndoRedoManager> manager;
    const size_t maxHistory = 5;

    // We need a dummy graph and gamedata to pass to the manager
    GameData testGameData;
    std::unique_ptr<FactoryGraph> graph;


    void SetUp() override {
        state.value = 0;
        manager = std::make_unique<UndoRedoManager>(maxHistory);
        // Initialize the graph with empty data
        graph = std::make_unique<FactoryGraph>(testGameData);
    }

    void TearDown() override {
        manager.reset();
        graph.reset();
    }

    // Helper to add and execute a command
    void addCommand(int newValue) {
        auto cmd = std::make_unique<ValueChangeCommand>(state, newValue);
        // Call the correct method: executeCommand
        manager->executeCommand(std::move(cmd), *graph);
    }
};

TEST_F(UndoRedoTest, InitialState) {
    EXPECT_FALSE(manager->canUndo());
    EXPECT_FALSE(manager->canRedo());
    EXPECT_EQ(manager->getUndoStackSize(), 0);
    EXPECT_EQ(manager->getRedoStackSize(), 0);
}

TEST_F(UndoRedoTest, AddCommand) {
    addCommand(10);

    EXPECT_TRUE(manager->canUndo());
    EXPECT_FALSE(manager->canRedo());
    EXPECT_EQ(state.value, 10);
    EXPECT_EQ(manager->getUndoStackSize(), 1);
    EXPECT_EQ(manager->getRedoStackSize(), 0);
}

TEST_F(UndoRedoTest, Undo) {
    addCommand(10);

    manager->undo(*graph); // Pass the graph

    EXPECT_FALSE(manager->canUndo());
    EXPECT_TRUE(manager->canRedo());
    EXPECT_EQ(state.value, 0); // Value is reverted
    EXPECT_EQ(manager->getUndoStackSize(), 0);
    EXPECT_EQ(manager->getRedoStackSize(), 1);
}

TEST_F(UndoRedoTest, Redo) {
    addCommand(10);
    manager->undo(*graph);

    ASSERT_TRUE(manager->canRedo());
    manager->redo(*graph); // Pass the graph

    EXPECT_TRUE(manager->canUndo());
    EXPECT_FALSE(manager->canRedo());
    EXPECT_EQ(state.value, 10); // Value is re-applied
    EXPECT_EQ(manager->getUndoStackSize(), 1);
    EXPECT_EQ(manager->getRedoStackSize(), 0);
}

TEST_F(UndoRedoTest, AddCommandClearsRedoStack) {
    addCommand(10);
    addCommand(20);
    manager->undo(*graph); // state is 10, redo stack has {cmd(20)}

    ASSERT_TRUE(manager->canRedo());
    EXPECT_EQ(state.value, 10);

    addCommand(30); // state is 30

    EXPECT_FALSE(manager->canRedo());
    EXPECT_EQ(manager->getRedoStackSize(), 0);
    EXPECT_EQ(manager->getUndoStackSize(), 2);

    manager->undo(*graph); // state is 10
    EXPECT_EQ(state.value, 10);

    manager->undo(*graph); // state is 0
    EXPECT_EQ(state.value, 0);

    EXPECT_FALSE(manager->canUndo());
}

TEST_F(UndoRedoTest, UndoRedoMultiple) {
    addCommand(10);
    addCommand(20);
    addCommand(30);
    EXPECT_EQ(state.value, 30);

    manager->undo(*graph);
    EXPECT_EQ(state.value, 20);

    manager->undo(*graph);
    EXPECT_EQ(state.value, 10);

    manager->redo(*graph);
    EXPECT_EQ(state.value, 20);

    manager->undo(*graph);
    EXPECT_EQ(state.value, 10);

    manager->undo(*graph);
    EXPECT_EQ(state.value, 0);

    EXPECT_FALSE(manager->canUndo());
    EXPECT_TRUE(manager->canRedo());

    manager->redo(*graph);
    EXPECT_EQ(state.value, 10);

    manager->redo(*graph);
    EXPECT_EQ(state.value, 20);

    manager->redo(*graph);
    EXPECT_EQ(state.value, 30);

    EXPECT_TRUE(manager->canUndo());
    EXPECT_FALSE(manager->canRedo());
}

TEST_F(UndoRedoTest, HistoryLimit) {
    // maxHistory is 5
    addCommand(1); // cmd 1
    addCommand(2); // cmd 2
    addCommand(3); // cmd 3
    addCommand(4); // cmd 4
    addCommand(5); // cmd 5

    EXPECT_EQ(manager->getUndoStackSize(), 5);
    EXPECT_EQ(state.value, 5);

    addCommand(6); // cmd 6, cmd 1 should be dropped

    EXPECT_EQ(manager->getUndoStackSize(), 5);
    EXPECT_EQ(state.value, 6);

    manager->undo(*graph); // state is 5
    manager->undo(*graph); // state is 4
    manager->undo(*graph); // state is 3
    manager->undo(*graph); // state is 2
    manager->undo(*graph); // state is 1

    EXPECT_EQ(state.value, 1);

    EXPECT_FALSE(manager->canUndo());
    EXPECT_EQ(manager->getUndoStackSize(), 0);

    manager->redo(*graph);
    EXPECT_EQ(state.value, 2);
}

TEST_F(UndoRedoTest, UndoRedoOnEmptyStack) {
    manager->undo(*graph);
    manager->redo(*graph);

    EXPECT_FALSE(manager->canUndo());
    EXPECT_FALSE(manager->canRedo());

    addCommand(10);
    manager->undo(*graph);

    EXPECT_TRUE(manager->canRedo());
    manager->redo(*graph);

    EXPECT_FALSE(manager->canRedo());
    manager->redo(*graph); // Should do nothing
    EXPECT_FALSE(manager->canRedo());
}

TEST_F(UndoRedoTest, GetCommandDescriptions) {
    EXPECT_EQ(manager->getUndoDescription(), "");
    EXPECT_EQ(manager->getRedoDescription(), "");

    auto cmd1 = std::make_unique<ValueChangeCommand>(state, 10, "First Command");
    manager->executeCommand(std::move(cmd1), *graph);

    EXPECT_EQ(manager->getUndoDescription(), "First Command");
    EXPECT_EQ(manager->getRedoDescription(), "");

    manager->undo(*graph);

    EXPECT_EQ(manager->getUndoDescription(), "");
    EXPECT_EQ(manager->getRedoDescription(), "First Command");

    manager->redo(*graph);

    EXPECT_EQ(manager->getUndoDescription(), "First Command");
    EXPECT_EQ(manager->getRedoDescription(), "");
}

TEST_F(UndoRedoTest, CompositeCommandUndo) {
    auto composite = std::make_unique<CompositeCommand>("Batch Change");
    composite->addCommand(std::make_unique<ValueChangeCommand>(state, 10, "Set 10"));
    composite->addCommand(std::make_unique<ValueChangeCommand>(state, 20, "Set 20"));

    EXPECT_FALSE(composite->isEmpty());

    manager->executeCommand(std::move(composite), *graph);

    EXPECT_EQ(state.value, 20);
    EXPECT_TRUE(manager->canUndo());
    EXPECT_EQ(manager->getUndoDescription(), "Batch Change");

    // Undo the composite command
    manager->undo(*graph);

    // Should be back to the original state (0)
    // The undo order is reversed: 20 -> 10, then 10 -> 0
    EXPECT_EQ(state.value, 0);
    EXPECT_TRUE(manager->canRedo());

    // Redo the composite command
    manager->redo(*graph);
    EXPECT_EQ(state.value, 20);
}

TEST_F(UndoRedoTest, EmptyCompositeCommand) {
    auto composite = std::make_unique<CompositeCommand>("Empty");
    EXPECT_TRUE(composite->isEmpty());

    manager->executeCommand(std::move(composite), *graph);

    EXPECT_EQ(state.value, 0);
    EXPECT_TRUE(manager->canUndo());

    manager->undo(*graph);
    EXPECT_EQ(state.value, 0);
    EXPECT_TRUE(manager->canRedo());

    manager->redo(*graph);
    EXPECT_EQ(state.value, 0);
}

// ============================================================================
// Concrete Commands Test Suite (Audit Item 3.10)
// ============================================================================

class ConcreteCommandsTest : public ::testing::Test {
protected:
    ImGuiContext* m_imguiContext = nullptr;
    ax::NodeEditor::EditorContext* m_editorContext = nullptr;
    GameData testGameData;
    std::unique_ptr<FactoryGraph> graph;
    std::unique_ptr<UndoRedoManager> manager;

    void SetUp() override {
        m_imguiContext = ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ax::NodeEditor::Config cfg;
        m_editorContext = ax::NodeEditor::CreateEditor(&cfg);
        ax::NodeEditor::SetCurrentEditor(m_editorContext);

        testGameData.game.id = "test_game";
        testGameData.game.name = "TestGame";
        testGameData.game.data_version = "1.0";
        testGameData.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
        testGameData.units.default_rate = gamedata::RateUnit::PerSecond;
        gamedata::ensureV3CompatProfile(testGameData);

        gamedata::upsertResource(testGameData, "iron_ore", "Iron Ore");
        gamedata::upsertResource(testGameData, "iron_ingot", "Iron Ingot");
        gamedata::upsertResource(testGameData, "iron_plate", "Iron Plate");
        gamedata::upsertResource(testGameData, "screw", "Screw");

        gamedata::upsertMachine(testGameData, "miner", "Miner", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "smelter", "Smelter", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "constructor", "Constructor", 1.0, "v3_compat");

        gamedata::upsertRecipe(testGameData, "mine_ore", "Mine Iron Ore", 1.0, {"miner"},
                               {}, {{"iron_ore", 30.0}});
        gamedata::upsertRecipe(testGameData, "smelt_ingot", "Smelt Iron Ingot", 1.0, {"smelter"},
                               {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}});
        gamedata::upsertRecipe(testGameData, "make_plates", "Make Plates", 1.0, {"constructor"},
                               {{"iron_ingot", 30.0}}, {{"iron_plate", 20.0}});

        graph = std::make_unique<FactoryGraph>(testGameData);
        manager = std::make_unique<UndoRedoManager>(10);
    }

    void TearDown() override {
        manager.reset();
        graph.reset();
        ax::NodeEditor::SetCurrentEditor(nullptr);
        if (m_editorContext) {
            ax::NodeEditor::DestroyEditor(m_editorContext);
            m_editorContext = nullptr;
        }
        if (m_imguiContext) {
            ImGui::DestroyContext(m_imguiContext);
            m_imguiContext = nullptr;
        }
    }
};

TEST_F(ConcreteCommandsTest, AddNodeCommand_Standalone_UndoRedo) {
    auto cmd = std::make_unique<AddNodeCommand>("Mine Iron Ore", "mine_ore", (uint64_t)-1, Vec2{100.0f, 200.0f});
    EXPECT_EQ(cmd->getDescription(), "Add Node: Mine Iron Ore");
    EXPECT_TRUE(cmd->getFlags().needsSolve);
    EXPECT_TRUE(cmd->getFlags().needsRebuild);

    manager->executeCommand(std::move(cmd), *graph);

    ASSERT_EQ(graph->getNodes().size(), 1);
    uint64_t nodeId = graph->getNodes()[0].id;
    const Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->name, "Mine Iron Ore");
    EXPECT_EQ(node->selected_recipe_key, "mine_ore");
    EXPECT_EQ(node->output_ports.size(), 1);
    EXPECT_FLOAT_EQ(node->position.x, 100.0f);
    EXPECT_FLOAT_EQ(node->position.y, 200.0f);

    // Undo: node and its ports should be removed
    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());

    // Redo: node and its ports should be restored with identical ID and position
    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1);
    ASSERT_NE(graph->getNode(nodeId), nullptr);
    EXPECT_EQ(graph->getNode(nodeId)->output_ports.size(), 1);
    const Vec2 pos = graph->getNode(nodeId)->position;
    EXPECT_FLOAT_EQ(pos.x, 100.0f);
    EXPECT_FLOAT_EQ(pos.y, 200.0f);
}

TEST_F(ConcreteCommandsTest, AddNodeCommand_ConnectedToExistingPort_UndoRedo) {
    uint64_t minerId = graph->addNode("Mine Iron Ore", "mine_ore");
    Node* minerNode = graph->getNode(minerId);
    ASSERT_NE(minerNode, nullptr);
    ASSERT_FALSE(minerNode->output_ports.empty());
    uint64_t minerOutPort = minerNode->output_ports[0];

    // Add smelter connected to miner's output port
    auto cmd = std::make_unique<AddNodeCommand>("Smelt Iron Ingot", "smelt_ingot", minerOutPort, Vec2{350.0f, 200.0f});
    manager->executeCommand(std::move(cmd), *graph);

    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);

    const Connection& conn = graph->getConnections()[0];
    EXPECT_EQ(conn.from_port, minerOutPort);
    uint64_t smelterId = (graph->getNodes()[0].id == minerId) ? graph->getNodes()[1].id : graph->getNodes()[0].id;
    EXPECT_EQ(conn.to_port, graph->getNode(smelterId)->input_ports[0]);
    EXPECT_EQ(conn.resource_key, "iron_ore");

    // Undo: smelter and connection removed, miner remains
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_NE(graph->getNode(minerId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty());

    // Redo: smelter and connection restored
    manager->redo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnections()[0].from_port, minerOutPort);
    EXPECT_EQ(graph->getConnections()[0].to_port, graph->getNode(smelterId)->input_ports[0]);
}

TEST_F(ConcreteCommandsTest, RemoveNodeCommand_UndoRedo) {
    uint64_t minerId = graph->addNode("Mine Iron Ore", "mine_ore");
    uint64_t smelterId = graph->addNode("Smelt Iron Ingot", "smelt_ingot");
    uint64_t outPort = graph->getNode(minerId)->output_ports[0];
    uint64_t inPort = graph->getNode(smelterId)->input_ports[0];
    uint64_t connId = graph->addConnection(outPort, inPort);
    ASSERT_NE(connId, (uint64_t)-1);
    graph->setNodePosition(minerId, Vec2{150.0f, 250.0f});

    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);

    auto cmd = std::make_unique<RemoveNodeCommand>(minerId);
    EXPECT_TRUE(cmd->getFlags().needsSolve);
    EXPECT_TRUE(cmd->getFlags().needsRebuild);

    manager->executeCommand(std::move(cmd), *graph);
    EXPECT_EQ(manager->getUndoDescription(), "Remove Node: Mine Iron Ore");

    // Miner and connection should be gone
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_EQ(graph->getNode(minerId), nullptr);
    EXPECT_NE(graph->getNode(smelterId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty());

    // Undo: miner and connection should be restored
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 2);
    EXPECT_NE(graph->getNode(minerId), nullptr);
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnections()[0].from_port, outPort);
    EXPECT_EQ(graph->getConnections()[0].to_port, inPort);
    const Vec2 pos = graph->getNode(minerId)->position;
    EXPECT_FLOAT_EQ(pos.x, 150.0f);
    EXPECT_FLOAT_EQ(pos.y, 250.0f);

    // Redo: miner and connection removed again
    manager->redo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_EQ(graph->getNode(minerId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty());
}

TEST_F(ConcreteCommandsTest, RemoveNodeCommand_MultiPortNode_UndoRedo) {
    // Test removing a middle node that has both input and output ports & connections
    uint64_t minerId = graph->addNode("Miner", "mine_ore");
    uint64_t smelterId = graph->addNode("Smelter", "smelt_ingot");
    uint64_t constructorId = graph->addNode("Constructor", "make_plates");

    uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    uint64_t smelterIn = graph->getNode(smelterId)->input_ports[0];
    uint64_t smelterOut = graph->getNode(smelterId)->output_ports[0];
    uint64_t constructorIn = graph->getNode(constructorId)->input_ports[0];

    uint64_t conn1 = graph->addConnection(minerOut, smelterIn);
    uint64_t conn2 = graph->addConnection(smelterOut, constructorIn);

    ASSERT_EQ(graph->getNodes().size(), 3);
    ASSERT_EQ(graph->getConnections().size(), 2);

    // Remove the middle node (Smelter) which has both input and output ports & connections
    auto cmd = std::make_unique<RemoveNodeCommand>(smelterId);
    manager->executeCommand(std::move(cmd), *graph);

    EXPECT_EQ(manager->getUndoDescription(), "Remove Node: Smelter");
    EXPECT_EQ(graph->getNodes().size(), 2);
    EXPECT_EQ(graph->getNode(smelterId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty()); // Both connections touching smelter removed

    // Undo: Smelter, its ports, and both connections are restored
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 3);
    EXPECT_NE(graph->getNode(smelterId), nullptr);
    ASSERT_EQ(graph->getConnections().size(), 2);
    EXPECT_EQ(graph->getConnections()[0].from_port, minerOut);
    EXPECT_EQ(graph->getConnections()[0].to_port, smelterIn);
    EXPECT_EQ(graph->getConnections()[1].from_port, smelterOut);
    EXPECT_EQ(graph->getConnections()[1].to_port, constructorIn);

    // Redo: Smelter and connections removed again
    manager->redo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 2);
    EXPECT_EQ(graph->getNode(smelterId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty());
}

TEST_F(ConcreteCommandsTest, PasteCommand_InternalConnections_UndoRedo) {
    CopyBuffer buffer;
    Node n1;
    n1.id = 100;
    n1.name = "Miner Copy";
    n1.selected_recipe_key = "mine_ore";
    n1.output_ports = {1001};
    n1.position = Vec2{50.0f, 60.0f};
    buffer.nodes[100] = n1;

    Port p1;
    p1.id = 1001;
    p1.node_id = 100;
    p1.resource_key = "iron_ore";
    p1.user_constraint = 42.0;
    buffer.ports[1001] = p1;

    Node n2;
    n2.id = 200;
    n2.name = "Smelter Copy";
    n2.selected_recipe_key = "smelt_ingot";
    n2.input_ports = {2001};
    n2.output_ports = {2002};
    n2.position = Vec2{250.0f, 60.0f};
    buffer.nodes[200] = n2;

    Port p2;
    p2.id = 2001;
    p2.node_id = 200;
    p2.resource_key = "iron_ore";
    buffer.ports[2001] = p2;

    Port p3;
    p3.id = 2002;
    p3.node_id = 200;
    p3.resource_key = "iron_ingot";
    buffer.ports[2002] = p3;

    Connection conn;
    conn.id = 3001;
    conn.from_port = 1001;
    conn.to_port = 2001;
    conn.resource_key = "iron_ore";
    buffer.connections.insert(conn);

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    EXPECT_EQ(pasteCmd->getDescription(), "Pasted 2 nodes");
    EXPECT_TRUE(pasteCmd->getFlags().needsSolve);
    EXPECT_TRUE(pasteCmd->getFlags().needsRebuild);

    manager->executeCommand(std::move(pasteCmd), *graph);

    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);

    // Verify user constraint was preserved on pasted miner's port
    bool constraintPreserved = false;
    for (const auto& port : graph->getPorts()) {
        if (port.resource_key == "iron_ore" && !graph->isInputPort(port.id)) {
            if (port.user_constraint == 42.0) {
                constraintPreserved = true;
            }
        }
    }
    EXPECT_TRUE(constraintPreserved);

    // Undo: all pasted nodes and connections removed
    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());
    EXPECT_TRUE(graph->getConnections().empty());

    // Redo: all pasted nodes and connections restored
    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);
}

TEST_F(ConcreteCommandsTest, PasteCommand_EmptyBuffer) {
    CopyBuffer emptyBuffer;
    EXPECT_TRUE(emptyBuffer.isEmpty());

    auto pasteCmd = std::make_unique<PasteCommand>(emptyBuffer, false);
    manager->executeCommand(std::move(pasteCmd), *graph);
    EXPECT_TRUE(graph->getNodes().empty());

    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());

    manager->redo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
}

TEST_F(ConcreteCommandsTest, AddAndRemoveConnectionCommand_UndoRedo) {
    uint64_t n1 = graph->addNode("Miner", "mine_ore");
    uint64_t n2 = graph->addNode("Smelter", "smelt_ingot");
    uint64_t pOut = graph->getNode(n1)->output_ports[0];
    uint64_t pIn = graph->getNode(n2)->input_ports[0];

    // AddConnectionCommand
    auto addConnCmd = std::make_unique<AddConnectionCommand>(pOut, pIn);
    EXPECT_EQ(addConnCmd->getDescription(), "Add Connection: " + std::to_string(pOut) + " -> " + std::to_string(pIn));
    EXPECT_TRUE(addConnCmd->getFlags().needsSolve);
    EXPECT_FALSE(addConnCmd->getFlags().needsRebuild);

    manager->executeCommand(std::move(addConnCmd), *graph);
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnections()[0].from_port, pOut);
    EXPECT_EQ(graph->getConnections()[0].to_port, pIn);

    // Undo AddConnection
    manager->undo(*graph);
    EXPECT_TRUE(graph->getConnections().empty());

    // Redo AddConnection
    manager->redo(*graph);
    ASSERT_EQ(graph->getConnections().size(), 1);

    // RemoveConnectionCommand
    auto remConnCmd = std::make_unique<RemoveConnectionCommand>(pOut, pIn);
    EXPECT_EQ(remConnCmd->getDescription(), "Remove Connection: " + std::to_string(pOut) + " -> " + std::to_string(pIn));
    EXPECT_TRUE(remConnCmd->getFlags().needsSolve);
    EXPECT_FALSE(remConnCmd->getFlags().needsRebuild);

    manager->executeCommand(std::move(remConnCmd), *graph);
    EXPECT_TRUE(graph->getConnections().empty());

    // Undo RemoveConnection
    manager->undo(*graph);
    ASSERT_EQ(graph->getConnections().size(), 1);

    // Redo RemoveConnection
    manager->redo(*graph);
    EXPECT_TRUE(graph->getConnections().empty());
}

TEST_F(ConcreteCommandsTest, RemoveNodeCommand_InvalidNodeId_UndoDoesNotCorruptGraph) {
    // Attempting to remove a nonexistent node ID should not mutate the graph,
    // and subsequent undo must be a safe no-op that never creates a dummy node ID 0.
    EXPECT_TRUE(graph->getNodes().empty());

    auto cmd = std::make_unique<RemoveNodeCommand>(99999);
    manager->executeCommand(std::move(cmd), *graph);

    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());

    // Undo should be a safe no-op
    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());

    // Redo should also be a safe no-op
    manager->redo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());
}

TEST_F(ConcreteCommandsTest, RemoveNodeCommand_MultipleUndoRedoCycles) {
    uint64_t minerId = graph->addNode("Miner", "mine_ore");
    uint64_t smelterId = graph->addNode("Smelter", "smelt_ingot");
    uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    uint64_t smelterIn = graph->getNode(smelterId)->input_ports[0];
    uint64_t connId = graph->addConnection(minerOut, smelterIn);
    ASSERT_NE(connId, (uint64_t)-1);

    auto cmd = std::make_unique<RemoveNodeCommand>(minerId);
    manager->executeCommand(std::move(cmd), *graph);

    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_TRUE(graph->getConnections().empty());

    // Verify multiple cycles of undo -> redo
    for (int cycle = 0; cycle < 3; ++cycle) {
        manager->undo(*graph);
        EXPECT_EQ(graph->getNodes().size(), 2);
        EXPECT_EQ(graph->getConnections().size(), 1);
        EXPECT_NE(graph->getNode(minerId), nullptr);
        EXPECT_EQ(graph->getConnections()[0].from_port, minerOut);
        EXPECT_EQ(graph->getConnections()[0].to_port, smelterIn);

        manager->redo(*graph);
        EXPECT_EQ(graph->getNodes().size(), 1);
        EXPECT_EQ(graph->getNode(minerId), nullptr);
        EXPECT_TRUE(graph->getConnections().empty());
    }

    // Final undo to confirm state restoration
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 2);
    EXPECT_EQ(graph->getConnections().size(), 1);
}

TEST_F(ConcreteCommandsTest, PasteCommand_ExternalConnections_UndoRedo) {
    // 1. Create upstream Miner in the graph
    uint64_t minerId = graph->addNode("Miner", "mine_ore");
    uint64_t minerOutPort = graph->getNode(minerId)->output_ports[0];

    // 2. Prepare CopyBuffer with Smelter, whose input port is wired to the upstream miner's port
    CopyBuffer buffer;
    Node smelterCopy;
    smelterCopy.id = 200;
    smelterCopy.name = "Smelter";
    smelterCopy.selected_recipe_key = "smelt_ingot";
    smelterCopy.input_ports = {2001};
    smelterCopy.output_ports = {2002};
    smelterCopy.position = Vec2{300.0f, 100.0f};
    buffer.nodes[200] = smelterCopy;

    Port pIn;
    pIn.id = 2001;
    pIn.node_id = 200;
    pIn.resource_key = "iron_ore";
    buffer.ports[2001] = pIn;

    Port pOut;
    pOut.id = 2002;
    pOut.node_id = 200;
    pOut.resource_key = "iron_ingot";
    buffer.ports[2002] = pOut;

    // External connection from minerOutPort (not in buffer) to smelterCopy input (in buffer)
    Connection conn;
    conn.id = 5001;
    conn.from_port = minerOutPort;
    conn.to_port = 2001;
    conn.resource_key = "iron_ore";
    buffer.connections.insert(conn);

    // Paste with mapExternalConnections = true
    auto pasteCmd = std::make_unique<PasteCommand>(buffer, true);
    manager->executeCommand(std::move(pasteCmd), *graph);

    // Graph should now have 2 nodes (original miner + pasted smelter) and 1 connection
    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnections()[0].from_port, minerOutPort);

    // Undo: pasted smelter and the external connection are removed; miner remains untouched
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_NE(graph->getNode(minerId), nullptr);
    EXPECT_TRUE(graph->getConnections().empty());

    // Redo: pasted smelter and external connection restored
    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 2);
    ASSERT_EQ(graph->getConnections().size(), 1);
    EXPECT_EQ(graph->getConnections()[0].from_port, minerOutPort);

    // Undo again to confirm multi-cycle stability
    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 1);
    EXPECT_TRUE(graph->getConnections().empty());
}

TEST_F(ConcreteCommandsTest, PasteCommand_MultipleUndoRedoCycles) {
    CopyBuffer buffer;
    Node n;
    n.id = 50;
    n.name = "Miner Node";
    n.selected_recipe_key = "mine_ore";
    n.output_ports = {501};
    n.position = Vec2{10.0f, 20.0f};
    buffer.nodes[50] = n;

    Port p;
    p.id = 501;
    p.node_id = 50;
    p.resource_key = "iron_ore";
    buffer.ports[501] = p;

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    manager->executeCommand(std::move(pasteCmd), *graph);
    ASSERT_EQ(graph->getNodes().size(), 1);

    for (int i = 0; i < 3; ++i) {
        manager->undo(*graph);
        EXPECT_TRUE(graph->getNodes().empty());
        EXPECT_TRUE(graph->getPorts().empty());

        manager->redo(*graph);
        EXPECT_EQ(graph->getNodes().size(), 1);
        EXPECT_EQ(graph->getPorts().size(), 1);
    }
}

TEST_F(ConcreteCommandsTest, AddNodeCommand_MultipleUndoRedoCycles) {
    auto cmd = std::make_unique<AddNodeCommand>("Mine Iron Ore", "mine_ore", (uint64_t)-1, Vec2{100.0f, 200.0f});
    manager->executeCommand(std::move(cmd), *graph);
    ASSERT_EQ(graph->getNodes().size(), 1);
    uint64_t nodeId = graph->getNodes()[0].id;

    for (int i = 0; i < 3; ++i) {
        manager->undo(*graph);
        EXPECT_TRUE(graph->getNodes().empty());

        manager->redo(*graph);
        ASSERT_EQ(graph->getNodes().size(), 1);
        EXPECT_EQ(graph->getNodes()[0].id, nodeId);
    }
}

TEST_F(ConcreteCommandsTest, AddAndRemoveConnectionCommand_MultipleUndoRedoCycles) {
    uint64_t n1 = graph->addNode("Miner", "mine_ore");
    uint64_t n2 = graph->addNode("Smelter", "smelt_ingot");
    uint64_t pOut = graph->getNode(n1)->output_ports[0];
    uint64_t pIn = graph->getNode(n2)->input_ports[0];

    auto addCmd = std::make_unique<AddConnectionCommand>(pOut, pIn);
    manager->executeCommand(std::move(addCmd), *graph);
    ASSERT_EQ(graph->getConnections().size(), 1);

    for (int i = 0; i < 3; ++i) {
        manager->undo(*graph);
        EXPECT_TRUE(graph->getConnections().empty());

        manager->redo(*graph);
        ASSERT_EQ(graph->getConnections().size(), 1);
    }
}

TEST_F(ConcreteCommandsTest, PasteCommand_PreservesMachineClockMultiplier_UndoRedo) {
    CopyBuffer buffer;
    Node n;
    n.id = 500;
    n.name = "Plates Node";
    n.selected_recipe_key = "make_plates";
    n.machine_key = "constructor";
    n.params["clock"] = gamedata::ParamValue{175.0};
    n.params["output_mult"] = gamedata::ParamValue{250.0};
    n.position = Vec2{100.0f, 150.0f};
    buffer.nodes[500] = n;

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    manager->executeCommand(std::move(pasteCmd), *graph);

    ASSERT_EQ(graph->getNodes().size(), 1);
    const Node& pasted = graph->getNodes()[0];
    EXPECT_EQ(pasted.machine_key, "constructor");
    ASSERT_TRUE(pasted.params.count("clock"));
    ASSERT_TRUE(pasted.params.count("output_mult"));
    EXPECT_DOUBLE_EQ(pasted.params.at("clock").asNumber(), 175.0);
    EXPECT_DOUBLE_EQ(pasted.params.at("output_mult").asNumber(), 250.0);

    // Undo
    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());

    // Redo
    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1);
    const Node& redone = graph->getNodes()[0];
    EXPECT_EQ(redone.machine_key, "constructor");
    ASSERT_TRUE(redone.params.count("clock"));
    ASSERT_TRUE(redone.params.count("output_mult"));
    EXPECT_DOUBLE_EQ(redone.params.at("clock").asNumber(), 175.0);
    EXPECT_DOUBLE_EQ(redone.params.at("output_mult").asNumber(), 250.0);
}

TEST_F(ConcreteCommandsTest, PasteCommand_NodeWithMorePortsThanClipboard_RestoresAllPortsOnRedo) {
    CopyBuffer buffer;
    Node n;
    n.id = 700;
    n.name = "Plates Node";
    n.selected_recipe_key = "make_plates"; // has 1 input port and 1 output port
    // Clipboard node has 0 input and 0 output ports (fewer than the recipe has)
    n.position = Vec2{100.0f, 150.0f};
    buffer.nodes[700] = n;

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    manager->executeCommand(std::move(pasteCmd), *graph);

    ASSERT_EQ(graph->getNodes().size(), 1);
    const Node& pasted = graph->getNodes()[0];
    ASSERT_EQ(pasted.input_ports.size(), 1);
    ASSERT_EQ(pasted.output_ports.size(), 1);
    uint64_t inPortId = pasted.input_ports[0];
    uint64_t outPortId = pasted.output_ports[0];
    EXPECT_NE(graph->getPort(inPortId), nullptr);
    EXPECT_NE(graph->getPort(outPortId), nullptr);

    // Undo removes node and ports
    manager->undo(*graph);
    EXPECT_TRUE(graph->getNodes().empty());
    EXPECT_TRUE(graph->getPorts().empty());

    // Redo must restore all ports in graph->m_ports
    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1);
    EXPECT_EQ(graph->getPorts().size(), 2);
    EXPECT_NE(graph->getPort(inPortId), nullptr);
    EXPECT_NE(graph->getPort(outPortId), nullptr);
}

TEST_F(ConcreteCommandsTest, PasteCommand_MissingNodePosition_DoesNotThrow) {
    CopyBuffer buffer;
    Node n;
    n.id = 600;
    n.name = "Plates Node";
    n.selected_recipe_key = "make_plates";
    buffer.nodes[600] = n;

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    EXPECT_NO_THROW(manager->executeCommand(std::move(pasteCmd), *graph));
    ASSERT_EQ(graph->getNodes().size(), 1);
}

// ============================================================================
// Headless Execution (No ax::NodeEditor Context) Tests - Bug Audit Run 1 Finding 1
// ============================================================================

class HeadlessUndoRedoTest : public ::testing::Test {
protected:
    GameData testGameData;
    std::unique_ptr<FactoryGraph> graph;
    std::unique_ptr<UndoRedoManager> manager;

    void SetUp() override {
        // Ensure no active ax::NodeEditor context exists
        ax::NodeEditor::SetCurrentEditor(nullptr);

        testGameData.game.id = "test_headless";
        testGameData.game.name = "TestGame";
        testGameData.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
        gamedata::ensureV3CompatProfile(testGameData);

        gamedata::upsertResource(testGameData, "iron_ore", "Iron Ore");
        gamedata::upsertResource(testGameData, "iron_ingot", "Iron Ingot");
        gamedata::upsertResource(testGameData, "iron_plate", "Iron Plate");

        gamedata::upsertMachine(testGameData, "miner", "Miner", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "smelter", "Smelter", 1.0, "v3_compat");
        gamedata::upsertMachine(testGameData, "constructor", "Constructor", 1.0, "v3_compat");

        gamedata::upsertRecipe(testGameData, "mine_ore", "Mine Iron Ore", 1.0, {"miner"},
                               {}, {{"iron_ore", 30.0}});
        gamedata::upsertRecipe(testGameData, "smelt_ingot", "Smelt Iron Ingot", 1.0, {"smelter"},
                               {{"iron_ore", 30.0}}, {{"iron_ingot", 30.0}});

        graph = std::make_unique<FactoryGraph>(testGameData);
        manager = std::make_unique<UndoRedoManager>(10);
    }

    void TearDown() override {
        manager.reset();
        graph.reset();
        ax::NodeEditor::SetCurrentEditor(nullptr);
    }
};

TEST_F(HeadlessUndoRedoTest, AddNodeCommand_WithoutEditorContext_SetsAndRestoresPosition) {
    auto cmd = std::make_unique<AddNodeCommand>("Mine Iron Ore", "mine_ore", (uint64_t)-1, Vec2{100.0f, 200.0f});
    manager->executeCommand(std::move(cmd), *graph);
    ASSERT_EQ(graph->getNodes().size(), 1u);
    const uint64_t nodeId = graph->getNodes()[0].id;
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{100.0f, 200.0f}));

    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 0u);

    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1u);
    ASSERT_NE(graph->getNode(nodeId), nullptr);
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{100.0f, 200.0f}));
}

TEST_F(HeadlessUndoRedoTest, RemoveNodeCommand_WithoutEditorContext_PreservesPosition) {
    uint64_t nodeId = graph->addNode("Mine Iron Ore", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(nodeId, Vec2{320.0f, -140.0f}));
    auto cmd = std::make_unique<RemoveNodeCommand>(nodeId);
    manager->executeCommand(std::move(cmd), *graph);
    EXPECT_EQ(graph->getNodes().size(), 0u);

    manager->undo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1u);
    ASSERT_NE(graph->getNode(nodeId), nullptr);
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{320.0f, -140.0f}));
}

TEST_F(HeadlessUndoRedoTest, MoveNodeCommand_WithoutEditorContext_UpdatesAndRestoresPosition) {
    uint64_t nodeId = graph->addNode("Mine Iron Ore", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(nodeId, Vec2{10.0f, 20.0f}));

    auto cmd = std::make_unique<MoveNodeCommand>(nodeId, Vec2{10.0f, 20.0f}, Vec2{110.0f, 220.0f});
    manager->executeCommand(std::move(cmd), *graph);
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{110.0f, 220.0f}));

    manager->undo(*graph);
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{10.0f, 20.0f}));

    manager->redo(*graph);
    EXPECT_EQ(graph->getNode(nodeId)->position, (Vec2{110.0f, 220.0f}));
}

TEST_F(HeadlessUndoRedoTest, PasteCommand_WithoutEditorContext_CentersAroundAnchorAndUndoes) {
    CopyBuffer buffer;
    Node n1;
    n1.id = 100;
    n1.name = "Mine Iron Ore 1";
    n1.selected_recipe_key = "mine_ore";
    n1.position = Vec2{0.0f, 0.0f};
    buffer.nodes[100] = n1;

    Node n2;
    n2.id = 101;
    n2.name = "Mine Iron Ore 2";
    n2.selected_recipe_key = "mine_ore";
    n2.position = Vec2{200.0f, 100.0f};
    buffer.nodes[101] = n2;

    // Original center = (100, 50); anchor = (500, 300) -> offset = (+400, +250)
    // Expected pasted positions: (400, 250) and (600, 350)
    auto cmd = std::make_unique<PasteCommand>(buffer, false, Vec2{500.0f, 300.0f});
    manager->executeCommand(std::move(cmd), *graph);
    ASSERT_EQ(graph->getNodes().size(), 2u);

    auto findPosByName = [&](const std::string& name) -> Vec2 {
        for (const auto& n : graph->getNodes()) {
            if (n.name == name) return n.position;
        }
        return Vec2{-9999.0f, -9999.0f};
    };
    EXPECT_EQ(findPosByName("Mine Iron Ore 1"), (Vec2{400.0f, 250.0f}));
    EXPECT_EQ(findPosByName("Mine Iron Ore 2"), (Vec2{600.0f, 350.0f}));

    manager->undo(*graph);
    EXPECT_EQ(graph->getNodes().size(), 0u);

    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 2u);
    EXPECT_EQ(findPosByName("Mine Iron Ore 1"), (Vec2{400.0f, 250.0f}));
    EXPECT_EQ(findPosByName("Mine Iron Ore 2"), (Vec2{600.0f, 350.0f}));
}

TEST_F(ConcreteCommandsTest, SetPortConstraintModeCommand_UndoRedo) {
    uint64_t n1 = graph->addNode("Miner", "mine_ore");
    uint64_t portId = graph->getNode(n1)->output_ports[0];
    ASSERT_EQ(graph->getPort(portId)->constraint_mode, ConstraintMode::AUTO);

    auto cmd = std::make_unique<SetPortConstraintModeCommand>(portId, ConstraintMode::AUTO, ConstraintMode::PUSH);
    manager->executeCommand(std::move(cmd), *graph);
    EXPECT_EQ(graph->getPort(portId)->constraint_mode, ConstraintMode::PUSH);

    manager->undo(*graph);
    EXPECT_EQ(graph->getPort(portId)->constraint_mode, ConstraintMode::AUTO);

    manager->redo(*graph);
    EXPECT_EQ(graph->getPort(portId)->constraint_mode, ConstraintMode::PUSH);
}

TEST_F(ConcreteCommandsTest, PasteCommand_PreservesPortConstraintAndMode_UndoRedo) {
    uint64_t n1 = graph->addNode("Smelter", "smelt_ingot");
    Node* origNode = graph->getNode(n1);
    ASSERT_NE(origNode, nullptr);
    uint64_t inPortId = origNode->input_ports[0];
    uint64_t outPortId = origNode->output_ports[0];
    graph->setPortConstraint(inPortId, 45.0, ConstraintMode::PUSH);
    graph->setPortConstraint(outPortId, 30.0, ConstraintMode::LIMIT);

    CopyBuffer buffer;
    origNode->position = Vec2{10.0f, 20.0f};
    buffer.nodes[n1] = *origNode;
    buffer.ports[inPortId] = *graph->getPort(inPortId);
    buffer.ports[outPortId] = *graph->getPort(outPortId);

    auto pasteCmd = std::make_unique<PasteCommand>(buffer, false);
    manager->executeCommand(std::move(pasteCmd), *graph);
    ASSERT_EQ(graph->getNodes().size(), 2);

    const Node& pastedNode = graph->getNodes()[1];
    const Port* pastedIn = graph->getPort(pastedNode.input_ports[0]);
    const Port* pastedOut = graph->getPort(pastedNode.output_ports[0]);
    ASSERT_NE(pastedIn, nullptr);
    ASSERT_NE(pastedOut, nullptr);
    EXPECT_DOUBLE_EQ(pastedIn->user_constraint, 45.0);
    EXPECT_EQ(pastedIn->constraint_mode, ConstraintMode::PUSH);
    EXPECT_DOUBLE_EQ(pastedOut->user_constraint, 30.0);
    EXPECT_EQ(pastedOut->constraint_mode, ConstraintMode::LIMIT);

    manager->undo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 1);

    manager->redo(*graph);
    ASSERT_EQ(graph->getNodes().size(), 2);
    const Node& redoneNode = graph->getNodes()[1];
    EXPECT_EQ(graph->getPort(redoneNode.input_ports[0])->constraint_mode, ConstraintMode::PUSH);
    EXPECT_EQ(graph->getPort(redoneNode.output_ports[0])->constraint_mode, ConstraintMode::LIMIT);
}

// ============================================================================
// GameData v4 Undo/Redo Command Tests (Params, Machine Extra Ports, Recipe, Globals, RateUnit)
// ============================================================================

TEST(UndoRedoV4CommandsTest, ChangeNodeParam_ChangeMachine_ChangeRecipe_SetGlobal_SetRateUnit) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "test_undo_v4", "name": "Test Undo V4", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" },
            { "id": "coal", "name": "Coal" }
        ],
        "globals": {
            "belt_tier": { "label": "Belt Tier", "type": "int", "default": 1, "min": 1, "max": 5 }
        },
        "parameters": {
            "clock": { "label": "Clock", "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 },
            "enable_out": { "label": "Enable Out", "type": "bool", "default": true }
        },
        "profiles": {
            "burner_prof": {
                "params": ["clock", "enable_out"],
                "craft_time": "recipe.time / (param.clock / 100.0)",
                "input_amount": "port.amount",
                "output_amount": "port.amount",
                "extra_ports": [
                    { "id": "fuel", "dir": "in", "resource": "coal", "amount": "1.0" }
                ]
            },
            "elec_prof": {
                "params": ["clock", "enable_out"],
                "craft_time": "recipe.time / (param.clock / 100.0)",
                "input_amount": "port.amount",
                "output_amount": "port.amount"
            }
        },
        "machines": [
            { "id": "burner_smelter", "name": "Burner Smelter", "profile": "burner_prof" },
            { "id": "elec_smelter", "name": "Elec Smelter", "profile": "elec_prof" }
        ],
        "recipes": [
            {
                "id": "mine_coal", "name": "Mine Coal", "time": 1.0, "machines": ["elec_smelter"],
                "in": [], "out": [{ "res": "coal", "amount": 10.0 }]
            },
            {
                "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["burner_smelter", "elec_smelter"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0, "enabled": "param.enable_out" }]
            },
            {
                "id": "alt_smelt", "name": "Alt Smelt", "time": 1.0, "machines": ["elec_smelter"],
                "in": [{ "res": "iron_ore", "amount": 2.0 }],
                "out": [{ "res": "iron_ingot", "amount": 3.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors[0].message);

    FactoryGraph g(pkg);
    UndoRedoManager mgr(20);

    uint64_t n_coal = g.addNode("Coal", "mine_coal");
    uint64_t n_smelt = g.addNode("Smelt", "smelt");
    uint64_t n_consumer = g.addNode("Consumer", "smelt");

    Port* p_coal_out = g.getPortBySlot(n_coal, "out:0");
    Port* p_smelt_fuel = g.getPortBySlot(n_smelt, "xin:fuel");
    Port* p_smelt_out = g.getPortBySlot(n_smelt, "out:0");
    ASSERT_NE(p_coal_out, nullptr);
    ASSERT_NE(p_smelt_fuel, nullptr);
    ASSERT_NE(p_smelt_out, nullptr);

    uint64_t fuel_port_id = p_smelt_fuel->id;
    g.setPortConstraint(fuel_port_id, 25.0, ConstraintMode::LIMIT);
    uint64_t c_fuel = g.addConnection(p_coal_out->id, fuel_port_id);
    ASSERT_NE(c_fuel, static_cast<uint64_t>(-1));

    // 1. ChangeNodeParamCommand: toggle enable_out -> false, then undo/redo
    auto paramCmd = std::make_unique<ChangeNodeParamCommand>(
        n_smelt, "enable_out", gamedata::ParamValue{true}, gamedata::ParamValue{false});
    mgr.executeCommand(std::move(paramCmd), g);
    EXPECT_FALSE(p_smelt_out->active);

    mgr.undo(g);
    EXPECT_TRUE(p_smelt_out->active);

    mgr.redo(g);
    EXPECT_FALSE(p_smelt_out->active);

    mgr.undo(g);
    EXPECT_TRUE(p_smelt_out->active);

    // 2. ChangeMachineCommand: switch burner_smelter -> elec_smelter (removes xin:fuel and c_fuel),
    //    then undo (restores xin:fuel with same port ID, constraint 25.0, and c_fuel wire!)
    auto macCmd = std::make_unique<ChangeMachineCommand>(n_smelt, "burner_smelter", "elec_smelter");
    mgr.executeCommand(std::move(macCmd), g);
    EXPECT_EQ(g.getNode(n_smelt)->machine_key, "elec_smelter");
    EXPECT_EQ(g.getPort(fuel_port_id), nullptr);
    EXPECT_EQ(g.getConnection(c_fuel), nullptr);

    mgr.undo(g);
    EXPECT_EQ(g.getNode(n_smelt)->machine_key, "burner_smelter");
    ASSERT_NE(g.getPort(fuel_port_id), nullptr);
    EXPECT_DOUBLE_EQ(g.getPort(fuel_port_id)->user_constraint, 25.0);
    EXPECT_EQ(g.getPort(fuel_port_id)->constraint_mode, ConstraintMode::LIMIT);
    ASSERT_NE(g.getConnection(c_fuel), nullptr);
    EXPECT_EQ(g.getConnection(c_fuel)->to_port, fuel_port_id);

    mgr.redo(g);
    EXPECT_EQ(g.getNode(n_smelt)->machine_key, "elec_smelter");
    EXPECT_EQ(g.getPort(fuel_port_id), nullptr);
    EXPECT_EQ(g.getConnection(c_fuel), nullptr);

    mgr.undo(g);
    ASSERT_NE(g.getPort(fuel_port_id), nullptr);
    ASSERT_NE(g.getConnection(c_fuel), nullptr);

    // 3. ChangeRecipeCommand: switch smelt -> alt_smelt, then undo/redo
    auto recCmd = std::make_unique<ChangeRecipeCommand>(n_smelt, "smelt", "alt_smelt");
    mgr.executeCommand(std::move(recCmd), g);
    EXPECT_EQ(g.getNode(n_smelt)->selected_recipe_key, "alt_smelt");
    EXPECT_EQ(g.getConnection(c_fuel), nullptr);

    mgr.undo(g);
    EXPECT_EQ(g.getNode(n_smelt)->selected_recipe_key, "smelt");
    ASSERT_NE(g.getPort(fuel_port_id), nullptr);
    ASSERT_NE(g.getConnection(c_fuel), nullptr);

    // 4. SetGlobalParamCommand: belt_tier 1 -> 4, then undo/redo
    auto globCmd = std::make_unique<SetGlobalParamCommand>(
        "belt_tier", gamedata::ParamValue{int64_t(1)}, gamedata::ParamValue{int64_t(4)});
    mgr.executeCommand(std::move(globCmd), g);
    ASSERT_TRUE(g.getGlobalParam("belt_tier").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("belt_tier")->asNumber(), 4.0);

    mgr.undo(g);
    ASSERT_TRUE(g.getGlobalParam("belt_tier").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("belt_tier")->asNumber(), 1.0);

    mgr.redo(g);
    ASSERT_TRUE(g.getGlobalParam("belt_tier").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("belt_tier")->asNumber(), 4.0);

    // 5. SetRateUnitCommand: PerSecond -> PerMinute, then undo/redo
    auto unitCmd = std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute);
    mgr.executeCommand(std::move(unitCmd), g);
    EXPECT_EQ(g.getRateUnit(), gamedata::RateUnit::PerMinute);

    mgr.undo(g);
    EXPECT_EQ(g.getRateUnit(), gamedata::RateUnit::PerSecond);

    mgr.redo(g);
    EXPECT_EQ(g.getRateUnit(), gamedata::RateUnit::PerMinute);
    (void)n_consumer;
}

TEST(UndoRedoV4Test, ChangeRecipeCommand_UndoRestoresUnresolvedNodeFallbackState) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "unresolved_undo_test", "name": "Unresolved Undo Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_ingot", "name": "Iron Ingot" }
        ],
        "profiles": {
            "std": {}
        },
        "machines": [
            { "id": "smelter", "name": "Smelter", "profile": "std" }
        ],
        "recipes": [
            {
                "id": "valid_smelt", "name": "Valid Smelt", "time": 1.0, "machines": ["smelter"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_ingot", "amount": 1.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    nlohmann::json projectJson = {
        {"game", {{"id", "unresolved_undo_test"}}},
        {"rate_unit", "s"},
        {"nodes", nlohmann::json::array({
            {
                {"id", 1},
                {"name", "Removed Node"},
                {"recipe", "removed_recipe"},
                {"machine", "removed_machine"},
                {"params", {{"old_param", 7}}},
                {"ports", {{"out:0", 77}}},
                {"custom_tag", "keep_me_verbatim"}
            },
            {
                {"id", 2},
                {"name", "Valid Consumer"},
                {"recipe", "valid_smelt"},
                {"machine", "smelter"},
                {"ports", {{"in:0", 88}, {"out:0", 89}}}
            }
        })},
        {"connections", nlohmann::json::array({
            {{"id", 10}, {"from_port", 77}, {"to_port", 88}}
        })},
        {"next_node_id", 3},
        {"next_port_id", 90},
        {"next_connection_id", 11}
    };

    FactoryGraph g(pkg);
    ASSERT_TRUE(g.deserialize(projectJson, pkg));
    ASSERT_TRUE(g.getNode(1)->is_unresolved);
    ASSERT_EQ(g.getNode(1)->unresolved_json["custom_tag"], "keep_me_verbatim");
    ASSERT_EQ(g.getConnection(10)->state, WireState::INACTIVE);

    UndoRedoManager mgr;
    auto recCmd = std::make_unique<ChangeRecipeCommand>(1, "removed_recipe", "valid_smelt");
    mgr.executeCommand(std::move(recCmd), g);

    EXPECT_FALSE(g.getNode(1)->is_unresolved);
    EXPECT_EQ(g.getNode(1)->selected_recipe_key, "valid_smelt");
    EXPECT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::OK);
    EXPECT_EQ(g.getConnection(10), nullptr);

    // Undo must restore is_unresolved, unresolved_json, unresolved port, and INACTIVE connection.
    mgr.undo(g);
    const Node* restored = g.getNode(1);
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->selected_recipe_key, "removed_recipe");
    EXPECT_EQ(restored->machine_key, "removed_machine");
    EXPECT_TRUE(restored->is_unresolved);
    EXPECT_EQ(restored->unresolved_json.value("custom_tag", ""), "keep_me_verbatim");
    EXPECT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::ERROR);
    ASSERT_NE(g.getPort(77), nullptr);
    EXPECT_TRUE(g.getPort(77)->is_unresolved);
    ASSERT_NE(g.getConnection(10), nullptr);
    EXPECT_EQ(g.getConnection(10)->state, WireState::INACTIVE);

    nlohmann::json saved = g.serialize();
    bool foundNode1 = false;
    for (const auto& nj : saved["nodes"]) {
        if (nj["id"] == 1) {
            foundNode1 = true;
            EXPECT_EQ(nj.value("recipe", ""), "removed_recipe");
            EXPECT_EQ(nj.value("custom_tag", ""), "keep_me_verbatim");
        }
    }
    EXPECT_TRUE(foundNode1);

    // Redo switches cleanly back to valid_smelt.
    mgr.redo(g);
    EXPECT_FALSE(g.getNode(1)->is_unresolved);
    EXPECT_EQ(g.getNode(1)->selected_recipe_key, "valid_smelt");
    EXPECT_EQ(g.getNodeEval(1)->status, gamedata::EvalStatus::OK);
}

TEST(UndoRedoV4Test, SetGlobalParamCommand_UndoWhenPreviouslyUnset) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "unset_global_undo_test", "name": "Unset Global Undo Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron", "name": "Iron" }
        ],
        "globals": {
            "difficulty": { "type": "int", "default": 1, "min": 1, "max": 5 }
        },
        "profiles": {
            "p": {
                "craft_time": "recipe.time",
                "output_amount": "port.amount * global.difficulty"
            }
        },
        "machines": [
            { "id": "m", "name": "M", "profile": "p" }
        ],
        "recipes": [
            {
                "id": "r", "name": "R", "time": 1.0, "machines": ["m"],
                "in": [],
                "out": [{ "res": "iron", "amount": 10.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    uint64_t nid = g.addNode("Node", "r");
    ASSERT_NE(nid, static_cast<uint64_t>(-1));
    ASSERT_EQ(g.getGlobals().count("difficulty"), 0u);
    ASSERT_TRUE(g.getGlobalParam("difficulty").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 1.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 10.0);

    UndoRedoManager mgr;
    auto cmd = std::make_unique<SetGlobalParamCommand>(
        "difficulty", std::optional<gamedata::ParamValue>{}, gamedata::ParamValue{int64_t(3)});
    mgr.executeCommand(std::move(cmd), g);

    EXPECT_EQ(g.getGlobals().count("difficulty"), 1u);
    ASSERT_TRUE(g.getGlobalParam("difficulty").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 3.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 30.0);
    EXPECT_TRUE(g.serialize()["globals"].contains("difficulty"));

    // Undo must remove the previously unset global and restore schema-default evaluation.
    mgr.undo(g);
    EXPECT_EQ(g.getGlobals().count("difficulty"), 0u);
    ASSERT_TRUE(g.getGlobalParam("difficulty").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 1.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 10.0);
    EXPECT_FALSE(g.serialize()["globals"].contains("difficulty"));

    // Redo re-applies the explicit global value.
    mgr.redo(g);
    EXPECT_EQ(g.getGlobals().count("difficulty"), 1u);
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 3.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 30.0);
}

TEST(UndoRedoV4Test, SetGlobalParamCommand_CreateClearAndUndoRedo) {
    const std::string pkg_json = R"({
        "schema_version": 4,
        "game": { "id": "clear_global_undo_test", "name": "Clear Global Undo Test" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "ore", "name": "Ore" },
            { "id": "plate", "name": "Plate" }
        ],
        "globals": {
            "difficulty": { "type": "int", "default": 1, "min": 1, "max": 5 }
        },
        "profiles": {
            "p": {
                "output_amount": "port.amount * global.difficulty"
            }
        },
        "machines": [
            { "id": "m", "name": "M", "profile": "p", "categories": ["c"] }
        ],
        "recipes": [
            { "id": "r", "name": "R", "category": "c", "time": 1, "in": [["ore", 1]], "out": [["plate", 10]] }
        ]
    })";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    uint64_t nid = g.addNode("Node", "r");
    ASSERT_NE(nid, static_cast<uint64_t>(-1));

    UndoRedoManager mgr;
    mgr.executeCommand(
        std::make_unique<SetGlobalParamCommand>("difficulty", std::optional<gamedata::ParamValue>{}, gamedata::ParamValue{int64_t(4)}),
        g);
    ASSERT_EQ(g.getGlobals().count("difficulty"), 1u);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 40.0);

    mgr.executeCommand(
        SetGlobalParamCommand::createClear("difficulty", g.getGlobals().at("difficulty")),
        g);
    EXPECT_EQ(g.getGlobals().count("difficulty"), 0u);
    ASSERT_TRUE(g.getGlobalParam("difficulty").has_value());
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 1.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 10.0);
    EXPECT_FALSE(g.serialize()["globals"].contains("difficulty"));

    mgr.undo(g);
    ASSERT_EQ(g.getGlobals().count("difficulty"), 1u);
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 4.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 40.0);
    EXPECT_TRUE(g.serialize()["globals"].contains("difficulty"));

    mgr.redo(g);
    EXPECT_EQ(g.getGlobals().count("difficulty"), 0u);
    EXPECT_DOUBLE_EQ(g.getGlobalParam("difficulty")->asNumber(), 1.0);
    EXPECT_DOUBLE_EQ(g.getPortBySlot(nid, "out:0")->amount_per_craft, 10.0);
    EXPECT_FALSE(g.serialize()["globals"].contains("difficulty"));
}

TEST(UndoRedoV4Test, AddNodeCommand_ExplicitMachineSelection_UndoRedoSymmetric) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "explicit_machine_place", "name": "Explicit Machine Place" },
        "units": { "recipe_time": "s", "default_rate": "s" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "steel_ingot", "name": "Steel Ingot" },
            { "id": "coolant", "name": "Coolant" }
        ],
        "parameters": {
            "parallels": { "label": "Parallels", "type": "int", "default": 4, "min": 1, "max": 256 }
        },
        "profiles": {
            "basic_bf": {
                "craft_time": "recipe.time"
            },
            "mega_bf": {
                "params": ["parallels"],
                "craft_time": "recipe.time / param.parallels",
                "extra_ports": [
                    { "id": "coolant", "dir": "in", "resource": "coolant", "amount": "10.0" }
                ]
            }
        },
        "machines": [
            { "id": "ebf",      "name": "Electric Blast Furnace", "profile": "basic_bf" },
            { "id": "mega_ebf", "name": "Mega Blast Furnace",     "profile": "mega_bf" },
            { "id": "volcanus", "name": "Volcanus",               "profile": "basic_bf", "speed": 2.0 },
            { "id": "macerator","name": "Macerator",              "profile": "basic_bf" }
        ],
        "recipes": [
            { "id": "smelt_steel", "name": "Steel Ingot", "time": 10.0,
              "machines": ["ebf", "mega_ebf", "volcanus"],
              "in": [{ "res": "iron_ore", "amount": 1.0 }],
              "out": [{ "res": "steel_ingot", "amount": 1.0 }] }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    UndoRedoManager mgr(20);

    // 1. Default placement (no explicit machine) selects the first compatible machine ("ebf").
    mgr.executeCommand(std::make_unique<AddNodeCommand>("Steel Ingot", "smelt_steel", static_cast<uint64_t>(-1), Vec2{0, 0}), g);
    ASSERT_EQ(g.getNodes().size(), 1u);
    EXPECT_EQ(g.getNodes()[0].machine_key, "ebf");
    EXPECT_EQ(g.getPortBySlot(g.getNodes()[0].id, "xin:coolant"), nullptr);

    // 2. Explicit placement with "mega_ebf" selects Mega Blast Furnace (with its extra port & param).
    mgr.executeCommand(std::make_unique<AddNodeCommand>("Steel Ingot", "smelt_steel", static_cast<uint64_t>(-1), Vec2{200, 0}, "mega_ebf"), g);
    ASSERT_EQ(g.getNodes().size(), 2u);
    const uint64_t megaNodeId = g.getNodes()[1].id;
    EXPECT_EQ(g.getNode(megaNodeId)->machine_key, "mega_ebf");
    ASSERT_NE(g.getPortBySlot(megaNodeId, "xin:coolant"), nullptr);
    const uint64_t coolantPortId = g.getPortBySlot(megaNodeId, "xin:coolant")->id;
    ASSERT_TRUE(g.getNodeParam(megaNodeId, "parallels").has_value());
    EXPECT_DOUBLE_EQ(g.getNodeParam(megaNodeId, "parallels")->asNumber(), 4.0);

    // 3. Undo removes the Mega Blast Furnace node; Redo restores exact node, machine, and extra port ID.
    mgr.undo(g);
    EXPECT_EQ(g.getNodes().size(), 1u);
    EXPECT_EQ(g.getNode(megaNodeId), nullptr);

    mgr.redo(g);
    ASSERT_EQ(g.getNodes().size(), 2u);
    ASSERT_NE(g.getNode(megaNodeId), nullptr);
    EXPECT_EQ(g.getNode(megaNodeId)->machine_key, "mega_ebf");
    ASSERT_NE(g.getPortBySlot(megaNodeId, "xin:coolant"), nullptr);
    EXPECT_EQ(g.getPortBySlot(megaNodeId, "xin:coolant")->id, coolantPortId);
    ASSERT_TRUE(g.getNodeParam(megaNodeId, "parallels").has_value());
    EXPECT_DOUBLE_EQ(g.getNodeParam(megaNodeId, "parallels")->asNumber(), 4.0);

    // 4. Explicit compatible machine overrides user preferred machine, while incompatible falls back to preferred.
    g.setMachinePreferred("mega_ebf", true);
    const uint64_t volcId = g.addNode("Steel Ingot", "smelt_steel", "volcanus");
    ASSERT_NE(volcId, static_cast<uint64_t>(-1));
    EXPECT_EQ(g.getNode(volcId)->machine_key, "volcanus");

    const uint64_t fallbackId = g.addNode("Steel Ingot", "smelt_steel", "macerator");
    ASSERT_NE(fallbackId, static_cast<uint64_t>(-1));
    EXPECT_EQ(g.getNode(fallbackId)->machine_key, "mega_ebf");
}

TEST(UndoRedoV4CommandsTest, FormulaSourceOfTruthMachineConstraintAndMuteCommands) {
    const std::string pkg_json = R"json({
        "schema_version": 4,
        "game": { "id": "undo_formula_test", "name": "Undo Formula Test" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "resources": [
            { "id": "iron_ore", "name": "Iron Ore" },
            { "id": "iron_plate", "name": "Iron Plate" }
        ],
        "globals": {
            "belt_speed": { "type": "number", "default": 60.0, "min": 1.0, "max": 10000.0 }
        },
        "parameters": {
            "clock": { "type": "number", "default": 100.0, "min": 1.0, "max": 250.0 }
        },
        "profiles": {
            "p": { "params": ["clock"], "craft_time": "recipe.time / (param.clock / 100.0)" }
        },
        "machines": [
            { "id": "m1", "name": "M1", "profile": "p" },
            { "id": "m2", "name": "M2", "profile": "p", "speed": 2.0 }
        ],
        "recipes": [
            {
                "id": "smelt", "name": "Smelt", "time": 2.0, "machines": ["m1", "m2"],
                "in": [{ "res": "iron_ore", "amount": 1.0 }],
                "out": [{ "res": "iron_plate", "amount": 1.0 }]
            }
        ]
    })json";

    gamedata::LoadReport report;
    gamedata::GamePackage pkg;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(pkg_json, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryGraph g(pkg);
    UndoRedoManager mgr(50);

    const uint64_t n1 = g.addNode("Smelt 1", "smelt", "m1");
    const uint64_t n2 = g.addNode("Smelt 2", "smelt", "m1");
    ASSERT_NE(n1, static_cast<uint64_t>(-1));
    ASSERT_NE(n2, static_cast<uint64_t>(-1));
    const uint64_t outPortId = g.getPortBySlot(n1, "out:0")->id;

    // 1. SetPortConstraintCommand formula + unit symmetry
    mgr.executeCommand(std::make_unique<SetPortConstraintCommand>(
        outPortId, "", gamedata::RateUnit::PerMinute, "144*16", gamedata::RateUnit::PerMinute), g);
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr, "144*16");
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(g.getPort(outPortId)->user_constraint, 2304.0 / 60.0, 1e-9);

    mgr.executeCommand(std::make_unique<SetPortConstraintCommand>(
        outPortId, "144*16", gamedata::RateUnit::PerMinute, "(144*16)/60", gamedata::RateUnit::PerSecond), g);
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr, "(144*16)/60");
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr_unit, gamedata::RateUnit::PerSecond);
    EXPECT_NEAR(g.getPort(outPortId)->user_constraint, 2304.0 / 60.0, 1e-9);

    mgr.undo(g);
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr, "144*16");
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr_unit, gamedata::RateUnit::PerMinute);

    mgr.redo(g);
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr, "(144*16)/60");
    EXPECT_EQ(g.getPort(outPortId)->constraint_expr_unit, gamedata::RateUnit::PerSecond);

    // 2. ChangeNodeParamCommand::forFormula & SetGlobalParamCommand::forFormula + createClear
    mgr.executeCommand(ChangeNodeParamCommand::forFormula(n1, "clock", std::nullopt, "100/3"), g);
    EXPECT_EQ(g.getNodeParamExpr(n1, "clock"), std::optional<std::string>("100/3"));
    EXPECT_NEAR(g.getNodeParam(n1, "clock")->asNumber(), 100.0 / 3.0, 1e-9);
    mgr.undo(g);
    EXPECT_FALSE(g.getNodeParamExpr(n1, "clock").has_value());
    mgr.redo(g);
    EXPECT_EQ(g.getNodeParamExpr(n1, "clock"), std::optional<std::string>("100/3"));

    mgr.executeCommand(SetGlobalParamCommand::forFormula("belt_speed", std::nullopt, "60*8"), g);
    EXPECT_EQ(g.getGlobalParamExpr("belt_speed"), std::optional<std::string>("60*8"));
    EXPECT_DOUBLE_EQ(g.getGlobalParam("belt_speed")->asNumber(), 480.0);

    mgr.executeCommand(SetGlobalParamCommand::createClear(
        "belt_speed", g.getGlobalParam("belt_speed"), g.getGlobalParamExpr("belt_speed")), g);
    EXPECT_FALSE(g.getGlobalParamExpr("belt_speed").has_value());
    mgr.undo(g);
    EXPECT_EQ(g.getGlobalParamExpr("belt_speed"), std::optional<std::string>("60*8"));
    EXPECT_DOUBLE_EQ(g.getGlobalParam("belt_speed")->asNumber(), 480.0);

    // 3. SetNodeMachineConstraintCommand (expr + mode)
    mgr.executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
        n1, "", "2*4", ConstraintMode::AUTO, ConstraintMode::TARGET), g);
    EXPECT_EQ(g.getNode(n1)->machine_constraint_expr, "2*4");
    EXPECT_DOUBLE_EQ(g.getNode(n1)->machine_constraint, 8.0);
    EXPECT_EQ(g.getNode(n1)->machine_constraint_mode, ConstraintMode::TARGET);
    mgr.undo(g);
    EXPECT_TRUE(g.getNode(n1)->machine_constraint_expr.empty());
    EXPECT_DOUBLE_EQ(g.getNode(n1)->machine_constraint, -1.0);
    EXPECT_EQ(g.getNode(n1)->machine_constraint_mode, ConstraintMode::AUTO);
    mgr.redo(g);
    EXPECT_EQ(g.getNode(n1)->machine_constraint_expr, "2*4");
    EXPECT_EQ(g.getNode(n1)->machine_constraint_mode, ConstraintMode::TARGET);

    // 4. ToggleNodeMutedCommand (single & composite)
    auto multiMute = std::make_unique<CompositeCommand>("Mute Nodes");
    multiMute->addCommand(std::make_unique<ToggleNodeMutedCommand>(n1, false, true));
    multiMute->addCommand(std::make_unique<ToggleNodeMutedCommand>(n2, false, true));
    mgr.executeCommand(std::move(multiMute), g);
    EXPECT_TRUE(g.getNode(n1)->muted);
    EXPECT_TRUE(g.getNode(n2)->muted);
    mgr.undo(g);
    EXPECT_FALSE(g.getNode(n1)->muted);
    EXPECT_FALSE(g.getNode(n2)->muted);
    mgr.redo(g);
    EXPECT_TRUE(g.getNode(n1)->muted);
    EXPECT_TRUE(g.getNode(n2)->muted);

    // 5. ChangeMachineCommand & PasteCommand preserve formulas, machine constraint, and mute
    mgr.executeCommand(std::make_unique<ChangeMachineCommand>(n1, "m1", "m2"), g);
    EXPECT_EQ(g.getNode(n1)->machine_key, "m2");
    EXPECT_EQ(g.getNodeParamExpr(n1, "clock"), std::optional<std::string>("100/3"));
    EXPECT_EQ(g.getNode(n1)->machine_constraint_expr, "2*4");
    EXPECT_TRUE(g.getNode(n1)->muted);
    mgr.undo(g);
    EXPECT_EQ(g.getNode(n1)->machine_key, "m1");
    EXPECT_EQ(g.getNodeParamExpr(n1, "clock"), std::optional<std::string>("100/3"));
    EXPECT_EQ(g.getNode(n1)->machine_constraint_expr, "2*4");
    EXPECT_TRUE(g.getNode(n1)->muted);

    CopyBuffer buf;
    buf.nodes[n1] = *g.getNode(n1);
    for (uint64_t pid : g.getNode(n1)->input_ports) buf.ports[pid] = *g.getPort(pid);
    for (uint64_t pid : g.getNode(n1)->output_ports) buf.ports[pid] = *g.getPort(pid);
    mgr.executeCommand(std::make_unique<PasteCommand>(buf, false), g);
    ASSERT_EQ(g.getNodes().size(), 3u);
    const Node& pasted = g.getNodes().back();
    EXPECT_EQ(g.getNodeParamExpr(pasted.id, "clock"), std::optional<std::string>("100/3"));
    EXPECT_EQ(pasted.machine_constraint_expr, "2*4");
    EXPECT_DOUBLE_EQ(pasted.machine_constraint, 8.0);
    EXPECT_EQ(pasted.machine_constraint_mode, ConstraintMode::TARGET);
    EXPECT_TRUE(pasted.muted);
    const Port* pastedOut = g.getPortBySlot(pasted.id, "out:0");
    ASSERT_NE(pastedOut, nullptr);
    EXPECT_EQ(pastedOut->constraint_expr, "(144*16)/60");
    EXPECT_EQ(pastedOut->constraint_expr_unit, gamedata::RateUnit::PerSecond);
}

// ============================================================================
// Subgraphs Task S.2: Full Headless Undo/Redo Commands & Recursive Clipboard Tests
// ============================================================================

namespace {

gamedata::GamePackage makeSubgraphUndoPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_undo_test", "name": "Subgraph Undo Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press", "name": "Press" }
      ],
      "recipes": [
        { "id": "mine", "name": "Mine", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "press_plate", "name": "Press Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok);
    return pkg;
}

} // namespace

TEST(SubgraphUndoTest, CreateRenameStyleMuteMovePortalAndCrossingWaypointsSymmetry) {
    FactoryGraph g(makeSubgraphUndoPackage());
    UndoRedoManager mgr;

    const uint64_t nMiner = g.addNode("Miner", "mine");
    const uint64_t pMinerOut = g.getNode(nMiner)->output_ports[0];

    // 1. CreateSubgraphCommand
    auto createCmd = std::make_unique<CreateSubgraphCommand>("Alpha", kRootSubgraphId, Vec2{100.0f, 50.0f});
    const CreateSubgraphCommand* rawCreate = createCmd.get();
    mgr.executeCommand(std::move(createCmd), g);
    const uint64_t sgId = rawCreate->getCreatedSubgraphId();
    ASSERT_NE(sgId, kRootSubgraphId);
    ASSERT_NE(g.getSubgraph(sgId), nullptr);
    EXPECT_EQ(g.getSubgraph(sgId)->name, "Alpha");
    EXPECT_EQ(g.getSubgraph(sgId)->position, (Vec2{100.0f, 50.0f}));

    mgr.undo(g);
    EXPECT_EQ(g.getSubgraph(sgId), nullptr);
    mgr.redo(g);
    ASSERT_NE(g.getSubgraph(sgId), nullptr);
    EXPECT_EQ(g.getSubgraph(sgId)->id, sgId);
    EXPECT_EQ(g.getSubgraph(sgId)->position, (Vec2{100.0f, 50.0f}));

    // 2. RenameSubgraphCommand
    mgr.executeCommand(std::make_unique<RenameSubgraphCommand>(sgId, "Alpha", "Smelting"), g);
    EXPECT_EQ(g.getSubgraph(sgId)->name, "Smelting");
    mgr.undo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->name, "Alpha");
    mgr.redo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->name, "Smelting");

    // 3. SetSubgraphStyleCommand (accent, icon, hide_unwired_pins)
    mgr.executeCommand(std::make_unique<SetSubgraphStyleCommand>(
        sgId,
        std::string(""), std::string("teal"),
        SubgraphIconSpec{SubgraphIconKind::Auto, ""}, SubgraphIconSpec{SubgraphIconKind::Resource, "ingot"},
        false, true), g);
    EXPECT_EQ(g.getSubgraph(sgId)->accent_color, "teal");
    EXPECT_EQ(g.getSubgraph(sgId)->icon.kind, SubgraphIconKind::Resource);
    EXPECT_EQ(g.getSubgraph(sgId)->icon.id, "ingot");
    EXPECT_TRUE(g.getSubgraph(sgId)->hide_unwired_pins);
    mgr.undo(g);
    EXPECT_TRUE(g.getSubgraph(sgId)->accent_color.empty());
    EXPECT_EQ(g.getSubgraph(sgId)->icon.kind, SubgraphIconKind::Auto);
    EXPECT_FALSE(g.getSubgraph(sgId)->hide_unwired_pins);
    mgr.redo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->accent_color, "teal");
    EXPECT_TRUE(g.getSubgraph(sgId)->hide_unwired_pins);

    // 4. ToggleSubgraphMutedCommand
    mgr.executeCommand(std::make_unique<ToggleSubgraphMutedCommand>(sgId, false, true), g);
    EXPECT_TRUE(g.getSubgraph(sgId)->muted);
    mgr.undo(g);
    EXPECT_FALSE(g.getSubgraph(sgId)->muted);
    mgr.redo(g);
    EXPECT_TRUE(g.getSubgraph(sgId)->muted);

    // 5. MoveSubgraphCommand
    mgr.executeCommand(std::make_unique<MoveSubgraphCommand>(sgId, Vec2{100.0f, 50.0f}, Vec2{250.0f, 180.0f}), g);
    EXPECT_EQ(g.getSubgraph(sgId)->position, (Vec2{250.0f, 180.0f}));
    mgr.undo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->position, (Vec2{100.0f, 50.0f}));
    mgr.redo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->position, (Vec2{250.0f, 180.0f}));

    // 6. MovePortalCommand (auto-placed nullopt -> saved -> moved -> undo restores exact optionality)
    mgr.executeCommand(std::make_unique<MovePortalCommand>(sgId, pMinerOut, std::nullopt, Vec2{-180.0f, 40.0f}), g);
    EXPECT_EQ(g.getSubgraph(sgId)->portal_positions.at(pMinerOut), (Vec2{-180.0f, 40.0f}));
    mgr.executeCommand(std::make_unique<MovePortalCommand>(
        sgId, pMinerOut, Vec2{-180.0f, 40.0f}, Vec2{-210.0f, 90.0f}), g);
    EXPECT_EQ(g.getSubgraph(sgId)->portal_positions.at(pMinerOut), (Vec2{-210.0f, 90.0f}));
    mgr.undo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->portal_positions.at(pMinerOut), (Vec2{-180.0f, 40.0f}));
    mgr.undo(g);
    EXPECT_FALSE(g.getSubgraph(sgId)->portal_positions.contains(pMinerOut));
    mgr.redo(g);
    EXPECT_EQ(g.getSubgraph(sgId)->portal_positions.at(pMinerOut), (Vec2{-180.0f, 40.0f}));

    // 7. SetCrossingWaypointsCommand
    const CrossingWaypointKey cKey{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, pMinerOut, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgId, "ore", false}
    };
    const CrossingWaypointData wp1{{Vec2{120.0f, 60.0f}, Vec2{180.0f, 90.0f}}, 1u};
    mgr.executeCommand(std::make_unique<SetCrossingWaypointsCommand>(cKey, std::nullopt, wp1), g);
    ASSERT_NE(g.getCrossingWaypoints(cKey), nullptr);
    EXPECT_EQ(*g.getCrossingWaypoints(cKey), wp1);
    mgr.undo(g);
    EXPECT_EQ(g.getCrossingWaypoints(cKey), nullptr);
    mgr.redo(g);
    ASSERT_NE(g.getCrossingWaypoints(cKey), nullptr);
    EXPECT_EQ(*g.getCrossingWaypoints(cKey), wp1);
}

TEST(SubgraphUndoTest, GroupAndUngroupWithWaypointsAndMutedBakeSymmetry) {
    FactoryGraph g(makeSubgraphUndoPackage());
    UndoRedoManager mgr;

    const uint64_t nMiner = g.addNode("Miner", "mine");
    const uint64_t nSmelt = g.addNode("Smelter", "smelt");
    const uint64_t nPress = g.addNode("Press", "press_plate");
    const uint64_t sgInner = g.addSubgraph("Inner", kRootSubgraphId, Vec2{500.0f, 200.0f});

    g.setNodePosition(nMiner, Vec2{0.0f, 100.0f});
    g.setNodePosition(nSmelt, Vec2{200.0f, 100.0f});
    g.setNodePosition(nPress, Vec2{400.0f, 100.0f});
    const Vec2 origSmeltPos = g.getNodePosition(nSmelt);
    const Vec2 origPressPos = g.getNodePosition(nPress);
    const Vec2 origInnerPos = g.getSubgraph(sgInner)->position;

    const uint64_t pMinerOut = g.getNode(nMiner)->output_ports[0];
    const uint64_t pSmeltIn = g.getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = g.getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = g.getNode(nPress)->input_ports[0];

    const uint64_t cExt = g.addConnection(pMinerOut, pSmeltIn);
    const uint64_t cInt = g.addConnection(pSmeltOut, pPressIn);
    g.setConnectionWaypoints(cExt, {Vec2{100.0f, 120.0f}});
    g.setConnectionLabelWaypoint(cExt, 0u);
    g.setConnectionWaypoints(cInt, {Vec2{300.0f, 120.0f}});
    g.setConnectionLabelWaypoint(cInt, 0u);

    // Crossing waypoint on Root between nPress and sgInner (will migrate inside grouped subgraph!)
    const CrossingWaypointKey cwKey{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, g.getNode(nPress)->output_ports[0], "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgInner, "plate", false}
    };
    g.setCrossingWaypoints(cwKey, CrossingWaypointData{{Vec2{460.0f, 150.0f}}, 0u});

    // Group {nSmelt, nPress} + {sgInner} with smart auto-name ("Iron Plate")
    auto groupCmd = std::make_unique<GroupSubgraphCommand>(
        kRootSubgraphId,
        std::vector<uint64_t>{nSmelt, nPress},
        std::vector<uint64_t>{sgInner});
    const GroupSubgraphCommand* rawGroup = groupCmd.get();
    mgr.executeCommand(std::move(groupCmd), g);

    const uint64_t sgNew = rawGroup->getCreatedSubgraphId();
    ASSERT_NE(sgNew, kRootSubgraphId);
    ASSERT_NE(g.getSubgraph(sgNew), nullptr);
    EXPECT_EQ(g.getSubgraph(sgNew)->name, "Iron Plate");
    EXPECT_EQ(g.getNode(nSmelt)->subgraph_id, sgNew);
    EXPECT_EQ(g.getNode(nPress)->subgraph_id, sgNew);
    EXPECT_EQ(g.getSubgraph(sgInner)->parent_id, sgNew);
    // Relative displacement between Smelt and Press preserved
    EXPECT_NEAR((g.getNodePosition(nPress) - g.getNodePosition(nSmelt)).x, 200.0f, 1e-3f);
    // Newly crossing connection cExt had its flat waypoints cleared
    EXPECT_TRUE(g.getConnection(cExt)->waypoints.empty());
    // Internal connection cInt waypoints translated by same delta as nSmelt
    const Vec2 groupDelta = g.getNodePosition(nSmelt) - origSmeltPos;
    ASSERT_EQ(g.getConnection(cInt)->waypoints.size(), 1u);
    EXPECT_NEAR(g.getConnection(cInt)->waypoints[0].x, 300.0f + groupDelta.x, 1e-3f);
    EXPECT_EQ(g.getConnection(cInt)->label_waypoint_index, std::optional<size_t>(0u));
    // Crossing waypoint migrated from Root to sgNew
    EXPECT_EQ(g.getCrossingWaypoints(cwKey), nullptr);
    CrossingWaypointKey migratedKey = cwKey;
    migratedKey.canvas_subgraph_id = sgNew;
    ASSERT_NE(g.getCrossingWaypoints(migratedKey), nullptr);
    EXPECT_NEAR(g.getCrossingWaypoints(migratedKey)->waypoints[0].x, 460.0f + groupDelta.x, 1e-3f);

    // Undo GroupSubgraphCommand -> restores EVERYTHING verbatim!
    mgr.undo(g);
    EXPECT_EQ(g.getSubgraph(sgNew), nullptr);
    EXPECT_EQ(g.getNode(nSmelt)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(g.getNode(nPress)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(g.getSubgraph(sgInner)->parent_id, kRootSubgraphId);
    EXPECT_EQ(g.getNodePosition(nSmelt), origSmeltPos);
    EXPECT_EQ(g.getNodePosition(nPress), origPressPos);
    EXPECT_EQ(g.getSubgraph(sgInner)->position, origInnerPos);
    ASSERT_EQ(g.getConnection(cExt)->waypoints.size(), 1u);
    EXPECT_EQ(g.getConnection(cExt)->waypoints[0], (Vec2{100.0f, 120.0f}));
    EXPECT_EQ(g.getConnection(cExt)->label_waypoint_index, std::optional<size_t>(0u));
    ASSERT_EQ(g.getConnection(cInt)->waypoints.size(), 1u);
    EXPECT_EQ(g.getConnection(cInt)->waypoints[0], (Vec2{300.0f, 120.0f}));
    ASSERT_NE(g.getCrossingWaypoints(cwKey), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(migratedKey), nullptr);

    // Redo GroupSubgraphCommand restores exact subgraph ID
    mgr.redo(g);
    ASSERT_NE(g.getSubgraph(sgNew), nullptr);
    EXPECT_EQ(g.getNode(nSmelt)->subgraph_id, sgNew);

    // Now mute sgNew (leaving nSmelt.muted == false, nPress.muted == true, sgInner.muted == false)
    ASSERT_TRUE(g.setNodeMuted(nPress, true));
    ASSERT_TRUE(g.setSubgraphMuted(sgNew, true));
    ASSERT_FALSE(g.getNode(nSmelt)->muted);
    ASSERT_TRUE(g.getNode(nPress)->muted);
    ASSERT_FALSE(g.getSubgraph(sgInner)->muted);

    // Ungroup muted sgNew -> bakes muted=true onto direct children (INV-SOLVE-2)
    auto ungroupCmd = std::make_unique<UngroupSubgraphCommand>(sgNew);
    const UngroupSubgraphCommand* rawUngroup = ungroupCmd.get();
    mgr.executeCommand(std::move(ungroupCmd), g);

    EXPECT_EQ(g.getSubgraph(sgNew), nullptr);
    EXPECT_EQ(g.getNode(nSmelt)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(g.getNode(nPress)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(g.getSubgraph(sgInner)->parent_id, kRootSubgraphId);
    EXPECT_TRUE(g.getNode(nSmelt)->muted);       // Baked!
    EXPECT_TRUE(g.getNode(nPress)->muted);       // Stayed muted
    EXPECT_TRUE(g.getSubgraph(sgInner)->muted);  // Baked!
    EXPECT_EQ(rawUngroup->getUngroupedNodeIds().size(), 2u);
    EXPECT_EQ(rawUngroup->getUngroupedSubgraphIds(), std::vector<uint64_t>{sgInner});
    // Crossing waypoint migrated back to Root
    ASSERT_NE(g.getCrossingWaypoints(cwKey), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(migratedKey), nullptr);

    // Undo UngroupSubgraphCommand -> restores sgNew AND restores nSmelt.muted=false & sgInner.muted=false!
    mgr.undo(g);
    ASSERT_NE(g.getSubgraph(sgNew), nullptr);
    EXPECT_TRUE(g.getSubgraph(sgNew)->muted);
    EXPECT_EQ(g.getNode(nSmelt)->subgraph_id, sgNew);
    EXPECT_FALSE(g.getNode(nSmelt)->muted);
    EXPECT_TRUE(g.getNode(nPress)->muted);
    EXPECT_FALSE(g.getSubgraph(sgInner)->muted);
    ASSERT_NE(g.getCrossingWaypoints(migratedKey), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(cwKey), nullptr);
}

TEST(SubgraphUndoTest, SetMembershipDeleteSubgraphAndMultiItemMoveWithWaypoints) {
    FactoryGraph g(makeSubgraphUndoPackage());
    UndoRedoManager mgr;

    const uint64_t sgA = g.addSubgraph("A", kRootSubgraphId, Vec2{100.0f, 100.0f});
    const uint64_t sgB = g.addSubgraph("B", sgA, Vec2{50.0f, 50.0f});
    const uint64_t sgTarget = g.addSubgraph("Target", kRootSubgraphId, Vec2{600.0f, 100.0f});

    const uint64_t nExisting = g.addNode("ExistingInTarget", "mine");
    ASSERT_TRUE(g.setNodeSubgraph(nExisting, sgTarget));
    g.setNodePosition(nExisting, Vec2{0.0f, 0.0f});

    const uint64_t n1 = g.addNode("Miner", "mine");
    const uint64_t n2 = g.addNode("Smelt", "smelt");
    g.setNodePosition(n1, Vec2{10.0f, 20.0f});
    g.setNodePosition(n2, Vec2{210.0f, 20.0f});
    const uint64_t c12 = g.addConnection(g.getNode(n1)->output_ports[0], g.getNode(n2)->input_ports[0]);
    g.setConnectionWaypoints(c12, {Vec2{110.0f, 40.0f}});

    // Cycle-creating SetSubgraphMembershipCommand (moving A into its descendant B) is a safe no-op
    auto badMove = std::make_unique<SetSubgraphMembershipCommand>(sgB, std::vector<uint64_t>{}, std::vector<uint64_t>{sgA});
    const SetSubgraphMembershipCommand* rawBad = badMove.get();
    mgr.executeCommand(std::move(badMove), g);
    EXPECT_FALSE(rawBad->didMoveAnything());
    EXPECT_EQ(g.getSubgraph(sgA)->parent_id, kRootSubgraphId);

    // Valid SetSubgraphMembershipCommand: move {n1, n2} into non-empty sgTarget
    mgr.executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
        sgTarget, std::vector<uint64_t>{n1, n2}), g);
    EXPECT_EQ(g.getNode(n1)->subgraph_id, sgTarget);
    EXPECT_EQ(g.getNode(n2)->subgraph_id, sgTarget);
    // Placed to the right of nExisting without overlap
    EXPECT_GT(g.getNodePosition(n1).x, g.getNodePosition(nExisting).x);
    // Internal connection c12 waypoints co-translated with n1 & n2!
    const Vec2 moveDelta = g.getNodePosition(n1) - Vec2{10.0f, 20.0f};
    ASSERT_EQ(g.getConnection(c12)->waypoints.size(), 1u);
    EXPECT_NEAR(g.getConnection(c12)->waypoints[0].x, 110.0f + moveDelta.x, 1e-3f);

    // Undo restores exact positions, parent, and waypoints
    mgr.undo(g);
    EXPECT_EQ(g.getNode(n1)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(g.getNodePosition(n1), (Vec2{10.0f, 20.0f}));
    EXPECT_EQ(g.getConnection(c12)->waypoints[0], (Vec2{110.0f, 40.0f}));

    // Build cross-boundary topology for DeleteSubgraphCommand & multi-item drag test:
    // Root: n1 -> A > B > nInB; crossing waypoint on Root; sibling portal in sgTarget
    const uint64_t nInB = g.addNode("InB", "smelt");
    ASSERT_TRUE(g.setNodeSubgraph(nInB, sgB));
    const uint64_t pN1Out = g.getNode(n1)->output_ports[0];
    const uint64_t pInBIn = g.getNode(nInB)->input_ports[0];
    const uint64_t cCross = g.addConnection(pN1Out, pInBIn);
    ASSERT_NE(cCross, static_cast<uint64_t>(-1));

    const CrossingWaypointKey rootCrossKey{
        kRootSubgraphId,
        VisualEndpointKey{VisualEndpointKind::RealPort, pN1Out, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgA, "ore", false}
    };
    g.setCrossingWaypoints(rootCrossKey, CrossingWaypointData{{Vec2{60.0f, 80.0f}}, 0u});
    g.setSubgraphPortalPosition(sgTarget, pInBIn, Vec2{300.0f, 40.0f});

    // Multi-item drag on Root moving n1 (+50, +10) and sgA (+50, +10) co-translates rootCrossKey!
    auto dragCmd = buildMoveCanvasItemsWithWaypointsCommand(
        g, kRootSubgraphId,
        {NodeMoveSpec{n1, Vec2{10.0f, 20.0f}, Vec2{60.0f, 30.0f}}},
        {SubgraphMoveSpec{sgA, Vec2{100.0f, 100.0f}, Vec2{150.0f, 110.0f}}});
    ASSERT_NE(dragCmd, nullptr);
    mgr.executeCommand(std::move(dragCmd), g);
    EXPECT_EQ(g.getNodePosition(n1), (Vec2{60.0f, 30.0f}));
    EXPECT_EQ(g.getSubgraph(sgA)->position, (Vec2{150.0f, 110.0f}));
    ASSERT_NE(g.getCrossingWaypoints(rootCrossKey), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(rootCrossKey)->waypoints[0], (Vec2{110.0f, 90.0f}));
    mgr.undo(g);
    EXPECT_EQ(g.getNodePosition(n1), (Vec2{10.0f, 20.0f}));
    EXPECT_EQ(g.getSubgraph(sgA)->position, (Vec2{100.0f, 100.0f}));
    EXPECT_EQ(g.getCrossingWaypoints(rootCrossKey)->waypoints[0], (Vec2{60.0f, 80.0f}));

    // DeleteSubgraphCommand on sgA removes A, nested B, nInB, cCross, rootCrossKey, and sibling portal!
    mgr.executeCommand(std::make_unique<DeleteSubgraphCommand>(sgA), g);
    EXPECT_EQ(g.getSubgraph(sgA), nullptr);
    EXPECT_EQ(g.getSubgraph(sgB), nullptr);
    EXPECT_EQ(g.getNode(nInB), nullptr);
    EXPECT_EQ(g.getConnection(cCross), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(rootCrossKey), nullptr);
    EXPECT_FALSE(g.getSubgraph(sgTarget)->portal_positions.contains(pInBIn));

    // Undo DeleteSubgraphCommand restores exact IDs, nested hierarchy, connection, crossing waypoints & sibling portal!
    mgr.undo(g);
    ASSERT_NE(g.getSubgraph(sgA), nullptr);
    ASSERT_NE(g.getSubgraph(sgB), nullptr);
    EXPECT_EQ(g.getSubgraph(sgB)->parent_id, sgA);
    ASSERT_NE(g.getNode(nInB), nullptr);
    EXPECT_EQ(g.getNode(nInB)->subgraph_id, sgB);
    ASSERT_NE(g.getConnection(cCross), nullptr);
    ASSERT_NE(g.getCrossingWaypoints(rootCrossKey), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(rootCrossKey)->waypoints[0], (Vec2{60.0f, 80.0f}));
    EXPECT_EQ(g.getSubgraph(sgTarget)->portal_positions.at(pInBIn), (Vec2{300.0f, 40.0f}));

    // Redo re-deletes cleanly
    mgr.redo(g);
    EXPECT_EQ(g.getSubgraph(sgA), nullptr);
    EXPECT_EQ(g.getSubgraph(sgB), nullptr);
    EXPECT_EQ(g.getNode(nInB), nullptr);
}

TEST(SubgraphUndoTest, RecursiveCopyAndPasteCommandWithAndWithoutExternalConnections) {
    FactoryGraph g(makeSubgraphUndoPackage());
    UndoRedoManager mgr;

    // External Root Miner -> Subgraph Outer (pos 100,100) containing:
    //   Direct node Smelt (pos 10, 20)
    //   Nested Subgraph Inner (pos 200, 30, accent="blue") containing Press (pos 5, 15)
    //   Internal wire Smelt -> Press + crossing waypoint on Outer + portal position in Outer & Inner
    const uint64_t nExtMiner = g.addNode("ExtMiner", "mine");
    g.setNodePosition(nExtMiner, Vec2{-200.0f, 100.0f});

    const uint64_t sgOuter = g.addSubgraph("Outer", kRootSubgraphId, Vec2{100.0f, 100.0f});
    ASSERT_TRUE(g.setSubgraphAccentColor(sgOuter, "green"));
    const uint64_t sgInner = g.addSubgraph("Inner", sgOuter, Vec2{200.0f, 30.0f});
    ASSERT_TRUE(g.setSubgraphAccentColor(sgInner, "blue"));

    const uint64_t nSmelt = g.addNode("Smelt", "smelt");
    const uint64_t nPress = g.addNode("Press", "press_plate");
    ASSERT_TRUE(g.setNodeSubgraph(nSmelt, sgOuter));
    ASSERT_TRUE(g.setNodeSubgraph(nPress, sgInner));
    g.setNodePosition(nSmelt, Vec2{10.0f, 20.0f});
    g.setNodePosition(nPress, Vec2{5.0f, 15.0f});

    const uint64_t pExtOut = g.getNode(nExtMiner)->output_ports[0];
    const uint64_t pSmeltIn = g.getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = g.getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = g.getNode(nPress)->input_ports[0];

    ASSERT_NE(g.addConnection(pExtOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmeltOut, pPressIn), static_cast<uint64_t>(-1));

    // Saved portal inside Outer (for external pExtOut) and inside Inner (for internal pSmeltOut)
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgOuter, pExtOut, Vec2{-180.0f, 20.0f}));
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgInner, pSmeltOut, Vec2{-150.0f, 15.0f}));

    // Crossing waypoint inside Outer: Smelt.out -> Inner(ingot)
    const CrossingWaypointKey outerCwKey{
        sgOuter,
        VisualEndpointKey{VisualEndpointKind::RealPort, pSmeltOut, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgInner, "ingot", false}
    };
    g.setCrossingWaypoints(outerCwKey, CrossingWaypointData{{Vec2{110.0f, 25.0f}}, 0u});

    const CopyBuffer buf = buildCopyBufferFromSelection(
        g, std::span<const uint64_t>{}, std::vector<uint64_t>{sgOuter});
    EXPECT_EQ(buf.subgraphs.size(), 2u);
    EXPECT_EQ(buf.rootCopiedSubgraphIds.size(), 1u);
    EXPECT_EQ(buf.nodes.size(), 2u);
    EXPECT_EQ(buf.connections.size(), 2u);
    EXPECT_EQ(buf.crossingWaypoints.size(), 1u);

    // 1. Paste without mapExternalConnections at (500, 400)
    auto pasteNoExt = std::make_unique<PasteCommand>(
        buf, /*map_external_connections=*/false, Vec2{500.0f, 400.0f}, kRootSubgraphId);
    const PasteCommand* rawNoExt = pasteNoExt.get();
    mgr.executeCommand(std::move(pasteNoExt), g);

    ASSERT_EQ(rawNoExt->getPastedSubgraphs().size(), 2u);
    ASSERT_EQ(rawNoExt->getPastedTopLevelSubgraphIds().size(), 1u);
    const uint64_t newOuterId = rawNoExt->getPastedTopLevelSubgraphIds()[0];
    const Subgraph* newOuter = g.getSubgraph(newOuterId);
    ASSERT_NE(newOuter, nullptr);
    EXPECT_NE(newOuterId, sgOuter);
    EXPECT_EQ(newOuter->name, "Outer");
    EXPECT_EQ(newOuter->accent_color, "green");
    EXPECT_EQ(newOuter->position, (Vec2{500.0f, 400.0f}));
    // External portal NOT mapped when mapExternalConnections == false
    EXPECT_TRUE(newOuter->portal_positions.empty());

    const auto newOuterChildSgs = g.getDirectChildSubgraphs(newOuterId);
    ASSERT_EQ(newOuterChildSgs.size(), 1u);
    const uint64_t newInnerId = newOuterChildSgs[0];
    const Subgraph* newInner = g.getSubgraph(newInnerId);
    ASSERT_NE(newInner, nullptr);
    EXPECT_EQ(newInner->accent_color, "blue");
    // Inner subgraph keeps its exact relative position (200, 30)!
    EXPECT_EQ(newInner->position, (Vec2{200.0f, 30.0f}));
    // Inner node Smelt & Press keep their exact relative positions!
    const auto newSmelts = g.getDirectChildNodes(newOuterId);
    const auto newPresses = g.getDirectChildNodes(newInnerId);
    ASSERT_EQ(newSmelts.size(), 1u);
    ASSERT_EQ(newPresses.size(), 1u);
    EXPECT_EQ(g.getNodePosition(newSmelts[0]), (Vec2{10.0f, 20.0f}));
    EXPECT_EQ(g.getNodePosition(newPresses[0]), (Vec2{5.0f, 15.0f}));
    // Internal portal in newInner remapped to newSmelt's output port!
    const uint64_t newSmeltOut = g.getNode(newSmelts[0])->output_ports[0];
    ASSERT_TRUE(newInner->portal_positions.contains(newSmeltOut));
    EXPECT_EQ(newInner->portal_positions.at(newSmeltOut), (Vec2{-150.0f, 15.0f}));
    // Internal wire newSmelt -> newPress exists, external wire pExtOut -> newSmelt does NOT
    EXPECT_TRUE(g.connectionExists(newSmeltOut, g.getNode(newPresses[0])->input_ports[0]));
    EXPECT_FALSE(g.connectionExists(pExtOut, g.getNode(newSmelts[0])->input_ports[0]));
    // Internal crossing waypoint remapped to newOuterId & preserved untranslated
    const CrossingWaypointKey expectedNewCw{
        newOuterId,
        VisualEndpointKey{VisualEndpointKind::RealPort, newSmeltOut, "", true},
        VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, newInnerId, "ingot", false}
    };
    ASSERT_NE(g.getCrossingWaypoints(expectedNewCw), nullptr);
    EXPECT_EQ(g.getCrossingWaypoints(expectedNewCw)->waypoints[0], (Vec2{110.0f, 25.0f}));

    // Undo & Redo symmetry
    mgr.undo(g);
    EXPECT_EQ(g.getSubgraphs().size(), 2u);
    EXPECT_EQ(g.getNodes().size(), 3u);
    EXPECT_EQ(g.getCrossingWaypoints(expectedNewCw), nullptr);

    mgr.redo(g);
    EXPECT_EQ(g.getSubgraphs().size(), 4u);
    EXPECT_EQ(g.getNodes().size(), 5u);
    ASSERT_NE(g.getSubgraph(newOuterId), nullptr);
    ASSERT_NE(g.getCrossingWaypoints(expectedNewCw), nullptr);

    // 2. Paste WITH mapExternalConnections = true into a target subgraph
    const uint64_t sgDest = g.addSubgraph("Dest", kRootSubgraphId);
    auto pasteWithExt = std::make_unique<PasteCommand>(
        buf, /*map_external_connections=*/true, Vec2{50.0f, 50.0f}, sgDest);
    const PasteCommand* rawWithExt = pasteWithExt.get();
    mgr.executeCommand(std::move(pasteWithExt), g);

    ASSERT_EQ(rawWithExt->getPastedTopLevelSubgraphIds().size(), 1u);
    const uint64_t extOuterId = rawWithExt->getPastedTopLevelSubgraphIds()[0];
    const Subgraph* extOuter = g.getSubgraph(extOuterId);
    ASSERT_NE(extOuter, nullptr);
    EXPECT_EQ(extOuter->parent_id, sgDest);
    // External portal & external connection ARE mapped!
    EXPECT_TRUE(extOuter->portal_positions.contains(pExtOut));
    const auto extSmelts = g.getDirectChildNodes(extOuterId);
    ASSERT_EQ(extSmelts.size(), 1u);
    EXPECT_TRUE(g.connectionExists(pExtOut, g.getNode(extSmelts[0])->input_ports[0]));
}

TEST(SubgraphUndoRedoTest, MultiPortAtomicCreationAndPortalEraseUndoRedo) {
    gamedata::GamePackage pkg = makeSubgraphUndoPackage();
    FactoryGraph g(pkg);
    UndoRedoManager mgr(50);

    const uint64_t sgId = g.addSubgraph("Smelting", kRootSubgraphId, Vec2{300.0f, 100.0f});
    const uint64_t s1 = g.addNode("Smelter 1", "smelt");
    const uint64_t s2 = g.addNode("Smelter 2", "smelt");
    ASSERT_TRUE(g.setNodeSubgraph(s1, sgId));
    ASSERT_TRUE(g.setNodeSubgraph(s2, sgId));
    const uint64_t s1In = g.getNode(s1)->input_ports[0];
    const uint64_t s2In = g.getNode(s2)->input_ports[0];

    // 1. AddNodeCommand connecting to 2 inner ports atomically on Root canvas
    auto addMiner = std::make_unique<AddNodeCommand>(
        "Mine Ore", "mine", s1In, Vec2{40.0f, 100.0f}, std::string{}, kRootSubgraphId,
        std::vector<uint64_t>{s2In});
    const AddNodeCommand* rawMiner = addMiner.get();
    mgr.executeCommand(std::move(addMiner), g);

    const uint64_t minerId = rawMiner->getCreatedNodeId();
    ASSERT_NE(minerId, static_cast<uint64_t>(-1));
    const uint64_t minerOut = g.getNode(minerId)->output_ports[0];
    EXPECT_EQ(g.getNode(minerId)->subgraph_id, kRootSubgraphId);
    EXPECT_TRUE(g.connectionExists(minerOut, s1In));
    EXPECT_TRUE(g.connectionExists(minerOut, s2In));
    EXPECT_EQ(g.getConnections().size(), 2u);

    mgr.undo(g);
    EXPECT_EQ(g.getNode(minerId), nullptr);
    EXPECT_TRUE(g.getConnections().empty());

    mgr.redo(g);
    ASSERT_NE(g.getNode(minerId), nullptr);
    EXPECT_TRUE(g.connectionExists(minerOut, s1In));
    EXPECT_TRUE(g.connectionExists(minerOut, s2In));
    EXPECT_EQ(g.getConnections().size(), 2u);

    // 2. AddVirtualNodeCommand connecting to 2 inner output ports atomically inside a target subgraph
    const uint64_t s1Out = g.getNode(s1)->output_ports[0];
    const uint64_t s2Out = g.getNode(s2)->output_ports[0];
    auto addSink = std::make_unique<AddVirtualNodeCommand>(
        NodeKind::ResourceSink, "ingot", s1Out, Vec2{520.0f, 100.0f},
        std::string{}, kRootSubgraphId, std::vector<uint64_t>{s2Out});
    const AddVirtualNodeCommand* rawSink = addSink.get();
    mgr.executeCommand(std::move(addSink), g);

    const uint64_t sinkId = rawSink->getCreatedNodeId();
    const uint64_t sinkIn = rawSink->getCreatedPortId();
    ASSERT_NE(sinkId, static_cast<uint64_t>(-1));
    EXPECT_TRUE(g.connectionExists(s1Out, sinkIn));
    EXPECT_TRUE(g.connectionExists(s2Out, sinkIn));

    mgr.undo(g);
    EXPECT_EQ(g.getNode(sinkId), nullptr);
    EXPECT_EQ(g.getConnections().size(), 2u);

    mgr.redo(g);
    ASSERT_NE(g.getNode(sinkId), nullptr);
    EXPECT_TRUE(g.connectionExists(s1Out, sinkIn));
    EXPECT_TRUE(g.connectionExists(s2Out, sinkIn));

    // 3. MovePortalCommand with std::nullopt erases saved portal position and restores on undo
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgId, minerOut, Vec2{-180.0f, 45.0f}));
    ASSERT_TRUE(g.getSubgraph(sgId)->portal_positions.contains(minerOut));

    mgr.executeCommand(std::make_unique<MovePortalCommand>(
        sgId, minerOut, std::optional<Vec2>(Vec2{-180.0f, 45.0f}), std::optional<Vec2>(std::nullopt)), g);
    EXPECT_FALSE(g.getSubgraph(sgId)->portal_positions.contains(minerOut));

    mgr.undo(g);
    ASSERT_TRUE(g.getSubgraph(sgId)->portal_positions.contains(minerOut));
    EXPECT_EQ(g.getSubgraph(sgId)->portal_positions.at(minerOut), (Vec2{-180.0f, 45.0f}));

    mgr.redo(g);
    EXPECT_FALSE(g.getSubgraph(sgId)->portal_positions.contains(minerOut));
}

TEST(UndoRedoSystemTest, VirtualTerminalStubReplacementAndPortalDetachSymmetry) {
    auto pkg = makeSubgraphUndoPackage();
    FactoryGraph g(pkg);
    UndoRedoManager mgr;

    // Root Miner + Subgraph A { Import(ore) -> Smelt1, Smelt2 -> Export(ingot) }
    // + Subgraph B { Import(ingot) -> Press1, Press2 }
    const uint64_t nMiner = g.addNode("Miner", "mine");
    const uint64_t sgA = g.addSubgraph("Smelting", kRootSubgraphId, Vec2{200.0f, 0.0f});
    const uint64_t sgB = g.addSubgraph("Plates", kRootSubgraphId, Vec2{600.0f, 0.0f});

    const uint64_t nImpOre = g.addVirtualNode(NodeKind::ResourceSource, "ore", "Ore In");
    const uint64_t nSmelt1 = g.addNode("Smelt1", "smelt");
    const uint64_t nSmelt2 = g.addNode("Smelt2", "smelt");
    const uint64_t nExpIngot = g.addVirtualNode(NodeKind::ResourceSink, "ingot", "Ingot Out");
    for (uint64_t id : {nImpOre, nSmelt1, nSmelt2, nExpIngot}) {
        ASSERT_TRUE(g.setNodeSubgraph(id, sgA));
    }

    const uint64_t nImpIngot = g.addVirtualNode(NodeKind::ResourceSource, "ingot", "Ingot In");
    const uint64_t nPress1 = g.addNode("Press1", "press_plate");
    const uint64_t nPress2 = g.addNode("Press2", "press_plate");
    for (uint64_t id : {nImpIngot, nPress1, nPress2}) {
        ASSERT_TRUE(g.setNodeSubgraph(id, sgB));
    }

    const uint64_t pMinerOut = g.getNode(nMiner)->output_ports[0];
    const uint64_t pImpOreOut = g.getNode(nImpOre)->output_ports[0];
    const uint64_t pSmelt1In = g.getNode(nSmelt1)->input_ports[0];
    const uint64_t pSmelt1Out = g.getNode(nSmelt1)->output_ports[0];
    const uint64_t pSmelt2In = g.getNode(nSmelt2)->input_ports[0];
    const uint64_t pSmelt2Out = g.getNode(nSmelt2)->output_ports[0];
    const uint64_t pExpIngotIn = g.getNode(nExpIngot)->input_ports[0];
    const uint64_t pImpIngotOut = g.getNode(nImpIngot)->output_ports[0];
    const uint64_t pPress1In = g.getNode(nPress1)->input_ports[0];
    const uint64_t pPress2In = g.getNode(nPress2)->input_ports[0];

    ASSERT_NE(g.addConnection(pImpOreOut, pSmelt1In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pImpOreOut, pSmelt2In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmelt1Out, pExpIngotIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pSmelt2Out, pExpIngotIn), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pImpIngotOut, pPress1In), static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(pImpIngotOut, pPress2In), static_cast<uint64_t>(-1));
    ASSERT_TRUE(g.setPortConstraint(pImpOreOut, 42.0, ConstraintMode::LIMIT));

    // 1. SetNodeLocalOnlyCommand symmetry
    mgr.executeCommand(std::make_unique<SetNodeLocalOnlyCommand>(nImpOre, false, true), g);
    EXPECT_TRUE(g.getNode(nImpOre)->local_only);
    mgr.undo(g);
    EXPECT_FALSE(g.getNode(nImpOre)->local_only);

    // 2. Single-stub ReplaceVirtualStubCommand: Root Miner replaces nImpOre (fan-out to Smelt1 & Smelt2)
    mgr.executeCommand(std::make_unique<ReplaceVirtualStubCommand>(nImpOre, pMinerOut), g);
    EXPECT_EQ(g.getNode(nImpOre), nullptr);
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt2In));

    mgr.undo(g);
    ASSERT_NE(g.getNode(nImpOre), nullptr);
    EXPECT_NEAR(g.getPort(pImpOreOut)->user_constraint, 42.0, 1e-9);
    EXPECT_TRUE(g.connectionExists(pImpOreOut, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(pImpOreOut, pSmelt2In));
    EXPECT_FALSE(g.connectionExists(pMinerOut, pSmelt1In));

    mgr.redo(g);
    EXPECT_EQ(g.getNode(nImpOre), nullptr);
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt2In));

    // 3. Dual-stub ReplaceVirtualStubCommand::forStubPair: nExpIngot (2 producers) -> nImpIngot (2 consumers) = 4 wires
    mgr.executeCommand(ReplaceVirtualStubCommand::forStubPair(nExpIngot, nImpIngot), g);
    EXPECT_EQ(g.getNode(nExpIngot), nullptr);
    EXPECT_EQ(g.getNode(nImpIngot), nullptr);
    EXPECT_TRUE(g.connectionExists(pSmelt1Out, pPress1In));
    EXPECT_TRUE(g.connectionExists(pSmelt1Out, pPress2In));
    EXPECT_TRUE(g.connectionExists(pSmelt2Out, pPress1In));
    EXPECT_TRUE(g.connectionExists(pSmelt2Out, pPress2In));

    mgr.undo(g);
    ASSERT_NE(g.getNode(nExpIngot), nullptr);
    ASSERT_NE(g.getNode(nImpIngot), nullptr);
    EXPECT_TRUE(g.connectionExists(pSmelt1Out, pExpIngotIn));
    EXPECT_TRUE(g.connectionExists(pImpIngotOut, pPress2In));
    EXPECT_FALSE(g.connectionExists(pSmelt1Out, pPress1In));

    // 4. DetachPortalToVirtualTerminalCommand: detach pMinerOut portal inside sgA into a local Import terminal
    ASSERT_TRUE(g.setSubgraphPortalPosition(sgA, pMinerOut, Vec2{-210.0f, 35.0f}));
    auto detachCmd = std::make_unique<DetachPortalToVirtualTerminalCommand>(sgA, pMinerOut, Vec2{-210.0f, 35.0f});
    const auto* rawDetach = detachCmd.get();
    mgr.executeCommand(std::move(detachCmd), g);
    const uint64_t newLocalImpId = rawDetach->getCreatedTerminalNodeId();
    ASSERT_NE(newLocalImpId, static_cast<uint64_t>(-1));
    const Node* newLocalImp = g.getNode(newLocalImpId);
    ASSERT_NE(newLocalImp, nullptr);
    EXPECT_EQ(newLocalImp->kind, NodeKind::ResourceSource);
    EXPECT_EQ(newLocalImp->subgraph_id, sgA);
    EXPECT_EQ(newLocalImp->position, (Vec2{-210.0f, 35.0f}));
    EXPECT_FALSE(g.connectionExists(pMinerOut, pSmelt1In));
    EXPECT_FALSE(g.connectionExists(pMinerOut, pSmelt2In));
    const uint64_t newImpPort = newLocalImp->output_ports[0];
    EXPECT_TRUE(g.connectionExists(newImpPort, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(newImpPort, pSmelt2In));
    EXPECT_FALSE(g.getSubgraph(sgA)->portal_positions.contains(pMinerOut));

    mgr.undo(g);
    EXPECT_EQ(g.getNode(newLocalImpId), nullptr);
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(pMinerOut, pSmelt2In));
    ASSERT_TRUE(g.getSubgraph(sgA)->portal_positions.contains(pMinerOut));
    EXPECT_EQ(g.getSubgraph(sgA)->portal_positions.at(pMinerOut), (Vec2{-210.0f, 35.0f}));

    mgr.redo(g);
    ASSERT_NE(g.getNode(newLocalImpId), nullptr);
    EXPECT_TRUE(g.connectionExists(newImpPort, pSmelt1In));
    EXPECT_TRUE(g.connectionExists(newImpPort, pSmelt2In));
}

TEST(UndoRedoSystemTest, MoveToParentAnchorsBesideSubgraphCardByFlowAndAvoidsCollisions) {
    auto pkg = makeSubgraphUndoPackage();
    FactoryGraph g(pkg);
    UndoRedoManager mgr;

    // Distant unrelated node in Root so global AABB is far away from the subgraph card
    const uint64_t nFar = g.addNode("FarNode", "mine");
    g.setNodePosition(nFar, Vec2{4000.0f, -2000.0f});

    // Subgraph card sitting at (500, 300) in Root with size (180, 120)
    const uint64_t sgId = g.addSubgraph("Module", kRootSubgraphId, Vec2{500.0f, 300.0f});
    ASSERT_NE(sgId, static_cast<uint64_t>(-1));
    g.getSubgraph(sgId)->size = Vec2{180.0f, 120.0f};

    // Inside sg: imp1 -> smelt -> exp1, plus a second import imp2 -> smelt
    const uint64_t nImp1 = g.addVirtualNode(NodeKind::ResourceSource, "ore", "Ore In 1");
    const uint64_t nImp2 = g.addVirtualNode(NodeKind::ResourceSource, "ore", "Ore In 2");
    const uint64_t nSmelt = g.addNode("Smelt", "smelt");
    const uint64_t nExp1 = g.addVirtualNode(NodeKind::ResourceSink, "ingot", "Ingot Out");
    for (uint64_t id : {nImp1, nImp2, nSmelt, nExp1}) {
        ASSERT_TRUE(g.setNodeSubgraph(id, sgId));
    }
    g.setNodePosition(nImp1, Vec2{-200.0f, 0.0f});
    g.setNodePosition(nImp2, Vec2{-200.0f, 60.0f});
    g.setNodePosition(nSmelt, Vec2{0.0f, 0.0f});
    g.setNodePosition(nExp1, Vec2{220.0f, 0.0f});
    ASSERT_NE(g.addConnection(g.getNode(nImp1)->output_ports[0], g.getNode(nSmelt)->input_ports[0]),
              static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getNode(nImp2)->output_ports[0], g.getNode(nSmelt)->input_ports[0]),
              static_cast<uint64_t>(-1));
    ASSERT_NE(g.addConnection(g.getNode(nSmelt)->output_ports[0], g.getNode(nExp1)->input_ports[0]),
              static_cast<uint64_t>(-1));

    // 1. Move feeding Import nImp1 to Parent (Root): must land to the LEFT of sg card, near Y=360 (not near nFar!)
    mgr.executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
        kRootSubgraphId, std::vector<uint64_t>{nImp1}), g);
    ASSERT_EQ(g.getNode(nImp1)->subgraph_id, kRootSubgraphId);
    const Vec2 imp1Pos = g.getNodePosition(nImp1);
    EXPECT_LT(imp1Pos.x + g.getNode(nImp1)->size.x, 500.0f);
    EXPECT_GT(imp1Pos.x, 0.0f);
    EXPECT_NEAR(imp1Pos.y + g.getNode(nImp1)->size.y * 0.5f, 360.0f, 2.0f);

    // 2. Move second feeding Import nImp2 to Parent: must also land LEFT of sg card, nudged below nImp1 (no overlap!)
    mgr.executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
        kRootSubgraphId, std::vector<uint64_t>{nImp2}), g);
    ASSERT_EQ(g.getNode(nImp2)->subgraph_id, kRootSubgraphId);
    const Vec2 imp2Pos = g.getNodePosition(nImp2);
    EXPECT_LT(imp2Pos.x + g.getNode(nImp2)->size.x, 500.0f);
    EXPECT_GE(imp2Pos.y, imp1Pos.y + g.getNode(nImp1)->size.y + 15.0f);

    // 3. Move fed Export nExp1 to Parent: must land to the RIGHT of sg card (near x = 500 + 180 + 160 = 840, not 4000!)
    mgr.executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
        kRootSubgraphId, std::vector<uint64_t>{nExp1}), g);
    ASSERT_EQ(g.getNode(nExp1)->subgraph_id, kRootSubgraphId);
    const Vec2 exp1Pos = g.getNodePosition(nExp1);
    EXPECT_GT(exp1Pos.x, 500.0f + 180.0f);
    EXPECT_LT(exp1Pos.x, 1200.0f);
    EXPECT_NEAR(exp1Pos.y + g.getNode(nExp1)->size.y * 0.5f, 360.0f, 2.0f);

    // 4. Undo restores exact original subgraph membership and position
    mgr.undo(g);
    EXPECT_EQ(g.getNode(nExp1)->subgraph_id, sgId);
    EXPECT_EQ(g.getNodePosition(nExp1), (Vec2{220.0f, 0.0f}));
}

TEST(SubgraphUndoTest, PasteNodeWithInvalidPortFormulaPopulatesNodeEvalImmediately) {
    FactoryGraph g(makeSubgraphUndoPackage());
    UndoRedoManager mgr;

    const uint64_t n1 = g.addNode("Mine", "mine");
    const uint64_t pOut = g.getNode(n1)->output_ports[0];
    ASSERT_TRUE(g.setPortConstraintExpr(pOut, "1 + * 2", gamedata::RateUnit::PerSecond));
    ASSERT_NE(g.getNodeEval(n1), nullptr);
    ASSERT_EQ(g.getNodeEval(n1)->status, gamedata::EvalStatus::WARNING);

    CopyBuffer buf;
    buf.nodes[n1] = *g.getNode(n1);
    buf.ports[pOut] = *g.getPort(pOut);

    mgr.executeCommand(std::make_unique<PasteCommand>(buf, false, Vec2{100.0f, 0.0f}), g);
    ASSERT_EQ(g.getNodes().size(), 2u);
    uint64_t pastedId = static_cast<uint64_t>(-1);
    for (const Node& n : g.getNodes()) {
        if (n.id != n1) {
            pastedId = n.id;
            break;
        }
    }
    ASSERT_NE(pastedId, static_cast<uint64_t>(-1));
    ASSERT_NE(g.getNodeEval(pastedId), nullptr);
    EXPECT_EQ(g.getNodeEval(pastedId)->status, gamedata::EvalStatus::WARNING);
    EXPECT_FALSE(g.getNodeEval(pastedId)->messages.empty());
}






