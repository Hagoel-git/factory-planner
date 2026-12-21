#include "ApplicationTestFixture.h"

TEST_F(ApplicationLifecycleTest, Issue1_1_PinRendering_UnknownResourceDoesNotThrow) {
    GameData gd;
    gd.game.id = "test_app_pin";
    gd.game.name = "TestGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "nothing", "Nothing");
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine_iron", "Mine Iron", 1.0, {"miner"},
                           {{"nothing", 1.0}}, {{"iron_ore", 30.0}});

    fs::path testFile = dirA / "unknown_res.fpp";
    auto editor = std::make_unique<FactoryNodeEditor>(std::move(gd), testFile, "unknown_res");
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    uint64_t nodeId = graph->addNode("Test Node", "mine_iron");
    ASSERT_NE(graph->getNode(nodeId), nullptr);

    Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    ASSERT_FALSE(node->input_ports.empty());

    Port* inputPort = graph->getPort(node->input_ports[0]);
    ASSERT_NE(inputPort, nullptr);
    inputPort->resource_key = "completely_unknown_nonexistent_resource";

    if (!node->output_ports.empty()) {
        Port* outputPort = graph->getPort(node->output_ports[0]);
        if (outputPort) {
            outputPort->resource_key = "another_unknown_nonexistent_resource";
        }
    }

    ImGui::NewFrame();
    EXPECT_NO_THROW({
        editor->draw();
    });
    ImGui::EndFrame();
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_CutClearsSelection) {
    GameData gd;
    gd.game.id = "test_app_cut";
    gd.game.name = "TestGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine_ore", "Mine Iron Ore", 1.0, {"miner"},
                           {}, {{"iron_ore", 30.0}});

    FactoryNodeEditor editor(gd, "", "CutTest");
    ax::NodeEditor::SetCurrentEditor(editor.getContext());

    uint64_t nodeId = editor.getGraph()->addNode("Mine Iron Ore", "mine_ore");
    ASSERT_NE(editor.getGraph()->getNode(nodeId), nullptr);

    // Draw one frame so imgui-node-editor registers the node
    ImGui::NewFrame();
    editor.draw();
    ImGui::EndFrame();

    // Select the node in ax::NodeEditor
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId), false);
    ASSERT_EQ(ax::NodeEditor::GetSelectedObjectCount(), 1);
    ASSERT_TRUE(ax::NodeEditor::IsNodeSelected(IdUtils::toNodeId(nodeId)));

    CopyBuffer copyBuffer;
    editor.cut(copyBuffer);

    // Node is cut to copyBuffer and removed from graph
    EXPECT_FALSE(copyBuffer.isEmpty());
    EXPECT_EQ(editor.getGraph()->getNode(nodeId), nullptr);

    // Selection in ax::NodeEditor must be cleared
    EXPECT_EQ(ax::NodeEditor::GetSelectedObjectCount(), 0);
    EXPECT_FALSE(ax::NodeEditor::IsNodeSelected(IdUtils::toNodeId(nodeId)));

    ax::NodeEditor::SetCurrentEditor(nullptr);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_PinContextMenu_EditRateAndClickRadioButtonAndDismiss) {
    GameData gd;
    gd.game.id = "test_app_popup";
    gd.game.name = "TestGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "nothing", "Nothing");
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine_ore", "Mine Iron Ore", 1.0, {"miner"},
                           {}, {{"iron_ore", 30.0}});

    FactoryNodeEditor editor(gd, "", "PinPopupTest");
    uint64_t nodeId = editor.getGraph()->addNode("Mine Iron Ore", "mine_ore");
    Node* node = editor.getGraph()->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    ASSERT_FALSE(node->output_ports.empty());
    uint64_t portId = node->output_ports[0];

    ImGuiIO& io = ImGui::GetIO();

    // Frame 1: Open Pin Context Menu inside the node-editor canvas scope
    drawEditorPinPopupFrame(editor, portId, true);
    ASSERT_EQ(GImGui->OpenPopupStack.Size, 1);

    // Frame 2: Let InputText("##rate") gain focus on appearing, then type "60"
    drawEditorPinPopupFrame(editor, portId, false);
    io.AddInputCharactersUTF8("60");
    drawEditorPinPopupFrame(editor, portId, false);

    ASSERT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, 60.0);
    // Live solve updated port rate while typing, but no undo command has been committed yet
    EXPECT_EQ(getEditorUndoStackSize(editor), 0u);
    ASSERT_EQ(GImGui->OpenPopupStack.Size, 1);

    // Find the "Limit (Cap)" RadioButton inside the popup window and click it
    ImGuiWindow* popupWin = GImGui->OpenPopupStack[0].Window;
    ASSERT_NE(popupWin, nullptr);
    ImGuiID limitRadioId = popupWin->GetID("Limit (Cap)");

    ImVec2 popupPos = popupWin->Pos;
    ImVec2 targetClickPos(popupPos.x + 25.0f, popupPos.y + 100.0f);
    for (float dy = 40.0f; dy < popupWin->Size.y; dy += 6.0f) {
        io.AddMousePosEvent(popupPos.x + 25.0f, popupPos.y + dy);
        drawEditorPinPopupFrame(editor, portId, false);
        if (GImGui->HoveredId == limitRadioId) {
            targetClickPos = ImVec2(popupPos.x + 25.0f, popupPos.y + dy);
            break;
        }
    }
    ASSERT_EQ(GImGui->HoveredId, limitRadioId);

    // Mouse down + up on the "Limit (Cap)" RadioButton
    io.AddMousePosEvent(targetClickPos.x, targetClickPos.y);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, portId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, portId, false);

    // Verify:
    // 1) Popup stayed OPEN after deactivating ##rate and clicking the RadioButton!
    EXPECT_EQ(GImGui->OpenPopupStack.Size, 1);
    // 2) Both rate (60.0) and mode (LIMIT) were applied
    EXPECT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, 60.0);
    EXPECT_EQ(editor.getGraph()->getPort(portId)->constraint_mode, ConstraintMode::LIMIT);
    // 3) Exactly 2 undo commands were pushed (1 for SetPortConstraintCommand on ##rate deactivation,
    //    1 for SetPortConstraintModeCommand on RadioButton click — NO duplicate SetPortConstraintCommand!)
    EXPECT_EQ(getEditorUndoStackSize(editor), 2u);

    // Close the popup by clicking outside on the canvas
    io.AddMousePosEvent(900.0f, 600.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, portId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, portId, false);
    ASSERT_EQ(GImGui->OpenPopupStack.Size, 0);

    // Reopen Pin Context Menu, edit ##rate to "120", and immediately click outside to dismiss (without pressing Enter):
    drawEditorPinPopupFrame(editor, portId, true);
    ASSERT_EQ(GImGui->OpenPopupStack.Size, 1);
    drawEditorPinPopupFrame(editor, portId, false);
    io.AddInputCharactersUTF8("120");
    drawEditorPinPopupFrame(editor, portId, false);
    ASSERT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, 120.0);
    // Still 2 commands before popup dismissal
    EXPECT_EQ(getEditorUndoStackSize(editor), 2u);

    // Click outside popup to dismiss -> must commit the 3rd undo command (60.0 -> 120.0)!
    io.AddMousePosEvent(900.0f, 600.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, portId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, portId, false);
    ASSERT_EQ(GImGui->OpenPopupStack.Size, 0);
    EXPECT_EQ(getEditorUndoStackSize(editor), 3u);

    // Undo all 3 commands and verify full rollback: 120.0 -> 60.0 -> AUTO -> -1.0
    editor.undo();
    EXPECT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, 60.0);
    EXPECT_EQ(editor.getGraph()->getPort(portId)->constraint_mode, ConstraintMode::LIMIT);
    editor.undo();
    EXPECT_EQ(editor.getGraph()->getPort(portId)->constraint_mode, ConstraintMode::AUTO);
    EXPECT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, 60.0);
    editor.undo();
    EXPECT_DOUBLE_EQ(editor.getGraph()->getPort(portId)->user_constraint, -1.0);
    EXPECT_FALSE(editor.canUndo());
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_PinDisplayTooltipAndInput_FollowRateUnitAndUndoRedo) {
    GameData gd;
    gd.game.id = "test_pin_rate_unit";
    gd.game.name = "TestPinRateUnit";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "byproduct", "Byproduct");
    gamedata::upsertResource(gd, "slag", "Slag");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "extract_ore", "Extract Ore", 1.0, {"miner"},
                           {}, {{"iron_ore", 1.0}, {"byproduct", 1.0}});
    gamedata::upsertRecipe(gd, "smelt_plate", "Smelt Plate", 1.0, {"smelter"},
                           {{"iron_ore", 1.0}}, {{"iron_plate", 1.0}});
    gamedata::upsertRecipe(gd, "process_byproduct", "Process Byproduct", 1.0, {"smelter"},
                           {{"byproduct", 1.0}}, {{"slag", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "pin_rate_unit.fpp", "PinRateUnit");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t prodNodeId = graph->addNode("Extract Ore", "extract_ore");
    const uint64_t consNodeId = graph->addNode("Smelt Plate", "smelt_plate");
    const uint64_t bypConsNodeId = graph->addNode("Process Byproduct", "process_byproduct");
    const Node* prodNode = graph->getNode(prodNodeId);
    const Node* consNode = graph->getNode(consNodeId);
    const Node* bypConsNode = graph->getNode(bypConsNodeId);
    ASSERT_NE(prodNode, nullptr);
    ASSERT_NE(consNode, nullptr);
    ASSERT_NE(bypConsNode, nullptr);

    std::optional<uint64_t> outOrePortOpt;
    std::optional<uint64_t> outByproductPortOpt;
    for (uint64_t pid : prodNode->output_ports) {
        const Port* p = graph->getPort(pid);
        ASSERT_NE(p, nullptr);
        if (p->resource_key == "iron_ore") outOrePortOpt = pid;
        else if (p->resource_key == "byproduct") outByproductPortOpt = pid;
    }
    ASSERT_TRUE(outOrePortOpt.has_value());
    ASSERT_TRUE(outByproductPortOpt.has_value());
    const uint64_t outOrePortId = *outOrePortOpt;
    const uint64_t outByproductPortId = *outByproductPortOpt;
    ASSERT_FALSE(consNode->input_ports.empty());
    ASSERT_FALSE(consNode->output_ports.empty());
    ASSERT_FALSE(bypConsNode->input_ports.empty());
    const uint64_t inOrePortId = consNode->input_ports[0];
    const uint64_t outPlatePortId = consNode->output_ports[0];
    const uint64_t inByproductPortId = bypConsNode->input_ports[0];

    graph->addConnection(outOrePortId, inOrePortId);
    graph->addConnection(outByproductPortId, inByproductPortId);
    ASSERT_TRUE(graph->connectionExists(outOrePortId, inOrePortId));
    ASSERT_TRUE(graph->connectionExists(outByproductPortId, inByproductPortId));
    graph->setPortConstraint(inByproductPortId, 0.0);
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(outPlatePortId, -1.0, 1.0));

    const Resource* plateRes = graph->getGameData().findResource("iron_plate");
    const Resource* byproductRes = graph->getGameData().findResource("byproduct");
    ASSERT_NE(plateRes, nullptr);
    ASSERT_NE(byproductRes, nullptr);

    const Port* outPlatePort = graph->getPort(outPlatePortId);
    const Port* inOrePort = graph->getPort(inOrePortId);
    const Port* outByproductPort = graph->getPort(outByproductPortId);
    ASSERT_NE(outPlatePort, nullptr);
    ASSERT_NE(inOrePort, nullptr);
    ASSERT_NE(outByproductPort, nullptr);

    // 1. Baseline in PerSecond (canonical /s)
    ASSERT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerSecond);
    EXPECT_DOUBLE_EQ(outPlatePort->user_constraint, 1.0);
    EXPECT_NEAR(outPlatePort->rate, 1.0, 1e-6);
    EXPECT_NEAR(inOrePort->rate, 1.0, 1e-6);
    EXPECT_NEAR(outByproductPort->excess_rate, 1.0, 1e-6);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "1 [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *inOrePort), "1");
    EXPECT_NE(buildEditorPinTooltipText(editor, *outPlatePort, *plateRes, false)
                  .find("target: 1/s (100.0%)"),
              std::string::npos);
    EXPECT_NE(buildEditorPinTooltipText(editor, *outByproductPort, *byproductRes, true)
                  .find("Excess: 1/s"),
              std::string::npos);

    // Opening Pin Context Menu in PerSecond populates display rate "1"
    drawEditorPinPopupFrame(editor, outPlatePortId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "1");
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);

    // 2. Switch RateUnit to PerMinute (60x display scale)
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute));
    EXPECT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerMinute);
    EXPECT_DOUBLE_EQ(outPlatePort->user_constraint, 1.0);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "60 [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *inOrePort), "60");
    EXPECT_NE(buildEditorPinTooltipText(editor, *outPlatePort, *plateRes, false)
                  .find("target: 60/min (100.0%)"),
              std::string::npos);
    EXPECT_NE(buildEditorPinTooltipText(editor, *outByproductPort, *byproductRes, true)
                  .find("Excess: 60/min"),
              std::string::npos);

    // 3. Open Pin Context Menu in PerMinute: buffer initializes to "60"; typing "120" stores 2.0/s
    drawEditorPinPopupFrame(editor, outPlatePortId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "60");
    drawEditorPinPopupFrame(editor, outPlatePortId, false); // settle appearing focus onto InputText

    io.AddInputCharactersUTF8("120");
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    EXPECT_EQ(getPinConstraintBuffer(editor), "120");
    EXPECT_NEAR(outPlatePort->user_constraint, 2.0, 1e-9);
    EXPECT_NEAR(outPlatePort->rate, 2.0, 1e-6);
    EXPECT_NEAR(outByproductPort->excess_rate, 2.0, 1e-6);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "120 [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *inOrePort), "120");
    EXPECT_NE(buildEditorPinTooltipText(editor, *outPlatePort, *plateRes, false)
                  .find("target: 120/min (100.0%)"),
              std::string::npos);
    EXPECT_NE(buildEditorPinTooltipText(editor, *outByproductPort, *byproductRes, true)
                  .find("Excess: 120/min"),
              std::string::npos);

    // Dismiss popup by clicking outside to commit SetPortConstraintCommand (1.0/s -> 2.0/s)
    io.AddMousePosEvent(1200.0f, 700.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    ASSERT_EQ(getEditorUndoStackSize(editor), 3u);
    EXPECT_DOUBLE_EQ(outPlatePort->user_constraint, 2.0);
    renderEditorFrame(editor);

    // 4. Switch RateUnit to PerHour (3600x display scale)
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerMinute, gamedata::RateUnit::PerHour));
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "7200 [T]");
    EXPECT_NE(buildEditorPinTooltipText(editor, *outPlatePort, *plateRes, false)
                  .find("target: 7200/h (100.0%)"),
              std::string::npos);
    drawEditorPinPopupFrame(editor, outPlatePortId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "7200");
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);

    // 5. Undo/Redo across RateUnit and SetPortConstraint transitions
    editor.undo(); // PerHour -> PerMinute
    EXPECT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerMinute);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "120 [T]");

    editor.undo(); // constraint 2.0/s -> 1.0/s (still PerMinute)
    EXPECT_DOUBLE_EQ(outPlatePort->user_constraint, 1.0);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "60 [T]");

    editor.undo(); // PerMinute -> PerSecond
    EXPECT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerSecond);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "1 [T]");
    drawEditorPinPopupFrame(editor, outPlatePortId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "1");
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorPinPopupFrame(editor, outPlatePortId, false);

    editor.redo(); // PerSecond -> PerMinute
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "60 [T]");

    editor.redo(); // constraint 1.0/s -> 2.0/s
    EXPECT_DOUBLE_EQ(outPlatePort->user_constraint, 2.0);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "120 [T]");

    editor.redo(); // PerMinute -> PerHour
    EXPECT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerHour);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPlatePort), "7200 [T]");
}


// -----------------------------------------------------------------------------
// v0.12 Bug Audit Fixes (#12, #14, #15, #16, #18)
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, Audit12_LinkContextMenu_DeleteLinkSkipsPostDeleteDebugInfo) {
    struct SettingsGuard {
        AppSettings prev = SettingsManager::instance().getSettings();
        ~SettingsGuard() { SettingsManager::instance().setSettings(prev); }
    } settingsGuard;

    AppSettings s = settingsGuard.prev;
    s.showDebugInfo = true;
    SettingsManager::instance().setSettings(s);

    GameData gd;
    gd.game.id = "audit12_test";
    gd.game.name = "Audit12Test";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "extract_ore", "Extract Ore", 1.0, {"miner"}, {}, {{"iron_ore", 1.0}});
    gamedata::upsertRecipe(gd, "smelt_plate", "Smelt Plate", 1.0, {"smelter"},
                           {{"iron_ore", 1.0}}, {{"iron_plate", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "audit12.fpp", "Audit12");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "extract_ore");
    const uint64_t smelter1Id = graph->addNode("Smelter1", "smelt_plate");
    const uint64_t smelter2Id = graph->addNode("Smelter2", "smelt_plate");
    const uint64_t outPortId = graph->getNode(minerId)->output_ports.front();
    const uint64_t inPort1Id = graph->getNode(smelter1Id)->input_ports.front();
    const uint64_t inPort2Id = graph->getNode(smelter2Id)->input_ports.front();

    const uint64_t link1Id = graph->addConnection(outPortId, inPort1Id);
    const uint64_t link2Id = graph->addConnection(outPortId, inPort2Id);
    ASSERT_NE(link1Id, static_cast<uint64_t>(-1));
    ASSERT_NE(link2Id, static_cast<uint64_t>(-1));
    ASSERT_EQ(graph->getConnections().size(), 2u);

    // 1. Delete link 1 (which swaps link 2 into index 0): Debug Info must NOT render for swapped link 2.
    drawEditorLinkPopupFrame(editor, link1Id, true);
    drawEditorLinkPopupFrame(editor, link1Id, false);
    ImGuiWindow* popupWin = findOpenPopupWindow();
    ASSERT_NE(popupWin, nullptr);
    const float heightWithDebug = popupWin->DC.CursorMaxPos.y - popupWin->DC.CursorStartPos.y;
    const ImGuiID deleteLinkId = popupWin->GetID("Delete Link");

    ImGui::ActivateItemByID(deleteLinkId);
    drawEditorLinkPopupFrame(editor, link1Id, false);
    const float heightAfterDelete = popupWin->DC.CursorMaxPos.y - popupWin->DC.CursorStartPos.y;

    EXPECT_EQ(graph->getConnection(link1Id), nullptr);
    EXPECT_EQ(graph->getConnections().size(), 1u);
    EXPECT_LT(heightAfterDelete, heightWithDebug - 30.0f);

    // 2. Delete the remaining last link (pop_back): must not read past end() or crash.
    drawEditorLinkPopupFrame(editor, link2Id, true);
    drawEditorLinkPopupFrame(editor, link2Id, false);
    popupWin = findOpenPopupWindow();
    ASSERT_NE(popupWin, nullptr);
    const float height2WithDebug = popupWin->DC.CursorMaxPos.y - popupWin->DC.CursorStartPos.y;
    ImGui::ActivateItemByID(popupWin->GetID("Delete Link"));
    drawEditorLinkPopupFrame(editor, link2Id, false);
    const float height2AfterDelete = popupWin->DC.CursorMaxPos.y - popupWin->DC.CursorStartPos.y;

    EXPECT_TRUE(graph->getConnections().empty());
    EXPECT_LT(height2AfterDelete, height2WithDebug - 30.0f);
}

TEST_F(ApplicationLifecycleTest, Audit14_PinDragAndBackgroundMenu_StoreScreenPopupPosOnce) {
    GameData gd;
    gd.game.id = "audit14_test";
    gd.game.name = "Audit14Test";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "extract_ore", "Extract Ore", 1.0, {"miner"}, {}, {{"iron_ore", 1.0}});
    gamedata::upsertRecipe(gd, "smelt_plate", "Smelt Plate", 1.0, {"smelter"},
                           {{"iron_ore", 1.0}}, {{"iron_plate", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "audit14.fpp", "Audit14");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    executeEditorCommand(editor, std::make_unique<AddNodeCommand>(
        "Miner", "extract_ore", static_cast<uint64_t>(-1), Vec2{2000.0f, 2000.0f}));
    ASSERT_EQ(graph->getNodes().size(), 1u);
    const uint64_t minerId = graph->getNodes().front().id;
    const uint64_t outPortId = graph->getNodes().front().output_ports.front();

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Pan + zoom to an off-origin region so canvas coords (~2000) differ strongly from screen coords.
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::NavigateTo(ImRect(1900.0f, 1900.0f, 2540.0f, 2260.0f), true, 0.0f);
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detailCtx, nullptr);
    auto* pinPtr = detailCtx->FindPin(IdUtils::toPinId(outPortId));
    ASSERT_NE(pinPtr, nullptr);

    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    const float zoom = ax::NodeEditor::GetCurrentZoom();
    const ImVec2 pinScreen = ax::NodeEditor::CanvasToScreen(pinPtr->m_Bounds.GetCenter());
    const ImVec2 dropScreen(pinScreen.x + 220.0f, pinScreen.y + 40.0f);
    const ImVec2 expectedCanvas = ax::NodeEditor::ScreenToCanvas(dropScreen);
    ax::NodeEditor::SetCurrentEditor(nullptr);
    ASSERT_LT(zoom, 0.85f);
    ASSERT_GT(expectedCanvas.x, 1800.0f);

    // Part A: Drag from output pin to empty background and release to trigger QueryNewNode.
    ASSERT_TRUE(pinPtr->m_IsLive) << "pin not live, pos=" << expectedCanvas.x << "," << expectedCanvas.y;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(pinScreen.x, pinScreen.y);
    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    const ax::NodeEditor::PinId hovPin = ax::NodeEditor::GetHoveredPin();
    ax::NodeEditor::SetCurrentEditor(nullptr);
    EXPECT_EQ(hovPin, IdUtils::toPinId(outPortId))
        << "pinScreen=" << pinScreen.x << "," << pinScreen.y
        << " pinBounds=" << pinPtr->m_Bounds.Min.x << "," << pinPtr->m_Bounds.Min.y
        << ".." << pinPtr->m_Bounds.Max.x << "," << pinPtr->m_Bounds.Max.y;
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(dropScreen.x, dropScreen.y);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_NE(findOpenPopupWindow(), nullptr);
    const ImVec2 storedFromPinDrag = getStoredPopupPosition(editor);
    EXPECT_NEAR(storedFromPinDrag.x, dropScreen.x, 5.0f);
    EXPECT_NEAR(storedFromPinDrag.y, dropScreen.y, 5.0f);

    ImGuiWindow* tableWin = findEditorWindowContaining("RecipeList");
    ASSERT_NE(tableWin, nullptr);
    const ImVec2 row0ClickPos(tableWin->Pos.x + tableWin->Size.x * 0.5f,
                              tableWin->Pos.y + ImGui::GetFrameHeight() + 20.0f);
    io.AddMousePosEvent(row0ClickPos.x, row0ClickPos.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    ASSERT_EQ(graph->getNodes().size(), 2u);
    uint64_t createdId = 0;
    for (const auto& n : graph->getNodes()) {
        if (n.id != minerId) createdId = n.id;
    }
    ASSERT_NE(graph->getNode(createdId), nullptr);
    const Vec2 createdPos = graph->getNode(createdId)->position;

    // Single ScreenToCanvas places X directly at expectedCanvas.x (double transform diverges by >400 px).
    EXPECT_NEAR(createdPos.x, expectedCanvas.x, 5.0f);
    EXPECT_NEAR(createdPos.y, expectedCanvas.y, 120.0f);

    // Part B: Right-click empty background triggers ShowBackgroundContextMenu.
    const ImVec2 bgScreen(120.0f, 120.0f);
    io.AddMousePosEvent(bgScreen.x, bgScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_NE(findOpenPopupWindow(), nullptr);
    const ImVec2 storedFromBg = getStoredPopupPosition(editor);
    EXPECT_NEAR(storedFromBg.x, bgScreen.x, 5.0f);
    EXPECT_NEAR(storedFromBg.y, bgScreen.y, 5.0f);
}

TEST_F(ApplicationLifecycleTest, Audit15_LiveEdits_IncludedInIsDirtyAndCommittedOnSaveAsAndCopy) {
    const char* manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "audit15_test", "name": "Audit15Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "parameters": {
        "input_scale": {
          "label": "Input Scale", "type": "number", "min": "0.5", "max": "20.0",
          "default": 1.0,
          "ui": { "widget": "input", "format": "%.2f", "group": "Tuning", "placement": "panel" }
        }
      },
      "profiles": {
        "prof": {
          "params": ["input_scale"],
          "craft_time": "recipe.time / param.input_scale"
        }
      },
      "machines": [
        { "id": "assembler", "name": "Assembler", "profile": "prof", "categories": ["craft"] }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "category": "craft", "time": 1,
          "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    {
        Application app;
        auto editorUnique = std::make_unique<FactoryNodeEditor>(pkg, dirA / "audit15.fpp", "Audit15");
        FactoryNodeEditor* editor = editorUnique.get();
        addEditorDirectly(app, std::move(editorUnique));

        FactoryGraph* graph = editor->getGraph();
        const uint64_t nodeId = graph->addNode("Smelt", "smelt");
        ASSERT_NE(graph->getNode(nodeId), nullptr);
        const uint64_t outPortId = graph->getNode(nodeId)->output_ports.front();
        executeEditorCommand(*editor, std::make_unique<SetPortConstraintCommand>(outPortId, -1.0, 10.0));
        ASSERT_TRUE(editor->save());
        ASSERT_FALSE(editor->isDirty());
        EXPECT_NEAR(graph->getNode(nodeId)->machine_count, 10.0, 1e-6);

        renderEditorFrame(*editor);
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
        ax::NodeEditor::SetCurrentEditor(nullptr);
        renderEditorFrame(*editor);

        ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
        ASSERT_NE(inspectorPanel, nullptr);
        const ImGuiID panelParamsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
        const ImGuiID scaleInputId = ImHashStr("##val", 0, ImHashStr("input_scale", 0, panelParamsRoot));

        // 1. Live parameter edit without Enter/deactivation must mark isDirty() and trigger quit prompt.
        ImGui::ActivateItemByID(scaleInputId);
        renderEditorFrame(*editor);
        ImGuiIO& io = ImGui::GetIO();
        io.AddInputCharactersUTF8("2");
        renderEditorFrame(*editor);

        EXPECT_TRUE(editor->isDirty());
        app.requestQuit();
        EXPECT_TRUE(app.isUnsavedChangesDialogOpen());

        // Settle edit cleanly and add 999 offscreen filler nodes so graph >= 1000 (deferred solve path).
        io.AddKeyEvent(ImGuiKey_Enter, true);
        io.AddKeyEvent(ImGuiKey_Enter, false);
        renderEditorFrame(*editor);
        for (int i = 0; i < 999; ++i) {
            const uint64_t fillerId = graph->addNode("Smelt", "smelt");
            graph->setNodePosition(fillerId, Vec2{8000.0f, 8000.0f});
        }
        markQuadtreeDirty(*editor);
        ASSERT_GE(graph->getNodes().size(), 1000u);
        ASSERT_TRUE(editor->save());
        ASSERT_FALSE(editor->isDirty());

        // 2. Live edit on >=1000-node graph without Enter -> saveAs must commit, solve, and clear dirty on SwitchToNewFile.
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
        ax::NodeEditor::SetCurrentEditor(nullptr);
        renderEditorFrame(*editor);

        ImGui::ActivateItemByID(scaleInputId);
        renderEditorFrame(*editor);
        io.AddInputCharactersUTF8("4");
        renderEditorFrame(*editor);
        EXPECT_TRUE(editor->isDirty());

        const size_t undoBeforeSaveAs = getEditorUndoStackSize(*editor);
        const fs::path copyPath = dirB / "audit15_copy.fpp";
        ASSERT_TRUE(editor->saveAs(copyPath, SaveAsMode::KeepCurrentFile));
        EXPECT_EQ(getEditorUndoStackSize(*editor), undoBeforeSaveAs + 1);
        EXPECT_NEAR(graph->getNode(nodeId)->machine_count, 2.5, 1e-6);

        FactoryGraph loadedCopy(graph->getGameData());
        ASSERT_TRUE(ProjectIO::loadProject(copyPath, loadedCopy));
        const Node* loadedNode = loadedCopy.getNode(nodeId);
        ASSERT_NE(loadedNode, nullptr);
        ASSERT_TRUE(loadedNode->params.contains("input_scale"));
        EXPECT_NEAR(loadedNode->params.at("input_scale").asNumber(), 4.0, 1e-6);

        // Also test SwitchToNewFile with a fresh live edit -> must commit, solve, clear isDirty().
        ImGui::ClearActiveID();
        renderEditorFrame(*editor);
        ImGui::ActivateItemByID(scaleInputId);
        renderEditorFrame(*editor);
        io.AddInputCharactersUTF8("5");
        renderEditorFrame(*editor);
        EXPECT_TRUE(editor->isDirty());

        ASSERT_TRUE(editor->saveAs(dirB / "audit15_switched.fpp", SaveAsMode::SwitchToNewFile));
        EXPECT_FALSE(editor->isDirty());
        EXPECT_NEAR(graph->getNode(nodeId)->machine_count, 2.0, 1e-6);

        // 3. copy() while a live edit is pending on >=1000-node graph must commit & solve before copying.
        ImGui::ClearActiveID();
        renderEditorFrame(*editor);
        ImGui::ActivateItemByID(scaleInputId);
        renderEditorFrame(*editor);
        io.AddInputCharactersUTF8("10");
        renderEditorFrame(*editor);
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
        ax::NodeEditor::SetCurrentEditor(nullptr);

        const size_t undoBeforeCopy = getEditorUndoStackSize(*editor);
        CopyBuffer copyBuf;
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        editor->copy(copyBuf);
        ax::NodeEditor::SetCurrentEditor(nullptr);
        EXPECT_EQ(getEditorUndoStackSize(*editor), undoBeforeCopy + 1);
        ASSERT_TRUE(copyBuf.nodes.contains(nodeId));
        EXPECT_NEAR(copyBuf.nodes.at(nodeId).machine_count, 1.0, 1e-6);
        EXPECT_TRUE(editor->isDirty());
    }

    {
        // 4. Pin Context Menu live constraint edit without Enter/close:
        //    must report isDirty()=true, prompt on requestQuit(), commit on save(),
        //    not duplicate undo on close, and commit before undo().
        Application app2;
        auto editorUnique = std::make_unique<FactoryNodeEditor>(pkg, dirA / "audit15_pin.fpp", "Audit15Pin");
        FactoryNodeEditor* editor2 = editorUnique.get();
        addEditorDirectly(app2, std::move(editorUnique));

        FactoryGraph* graph2 = editor2->getGraph();
        const uint64_t nodeId = graph2->addNode("Smelt", "smelt");
        const uint64_t outPortId = graph2->getNode(nodeId)->output_ports.front();
        executeEditorCommand(*editor2, std::make_unique<SetPortConstraintCommand>(outPortId, -1.0, 10.0));
        ASSERT_TRUE(editor2->save());
        ASSERT_FALSE(editor2->isDirty());
        const size_t undoBeforePin = getEditorUndoStackSize(*editor2);

        ImGuiIO& io = ImGui::GetIO();
        drawEditorPinPopupFrame(*editor2, outPortId, true);
        drawEditorPinPopupFrame(*editor2, outPortId, false);
        io.AddInputCharactersUTF8("20");
        drawEditorPinPopupFrame(*editor2, outPortId, false);

        EXPECT_TRUE(editor2->isDirty());
        app2.requestQuit();
        EXPECT_TRUE(app2.isUnsavedChangesDialogOpen());

        ASSERT_TRUE(editor2->save());
        EXPECT_FALSE(editor2->isDirty());
        EXPECT_EQ(getEditorUndoStackSize(*editor2), undoBeforePin + 1);
        EXPECT_NEAR(graph2->getPort(outPortId)->user_constraint, 20.0, 1e-6);

        // Dismiss popup by clicking outside -> must NOT push a duplicate undo command.
        io.AddMousePosEvent(900.0f, 600.0f);
        io.AddMouseButtonEvent(0, true);
        drawEditorPinPopupFrame(*editor2, outPortId, false);
        io.AddMouseButtonEvent(0, false);
        drawEditorPinPopupFrame(*editor2, outPortId, false);
        EXPECT_EQ(getEditorUndoStackSize(*editor2), undoBeforePin + 1);

        // Live edit again and undo() while popup is still open -> commits then undoes cleanly back to 20.
        drawEditorPinPopupFrame(*editor2, outPortId, true);
        drawEditorPinPopupFrame(*editor2, outPortId, false);
        io.AddInputCharactersUTF8("40");
        drawEditorPinPopupFrame(*editor2, outPortId, false);
        EXPECT_NEAR(graph2->getPort(outPortId)->user_constraint, 40.0, 1e-6);

        editor2->undo();
        EXPECT_NEAR(graph2->getPort(outPortId)->user_constraint, 20.0, 1e-6);
    }
}

TEST_F(ApplicationLifecycleTest, Audit16_DrawNodes_KeepsActiveParamEditNodeWhenCulledOffscreen) {
    const char* manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "audit16_test", "name": "Audit16Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "parameters": {
        "overclock": {
          "label": "Overclock", "type": "number", "min": "1", "max": "250",
          "default": 100, "unit": "%",
          "ui": { "widget": "input", "format": "%.1f", "group": "Tuning", "placement": "body" }
        }
      },
      "profiles": {
        "prof": {
          "params": ["overclock"],
          "craft_time": "recipe.time / (param.overclock / 100)"
        }
      },
      "machines": [
        { "id": "assembler", "name": "Assembler", "profile": "prof", "categories": ["craft"] }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "category": "craft", "time": 1,
          "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "audit16.fpp", "Audit16");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    executeEditorCommand(editor, std::make_unique<AddNodeCommand>(
        "Smelt", "smelt", static_cast<uint64_t>(-1), Vec2{0.0f, 0.0f}));
    executeEditorCommand(editor, std::make_unique<AddNodeCommand>(
        "Smelt", "smelt", static_cast<uint64_t>(-1), Vec2{4000.0f, 0.0f}));
    ASSERT_EQ(graph->getNodes().size(), 2u);
    const uint64_t node1Id = graph->getNodes()[0].id;
    const uint64_t node2Id = graph->getNodes()[1].id;

    graph->setNodePosition(node1Id, Vec2{0.0f, 0.0f});
    graph->setNodePosition(node2Id, Vec2{4000.0f, 0.0f});
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::NavigateTo(ImRect(-150.0f, -150.0f, 450.0f, 250.0f), true, 0.0f);
    ax::NodeEditor::SetCurrentEditor(nullptr);
    markQuadtreeDirty(editor);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ImGuiWindow* hostWin = findEditorWindowContaining("EditorHost");
    ASSERT_NE(hostWin, nullptr);
    const ImGuiID editorScope = ImHashStr(editor.getName().c_str(), 0, hostWin->ID);
    const std::string bodyScopeName = "##nbody_" + std::to_string(node1Id);
    const ImGuiID bodyNodeScope = ImHashStr(bodyScopeName.c_str(), 0, editorScope);
    const ImGuiID bodyOcScope = ImHashStr("overclock", 0, bodyNodeScope);
    const ImGuiID bodyOcInputId = ImHashStr("##val", 0, bodyOcScope);

    // Begin editing node1's body parameter without pressing Enter/deactivating.
    ImGui::ActivateItemByID(bodyOcInputId);
    renderEditorFrame(editor);
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("200");
    renderEditorFrame(editor);

    ASSERT_TRUE(isActiveParamEdit(editor));
    ASSERT_TRUE(graph->getNode(node1Id)->params.contains("overclock"));
    EXPECT_NEAR(graph->getNode(node1Id)->params.at("overclock").asNumber(), 200.0, 1e-6);

    const size_t undoBeforePan = getEditorUndoStackSize(editor);

    // Pan/navigate completely off node1 so only node2 (at 4000,0) is inside the viewport.
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::NavigateTo(ImRect(3900.0f, -100.0f, 4500.0f, 300.0f), true, 0.0f);
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_GT(editor.getDebugInfo().viewBoundsMin[0], 1000.0f);

    // Press Enter while node1 is offscreen: trackContinuousScalar must still run, commit undo, and clear active edit.
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforePan + 1);
    EXPECT_FALSE(isActiveParamEdit(editor));

    // Hovering node2 must now show a node tooltip (not suppressed by a stuck m_activeParamEdit.active).
    const ImVec2 hoverNode2Pos = getNodeCenterScreenPos(editor, node2Id);
    io.AddMousePosEvent(hoverNode2Pos.x, hoverNode2Pos.y);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ImGuiWindow* tooltipWin = findEditorWindowContaining("##Tooltip");
    ASSERT_NE(tooltipWin, nullptr);
    EXPECT_TRUE(tooltipWin->Active);
}

TEST_F(ApplicationLifecycleTest, Audit18_NumberStepper_RejectsNonFiniteTempInput) {
    const char* manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "audit18_test", "name": "Audit18Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "parameters": {
        "overclock_bounded": {
          "label": "Overclock", "type": "number", "min": "50", "max": "250",
          "default": 100, "step": 10, "unit": "%",
          "ui": { "widget": "stepper", "format": "%.1f", "group": "Tuning", "placement": "panel" }
        },
        "rate_unbounded": {
          "label": "Scale", "type": "number",
          "default": 10, "step": 1,
          "ui": { "widget": "stepper", "format": "%.2f", "group": "Tuning", "placement": "panel" }
        }
      },
      "profiles": {
        "prof": {
          "params": ["overclock_bounded", "rate_unbounded"],
          "craft_time": "recipe.time / ((param.overclock_bounded / 100) * param.rate_unbounded)"
        }
      },
      "machines": [
        { "id": "assembler", "name": "Assembler", "profile": "prof", "categories": ["craft"] }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "category": "craft", "time": 1,
          "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "audit18.fpp", "Audit18");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t nodeId = graph->addNode("Smelt", "smelt");
    ASSERT_NE(graph->getNode(nodeId), nullptr);
    ASSERT_TRUE(editor.save());
    ASSERT_FALSE(editor.isDirty());

    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(inspectorPanel, nullptr);
    const ImGuiID panelParamsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
    const ImGuiID ocValId = ImHashStr("##val", 0, ImHashStr("overclock_bounded", 0, panelParamsRoot));
    const ImGuiID rateValId = ImHashStr("##val", 0, ImHashStr("rate_unbounded", 0, panelParamsRoot));

    const size_t undoBefore = getEditorUndoStackSize(editor);
    ImGuiIO& io = ImGui::GetIO();

    // 1. Bounded stepper: TempInputScalar typing "nan" + Enter must be rejected without writing NaN.
    ImGui::GetCurrentContext()->NavNextActivateId = ocValId;
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("nan");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    if (auto it = node->params.find("overclock_bounded"); it != node->params.end()) {
        EXPECT_TRUE(it->second.isNumber() && std::isfinite(it->second.asNumber()));
    }
    const auto* evalAfterNan = graph->getNodeEval(nodeId);
    ASSERT_NE(evalAfterNan, nullptr);
    EXPECT_EQ(evalAfterNan->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(std::isfinite(evalAfterNan->resolved_params.at("overclock_bounded").asNumber()));
    EXPECT_FALSE(editor.isDirty());
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBefore);

    // 2. Unbounded stepper: TempInputScalar typing "inf" + Enter must be rejected without writing Inf.
    ImGui::GetCurrentContext()->NavNextActivateId = rateValId;
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("inf");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    if (auto it = node->params.find("rate_unbounded"); it != node->params.end()) {
        EXPECT_TRUE(it->second.isNumber() && std::isfinite(it->second.asNumber()));
    }
    const auto* evalAfterInf = graph->getNodeEval(nodeId);
    ASSERT_NE(evalAfterInf, nullptr);
    EXPECT_EQ(evalAfterInf->status, gamedata::EvalStatus::OK);
    EXPECT_TRUE(std::isfinite(evalAfterInf->resolved_params.at("rate_unbounded").asNumber()));
    EXPECT_FALSE(editor.isDirty());
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBefore);

    const nlohmann::json serialized = graph->serialize();
    for (const auto& jNode : serialized.at("nodes")) {
        if (jNode.contains("params") && jNode.at("params").is_object()) {
            for (auto it = jNode.at("params").begin(); it != jNode.at("params").end(); ++it) {
                EXPECT_FALSE(it.value().is_null()) << "Param " << it.key() << " serialized as null";
            }
        }
    }
}


TEST_F(ApplicationLifecycleTest, NodeEditor_SpaceAndCtrlDNotCapturedByEnd) {
    ed::Config cfg;
    ed::EditorContext* ctx = ed::CreateEditor(&cfg);
    ASSERT_NE(ctx, nullptr);
    auto* detail = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(ctx);
    ed::SetCurrentEditor(ctx);

    auto runFrame = [&](ImGuiKey key, bool ctrl) {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(800, 600);
        io.DeltaTime = 1.0f / 60.0f;
        if (ctrl) {
            io.AddKeyEvent(ImGuiMod_Ctrl, true);
        }
        if (key != ImGuiKey_None) {
            io.AddKeyEvent(key, true);
        }

        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::SetNextWindowFocus();
        ImGui::Begin("TestCanvas");
        ed::Begin("Canvas", ImVec2(640, 480));
        ed::BeginNode(ed::NodeId(1), ImVec2(0.0f, 0.0f));
        ImGui::TextUnformatted("Node");
        ed::EndNode();
        ed::End();
        EXPECT_EQ(detail->GetCurrentAction(), nullptr);
        ImGui::End();
        ImGui::EndFrame();

        if (key != ImGuiKey_None) {
            io.AddKeyEvent(key, false);
        }
        if (ctrl) {
            io.AddKeyEvent(ImGuiMod_Ctrl, false);
        }
    };

    // Warm up focus and select the node so Ctrl+D would have had a selection context.
    runFrame(ImGuiKey_None, false);
    ed::SelectNode(ed::NodeId(1), false);
    runFrame(ImGuiKey_None, false);

    // Space and Ctrl+D must not be captured by a ShortcutAction inside ed::End().
    runFrame(ImGuiKey_Space, false);
    runFrame(ImGuiKey_D, true);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_ShowGridFalseSkipsGridLines) {
    auto countCanvasDrawVerts = [](bool showGrid) -> int {
        ed::Config cfg;
        cfg.ShowGrid = showGrid;
        ed::EditorContext* ctx = ed::CreateEditor(&cfg);
        ed::SetCurrentEditor(ctx);

        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(800, 600);
        io.DeltaTime = 1.0f / 60.0f;

        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("GridTestCanvas");
        ed::Begin("Canvas", ImVec2(640, 480));
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const int vertsBefore = drawList->VtxBuffer.Size;
        ed::End();
        const int vertsAfter = drawList->VtxBuffer.Size;
        ImGui::End();
        ImGui::EndFrame();

        ed::SetCurrentEditor(nullptr);
        ed::DestroyEditor(ctx);
        return vertsAfter - vertsBefore;
    };

    const int vertsOff = countCanvasDrawVerts(false);
    const int vertsOn  = countCanvasDrawVerts(true);

    // With ShowGrid=false, only the background fill rect is emitted (<= 12 vertices
    // with AA fringe), whereas ShowGrid=true emits ~35 grid lines (> 100 extra verts).
    EXPECT_GT(vertsOff, 0);
    EXPECT_LE(vertsOff, 12);
    EXPECT_GT(vertsOn, vertsOff + 100);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_ExplicitSizeBoundsAndEndNodeMeasured) {
    ed::Config cfg;
    ed::EditorContext* ctx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(ctx);
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(ctx);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    io.DeltaTime = 1.0f / 60.0f;

    ImVec2 measuredExplicit(0.0f, 0.0f);
    ImVec2 measuredAuto(0.0f, 0.0f);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(800, 600));
    ImGui::Begin("ExplicitSizeCanvas");
    ed::Begin("Canvas", ImVec2(640, 480));

    ed::BeginNode(ed::NodeId(10), ImVec2(120.0f, 80.0f), ImVec2(240.0f, 110.0f));
    ImGui::TextUnformatted("Hi");
    ed::EndNode(&measuredExplicit);

    ed::BeginNode(ed::NodeId(11), ImVec2(400.0f, 80.0f));
    ImGui::TextUnformatted("Auto-sized content");
    ed::EndNode(&measuredAuto);

    ed::End();
    ImGui::End();
    ImGui::EndFrame();

    // Explicit-sized node keeps exact requested bounds even though measured content is smaller
    auto* explicitNode = detail->FindNode(ed::NodeId(10));
    ASSERT_NE(explicitNode, nullptr);
    EXPECT_FLOAT_EQ(explicitNode->m_Bounds.Min.x, 120.0f);
    EXPECT_FLOAT_EQ(explicitNode->m_Bounds.Min.y, 80.0f);
    EXPECT_FLOAT_EQ(explicitNode->m_Bounds.GetWidth(), 240.0f);
    EXPECT_FLOAT_EQ(explicitNode->m_Bounds.GetHeight(), 110.0f);
    EXPECT_GT(measuredExplicit.x, 0.0f);
    EXPECT_LT(measuredExplicit.x, 240.0f);

    // Auto-sized node (size == 0) tracks measured content size
    auto* autoNode = detail->FindNode(ed::NodeId(11));
    ASSERT_NE(autoNode, nullptr);
    EXPECT_FLOAT_EQ(autoNode->m_Bounds.Min.x, 400.0f);
    EXPECT_FLOAT_EQ(autoNode->m_Bounds.Min.y, 80.0f);
    EXPECT_FLOAT_EQ(autoNode->m_Bounds.GetWidth(), measuredAuto.x);
    EXPECT_FLOAT_EQ(autoNode->m_Bounds.GetHeight(), measuredAuto.y);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_ExplicitPinGroupsDoNotInflateEndNodeMeasuredSize) {
    ed::Config cfg;
    ed::EditorContext* ctx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(ctx);
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(ctx);
    ed::GetStyle().NodePadding = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280, 720);
    io.DeltaTime = 1.0f / 60.0f;

    ImVec2 measuredFirst(0.0f, 0.0f);
    ImVec2 measuredNegative(0.0f, 0.0f);
    ImVec2 measuredFar(0.0f, 0.0f);
    ImVec2 measuredAfterFar(0.0f, 0.0f);
    ImVec2 measuredManyPins(0.0f, 0.0f);
    ImVec2 measuredEmpty(0.0f, 0.0f);
    ImVec2 measuredOverflow(0.0f, 0.0f);
    ImVec2 measuredWidgetPin(0.0f, 0.0f);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(1280, 720));
    ImGui::Begin("MeasuredSizeIsolationCanvas");
    ed::Begin("Canvas", ImVec2(1200, 680));

    auto drawCardWithExplicitPins = [](ed::NodeId nodeId, ImVec2 origin, ImVec2 size,
                                       uintptr_t basePinId, int pinCount, ImVec2* outMeasured) {
        ed::BeginNode(nodeId, origin, size);
        for (int i = 0; i < pinCount; ++i) {
            const bool isInput = (i % 2 == 0);
            const float yOff = 10.0f + static_cast<float>(i / 2) * 16.0f;
            const ImVec2 hitMin(origin.x + (isInput ? 0.0f : size.x - 36.0f), origin.y + yOff);
            const ImVec2 hitMax(hitMin.x + 36.0f, hitMin.y + 14.0f);
            const ImVec2 pivot(isInput ? origin.x : origin.x + size.x, hitMin.y + 7.0f);
            ed::BeginPin(ed::PinId(basePinId + static_cast<uintptr_t>(i)),
                         isInput ? ed::PinKind::Input : ed::PinKind::Output);
            ed::PinRect(hitMin, hitMax);
            ed::PinPivotRect(pivot, pivot);
            ed::EndPin();
        }
        ImGui::SetCursorScreenPos(origin);
        ImGui::Dummy(size);
        ed::EndNode(outMeasured);
    };

    // Node 1 right after Canvas::Begin()'s m_ViewRect dummy
    drawCardWithExplicitPins(ed::NodeId(1), ImVec2(50.0f, 40.0f), ImVec2(176.0f, 96.0f), 100, 2, &measuredFirst);
    // Node 2 at negative coordinates (far above/left of m_ViewRect.Max)
    drawCardWithExplicitPins(ed::NodeId(2), ImVec2(-320.0f, -180.0f), ImVec2(176.0f, 96.0f), 200, 4, &measuredNegative);
    // Node 3 far down/right to set a large LastItemData.Rect.Max
    drawCardWithExplicitPins(ed::NodeId(3), ImVec2(900.0f, 500.0f), ImVec2(190.0f, 120.0f), 300, 2, &measuredFar);
    // Node 4 rendered AFTER Node 3 at a smaller origin (must not inherit Node 3's max)
    drawCardWithExplicitPins(ed::NodeId(4), ImVec2(10.0f, 10.0f), ImVec2(176.0f, 96.0f), 400, 4, &measuredAfterFar);
    // Node 5 with 20 draw-list-only pins inside a compact 176x96 card (must not accumulate ItemSpacing.y)
    drawCardWithExplicitPins(ed::NodeId(5), ImVec2(240.0f, 40.0f), ImVec2(176.0f, 96.0f), 500, 20, &measuredManyPins);

    // Node 6 completely empty (no pins, no widgets): must measure 0x0, not leak prior rects
    ed::BeginNode(ed::NodeId(6), ImVec2(20.0f, 20.0f), ImVec2(176.0f, 96.0f));
    ed::EndNode(&measuredEmpty);

    // Node 7 with genuinely overflowing ImGui widget content: EndNode must still report real overflow
    const ImVec2 overflowOrigin(30.0f, 200.0f);
    ed::BeginNode(ed::NodeId(7), overflowOrigin, ImVec2(176.0f, 96.0f));
    ed::BeginPin(ed::PinId(700), ed::PinKind::Input);
    ed::PinRect(ImVec2(30.0f, 210.0f), ImVec2(66.0f, 224.0f));
    ed::PinPivotRect(ImVec2(30.0f, 217.0f), ImVec2(30.0f, 217.0f));
    ed::EndPin();
    ImGui::SetCursorScreenPos(overflowOrigin);
    ImGui::Dummy(ImVec2(260.0f, 150.0f));
    ImGui::SetCursorScreenPos(overflowOrigin);
    ImGui::Dummy(ImVec2(176.0f, 96.0f));
    ed::EndNode(&measuredOverflow);

    // Node 8 with widget-based pin (no PinRect): pin bounds and node measurement still track widget
    ed::BeginNode(ed::NodeId(8), ImVec2(500.0f, 100.0f));
    ed::BeginPin(ed::PinId(800), ed::PinKind::Output);
    ImGui::Dummy(ImVec2(24.0f, 18.0f));
    ed::EndPin();
    ed::EndNode(&measuredWidgetPin);

    ed::End();
    ImGui::End();
    ImGui::EndFrame();

    EXPECT_FLOAT_EQ(measuredFirst.x, 176.0f);
    EXPECT_FLOAT_EQ(measuredFirst.y, 96.0f);
    EXPECT_FLOAT_EQ(measuredNegative.x, 176.0f);
    EXPECT_FLOAT_EQ(measuredNegative.y, 96.0f);
    EXPECT_FLOAT_EQ(measuredFar.x, 190.0f);
    EXPECT_FLOAT_EQ(measuredFar.y, 120.0f);
    EXPECT_FLOAT_EQ(measuredAfterFar.x, 176.0f);
    EXPECT_FLOAT_EQ(measuredAfterFar.y, 96.0f);
    EXPECT_FLOAT_EQ(measuredManyPins.x, 176.0f);
    EXPECT_FLOAT_EQ(measuredManyPins.y, 96.0f);

    EXPECT_FLOAT_EQ(measuredEmpty.x, 0.0f);
    EXPECT_FLOAT_EQ(measuredEmpty.y, 0.0f);

    EXPECT_FLOAT_EQ(measuredOverflow.x, 260.0f);
    EXPECT_FLOAT_EQ(measuredOverflow.y, 150.0f);

    EXPECT_FLOAT_EQ(measuredWidgetPin.x, 24.0f);
    EXPECT_FLOAT_EQ(measuredWidgetPin.y, 18.0f);

    // Verify explicit PinRect/PinPivotRect and widget-based pin bounds remain intact
    auto* explicitPin = detail->FindPin(ed::PinId(100));
    ASSERT_NE(explicitPin, nullptr);
    EXPECT_FLOAT_EQ(explicitPin->m_Bounds.Min.x, 50.0f);
    EXPECT_FLOAT_EQ(explicitPin->m_Bounds.Min.y, 50.0f);
    EXPECT_FLOAT_EQ(explicitPin->m_Bounds.Max.x, 86.0f);
    EXPECT_FLOAT_EQ(explicitPin->m_Bounds.Max.y, 64.0f);
    EXPECT_FLOAT_EQ(explicitPin->m_Pivot.Min.x, 50.0f);
    EXPECT_FLOAT_EQ(explicitPin->m_Pivot.Min.y, 57.0f);

    auto* widgetPin = detail->FindPin(ed::PinId(800));
    ASSERT_NE(widgetPin, nullptr);
    EXPECT_FLOAT_EQ(widgetPin->m_Bounds.GetWidth(), 24.0f);
    EXPECT_FLOAT_EQ(widgetPin->m_Bounds.GetHeight(), 18.0f);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_CameraViewStateRoundTripViaProjectIO) {
    GameData gd;
    gd.game.id = "cam_game";
    gd.game.name = "CamGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt", 1.0, {"smelter"},
                           {{"iron_ore", 1.0}}, {{"iron_plate", 1.0}});
    FactoryGraph origGraph(gd);
    uint64_t nid = origGraph.addNode("Smelt", "smelt");
    ASSERT_TRUE(origGraph.setNodePosition(nid, Vec2{333.0f, -222.0f}));

    ed::Config cfg;
    ed::EditorContext* saveCtx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(saveCtx);
    ed::SetViewState(ImVec2(-450.0f, 180.0f), 0.75f);

    ImVec2 checkScroll(0.0f, 0.0f);
    float checkZoom = 0.0f;
    ed::GetViewState(&checkScroll, &checkZoom);
    EXPECT_FLOAT_EQ(checkScroll.x, -450.0f);
    EXPECT_FLOAT_EQ(checkScroll.y, 180.0f);
    EXPECT_FLOAT_EQ(checkZoom, 0.75f);

    const fs::path projectPath = dirA / "camera_roundtrip.fpp";
    ASSERT_TRUE(ProjectIO::saveProject(projectPath, origGraph, saveCtx));
    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(saveCtx);

    ed::EditorContext* loadCtx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(loadCtx);
    FactoryGraph loadedGraph(gd);
    ASSERT_TRUE(ProjectIO::loadProject(projectPath, loadedGraph));

    ImVec2 loadedScroll(0.0f, 0.0f);
    float loadedZoom = 0.0f;
    ed::GetViewState(&loadedScroll, &loadedZoom);
    EXPECT_FLOAT_EQ(loadedScroll.x, -450.0f);
    EXPECT_FLOAT_EQ(loadedScroll.y, 180.0f);
    EXPECT_FLOAT_EQ(loadedZoom, 0.75f);

    ASSERT_NE(loadedGraph.getNode(nid), nullptr);
    EXPECT_EQ(loadedGraph.getNode(nid)->position, (Vec2{333.0f, -222.0f}));

    // Verify first Begin/End preserves the loaded view state without overwriting it
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    io.DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(800, 600));
    ImGui::Begin("CamCanvas");
    ed::Begin("Canvas", ImVec2(640, 480));
    ed::End();
    ImGui::End();
    ImGui::EndFrame();

    ed::GetViewState(&loadedScroll, &loadedZoom);
    EXPECT_FLOAT_EQ(loadedScroll.x, -450.0f);
    EXPECT_FLOAT_EQ(loadedScroll.y, 180.0f);
    EXPECT_FLOAT_EQ(loadedZoom, 0.75f);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(loadCtx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_ResetTransientStateClearsSelectionHoverAndAnimations) {
    ed::Config cfg;
    ed::EditorContext* ctx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(ctx);
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(ctx);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    io.DeltaTime = 1.0f / 60.0f;

    auto renderOne = [&]() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(800, 600));
        ImGui::Begin("ResetCanvas");
        ed::Begin("Canvas", ImVec2(640, 480));
        ed::BeginNode(ed::NodeId(1), ImVec2(50.0f, 50.0f), ImVec2(120.0f, 60.0f));
        ed::BeginPin(ed::PinId(101), ed::PinKind::Output);
        ImGui::Dummy(ImVec2(10, 10));
        ed::EndPin();
        ed::EndNode();
        ed::BeginNode(ed::NodeId(2), ImVec2(300.0f, 50.0f), ImVec2(120.0f, 60.0f));
        ed::BeginPin(ed::PinId(102), ed::PinKind::Input);
        ImGui::Dummy(ImVec2(10, 10));
        ed::EndPin();
        ed::EndNode();
        ed::Link(ed::LinkId(201), ed::PinId(101), ed::PinId(102));
        ed::End();
        ImGui::End();
        ImGui::EndFrame();
    };

    renderOne();
    ed::SelectNode(ed::NodeId(1), false);
    ed::Flow(ed::LinkId(201));
    ed::NavigateTo(ImRect(0.0f, 0.0f, 500.0f, 300.0f), true, 1.0f);
    ASSERT_EQ(ed::GetSelectedObjectCount(), 1);

    ed::ResetTransientState();

    EXPECT_EQ(ed::GetSelectedObjectCount(), 0);
    EXPECT_FALSE(ed::IsNodeSelected(ed::NodeId(1)));
    EXPECT_EQ(ed::GetHoveredNode(), ed::NodeId::Invalid);
    EXPECT_EQ(ed::GetHoveredPin(), ed::PinId::Invalid);
    EXPECT_EQ(ed::GetHoveredLink(), ed::LinkId::Invalid);
    EXPECT_EQ(detail->GetCurrentAction(), nullptr);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_FindNodeO1AcrossCreationZOrderAndDeletion) {
    ed::Config cfg;
    ed::EditorContext* ctx = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(ctx);
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(ctx);

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800, 600);
    io.DeltaTime = 1.0f / 60.0f;

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(800, 600));
    ImGui::Begin("FindNodeCanvas");
    ed::Begin("Canvas", ImVec2(640, 480));
    for (uintptr_t i = 1; i <= 50; ++i) {
        ed::BeginNode(ed::NodeId(i), ImVec2(static_cast<float>(i * 10), 0.0f), ImVec2(80.0f, 40.0f));
        ImGui::Dummy(ImVec2(10, 10));
        ed::EndNode();
    }
    ed::SetNodeZPosition(ed::NodeId(5), 10.0f);
    ed::SetNodeZPosition(ed::NodeId(25), -5.0f);
    ed::End();
    ImGui::End();
    ImGui::EndFrame();

    for (uintptr_t i = 1; i <= 50; ++i) {
        auto* n = detail->FindNode(ed::NodeId(i));
        ASSERT_NE(n, nullptr);
        EXPECT_EQ(n->m_ID, ed::NodeId(i));
    }
    EXPECT_EQ(detail->FindNode(ed::NodeId(999)), nullptr);

    // Mark node 5 for deletion on new frame and verify it is removed from O(1) map too
    detail->FindNode(ed::NodeId(5))->m_DeleteOnNewFrame = true;
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(800, 600));
    ImGui::Begin("FindNodeCanvas");
    ed::Begin("Canvas", ImVec2(640, 480));
    ed::End();
    ImGui::End();
    ImGui::EndFrame();

    EXPECT_EQ(detail->FindNode(ed::NodeId(5)), nullptr);
    EXPECT_NE(detail->FindNode(ed::NodeId(25)), nullptr);

    ed::SetCurrentEditor(nullptr);
    ed::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_QueryDraggedNodesLiveAndCommitUndo) {
    GameData gd;
    gd.game.id = "drag_game";
    gd.game.name = "DragGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt", 1.0, {"smelter"},
                           {{"iron_ore", 1.0}}, {{"iron_plate", 1.0}});
    FactoryNodeEditor editor(gd, dirA / "drag_test.fpp", "DragTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    executeEditorCommand(editor, std::make_unique<AddNodeCommand>(
        "Smelt", "smelt", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    ASSERT_EQ(graph->getNodes().size(), 1u);
    const uint64_t nodeId = graph->getNodes()[0].id;
    editor.setDirty(false);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const Vec2 startPos = graph->getNode(nodeId)->position;
    const ImVec2 centerScreen = getNodeCenterScreenPos(editor, nodeId);
    const size_t undoBefore = getEditorUndoStackSize(editor);

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(centerScreen.x, centerScreen.y);
    renderEditorFrame(editor);

    // Press left mouse button and drag right by 80 px, down by 48 px
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(centerScreen.x + 80.0f, centerScreen.y + 48.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Live position on Node::position must have moved before mouse release
    const Vec2 livePos = graph->getNode(nodeId)->position;
    EXPECT_GT(livePos.x, startPos.x + 30.0f);
    EXPECT_GT(livePos.y, startPos.y + 15.0f);

    // Release mouse button -> commits MoveNodeCommand
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    const Vec2 finalPos = graph->getNode(nodeId)->position;
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBefore + 1);
    EXPECT_TRUE(editor.isDirty());
    EXPECT_NE(finalPos, startPos);

    // Undo restores exact startPos; redo restores exact finalPos
    editor.undo();
    EXPECT_EQ(graph->getNode(nodeId)->position, startPos);
    editor.redo();
    EXPECT_EQ(graph->getNode(nodeId)->position, finalPos);
}


TEST_F(ApplicationLifecycleTest, NodeEditor_MiddleClickOnNodeDoesNotSelectNode) {
    ax::NodeEditor::Config cfg;
    cfg.DragButtonIndex = 0;
    cfg.SelectButtonIndex = 0;
    cfg.NavigateButtonIndex = 2;
    cfg.ContextMenuButtonIndex = 1;

    ax::NodeEditor::EditorContext* ctx = ax::NodeEditor::CreateEditor(&cfg);
    ASSERT_NE(ctx, nullptr);

    const ax::NodeEditor::NodeId nodeA(101);
    const ax::NodeEditor::NodeId nodeB(102);
    const ImVec2 posA(100.0f, 100.0f);
    const ImVec2 sizeA(120.0f, 60.0f);
    const ImVec2 posB(400.0f, 100.0f);
    const ImVec2 sizeB(120.0f, 60.0f);
    ImVec2 nodeACenterScreen(0.0f, 0.0f);
    ImVec2 nodeBCenterScreen(0.0f, 0.0f);

    auto renderFrame = [&]() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f));
        ImGui::Begin("MiddleClickTestHost", nullptr, ImGuiWindowFlags_NoDecoration);
        ax::NodeEditor::SetCurrentEditor(ctx);
        ax::NodeEditor::Begin("MiddleClickCanvas");

        ax::NodeEditor::BeginNode(nodeA, posA, sizeA);
        ImGui::Dummy(sizeA);
        ax::NodeEditor::EndNode();

        ax::NodeEditor::BeginNode(nodeB, posB, sizeB);
        ImGui::Dummy(sizeB);
        ax::NodeEditor::EndNode();

        nodeACenterScreen = ax::NodeEditor::CanvasToScreen(
            ImVec2(posA.x + sizeA.x * 0.5f, posA.y + sizeA.y * 0.5f));
        nodeBCenterScreen = ax::NodeEditor::CanvasToScreen(
            ImVec2(posB.x + sizeB.x * 0.5f, posB.y + sizeB.y * 0.5f));

        ax::NodeEditor::End();
        ax::NodeEditor::SetCurrentEditor(nullptr);
        ImGui::End();
        ImGui::Render();
    };

    // Warm up layout so node bounds and screen coordinates are established.
    renderFrame();
    renderFrame();

    ImGuiIO& io = ImGui::GetIO();
    auto clickAt = [&](ImVec2 pos, int button) {
        io.AddMousePosEvent(pos.x, pos.y);
        renderFrame();
        io.AddMouseButtonEvent(button, true);
        renderFrame();
        io.AddMouseButtonEvent(button, false);
        renderFrame();
    };

    // 1. Middle-clicking on unselected nodeA must NOT select it.
    clickAt(nodeACenterScreen, ImGuiMouseButton_Middle);
    ax::NodeEditor::SetCurrentEditor(ctx);
    EXPECT_FALSE(ax::NodeEditor::IsNodeSelected(nodeA));
    EXPECT_EQ(ax::NodeEditor::GetSelectedObjectCount(), 0);
    ax::NodeEditor::SetCurrentEditor(nullptr);

    // 2. Left-clicking on nodeA DOES select it.
    clickAt(nodeACenterScreen, ImGuiMouseButton_Left);
    ax::NodeEditor::SetCurrentEditor(ctx);
    EXPECT_TRUE(ax::NodeEditor::IsNodeSelected(nodeA));
    EXPECT_EQ(ax::NodeEditor::GetSelectedObjectCount(), 1);
    ax::NodeEditor::SetCurrentEditor(nullptr);

    // 3. Middle-clicking on nodeB must neither select nodeB nor replace nodeA's selection.
    clickAt(nodeBCenterScreen, ImGuiMouseButton_Middle);
    ax::NodeEditor::SetCurrentEditor(ctx);
    EXPECT_TRUE(ax::NodeEditor::IsNodeSelected(nodeA));
    EXPECT_FALSE(ax::NodeEditor::IsNodeSelected(nodeB));
    EXPECT_EQ(ax::NodeEditor::GetSelectedObjectCount(), 1);
    ax::NodeEditor::SetCurrentEditor(nullptr);

    ax::NodeEditor::DestroyEditor(ctx);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_MachineCountOpensConstraintPopover) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "mc_popover_pack", "name": "MC Popover Pack" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [ { "id": "smelter", "name": "Smelter", "categories": ["smelt"] } ],
      "recipes": [
        { "id": "r_smelt", "name": "Smelt Plate", "category": "smelt", "time": 2, "in": [["ore", 1]], "out": [["plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage gd;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, gd, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(gd, dirA / "mc_popover.fpp", "McPopoverTest");
    ASSERT_TRUE(editor.isLoadedSuccessfully());

    auto* graph = editor.getGraph();
    const uint64_t nodeId = graph->addNode("Smelter", "r_smelt");
    ASSERT_NE(nodeId, static_cast<uint64_t>(-1));
    Node* node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    node->position = {120.0, 120.0};

    ImVec2 mcCenterScreen(0.0f, 0.0f);
    ImVec2 mcOuterEdgeScreen(0.0f, 0.0f);
    ImVec2 iconCenterScreen(0.0f, 0.0f);
    auto renderFrame = [&]() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f));
        ImGui::Begin("McPopoverHost", nullptr, ImGuiWindowFlags_NoDecoration);
        editor.draw();

        const NodeLayout layout = computeNodeLayout(*node, gd, NodeDensity::Default);
        const ImVec2 mcCanvasCenter(
            static_cast<float>(node->position.x) + (layout.machineCountRect.min.x + layout.machineCountRect.max.x) * 0.5f,
            static_cast<float>(node->position.y) + (layout.machineCountRect.min.y + layout.machineCountRect.max.y) * 0.5f);
        const ImVec2 mcCanvasOuterEdge(
            static_cast<float>(node->position.x) + layout.machineCountRect.min.x + 2.0f,
            static_cast<float>(node->position.y) + (layout.machineCountRect.min.y + layout.machineCountRect.max.y) * 0.5f);
        const ImVec2 iconCanvasCenter(
            static_cast<float>(node->position.x) + (layout.machineIconRect.min.x + layout.machineIconRect.max.x) * 0.5f,
            static_cast<float>(node->position.y) + (layout.machineIconRect.min.y + layout.machineIconRect.max.y) * 0.5f);

        ax::NodeEditor::SetCurrentEditor(editor.getContext());
        mcCenterScreen = ax::NodeEditor::CanvasToScreen(mcCanvasCenter);
        mcOuterEdgeScreen = ax::NodeEditor::CanvasToScreen(mcCanvasOuterEdge);
        iconCenterScreen = ax::NodeEditor::CanvasToScreen(iconCanvasCenter);
        ax::NodeEditor::SetCurrentEditor(nullptr);

        ImGui::End();
        ImGui::Render();
    };

    // Warm up canvas & node bounds.
    renderFrame();
    renderFrame();

    ImGuiIO& io = ImGui::GetIO();
    auto clickAt = [&](ImVec2 pos, int button) {
        io.AddMousePosEvent(pos.x, pos.y);
        renderFrame();
        io.AddMouseButtonEvent(button, true);
        renderFrame();
        io.AddMouseButtonEvent(button, false);
        renderFrame();
        renderFrame();
    };
    auto pressEscape = [&]() {
        io.AddKeyEvent(ImGuiKey_Escape, true);
        renderFrame();
        io.AddKeyEvent(ImGuiKey_Escape, false);
        renderFrame();
    };

    // 1. Single left-click on machine count does NOT start inline on-body editing or open a popup.
    clickAt(mcCenterScreen, ImGuiMouseButton_Left);
    EXPECT_EQ(findOpenPopupWindow(), nullptr);
    EXPECT_FALSE(isMachineConstraintPopoverOpen(editor));
    EXPECT_FALSE(isNodeContextMenuOpen(editor));
    EXPECT_EQ(ImGui::GetMouseCursor(), ImGuiMouseCursor_Hand);
    io.AddInputCharacter('9');
    renderFrame();
    node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_TRUE(node->machine_constraint_expr.empty());
    EXPECT_LT(node->machine_constraint, 0.0);

    // 2. Right-click directly on machine count opens Machine Constraint Popover (not Node Context Menu).
    clickAt(mcCenterScreen, ImGuiMouseButton_Right);
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    EXPECT_TRUE(isMachineConstraintPopoverOpen(editor));
    EXPECT_FALSE(isNodeContextMenuOpen(editor));

    // Focus settles; type "5" + Enter to set machine constraint = 5.
    renderFrame();
    io.AddInputCharacter('5');
    renderFrame();
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderFrame();
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderFrame();

    EXPECT_EQ(findOpenPopupWindow(), nullptr);
    EXPECT_FALSE(isMachineConstraintPopoverOpen(editor));
    node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->machine_constraint_expr, "5");
    EXPECT_DOUBLE_EQ(node->machine_constraint, 5.0);

    // 3. Right-clicking machine count again does NOT clear the constraint; it reopens the popover.
    clickAt(mcCenterScreen, ImGuiMouseButton_Right);
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    EXPECT_TRUE(isMachineConstraintPopoverOpen(editor));
    EXPECT_FALSE(isNodeContextMenuOpen(editor));
    node = graph->getNode(nodeId);
    ASSERT_NE(node, nullptr);
    EXPECT_EQ(node->machine_constraint_expr, "5");
    EXPECT_DOUBLE_EQ(node->machine_constraint, 5.0);
    pressEscape();
    EXPECT_EQ(findOpenPopupWindow(), nullptr);
    EXPECT_FALSE(isMachineConstraintPopoverOpen(editor));

    // 4. Double-clicking machine count opens Machine Constraint Popover (matching pin constraint UX).
    io.AddMousePosEvent(mcCenterScreen.x, mcCenterScreen.y);
    renderFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    renderFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    renderFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    renderFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    renderFrame();
    renderFrame();
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    EXPECT_TRUE(isMachineConstraintPopoverOpen(editor));
    EXPECT_FALSE(isNodeContextMenuOpen(editor));
    pressEscape();
    EXPECT_EQ(findOpenPopupWindow(), nullptr);

    // 5. Right-clicking the node outside the machine count (on the outer margin or machine icon) opens Node Context Menu.
    clickAt(mcOuterEdgeScreen, ImGuiMouseButton_Right);
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    EXPECT_TRUE(isNodeContextMenuOpen(editor));
    EXPECT_FALSE(isMachineConstraintPopoverOpen(editor));
    clickAt(ImVec2(10.0f, 10.0f), ImGuiMouseButton_Left);
    EXPECT_EQ(findOpenPopupWindow(), nullptr);

    clickAt(iconCenterScreen, ImGuiMouseButton_Right);
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    EXPECT_TRUE(isNodeContextMenuOpen(editor));
    EXPECT_FALSE(isMachineConstraintPopoverOpen(editor));
    clickAt(ImVec2(10.0f, 10.0f), ImGuiMouseButton_Left);
}


TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_MachineConstraintPopoverAndMuteToggle) {
    GameData gd;
    gd.game.id = "machine_mute_ui_test";
    gd.game.name = "MachineMuteUITest";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_ingot", "Iron Ingot");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine", "Mine", 1.0, {"miner"}, {}, {{"iron_ore", 10.0}});
    gamedata::upsertRecipe(gd, "smelt", "Smelt", 1.0, {"smelter"}, {{"iron_ore", 10.0}}, {{"iron_ingot", 10.0}});

    FactoryNodeEditor editor(gd, dirA / "machine_mute.fpp", "MachineMute");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t nMine = graph->addNode("Mine", "mine");
    const uint64_t nSmelt = graph->addNode("Smelt", "smelt");
    const uint64_t connId = graph->addConnection(
        graph->getPortBySlot(nMine, "out:0")->id,
        graph->getPortBySlot(nSmelt, "in:0")->id);
    ASSERT_NE(connId, static_cast<uint64_t>(-1));

    // 1. Open Machine Constraint Popover, type "2*3" + Enter -> sets machine constraint = 6 and solves!
    openEditorMachineConstraintPopover(editor, nSmelt, ImVec2(200.0f, 200.0f));
    renderEditorFrame(editor); // opens popover + focuses input
    renderEditorFrame(editor); // settles focus
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("2*3");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    EXPECT_EQ(graph->getNode(nSmelt)->machine_constraint_expr, "2*3");
    EXPECT_DOUBLE_EQ(graph->getNode(nSmelt)->machine_constraint, 6.0);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 6.0, 1e-6);
    EXPECT_NEAR(graph->getNode(nMine)->machine_count, 6.0, 1e-6);

    // 2. Toggle mute on selected node via toggleMuteSelectedNodes() (M shortcut target) + undo/redo!
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nSmelt));
    ax::NodeEditor::SetCurrentEditor(nullptr);

    editor.toggleMuteSelectedNodes();
    EXPECT_TRUE(graph->getNode(nSmelt)->muted);
    EXPECT_DOUBLE_EQ(graph->getNode(nSmelt)->machine_count, 0.0);
    EXPECT_DOUBLE_EQ(graph->getNode(nMine)->machine_count, 0.0);
    EXPECT_EQ(graph->getConnection(connId)->state, WireState::INACTIVE);

    // Calling again unmutes and restores exact solved state
    editor.toggleMuteSelectedNodes();
    EXPECT_FALSE(graph->getNode(nSmelt)->muted);
    EXPECT_NEAR(graph->getNode(nSmelt)->machine_count, 6.0, 1e-6);
    EXPECT_EQ(graph->getConnection(connId)->state, WireState::OK);

    // Undo restores muted, undo again restores unmuted
    editor.undo();
    EXPECT_TRUE(graph->getNode(nSmelt)->muted);
    editor.undo();
    EXPECT_FALSE(graph->getNode(nSmelt)->muted);
}

// -----------------------------------------------------------------------------
// Task 6.6 — VS Code Workbench Shell, Theme, HiDPI, Inspector, Problems & Explorer Tests
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, WorkbenchShell_DockablePanelsLifecycleResetLayoutAndTabSwitchCommit) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wb_shell_test", "name": "Workbench Shell Test", "data_version": "2.0" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "parameters": {
        "input_scale": {
          "label": "Input Scale", "type": "number", "min": "0.5", "max": "10", "default": 1.0,
          "ui": { "widget": "input", "placement": "panel" }
        }
      },
      "profiles": {
        "prof": {
          "params": ["input_scale"],
          "craft_time": "recipe.time / param.input_scale"
        }
      },
      "machines": [
        { "id": "smelter_a", "name": "Smelter A", "profile": "prof", "speed": 1.0, "categories": ["smelt"] },
        { "id": "smelter_b", "name": "Smelter B", "profile": "prof", "speed": 2.0, "categories": ["smelt"] }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt Iron", "category": "smelt", "time": 1.0,
          "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    Application app;
    auto edA = std::make_unique<FactoryNodeEditor>(pkg, dirA / "tab_a.fpp", "TabA");
    auto edB = std::make_unique<FactoryNodeEditor>(pkg, dirB / "tab_b.fpp", "TabB");
    FactoryNodeEditor* ptrA = edA.get();
    FactoryNodeEditor* ptrB = edB.get();
    addEditorDirectly(app, std::move(edA));
    addEditorDirectly(app, std::move(edB));
    app.setActiveEditor(0);

    executeEditorCommand(*ptrA, std::make_unique<AddNodeCommand>(
        "Smelt A", "smelt", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    const uint64_t nodeA = ptrA->getGraph()->getNodes().front().id;

    auto drawAppFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // Initial dockable workbench windows & status bar render cleanly.
    drawAppFrame();
    EXPECT_TRUE(app.isInspectorOpen());
    EXPECT_TRUE(app.isTotalsOpen());
    EXPECT_TRUE(app.isGlobalsOpen());
    EXPECT_FALSE(app.isExplorerOpen());
    EXPECT_FALSE(app.isProblemsOpen());
    EXPECT_NE(findEditorWindowContaining("###panel_inspector"), nullptr);
    EXPECT_NE(findEditorWindowContaining("###panel_totals"), nullptr);
    EXPECT_NE(findEditorWindowContaining("###panel_globals"), nullptr);
    EXPECT_NE(findEditorWindowContaining("##WorkbenchStatusBar"), nullptr);
    EXPECT_EQ(findEditorWindowContaining("##CanvasBreadcrumbBar"), nullptr);
    EXPECT_EQ(findEditorWindowContaining("##EditorSidePanel"), nullptr);

    // Open Explorer & Problems, then Reset Window Layout restores clean defaults.
    app.setExplorerOpen(true);
    app.setProblemsOpen(true);
    drawAppFrame();
    EXPECT_NE(findEditorWindowContaining("###panel_explorer"), nullptr);
    EXPECT_NE(findEditorWindowContaining("###panel_problems"), nullptr);

    app.resetWindowLayout();
    EXPECT_TRUE(app.isResetLayoutRequested());
    EXPECT_TRUE(app.isInspectorOpen());
    EXPECT_TRUE(app.isTotalsOpen());
    EXPECT_TRUE(app.isGlobalsOpen());
    EXPECT_FALSE(app.isExplorerOpen());
    EXPECT_FALSE(app.isProblemsOpen());
    drawAppFrame();
    EXPECT_FALSE(app.isResetLayoutRequested());

    // Start a live parameter edit in TabA's Inspector, then switch active tab to TabB ->
    // setActiveEditor(1) must commit TabA's pending edit cleanly!
    ImGui::SetWindowFocus(findEditorWindowContaining("TabA")->Name);
    app.setActiveEditor(0);
    ptrA->selectNodes({nodeA});
    drawAppFrame();
    ASSERT_EQ(app.getActiveEditor(), ptrA);
    ImGuiWindow* inspWin = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(inspWin, nullptr);
    const ImGuiID panelParamsRoot = ImHashStr("##props_node", 0, inspWin->ID);
    const ImGuiID scaleInputId = ImHashStr("##val", 0, ImHashStr("input_scale", 0, panelParamsRoot));
    const size_t undoBefore = getEditorUndoStackSize(*ptrA);

    ImGui::ActivateItemByID(scaleInputId);
    drawAppFrame();
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("3.5");
    drawAppFrame();
    ASSERT_TRUE(isActiveParamEdit(*ptrA));

    // Switch active tab from A (0) to B (1)
    app.setActiveEditor(1);
    EXPECT_EQ(app.getActiveEditor(), ptrB);
    EXPECT_FALSE(isActiveParamEdit(*ptrA));
    EXPECT_EQ(getEditorUndoStackSize(*ptrA), undoBefore + 1);
    EXPECT_NEAR(ptrA->getGraph()->getNodeParam(nodeA, "input_scale")->asNumber(), 3.5, 1e-6);
}

TEST_F(ApplicationLifecycleTest, WorkbenchShell_ActiveProjectVsCanvasOnlyShortcutsWhilePanelFocused) {
    GameData gd;
    gd.game.id = "shortcut_scope_test";
    gd.game.name = "ShortcutScopeTest";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "ore", "Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine", "Mine", 1.0, {"miner"}, {}, {{"ore", 10.0}});

    Application app;
    const fs::path projPath = dirA / "shortcuts.fpp";
    auto ed = std::make_unique<FactoryNodeEditor>(gd, projPath, "ShortcutsProj");
    FactoryNodeEditor* editor = ed.get();
    addEditorDirectly(app, std::move(ed));

    executeEditorCommand(*editor, std::make_unique<AddNodeCommand>(
        "Mine", "mine", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    ASSERT_EQ(editor->getGraph()->getNodes().size(), 1u);
    const uint64_t n1 = editor->getGraph()->getNodes().front().id;
    editor->selectNodes({n1});

    // Simulate focus inside a dockable panel (canvas NOT focused: editor->isFocused() == false).
    setEditorFocused(*editor, false);

    auto runShortcutFrame = [&](ImGuiKey key, bool ctrl, bool shift, bool wantTextInput = false) {
        ImGuiIO& io = ImGui::GetIO();
        io.WantTextInput = wantTextInput;
        io.AddKeyEvent(ImGuiMod_Ctrl, ctrl);
        io.AddKeyEvent(ImGuiMod_Shift, shift);
        io.AddKeyEvent(key, true);
        ImGui::NewFrame();
        io.WantTextInput = wantTextInput;
        handleApplicationShortcuts(app);
        ImGui::EndFrame();
        io.AddKeyEvent(key, false);
        io.AddKeyEvent(ImGuiMod_Shift, false);
        io.AddKeyEvent(ImGuiMod_Ctrl, false);
        ImGui::NewFrame();
        ImGui::EndFrame();
    };

    // 1. Active-project Ctrl+Z / Ctrl+Y / Ctrl+Shift+Z work while panel is focused (!WantTextInput).
    runShortcutFrame(ImGuiKey_Z, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 0u);

    runShortcutFrame(ImGuiKey_Y, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 1u);

    runShortcutFrame(ImGuiKey_Z, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 0u);

    runShortcutFrame(ImGuiKey_Z, /*ctrl=*/true, /*shift=*/true, /*wantTextInput=*/false);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 1u);

    // 2. While typing in a text input inside a panel (WantTextInput == true), Ctrl+Z MUST NOT undo graph.
    runShortcutFrame(ImGuiKey_Z, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/true);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 1u);

    // 3. Active-project Ctrl+S saves while panel is focused!
    ASSERT_TRUE(editor->isDirty());
    runShortcutFrame(ImGuiKey_S, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_FALSE(editor->isDirty());
    EXPECT_TRUE(fs::exists(projPath));

    // 4. Active-project Ctrl+F opens Graph Explorer while panel is focused!
    EXPECT_FALSE(app.isExplorerOpen());
    runShortcutFrame(ImGuiKey_F, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_TRUE(app.isExplorerOpen());

    // 5. Global Ctrl+/ toggles Keyboard Shortcuts modal!
    EXPECT_FALSE(app.isShortcutsModalOpen());
    runShortcutFrame(ImGuiKey_Slash, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_TRUE(app.isShortcutsModalOpen());
    runShortcutFrame(ImGuiKey_Slash, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_FALSE(app.isShortcutsModalOpen());

    // 6. Canvas-only shortcuts (Ctrl+D, M, Ctrl+0, Z) MUST NOT fire when canvas is NOT focused!
    editor->selectNodes({n1});
    runShortcutFrame(ImGuiKey_D, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_EQ(editor->getGraph()->getNodes().size(), 1u);
    runShortcutFrame(ImGuiKey_M, /*ctrl=*/false, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_FALSE(editor->getGraph()->getNode(n1)->muted);

    // 7. When canvas IS focused: Ctrl+D duplicates selection (+32, +32), M mutes, Ctrl+0 resets zoom!
    setEditorFocused(*editor, true);
    ax::NodeEditor::SetCurrentEditor(editor->getContext());
    ax::NodeEditor::SetViewState(ImVec2(50.0f, 50.0f), 2.0f);
    ax::NodeEditor::SetCurrentEditor(nullptr);

    runShortcutFrame(ImGuiKey_0, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_NEAR(editor->getCurrentZoom(), 1.0f, 1e-5f);

    runShortcutFrame(ImGuiKey_D, /*ctrl=*/true, /*shift=*/false, /*wantTextInput=*/false);
    ASSERT_EQ(editor->getGraph()->getNodes().size(), 2u);
    const uint64_t dupId = editor->getSelectedNodeIds().front();
    EXPECT_NE(dupId, n1);
    EXPECT_NEAR(editor->getGraph()->getNode(dupId)->position.x, 132.0f, 1e-3f);
    EXPECT_NEAR(editor->getGraph()->getNode(dupId)->position.y, 132.0f, 1e-3f);

    runShortcutFrame(ImGuiKey_M, /*ctrl=*/false, /*shift=*/false, /*wantTextInput=*/false);
    EXPECT_TRUE(editor->getGraph()->getNode(dupId)->muted);

    // Shift+F triggers Fit Selection navigation animation cleanly
    editor->setNavigationAnimationUntil(0.0);
    runShortcutFrame(ImGuiKey_F, /*ctrl=*/false, /*shift=*/true, /*wantTextInput=*/false);
    EXPECT_GT(editor->getNavigationAnimationUntil(), 0.0);
}

TEST_F(ApplicationLifecycleTest, WorkbenchShell_ProblemsAndExplorerGenerationCacheAndFocus) {
    GameData gd;
    gd.game.id = "cache_test";
    gd.game.name = "CacheTest";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "ore", "Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "mine", "Mine", 1.0, {"miner"}, {}, {{"ore", 10.0}});

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(gd, dirA / "cache.fpp", "CacheProj");
    FactoryNodeEditor* editor = ed.get();
    addEditorDirectly(app, std::move(ed));

    executeEditorCommand(*editor, std::make_unique<AddNodeCommand>(
        "Mine 1", "mine", static_cast<uint64_t>(-1), Vec2{400.0f, 250.0f}));
    const uint64_t n1 = editor->getGraph()->getNodes().front().id;

    app.setProblemsOpen(true);
    app.setExplorerOpen(true);

    // Render 5 idle frames: Problems & Explorer caches MUST compute only once (§7.1, §7.3)!
    for (int f = 0; f < 5; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    const size_t probRecomputesIdle = editor->getProblemsRecomputeCount();
    const size_t expRecomputesIdle = editor->getExplorerRecomputeCount();
    EXPECT_EQ(probRecomputesIdle, 1u);
    EXPECT_EQ(expRecomputesIdle, 1u);

    // Mutate graph (add invalid machine constraint formula) -> caches recompute exactly once on next frame.
    executeEditorCommand(*editor, std::make_unique<SetNodeMachineConstraintCommand>(n1, "", "bad +"));
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getProblemsRecomputeCount(), probRecomputesIdle + 1);
    EXPECT_EQ(editor->getExplorerRecomputeCount(), expRecomputesIdle + 1);
    EXPECT_GE(editor->getProblemCounts().errors, 1u);

    // Click-to-focus selects the node and triggers navigation animation.
    editor->focusNode(n1, /*zoomToFit=*/true);
    ASSERT_EQ(editor->getSelectedNodeIds().size(), 1u);
    EXPECT_EQ(editor->getSelectedNodeIds()[0], n1);
    EXPECT_GT(editor->getNavigationAnimationUntil(), 0.0);
}

TEST_F(ApplicationLifecycleTest, WorkbenchShell_ThemePaletteDefaultFontAndHiDPIScaling) {
    // Default UI prose font is NotoSans-Regular.ttf (REV-1)
    AppSettings defaults;
    EXPECT_EQ(defaults.fontName, "NotoSans-Regular.ttf");
    EXPECT_EQ(defaults.nodeDensity, NodeDensity::Default);

    const AppSettings orig = SettingsManager::instance().getSettings();
    struct RestoreSettings {
        AppSettings saved;
        ~RestoreSettings() { SettingsManager::instance().setSettings(saved); }
    } guard{orig};

    Application app;
    AppSettings s = SettingsManager::instance().getSettings();
    s.themeName = "Dark";
    s.fontSize = 18.0f;
    SettingsManager::instance().setSettings(s);
    app.setDpiScale(1.0f);
    app.applyThemeToAllEditors();
    const ImVec2 spacing1x = ImGui::GetStyle().ItemSpacing;
    const ImVec4 darkWinBg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    EXPECT_NEAR(darkWinBg.x, 0x1E / 255.0f, 1e-2f);

    // Switch to 1.5x HiDPI and then back to 1.5x -> ScaleAllSizes must NOT compound!
    app.setDpiScale(1.5f);
    const ImVec2 spacing15x = ImGui::GetStyle().ItemSpacing;
    EXPECT_GT(spacing15x.x, spacing1x.x);
    EXPECT_NEAR(ImGui::GetStyle().FontScaleDpi * ImGui::GetStyle().FontSizeBase,
                std::round(18.0f * 1.5f), 1e-3f);

    // Switch to Light+ theme at 1.5x -> colors switch to Light+, spacing stays identical (no drift).
    s.themeName = "Light";
    SettingsManager::instance().setSettings(s);
    app.applyThemeToAllEditors();
    const ImVec4 lightWinBg = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
    EXPECT_NEAR(lightWinBg.x, 1.0f, 1e-2f);
    EXPECT_NEAR(ImGui::GetStyle().ItemSpacing.x, spacing15x.x, 1e-3f);
}

TEST_F(ApplicationLifecycleTest, WorkbenchShell_ScopedTotalsCachingScopeSwitchingAndPackPanels) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "pack_panel_ui_test", "name": "Pack Panel UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "option_sets": {
        "tiers": {
          "attrs": { "v": { "type": "number", "default": 32 } },
          "options": [
            { "key": "lv", "label": "LV", "badge_color": "#DCDCDC", "attrs": { "v": 32 } },
            { "key": "hv", "label": "HV", "badge_color": "#FF9800", "attrs": { "v": 512 } }
          ]
        }
      },
      "globals": {
        "allow_hv": { "type": "bool", "default": true, "label": "Allow HV" }
      },
      "parameters": {
        "tier": { "type": "enum", "option_set": "tiers", "default": "lv" }
      },
      "metrics": {
        "eut": { "label": "EU/t", "unit": "EU/t", "display": ["totals"], "aggregate": "sum" }
      },
      "profiles": {
        "elec": {
          "params": ["tier"],
          "icon_param": "tier",
          "metrics": { "eut": { "per_machine": "param.tier.v" } }
        }
      },
      "resources": [
        { "id": "ore", "name": "Ore" },
        { "id": "plate", "name": "Plate" }
      ],
      "machines": [
        { "id": "m1", "name": "Macerator", "profile": "elec", "categories": ["c"] }
      ],
      "recipes": [
        { "id": "r1", "name": "Process Ore", "category": "c", "time": 1, "in": [["ore", 2]], "out": [["plate", 1]] }
      ],
      "totals_sections": [
        { "kind": "metrics_summary", "title": "Power" },
        { "kind": "resource_balance", "title": "Balance" },
        {
          "kind": "group_breakdown",
          "title": "Machines by Tier",
          "group_by": ["machine.id", "param.tier"],
          "count_rounding": "sum_ceil",
          "row": { "icon": "node_icon", "label": "machine.name", "badge": "param.tier", "inline_metric": "eut" }
        }
      ],
      "panels": [
        {
          "id": "hv_tracker",
          "title": "HV Tracker",
          "default_open": true,
          "sections": [
            { "kind": "globals_group", "title": "Global Toggles", "globals": ["allow_hv"] },
            { "kind": "node_list", "title": "HV Nodes", "filter": "param.tier == 'hv'", "columns": ["machine_count", "eut"] }
          ]
        },
        {
          "id": "hidden_panel",
          "title": "Hidden By Default",
          "default_open": false,
          "sections": [
            { "kind": "metrics_summary", "title": "All Metrics" }
          ]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "pack_panels.fpp", "PackPanelsProj");
    FactoryNodeEditor* editor = ed.get();
    addEditorDirectly(app, std::move(ed));

    executeEditorCommand(*editor, std::make_unique<AddNodeCommand>(
        "LV Node", "r1", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    executeEditorCommand(*editor, std::make_unique<AddNodeCommand>(
        "HV Node", "r1", static_cast<uint64_t>(-1), Vec2{400.0f, 100.0f}));
    const uint64_t nLv = editor->getGraph()->getNodes()[0].id;
    const uint64_t nHv = editor->getGraph()->getNodes()[1].id;
    executeEditorCommand(*editor, std::make_unique<ChangeNodeParamCommand>(
        nHv, "tier", std::optional<gamedata::ParamValue>{std::nullopt},
        gamedata::ParamValue::string("hv")));
    executeEditorCommand(*editor, std::make_unique<SetNodeMachineConstraintCommand>(nLv, "", "2"));
    executeEditorCommand(*editor, std::make_unique<SetNodeMachineConstraintCommand>(nHv, "", "1"));

    app.setTotalsOpen(true);

    // Render 5 idle frames: Totals computes only once (§7.1, §7.3)!
    // Pack panel 0 (hv_tracker) starts docked behind Totals & Balance, so it isn't even
    // evaluated until its tab becomes visible.
    for (int f = 0; f < 5; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getTotalsRecomputeCount(), 1u);
    EXPECT_EQ(editor->getCustomPanelRecomputeCount(1), 0u); // default_open == false -> not rendered/computed

    // Verify stable namespaced ImGui window ID for open pack custom panel (Task 6.7)
    ImGuiWindow* hvWin = findEditorWindowContaining("###pack_panel:pack_panel_ui_test:hv_tracker");
    ASSERT_NE(hvWin, nullptr);
    EXPECT_TRUE(hvWin->Active);
    EXPECT_EQ(findEditorWindowContaining("###pack_panel:pack_panel_ui_test:hidden_panel"), nullptr);

    // Focus pack panel 0 (mirrors clicking its tab or View menu) -> computes ONCE across 3 idle frames
    app.setPackPanelOpen(pkg.game.id, "hv_tracker", true);
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getCustomPanelRecomputeCount(0), 1u);

    // Toggle second panel open via Application API (mirrors View menu toggle -> focuses tab and renders!)
    app.setPackPanelOpen(pkg.game.id, "hidden_panel", true);
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    ImGuiWindow* hiddenWin = findEditorWindowContaining("###pack_panel:pack_panel_ui_test:hidden_panel");
    ASSERT_NE(hiddenWin, nullptr);
    EXPECT_EQ(editor->getCustomPanelRecomputeCount(1), 1u);

    // Re-focus Totals & Balance so its tab is actively drawn during scope-switching checks
    ImGui::SetWindowFocus("Totals & Balance###panel_totals");
    ImGui::NewFrame();
    app.draw();
    ImGui::Render();
    EXPECT_EQ(editor->getTotalsRecomputeCount(), 1u);

    // While in Project scope, changing selection must NOT cause redundant Project-scope recomputes!
    editor->selectNodes({nHv}, /*append=*/false);
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getTotalsRecomputeCount(), 1u);
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 2u);

    // Switching scope to Selection recomputes ONCE and slices metrics/I/O/breakdown to {nHv} only
    editor->setTotalsScope(TotalsScope::Selection);
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getTotalsRecomputeCount(), 2u);
    const ScopedTotalsResult& selTotals = editor->getCachedTotals();
    EXPECT_EQ(selTotals.scoped_node_count, 1u);
    ASSERT_EQ(selTotals.sections[0].metrics.size(), 1u);
    EXPECT_NEAR(selTotals.sections[0].metrics[0].value, 512.0, 1e-4);
    ASSERT_EQ(selTotals.sections[2].groups.size(), 1u);
    EXPECT_EQ(selTotals.sections[2].groups[0].badge_text, "HV");

    // Changing selection while in Selection scope recomputes ONCE -> {nLv} only (2 * 32 = 64 EU/t)
    editor->selectNodes({nLv}, /*append=*/false);
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    EXPECT_EQ(editor->getTotalsRecomputeCount(), 3u);
    EXPECT_NEAR(editor->getCachedTotals().sections[0].metrics[0].value, 64.0, 1e-4);

    // Custom panel 0 ("HV Nodes") also follows Selection scope and shows 0 HV nodes when only nLv selected
    EXPECT_TRUE(editor->getCachedCustomPanel(0).sections[1].nodes.empty());
    editor->setTotalsScope(TotalsScope::Project);
    ImGui::NewFrame();
    app.draw();
    ImGui::Render();
    ASSERT_EQ(editor->getCachedCustomPanel(0).sections[1].nodes.size(), 1u);
    EXPECT_EQ(editor->getCachedCustomPanel(0).sections[1].nodes[0].node_id, nHv);

    // Stress sanity check (500-node Selection totals cache hit invariant + logged timing per §7.3)
    {
        FactoryGraph bigGraph(pkg);
        FactorySolver bigSolver;
        std::vector<uint64_t> allIds;
        allIds.reserve(500);
        for (int i = 0; i < 500; ++i) {
            uint64_t nid = bigGraph.addNode("Node " + std::to_string(i), "r1", "m1");
            if (i % 2 == 0) {
                bigGraph.setNodeParam(nid, "tier", gamedata::ParamValue::string("hv"));
            }
            bigGraph.setNodeMachineConstraint(nid, 1.0, ConstraintMode::TARGET);
            allIds.push_back(nid);
        }
        ASSERT_EQ(bigSolver.solve(bigGraph).status, FactorySolver::SolverResultStatus::SUCCESS);
        const auto t0 = std::chrono::steady_clock::now();
        const ScopedTotalsResult bigSel = computeScopedTotals(bigGraph, bigSolver, TotalsScope::Selection, allIds);
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        LOG(INFO) << "computeScopedTotals(500-node Selection) took " << ms << " ms.";
        EXPECT_EQ(bigSel.scoped_node_count, 500u);
        EXPECT_EQ(bigSel.sections[2].groups.size(), 2u); // 250 LV + 250 HV
        EXPECT_LT(ms, 5000.0); // generous catastrophic regression bound only (§7.3)
    }
}

TEST_F(ApplicationLifecycleTest, LinkStylesWaypointsAndFlowLabelZoomLodIntegration) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "wire_ui_test", "name": "Wire UI Test", "data_version": "1.0" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner", "speed": 1.0, "categories": ["mine"] },
        { "id": "smelter", "name": "Smelter", "speed": 1.0, "categories": ["smelt"] }
      ],
      "recipes": [
        { "id": "mine_iron", "name": "Mine Iron", "category": "mine", "time": 1.0,
          "in": [], "out": [["iron_ore", 1]] },
        { "id": "smelt_iron", "name": "Smelt Iron", "category": "smelt", "time": 1.0,
          "in": [["iron_ore", 1]], "out": [["iron_ingot", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    const AppSettings savedSettings = SettingsManager::instance().getSettings();
    Application app;
    auto edPtr = std::make_unique<FactoryNodeEditor>(pkg, tempRoot / "wires.fpp", "Wires");
    FactoryNodeEditor* editor = edPtr.get();
    addEditorDirectly(app, std::move(edPtr));

    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);
    const uint64_t n1 = graph->addNode("Miner", "mine_iron", "miner");
    const uint64_t n2 = graph->addNode("Smelter", "smelt_iron", "smelter");
    graph->setNodePosition(n1, {0.0f, 0.0f});
    graph->setNodePosition(n2, {320.0f, 80.0f});
    const uint64_t cid = graph->addConnection(graph->getNode(n1)->output_ports[0], graph->getNode(n2)->input_ports[0]);
    ASSERT_NE(cid, static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setConnectionWaypoints(cid, {{150.0f, 160.0f}, {240.0f, 160.0f}}));
    ASSERT_TRUE(graph->setConnectionLabelWaypoint(cid, 1u));
    graph->setPortConstraint(graph->getNode(n2)->output_ports[0], 1.0, ConstraintMode::TARGET);
    ASSERT_EQ(editor->getSolver()->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    auto drawFrames = [&](int count) {
        for (int i = 0; i < count; ++i) {
            ImGui::NewFrame();
            app.draw();
            ImGui::Render();
        }
    };

    // Switch through all 3 LinkStyles via SettingsManager and confirm live propagation to editor config
    for (LinkStyle style : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
        AppSettings s = SettingsManager::instance().getSettings();
        s.linkStyle = style;
        SettingsManager::instance().setSettings(s);
        drawFrames(2);

        const auto& cfg = ax::NodeEditor::GetConfig(editor->getContext());
        EXPECT_EQ(cfg.LinkStyle, style);

        auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor->getContext());
        ASSERT_NE(detailCtx, nullptr);
        auto* link = detailCtx->FindLink(IdUtils::toLinkId(cid));
        ASSERT_NE(link, nullptr);
        EXPECT_EQ(link->m_Path.style, style);
        EXPECT_EQ(link->m_Waypoints.size(), 2u);
        EXPECT_TRUE(link->m_LabelVisible);
        EXPECT_FALSE(link->m_LabelText.empty());

        // Label pill sits on explicitly pinned waypoint 1 (240, 160) and acts as its hit-test handle
        const ImVec2 labelCenter = link->m_LabelRect.GetCenter();
        EXPECT_NEAR(labelCenter.x, 240.0f, 1.5f);
        EXPECT_NEAR(labelCenter.y, 160.0f, 1.5f);
        const auto wpHit = detailCtx->FindWaypointAt(labelCenter);
        EXPECT_TRUE(wpHit.IsValid());
        EXPECT_EQ(wpHit.Link, IdUtils::toLinkId(cid));
        EXPECT_EQ(wpHit.Index, 1);
    }

    // Inserting a waypoint on the left shifts label_waypoint_index from 1 -> 2 without moving the label
    ASSERT_TRUE(graph->insertConnectionWaypoint(cid, 0, {90.0f, 160.0f}, /*as_label_waypoint=*/false));
    drawFrames(2);
    {
        auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor->getContext());
        auto* link = detailCtx->FindLink(IdUtils::toLinkId(cid));
        ASSERT_NE(link, nullptr);
        EXPECT_EQ(link->m_Waypoints.size(), 3u);
        const ImVec2 labelCenter = link->m_LabelRect.GetCenter();
        EXPECT_NEAR(labelCenter.x, 240.0f, 1.5f);
        EXPECT_NEAR(labelCenter.y, 160.0f, 1.5f);
        const auto wpHit = detailCtx->FindWaypointAt(labelCenter);
        EXPECT_TRUE(wpHit.IsValid());
        EXPECT_EQ(wpHit.Index, 2);
        const auto leftDotHit = detailCtx->FindWaypointAt(ImVec2(90.0f, 160.0f));
        EXPECT_TRUE(leftDotHit.IsValid());
        EXPECT_EQ(leftDotHit.Index, 0);
    }

    // Unpinned (floating) label is detected by FindLinkLabelAt both with waypoints and with 0 waypoints
    ASSERT_TRUE(graph->setConnectionLabelWaypoint(cid, std::nullopt));
    drawFrames(2);
    {
        auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor->getContext());
        auto* link = detailCtx->FindLink(IdUtils::toLinkId(cid));
        ASSERT_NE(link, nullptr);
        EXPECT_TRUE(link->m_LabelVisible);
        const ImVec2 labelCenter = link->m_LabelRect.GetCenter();
        EXPECT_EQ(detailCtx->FindLinkLabelAt(labelCenter), link);
        const auto leftDotHit = detailCtx->FindWaypointAt(ImVec2(90.0f, 160.0f));
        EXPECT_TRUE(leftDotHit.IsValid());
        EXPECT_EQ(leftDotHit.Index, 0);
    }

    ASSERT_TRUE(graph->clearConnectionWaypoints(cid));
    drawFrames(2);
    {
        auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor->getContext());
        auto* link = detailCtx->FindLink(IdUtils::toLinkId(cid));
        ASSERT_NE(link, nullptr);
        EXPECT_TRUE(link->m_LabelVisible);
        const ImVec2 labelCenter = link->m_LabelRect.GetCenter();
        EXPECT_EQ(detailCtx->FindLinkLabelAt(labelCenter), link);
    }
    ASSERT_TRUE(graph->setConnectionWaypoints(cid, {{150.0f, 160.0f}, {240.0f, 160.0f}}));
    ASSERT_TRUE(graph->setConnectionLabelWaypoint(cid, 1u));
    drawFrames(2);

    // Waypoint selection + ResetTransientState clearing
    {
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        const ax::NodeEditor::LinkId lid = IdUtils::toLinkId(cid);
        ax::NodeEditor::SelectLink(lid, false);
        ax::NodeEditor::SelectWaypoint(lid, 1);
        ax::NodeEditor::LinkId outLink = ax::NodeEditor::LinkId::Invalid;
        int outIdx = -1;
        EXPECT_TRUE(ax::NodeEditor::GetSelectedWaypoint(&outLink, &outIdx));
        EXPECT_EQ(outLink, lid);
        EXPECT_EQ(outIdx, 1);

        // Zoom out below 0.45 -> connection flow label must hide automatically
        ax::NodeEditor::SetViewState(ImVec2(0.0f, 0.0f), 0.30f);
        ax::NodeEditor::SetCurrentEditor(nullptr);
        drawFrames(2);

        auto* detailCtx = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(editor->getContext());
        auto* link = detailCtx->FindLink(lid);
        ASSERT_NE(link, nullptr);
        EXPECT_FALSE(link->m_LabelVisible);

        // ResetTransientState clears selected waypoint cleanly
        ax::NodeEditor::SetCurrentEditor(editor->getContext());
        ax::NodeEditor::ResetTransientState();
        EXPECT_FALSE(ax::NodeEditor::GetSelectedWaypoint(&outLink, &outIdx));
        ax::NodeEditor::SetCurrentEditor(nullptr);
    }

    SettingsManager::instance().setSettings(savedSettings);
}

// =============================================================================
// Task 6.10: Configurable Snapping (Alt Toggle), Viewport Link Culling & showFlow LOD
// =============================================================================

TEST_F(ApplicationLifecycleTest, NodeEditor_ConfigurableSnappingOffOnAndHoldInvert) {
    const AppSettings savedSettings = SettingsManager::instance().getSettings();

    GameData gd;
    gd.game.id = "snap_drag_game";
    gd.game.name = "SnapDragGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertResource(gd, "iron_plate", "Iron Plate");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt", 1.0, {"smelter"},
                           {{"iron_plate", 1.0}}, {{"iron_plate", 1.0}});

    AppSettings s = savedSettings;
    s.snapToGrid = false;
    s.gridSnapSize = 32.0f;
    s.snapModifierMode = SnapModifierMode::TapToggle;
    SettingsManager::instance().setSettings(s);

    FactoryNodeEditor editor(gd, dirA / "snap_drag.fpp", "SnapDrag");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t nodeId = graph->addNode("Smelt", "smelt");
    ASSERT_TRUE(graph->setNodePosition(nodeId, Vec2{100.0f, 100.0f}));
    const uint64_t nodeId2 = graph->addNode("Smelt", "smelt");
    ASSERT_TRUE(graph->setNodePosition(nodeId2, Vec2{500.0f, 100.0f}));
    const uint64_t outPort = graph->getNode(nodeId)->output_ports.front();
    const uint64_t inPort = graph->getNode(nodeId2)->input_ports.front();
    const uint64_t connId = graph->addConnection(outPort, inPort);
    ASSERT_NE(connId, static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->insertConnectionWaypoint(connId, 0, Vec2{350.0f, 200.0f}));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto dragNodeBy = [&](float dx, float dy, bool holdAlt) {
        const ImVec2 startScreen = getNodeCenterScreenPos(editor, nodeId);
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Alt, holdAlt);
        io.AddMousePosEvent(startScreen.x, startScreen.y);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, true);
        renderEditorFrame(editor);
        io.AddMousePosEvent(startScreen.x + dx, startScreen.y + dy);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, false);
        renderEditorFrame(editor);
        io.AddKeyEvent(ImGuiMod_Alt, false);
        renderEditorFrame(editor);
    };

    // 1. Default SnapToGrid = false -> free placement (no 16px pin-pivot snapping!)
    dragNodeBy(23.0f, 19.0f, /*holdAlt=*/false);
    const Vec2 freePos = graph->getNode(nodeId)->position;
    EXPECT_NEAR(freePos.x, 123.0f, 1.5f);
    EXPECT_NEAR(freePos.y, 119.0f, 1.5f);

    // 2. SnapToGrid = true with GridSnapSize = 32 -> snaps node top-left cleanly to multiples of 32
    {
        ed::SetCurrentEditor(editor.getContext());
        auto& cfg = const_cast<ed::Config&>(ed::GetConfig());
        cfg.SnapToGrid = true;
        cfg.GridSnapSize = 32.0f;
        cfg.SnapModifierMode = SnapModifierMode::TapToggle;
        ed::SetCurrentEditor(nullptr);
    }
    ASSERT_TRUE(graph->setNodePosition(nodeId, Vec2{100.0f, 100.0f}));
    renderEditorFrame(editor);
    dragNodeBy(23.0f, 19.0f, /*holdAlt=*/false);
    const Vec2 snappedPos = graph->getNode(nodeId)->position;
    // 100 + 23 = 123 -> nearest multiple of 32 is 128; 100 + 19 = 119 -> nearest multiple of 32 is 128
    EXPECT_FLOAT_EQ(std::fmod(std::abs(snappedPos.x), 32.0f), 0.0f);
    EXPECT_FLOAT_EQ(std::fmod(std::abs(snappedPos.y), 32.0f), 0.0f);
    EXPECT_FLOAT_EQ(snappedPos.x, 128.0f);
    EXPECT_FLOAT_EQ(snappedPos.y, 128.0f);

    // 3. HoldInvert mode: SnapToGrid = false + Alt held -> snaps to 32px without mutating SnapToGrid
    {
        ed::SetCurrentEditor(editor.getContext());
        auto& cfg = const_cast<ed::Config&>(ed::GetConfig());
        cfg.SnapToGrid = false;
        cfg.GridSnapSize = 32.0f;
        cfg.SnapModifierMode = SnapModifierMode::HoldInvert;
        ed::SetCurrentEditor(nullptr);
    }
    ASSERT_TRUE(graph->setNodePosition(nodeId, Vec2{100.0f, 100.0f}));
    renderEditorFrame(editor);
    dragNodeBy(23.0f, 19.0f, /*holdAlt=*/true);
    const Vec2 holdSnappedPos = graph->getNode(nodeId)->position;
    EXPECT_FLOAT_EQ(holdSnappedPos.x, 128.0f);
    EXPECT_FLOAT_EQ(holdSnappedPos.y, 128.0f);
    {
        ed::SetCurrentEditor(editor.getContext());
        EXPECT_FALSE(ed::GetConfig().SnapToGrid);
        ed::SetCurrentEditor(nullptr);
    }

    // 4. Waypoint dragging respects SnapToGrid (snapped when true, free when false)
    {
        ed::SetCurrentEditor(editor.getContext());
        auto& cfg = const_cast<ed::Config&>(ed::GetConfig());
        cfg.SnapToGrid = true;
        cfg.GridSnapSize = 32.0f;
        cfg.SnapModifierMode = SnapModifierMode::TapToggle;
        const ImVec2 wpScreen = ed::CanvasToScreen(ImVec2(350.0f, 200.0f));
        ed::SetCurrentEditor(nullptr);

        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(wpScreen.x, wpScreen.y);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, true);
        renderEditorFrame(editor);
        io.AddMousePosEvent(wpScreen.x + 17.0f, wpScreen.y + 13.0f);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, false);
        renderEditorFrame(editor);

        const Connection* conn = graph->getConnection(connId);
        ASSERT_NE(conn, nullptr);
        ASSERT_EQ(conn->waypoints.size(), 1u);
        // 350 + 17 = 367 -> 352; 200 + 13 = 213 -> 224
        EXPECT_FLOAT_EQ(std::fmod(std::abs(conn->waypoints[0].x), 32.0f), 0.0f);
        EXPECT_FLOAT_EQ(std::fmod(std::abs(conn->waypoints[0].y), 32.0f), 0.0f);
    }

    SettingsManager::instance().setSettings(savedSettings);
}

TEST_F(ApplicationLifecycleTest, Application_AltTapTogglesSnapWhileAltClickDoesNot) {
    const AppSettings savedSettings = SettingsManager::instance().getSettings();

    AppSettings s = savedSettings;
    s.snapToGrid = false;
    s.gridSnapSize = 16.0f;
    s.snapModifierMode = SnapModifierMode::TapToggle;
    SettingsManager::instance().setSettings(s);

    Application app;
    GameData gd;
    gd.game.id = "alt_tap_game";
    gd.game.name = "AltTapGame";
    auto editor = std::make_unique<FactoryNodeEditor>(gd, dirA / "alt_tap.fpp", "AltTap");
    FactoryNodeEditor* edPtr = editor.get();
    addEditorDirectly(app, std::move(editor));
    setEditorFocused(*edPtr, true);

    ImGuiIO& io = ImGui::GetIO();
    auto stepShortcutFrame = [&]() {
        ImGui::NewFrame();
        handleApplicationShortcuts(app);
        ImGui::EndFrame();
    };

    // Baseline idle frame
    stepShortcutFrame();
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    // 1. Clean Alt tap -> toggles snap OFF -> ON immediately and syncs editor Config
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiMod_Alt, true);
    stepShortcutFrame();
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    stepShortcutFrame();
    EXPECT_TRUE(SettingsManager::instance().getSettings().snapToGrid);
    ed::SetCurrentEditor(edPtr->getContext());
    EXPECT_TRUE(ed::GetConfig().SnapToGrid);
    ed::SetCurrentEditor(nullptr);

    // 2. Alt + Left Click -> MUST NOT toggle snap
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiMod_Alt, true);
    stepShortcutFrame();
    io.AddMouseButtonEvent(0, true);
    stepShortcutFrame();
    io.AddMouseButtonEvent(0, false);
    stepShortcutFrame();
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    stepShortcutFrame();
    EXPECT_TRUE(SettingsManager::instance().getSettings().snapToGrid);

    // 3. Another clean Alt tap -> toggles snap ON -> OFF
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiMod_Alt, true);
    stepShortcutFrame();
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    stepShortcutFrame();
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);
    ed::SetCurrentEditor(edPtr->getContext());
    EXPECT_FALSE(ed::GetConfig().SnapToGrid);
    ed::SetCurrentEditor(nullptr);

    SettingsManager::instance().setSettings(savedSettings);
    SettingsManager::instance().save();
}

TEST_F(ApplicationLifecycleTest, NodeEditor_ViewportLinkCulling_WaypointsAndGeometryCache) {
    GameData gd;
    gd.game.id = "cull_game";
    gd.game.name = "CullGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron", "Iron");
    gamedata::upsertMachine(gd, "m", "Machine", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "r", "Recipe", 1.0, {"m"}, {{"iron", 1.0}}, {{"iron", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "cull.fpp", "Cull");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Pair 1: on-screen inside [0..1280, 0..720]
    const uint64_t n1 = graph->addNode("R", "r");
    const uint64_t n2 = graph->addNode("R", "r");
    ASSERT_TRUE(graph->setNodePosition(n1, Vec2{100.0f, 100.0f}));
    ASSERT_TRUE(graph->setNodePosition(n2, Vec2{450.0f, 100.0f}));
    const uint64_t cVisible = graph->addConnection(graph->getNode(n1)->output_ports[0],
                                                   graph->getNode(n2)->input_ports[0]);

    // Pair 2: far off-screen, no waypoints
    const uint64_t n3 = graph->addNode("R", "r");
    const uint64_t n4 = graph->addNode("R", "r");
    ASSERT_TRUE(graph->setNodePosition(n3, Vec2{5000.0f, 5000.0f}));
    ASSERT_TRUE(graph->setNodePosition(n4, Vec2{5400.0f, 5000.0f}));
    const uint64_t cOffscreen = graph->addConnection(graph->getNode(n3)->output_ports[0],
                                                     graph->getNode(n4)->input_ports[0]);

    // Pair 3: far off-screen endpoints, but waypoint detours right into viewport!
    const uint64_t n5 = graph->addNode("R", "r");
    const uint64_t n6 = graph->addNode("R", "r");
    ASSERT_TRUE(graph->setNodePosition(n5, Vec2{-4000.0f, -4000.0f}));
    ASSERT_TRUE(graph->setNodePosition(n6, Vec2{-3600.0f, -4000.0f}));
    const uint64_t cWaypointDetour = graph->addConnection(graph->getNode(n5)->output_ports[0],
                                                          graph->getNode(n6)->input_ports[0]);
    ASSERT_TRUE(graph->insertConnectionWaypoint(cWaypointDetour, 0, Vec2{600.0f, 350.0f}));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detail, nullptr);

    const auto& visConns = editor.getVisibleConnectionIds();
    EXPECT_EQ(visConns.size(), 2u);
    EXPECT_NE(std::find(visConns.begin(), visConns.end(), cVisible), visConns.end());
    EXPECT_NE(std::find(visConns.begin(), visConns.end(), cWaypointDetour), visConns.end());
    EXPECT_EQ(std::find(visConns.begin(), visConns.end(), cOffscreen), visConns.end());
    EXPECT_EQ(detail->CountLiveLinks(), 2);
    EXPECT_EQ(editor.getDebugInfo().visibleConnections, 2);

    // Idle frame must NOT rebuild cached connection AABBs
    const size_t rebuildsBeforeIdle = editor.getConnectionBoundsRebuildCount();
    renderEditorFrame(editor);
    EXPECT_EQ(editor.getConnectionBoundsRebuildCount(), rebuildsBeforeIdle);

    // Moving the detour waypoint off-screen invalidates geometryGen and culls cWaypointDetour
    ASSERT_TRUE(graph->moveConnectionWaypoint(cWaypointDetour, 0, Vec2{-3800.0f, -3800.0f}));
    renderEditorFrame(editor);
    EXPECT_GT(editor.getConnectionBoundsRebuildCount(), rebuildsBeforeIdle);
    EXPECT_EQ(editor.getVisibleConnectionIds().size(), 1u);
    EXPECT_EQ(editor.getVisibleConnectionIds().front(), cVisible);
    EXPECT_EQ(detail->CountLiveLinks(), 1);
    EXPECT_EQ(editor.getDebugInfo().visibleConnections, 1);
}

TEST_F(ApplicationLifecycleTest, NodeEditor_FlowLodZoomTiersAndZeroLeaks) {
    GameData gd;
    gd.game.id = "flow_lod_game";
    gd.game.name = "FlowLodGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron", "Iron");
    gamedata::upsertMachine(gd, "m", "Machine", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "r", "Recipe", 1.0, {"m"}, {{"iron", 1.0}}, {{"iron", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "flow_lod.fpp", "FlowLod");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t n1 = graph->addNode("R", "r");
    const uint64_t n2 = graph->addNode("R", "r");
    ASSERT_TRUE(graph->setNodePosition(n1, Vec2{50.0f, 150.0f}));
    ASSERT_TRUE(graph->setNodePosition(n2, Vec2{700.0f, 150.0f}));
    ASSERT_NE(graph->addConnection(graph->getNode(n1)->output_ports[0],
                                   graph->getNode(n2)->input_ports[0]),
              static_cast<uint64_t>(-1));

    ed::SetCurrentEditor(editor.getContext());
    ed::GetStyle().FlowDuration = 1.0f;
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    const auto& flowCtrl = detail->GetFlowAnimationController();

    editor.showFlow();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 1u);

    // Re-triggering showFlow while already playing must not duplicate or leak slots
    editor.showFlow();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 1u);
    EXPECT_EQ(flowCtrl.GetFreePoolCount(), 0u);

    // 1. zoom = 1.0 -> full 12-segment markers + wire glow
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 1u);
    EXPECT_GT(flowCtrl.GetLastFrameMarkerDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerSegments(), 12);
    const size_t markersAtZoom1 = flowCtrl.GetLastFrameMarkerDraws();

    // 2. zoom = 0.5 -> low-poly 6-segment markers, fewer markers due to 24/zoom spacing
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.50f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 1u);
    EXPECT_GT(flowCtrl.GetLastFrameMarkerDraws(), 0u);
    EXPECT_LE(flowCtrl.GetLastFrameMarkerDraws(), markersAtZoom1);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerSegments(), 6);

    // 3. zoom = 0.25 -> wire glow only, zero markers
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.25f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 1u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // 4. zoom = 0.10 -> skipped completely (0 wire glows, 0 markers)
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.10f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // 5. Advance past FlowDuration -> 0 active animations, 0 live animations, pooled cleanly
    io.DeltaTime = 1.2f;
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 0u);
    EXPECT_EQ(detail->GetLiveAnimationCount(), 0u);
    EXPECT_EQ(flowCtrl.GetFreePoolCount(), 1u);
    const size_t totalAllocated = flowCtrl.GetTotalAllocatedCount();
    EXPECT_EQ(totalAllocated, 1u);

    // 6. Triggering showFlow again reuses pooled animation (zero allocation growth)
    io.DeltaTime = 1.0f / 60.0f;
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    editor.showFlow();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 1u);
    EXPECT_EQ(flowCtrl.GetTotalAllocatedCount(), totalAllocated);
}

TEST_F(ApplicationLifecycleTest, Perf_1000Nodes_2000Links_ViewportCullingAndShowFlow) {
    GameData gd;
    gd.game.id = "perf_1k_game";
    gd.game.name = "Perf1kGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "res_a", "Resource A");
    gamedata::upsertResource(gd, "res_b", "Resource B");
    gamedata::upsertMachine(gd, "asm", "Assembler", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "step", "Step", 1.0, {"asm"},
                           {{"res_a", 1.0}, {"res_b", 1.0}},
                           {{"res_a", 1.0}, {"res_b", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "perf_1k.fpp", "Perf1k");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Construct a deterministic 40 x 25 = 1,000-node grid with exactly 2,000 directed links.
    constexpr int kCols = 40;
    constexpr int kRows = 25;
    constexpr float kSpacingX = 480.0f;
    constexpr float kSpacingY = 320.0f;
    std::vector<uint64_t> nodeGrid(static_cast<size_t>(kCols * kRows), 0);

    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const uint64_t nid = graph->addNode("Step", "step");
            ASSERT_NE(nid, static_cast<uint64_t>(-1));
            ASSERT_TRUE(graph->setNodePosition(nid, Vec2{c * kSpacingX, r * kSpacingY}));
            nodeGrid[static_cast<size_t>(r * kCols + c)] = nid;
        }
    }
    ASSERT_EQ(graph->getNodes().size(), 1000u);

    size_t linkCount = 0;
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const uint64_t srcId = nodeGrid[static_cast<size_t>(r * kCols + c)];
            const Node* srcNode = graph->getNode(srcId);
            // Horizontal link (wraps last col to col 0 on next row) + diagonal/vertical link -> 2,000 total
            const int dstC1 = (c + 1) % kCols;
            const int dstR1 = (c + 1 < kCols) ? r : ((r + 1) % kRows);
            const Node* dstNode1 = graph->getNode(nodeGrid[static_cast<size_t>(dstR1 * kCols + dstC1)]);
            if (graph->addConnection(srcNode->output_ports[0], dstNode1->input_ports[0]) != static_cast<uint64_t>(-1)) {
                ++linkCount;
            }
            const int dstC2 = c;
            const int dstR2 = (r + 1) % kRows;
            const Node* dstNode2 = graph->getNode(nodeGrid[static_cast<size_t>(dstR2 * kCols + dstC2)]);
            if (graph->addConnection(srcNode->output_ports[1], dstNode2->input_ports[1]) != static_cast<uint64_t>(-1)) {
                ++linkCount;
            }
        }
    }
    ASSERT_EQ(linkCount, 2000u);
    ASSERT_EQ(graph->getConnections().size(), 2000u);

    ed::SetCurrentEditor(editor.getContext());
    ed::GetStyle().FlowDuration = 1.0f;
    // Part 1: Zoomed in at 1.0x on top-left viewport (1280 x 720)
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;

    // Warm-up frames (builds quadtree & cached connection AABBs)
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detail, nullptr);
    const auto& flowCtrl = detail->GetFlowAnimationController();

    // Structural invariant 1: culled link submission count == exact visible AABB hits (<< 2,000)
    const ImRect edViewRect = detail->GetViewRect();
    const Rect viewRect(edViewRect.Min.x, edViewRect.Min.y, edViewRect.Max.x, edViewRect.Max.y);
    size_t expectedVisibleLinks = 0;
    for (const auto& conn : graph->getConnections()) {
        const Port* fp = graph->getPort(conn.from_port);
        const Port* tp = graph->getPort(conn.to_port);
        const Node* na = graph->getNode(fp->node_id);
        const Node* nb = graph->getNode(tp->node_id);
        const Rect fromEdge(na->position.x + na->size.x, na->position.y,
                            na->position.x + na->size.x, na->position.y + na->size.y);
        const Rect toEdge(nb->position.x, nb->position.y,
                          nb->position.x, nb->position.y + nb->size.y);
        if (wire_geom::isConnectionVisibleInRect(fromEdge, toEdge, conn.waypoints, viewRect)) {
            ++expectedVisibleLinks;
        }
    }

    const size_t visibleAt1x = editor.getVisibleConnectionIds().size();
    EXPECT_GT(visibleAt1x, 0u);
    EXPECT_LT(visibleAt1x, 200u); // Dramatic culling out of 2,000 links
    EXPECT_EQ(visibleAt1x, expectedVisibleLinks);
    EXPECT_EQ(static_cast<size_t>(detail->CountLiveLinks()), visibleAt1x);
    EXPECT_EQ(static_cast<size_t>(editor.getDebugInfo().visibleConnections), visibleAt1x);

    // Structural invariant 2: showFlow() only activates viewport-visible links
    const auto tFlowStart = std::chrono::steady_clock::now();
    editor.showFlow();
    const double showFlow1xMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tFlowStart).count();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), visibleAt1x);

    const auto tDraw1xStart = std::chrono::steady_clock::now();
    for (int f = 0; f < 5; ++f) {
        renderEditorFrame(editor);
    }
    const double draw1xAvgMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tDraw1xStart).count() / 5.0;
    EXPECT_GT(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_GT(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Structural invariant 3: 0 leaked FlowAnimations after FlowDuration elapses
    io.DeltaTime = 1.5f;
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 0u);
    EXPECT_EQ(detail->GetLiveAnimationCount(), 0u);

    // Part 2: Zoomed out to 0.10x showing the entire 1,000-node / 2,000-link graph
    io.DeltaTime = 1.0f / 60.0f;
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.10f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const size_t visibleAt01x = editor.getVisibleConnectionIds().size();
    EXPECT_GT(visibleAt01x, 1000u);

    const auto tFlowAllStart = std::chrono::steady_clock::now();
    editor.showFlow();
    const double showFlowAllMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tFlowAllStart).count();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), visibleAt01x);

    // At 0.10x zoom, flow draw skips completely (0 glows, 0 markers)
    const auto tDraw01xStart = std::chrono::steady_clock::now();
    for (int f = 0; f < 5; ++f) {
        renderEditorFrame(editor);
    }
    const double draw01xAvgMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tDraw01xStart).count() / 5.0;
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // At 0.25x zoom, wire glow draws without markers
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.25f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_GT(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Expire all active animations simultaneously -> O(N) cleanup, 0 leaks
    const auto tExpireStart = std::chrono::steady_clock::now();
    io.DeltaTime = 1.5f;
    renderEditorFrame(editor);
    const double expireAllMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tExpireStart).count();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 0u);
    EXPECT_EQ(detail->GetLiveAnimationCount(), 0u);

    LOG(INFO) << "[Perf 1000-node / 2000-link] "
              << "visible@1.0x=" << visibleAt1x << "/2000"
              << ", showFlow@1.0x=" << showFlow1xMs << "ms"
              << ", avgFrame@1.0x=" << draw1xAvgMs << "ms"
              << ", visible@0.10x=" << visibleAt01x << "/2000"
              << ", showFlow@0.10x=" << showFlowAllMs << "ms"
              << ", avgFrame@0.10x=" << draw01xAvgMs << "ms"
              << ", expireAll=" << expireAllMs << "ms";

    // Generous catastrophic-regression bounds for CI; strict budget gated on FP_STRICT_PERF=1 (§7.3)
    EXPECT_LT(showFlowAllMs, 2000.0);
    EXPECT_LT(expireAllMs, 2000.0);
    if (const char* strictEnv = std::getenv("FP_STRICT_PERF");
        strictEnv && std::string(strictEnv) == "1") {
        EXPECT_LT(showFlowAllMs, 20.0);
        EXPECT_LT(draw1xAvgMs, 16.0);
        EXPECT_LT(expireAllMs, 50.0);
    }
}


TEST(CanvasZoomFontDensityTest, CanvasZoomScalesFontRasterizerDensity) {
#if defined(IMGUI_HAS_TEXTURES)
    ImGuiContext* prevCtx = ImGui::GetCurrentContext();
    ImGuiContext* ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);

    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280.0f, 720.0f);
    io.DeltaTime = 1.0f / 60.0f;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    // Load two fonts so we verify non-active fonts (e.g. mathFont passed
    // directly to ImDrawList::AddText) also receive the updated density.
    ImFont* primaryFont = io.Fonts->AddFontDefault();
    ImFont* secondaryFont = io.Fonts->AddFontDefault();
    ASSERT_NE(primaryFont, nullptr);
    ASSERT_NE(secondaryFont, nullptr);

    ImGui::NewFrame();
    ImGui::Begin("CanvasFontDensityTestWindow", nullptr, ImGuiWindowFlags_NoSavedSettings);

    const float baseDensity = ImGui::GetFontRasterizerDensity();
    EXPECT_FLOAT_EQ(baseDensity, 1.0f);
    const ImVec2 baseTextSize = ImGui::CalcTextSize("Assembler 12.5/min");

    ImGuiEx::Canvas canvas;
    canvas.SetView(ImVec2(0.0f, 0.0f), 0.5f);
    ASSERT_TRUE(canvas.Begin("test_canvas_zoom_out", ImVec2(400.0f, 300.0f)));
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 1.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 1.0f);

    // Zooming in to 2.5x bumps density to the 3.0x bucket across all fonts
    // without changing local-space layout metrics.
    canvas.SetView(ImVec2(0.0f, 0.0f), 2.5f);
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 3.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 3.0f);
    const ImVec2 zoomedTextSize = ImGui::CalcTextSize("Assembler 12.5/min");
    EXPECT_NEAR(zoomedTextSize.x, baseTextSize.x, 1e-3f);
    EXPECT_NEAR(zoomedTextSize.y, baseTextSize.y, 1e-3f);

    // Suspending (e.g. for tooltips/popups) restores base density; resuming re-applies zoom density.
    canvas.Suspend();
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 1.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 1.0f);
    canvas.Resume();
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 3.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 3.0f);

    // Extreme zoom is clamped to the max density ceiling (8.0x).
    canvas.SetView(ImVec2(0.0f, 0.0f), 12.0f);
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 8.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 8.0f);

    canvas.End();
    EXPECT_FLOAT_EQ(ImGui::GetFontRasterizerDensity(), 1.0f);
    EXPECT_FLOAT_EQ(secondaryFont->CurrentRasterizerDensity, 1.0f);

    ImGui::End();
    ImGui::Render();

    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prevCtx);
#endif
}

TEST_F(ApplicationLifecycleTest, RightClickUnfocusedCanvasOpensRecipeMenuAndIgnoresOverlappingWindow) {
    GameData gd;
    gd.game.id = "unfocused_rc_test";
    gd.game.name = "UnfocusedRightClickTest";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "iron_ore", "Iron Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "extract_ore", "Extract Ore", 1.0, {"miner"}, {}, {{"iron_ore", 1.0}});

    // Use default middle-mouse navigation (navigationButtonIndex == 2) so right-click is ContextMenu-only.
    AppSettings settings = SettingsManager::instance().getSettings();
    settings.navigationButtonIndex = 2;
    SettingsManager::instance().setSettings(settings);

    FactoryNodeEditor editor(gd, dirA / "unfocused_rc.fpp", "UnfocusedRC");

    auto renderFrame = [&](bool showFloatingOverlay, bool focusSidePanel) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(900.0f, 720.0f), ImGuiCond_Always);
        ImGui::Begin("CanvasHost", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBringToFrontOnFocus);
        editor.draw();
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(920.0f, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(360.0f, 720.0f), ImGuiCond_Always);
        if (focusSidePanel) {
            ImGui::SetNextWindowFocus();
        }
        ImGui::Begin("InspectorSidePanel", nullptr, ImGuiWindowFlags_NoCollapse);
        ImGui::TextUnformatted("Side Panel");
        ImGui::End();

        if (showFloatingOverlay) {
            ImGui::SetNextWindowPos(ImVec2(100.0f, 100.0f), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(300.0f, 300.0f), ImGuiCond_Always);
            ImGui::Begin("FloatingOverlay", nullptr, ImGuiWindowFlags_NoCollapse);
            ImGui::TextUnformatted("Overlay");
            ImGui::End();
        }
        ImGui::EndFrame();
    };

    ImGuiIO& io = ImGui::GetIO();

    // 1. Focus the side panel so the canvas is explicitly NOT focused.
    renderFrame(/*showFloatingOverlay=*/false, /*focusSidePanel=*/true);
    renderFrame(/*showFloatingOverlay=*/false, /*focusSidePanel=*/false);
    ASSERT_FALSE(editor.isFocused());
    ASSERT_FALSE(editor.isRecipePickerOpen());

    // 2. Right-click directly on empty canvas while side panel is focused -> Recipe Picker opens!
    const ImVec2 canvasBgPos(250.0f, 250.0f);
    io.AddMousePosEvent(canvasBgPos.x, canvasBgPos.y);
    renderFrame(false, false);
    io.AddMouseButtonEvent(1, true);
    renderFrame(false, false);
    io.AddMouseButtonEvent(1, false);
    renderFrame(false, false);
    renderFrame(false, false);

    EXPECT_TRUE(editor.isRecipePickerOpen());
    EXPECT_NEAR(getStoredPopupPosition(editor).x, canvasBgPos.x, 5.0f);
    EXPECT_NEAR(getStoredPopupPosition(editor).y, canvasBgPos.y, 5.0f);

    // Dismiss the Recipe Picker with Escape.
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderFrame(false, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderFrame(false, false);
    ASSERT_FALSE(editor.isRecipePickerOpen());

    // 3. With a floating window directly overlapping the canvas at (100..400, 100..400),
    //    right-clicking inside the floating window must NOT open the canvas Recipe Picker.
    renderFrame(/*showFloatingOverlay=*/true, /*focusSidePanel=*/false);
    io.AddMousePosEvent(250.0f, 250.0f);
    renderFrame(true, false);
    io.AddMouseButtonEvent(1, true);
    renderFrame(true, false);
    io.AddMouseButtonEvent(1, false);
    renderFrame(true, false);
    renderFrame(true, false);

    EXPECT_FALSE(editor.isRecipePickerOpen());
}

TEST_F(ApplicationLifecycleTest, ExtendedZoomOutRangeAndStatusBarZoomPercentage) {
    GameData gd;
    gd.game.id = "zoom_status_game";
    gd.game.name = "ZoomStatusGame";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "ore", "Iron Ore");
    gamedata::upsertMachine(gd, "miner", "Miner", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "extract_ore", "Extract Ore", 1.0, {"miner"}, {}, {{"ore", 1.0}});

    Application app;
    addEditorDirectly(app, std::make_unique<FactoryNodeEditor>(gd, dirA / "zoom_status_test.fpp", "zoom_status_test"));
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    // Place two nodes far apart (24,000 px wide) so Fit View zooms into the extended ~4-5% range.
    const uint64_t leftId = graph->addNode("Left", "extract_ore", "miner");
    const uint64_t rightId = graph->addNode("Right", "extract_ore", "miner");
    graph->setNodePosition(leftId, Vec2{0.0f, 0.0f});
    graph->setNodePosition(rightId, Vec2{24000.0f, 0.0f});

    auto renderAppFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::EndFrame();
    };

    renderAppFrame();
    renderAppFrame();

    // 1. Verify getCurrentZoom() stores ViewScale (NOT InvScale) after rendering frames at multiple zoom levels.
    namespace ed = ax::NodeEditor;
    const std::pair<float, std::string> zoomCases[] = {
        {0.04f, "4%"},
        {0.05f, "5%"},
        {0.10f, "10%"},
        {0.50f, "50%"},
        {1.00f, "100%"},
        {2.00f, "200%"},
        {8.00f, "800%"},
    };
    for (const auto& [scale, expectedText] : zoomCases) {
        ed::SetCurrentEditor(editor->getContext());
        ed::SetViewState(ImVec2(0.0f, 0.0f), scale);
        ed::SetCurrentEditor(nullptr);

        renderAppFrame();
        renderAppFrame();

        EXPECT_NEAR(editor->getCurrentZoom(), scale, 1e-4f)
            << "getCurrentZoom() must report ViewScale, not InvScale";
        EXPECT_EQ(Application::formatZoomPercentage(editor->getCurrentZoom()), expectedText);

        ed::SetCurrentEditor(editor->getContext());
        EXPECT_NEAR(ed::GetCurrentZoom(), 1.0f / scale, 1e-3f);
        ed::SetCurrentEditor(nullptr);
    }

    // 2. Verify scroll-wheel zoom-out reaches 4% (ViewScale = 0.04, InvScale = 25.0)
    //    and scroll-wheel zoom-in preserves the 800% (ViewScale = 8.0) ceiling.
    ed::SetCurrentEditor(editor->getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderAppFrame();

    ImGuiWindow* editorWin = findEditorWindowContaining("zoom_status_test");
    ASSERT_NE(editorWin, nullptr);
    const ImVec2 canvasCenter(editorWin->Pos.x + editorWin->Size.x * 0.5f,
                              editorWin->Pos.y + editorWin->Size.y * 0.5f);
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 0.5f; // Advance mouse-zoom animation quickly
    io.AddMousePosEvent(canvasCenter.x, canvasCenter.y);
    renderAppFrame();

    for (int i = 0; i < 20; ++i) {
        io.AddMouseWheelEvent(0.0f, -1.0f);
        renderAppFrame();
        renderAppFrame();
    }
    EXPECT_NEAR(editor->getCurrentZoom(), 0.04f, 1e-3f);
    EXPECT_EQ(Application::formatZoomPercentage(editor->getCurrentZoom()), "4%");

    for (int i = 0; i < 30; ++i) {
        io.AddMouseWheelEvent(0.0f, 1.0f);
        renderAppFrame();
        renderAppFrame();
    }
    EXPECT_NEAR(editor->getCurrentZoom(), 8.0f, 1e-3f);
    EXPECT_EQ(Application::formatZoomPercentage(editor->getCurrentZoom()), "800%");

    // 3. Verify Fit View (NavigateTo) on the 24,000 px graph zooms cleanly into the extended range (< 0.10)
    //    and scrolling out from below 0.04 never jumps inward.
    editor->fitView(/*force=*/true);
    for (int i = 0; i < 4; ++i) {
        renderAppFrame();
    }
    EXPECT_LT(editor->getCurrentZoom(), 0.10f);
    EXPECT_GT(editor->getCurrentZoom(), 0.01f);

    ed::SetCurrentEditor(editor->getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.02f);
    ed::SetCurrentEditor(nullptr);
    renderAppFrame();
    io.AddMouseWheelEvent(0.0f, -1.0f);
    renderAppFrame();
    renderAppFrame();
    EXPECT_LE(editor->getCurrentZoom(), 0.025f);
}

TEST_F(ApplicationLifecycleTest, RealNodeRenderCacheAndZoomAdaptiveLod) {
    namespace ed = ax::NodeEditor;

    GameData gd;
    gd.game.id = "lod_cache_test";
    gd.game.name = "LodCacheTest";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);

    // Augment v3_compat profile with an explicit node_view (header badge + body param row)
    // so evaluateNodeView and body widget LOD are both actively exercised.
    if (auto it = gd.profile_index.find("v3_compat"); it != gd.profile_index.end()) {
        auto& prof = gd.profiles[it->second];
        prof.node_view.is_present = true;
        prof.node_view.has_header_badges = true;
        gamedata::NodeViewHeaderBadge b;
        b.kind = gamedata::NodeViewBadgeKind::Param;
        b.param_id = "clock";
        prof.node_view.header_badges.push_back(std::move(b));

        prof.node_view.has_rows = true;
        gamedata::NodeViewRow r;
        r.kind = gamedata::NodeViewRowKind::Param;
        r.id = "clock";
        prof.node_view.rows.push_back(std::move(r));
    }

    gamedata::upsertResource(gd, "ore", "Iron Ore");
    gamedata::upsertResource(gd, "ingot", "Iron Ingot");
    gamedata::upsertResource(gd, "plate", "Iron Plate");
    gamedata::upsertMachine(gd, "smelter", "Smelter", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "smelt", "Smelt Iron", 1.0, {"smelter"}, {{"ore", 1.0}}, {{"ingot", 1.0}});
    gamedata::upsertRecipe(gd, "press", "Press Plate", 1.0, {"smelter"}, {{"ingot", 1.0}}, {{"plate", 1.0}});

    AppSettings settings = SettingsManager::instance().getSettings();
    settings.nodeDensity = NodeDensity::Default;
    settings.linkStyle = LinkStyle::Bezier;
    SettingsManager::instance().setSettings(settings);

    FactoryNodeEditor editor(gd, dirA / "lod_cache.fpp", "LodCache");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t srcTermId = graph->addVirtualNode(NodeKind::ResourceSource, "ore", "Import Ore");
    const uint64_t n1 = graph->addNode("Smelter 1", "smelt", "smelter");
    const uint64_t n2 = graph->addNode("Press 1", "press", "smelter");
    graph->setNodePosition(srcTermId, Vec2{40.0f, 100.0f});
    graph->setNodePosition(n1, Vec2{280.0f, 100.0f});
    graph->setNodePosition(n2, Vec2{600.0f, 100.0f});
    const uint64_t c1 = graph->addConnection(graph->getNode(srcTermId)->output_ports[0],
                                             graph->getNode(n1)->input_ports[0]);
    const uint64_t c2 = graph->addConnection(graph->getNode(n1)->output_ports[0],
                                             graph->getNode(n2)->input_ports[0]);
    ASSERT_NE(c1, static_cast<uint64_t>(-1));
    ASSERT_NE(c2, static_cast<uint64_t>(-1));
    graph->setPortConstraint(graph->getNode(n2)->output_ports[0], 10.0, ConstraintMode::TARGET);
    const auto solveRes = editor.getSolver()->solve(*graph);
    EXPECT_EQ(solveRes.status, FactorySolver::SolverResultStatus::SUCCESS);

    auto renderFrameAndMeasure = [&](int& outVtxCount) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f), ImGuiCond_Always);
        ImGui::Begin("LodHost", nullptr, ImGuiWindowFlags_NoDecoration);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const int vtxBefore = dl ? dl->VtxBuffer.Size : 0;
        editor.draw();
        outVtxCount = dl ? (dl->VtxBuffer.Size - vtxBefore) : 0;
        ImGui::End();
        ImGui::EndFrame();
    };

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    int vtxAt1x = 0;
    renderFrameAndMeasure(vtxAt1x);
    renderFrameAndMeasure(vtxAt1x);

    // 1. Static frames, panning, zooming, and node moves MUST hit per-node render cache (0 recomputations).
    const size_t recomputesAfterWarmup = editor.getNodeRenderCacheRecomputeCount();
    EXPECT_EQ(recomputesAfterWarmup, 3u);
    EXPECT_EQ(editor.getNodeRenderCacheSize(), 3u);
    EXPECT_FALSE(editor.isLastFrameSilhouetteLod());

    // Capture exact pin anchor coordinates at 1.0x zoom for later comparison against silhouette LOD.
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detail, nullptr);
    const uint64_t n1InPort = graph->getNode(n1)->input_ports[0];
    const uint64_t n1OutPort = graph->getNode(n1)->output_ports[0];
    const uint64_t termOutPort = graph->getNode(srcTermId)->output_ports[0];
    auto* pinIn1x = detail->FindPin(IdUtils::toPinId(n1InPort));
    auto* pinOut1x = detail->FindPin(IdUtils::toPinId(n1OutPort));
    auto* pinTerm1x = detail->FindPin(IdUtils::toPinId(termOutPort));
    ASSERT_NE(pinIn1x, nullptr);
    ASSERT_NE(pinOut1x, nullptr);
    ASSERT_NE(pinTerm1x, nullptr);
    const ImVec2 expectedInPivot = pinIn1x->m_Pivot.GetCenter();
    const ImVec2 expectedOutPivot = pinOut1x->m_Pivot.GetCenter();
    const ImVec2 expectedTermPivot = pinTerm1x->m_Pivot.GetCenter();

    // Link labels visible at 1.0x
    auto* link1 = detail->FindLink(IdUtils::toLinkId(c1));
    ASSERT_NE(link1, nullptr);
    EXPECT_TRUE(link1->m_LabelVisible);

    // Render 5 unchanged frames at 1.0x -> 0 cache recomputes
    int dummyVtx = 0;
    for (int f = 0; f < 5; ++f) {
        renderFrameAndMeasure(dummyVtx);
    }
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);

    // Pan & zoom across all LOD tiers (0.40x, 0.30x, 0.15x, 0.05x) -> 0 cache recomputes!
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(25.0f, 15.0f), 0.40f);
    ed::SetCurrentEditor(nullptr);
    renderFrameAndMeasure(dummyVtx);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);
    EXPECT_FALSE(editor.isLastFrameSilhouetteLod());
    // Below 0.45x: link label skipped & hidden
    EXPECT_FALSE(link1->m_LabelVisible);

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.30f);
    ed::SetCurrentEditor(nullptr);
    int vtxAt030x = 0;
    renderFrameAndMeasure(vtxAt030x);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);
    EXPECT_FALSE(editor.isLastFrameSilhouetteLod());
    EXPECT_LT(vtxAt030x, vtxAt1x); // Skipped outside pills, link labels, and body param widgets

    // Silhouette LOD with centered machine icon (0.15x < 0.22x, >= 0.12x)
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.15f);
    ed::SetCurrentEditor(nullptr);
    int vtxAt015x = 0;
    renderFrameAndMeasure(vtxAt015x);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);
    EXPECT_TRUE(editor.isLastFrameSilhouetteLod());
    EXPECT_LT(vtxAt015x, vtxAt030x);

    // Pin anchors MUST still be live at exact identical socket coordinates so wires never detach!
    ASSERT_TRUE(pinIn1x->m_IsLive);
    ASSERT_TRUE(pinOut1x->m_IsLive);
    ASSERT_TRUE(pinTerm1x->m_IsLive);
    EXPECT_NEAR(pinIn1x->m_Pivot.GetCenter().x, expectedInPivot.x, 0.5f);
    EXPECT_NEAR(pinIn1x->m_Pivot.GetCenter().y, expectedInPivot.y, 0.5f);
    EXPECT_NEAR(pinOut1x->m_Pivot.GetCenter().x, expectedOutPivot.x, 0.5f);
    EXPECT_NEAR(pinOut1x->m_Pivot.GetCenter().y, expectedOutPivot.y, 0.5f);
    EXPECT_NEAR(pinTerm1x->m_Pivot.GetCenter().x, expectedTermPivot.x, 0.5f);
    EXPECT_NEAR(pinTerm1x->m_Pivot.GetCenter().y, expectedTermPivot.y, 0.5f);
    EXPECT_TRUE(link1->m_IsLive);

    // Ultra-light silhouette LOD + ultra-coarse wire tessellation (0.05x < 0.12x and < 0.08x)
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.05f);
    ed::SetCurrentEditor(nullptr);
    int vtxAt005x = 0;
    renderFrameAndMeasure(vtxAt005x);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);
    EXPECT_TRUE(editor.isLastFrameSilhouetteLod());
    EXPECT_LT(vtxAt005x, vtxAt015x);
    EXPECT_NEAR(pinIn1x->m_Pivot.GetCenter().x, expectedInPivot.x, 0.5f);
    EXPECT_NEAR(pinOut1x->m_Pivot.GetCenter().x, expectedOutPivot.x, 0.5f);

    // Moving a node (geometry-only change) MUST NOT invalidate per-node eval/layout cache
    graph->setNodePosition(n2, Vec2{640.0f, 120.0f});
    renderFrameAndMeasure(dummyVtx);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesAfterWarmup);

    // 2. Semantic / eval / density changes MUST cleanly invalidate and recompute the cache.
    ASSERT_TRUE(graph->setNodeParam(n1, "clock", gamedata::ParamValue::number(200.0)));
    renderFrameAndMeasure(dummyVtx);
    const size_t afterParam = editor.getNodeRenderCacheRecomputeCount();
    EXPECT_GT(afterParam, recomputesAfterWarmup);

    renderFrameAndMeasure(dummyVtx);
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), afterParam);

    graph->setPortConstraint(n1OutPort, 5.0, ConstraintMode::LIMIT);
    renderFrameAndMeasure(dummyVtx);
    const size_t afterConstraint = editor.getNodeRenderCacheRecomputeCount();
    EXPECT_GT(afterConstraint, afterParam);

    graph->setNodeMuted(n1, true);
    renderFrameAndMeasure(dummyVtx);
    const size_t afterMute = editor.getNodeRenderCacheRecomputeCount();
    EXPECT_GT(afterMute, afterConstraint);

    settings.nodeDensity = NodeDensity::Minimal;
    SettingsManager::instance().setSettings(settings);
    renderFrameAndMeasure(dummyVtx);
    const size_t afterDensity = editor.getNodeRenderCacheRecomputeCount();
    EXPECT_GT(afterDensity, afterMute);

    // Restore Default density for cleanliness
    settings.nodeDensity = NodeDensity::Default;
    SettingsManager::instance().setSettings(settings);
}

TEST_F(ApplicationLifecycleTest, OverviewZoom200NodeFactoryLodPerformanceAndCacheStability) {
    namespace ed = ax::NodeEditor;

    GameData gd;
    gd.game.id = "overview_200_test";
    gd.game.name = "Overview200Test";
    gd.units.recipe_time = gamedata::RecipeTimeUnit::Seconds;
    gd.units.default_rate = gamedata::RateUnit::PerSecond;
    gamedata::ensureV3CompatProfile(gd);
    gamedata::upsertResource(gd, "a", "Resource A");
    gamedata::upsertResource(gd, "b", "Resource B");
    gamedata::upsertMachine(gd, "asm", "Assembler", 1.0, "v3_compat");
    gamedata::upsertRecipe(gd, "rec", "Process AB", 1.0, {"asm"},
                           {{"a", 1.0}, {"b", 1.0}}, {{"a", 1.0}, {"b", 1.0}});

    FactoryNodeEditor editor(gd, dirA / "overview_200.fpp", "Overview200");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    constexpr int kCols = 20;
    constexpr int kRows = 10;
    std::vector<uint64_t> nodes;
    nodes.reserve(kCols * kRows);
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const uint64_t id = graph->addNode("Asm_" + std::to_string(r * kCols + c), "rec", "asm");
            graph->setNodePosition(id, Vec2{static_cast<float>(c) * 300.0f, static_cast<float>(r) * 200.0f});
            nodes.push_back(id);
        }
    }
    for (int r = 0; r < kRows; ++r) {
        for (int c = 0; c < kCols; ++c) {
            const Node* src = graph->getNode(nodes[static_cast<size_t>(r * kCols + c)]);
            const Node* dstH = graph->getNode(nodes[static_cast<size_t>(r * kCols + ((c + 1) % kCols))]);
            const Node* dstV = graph->getNode(nodes[static_cast<size_t>(((r + 1) % kRows) * kCols + c)]);
            graph->addConnection(src->output_ports[0], dstH->input_ports[0]);
            graph->addConnection(src->output_ports[1], dstV->input_ports[1]);
        }
    }
    ASSERT_EQ(graph->getNodes().size(), 200u);
    ASSERT_EQ(graph->getConnections().size(), 400u);

    auto measureFrame = [&](int& outVtx) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(1280.0f, 720.0f), ImGuiCond_Always);
        ImGui::Begin("Overview200Host", nullptr, ImGuiWindowFlags_NoDecoration);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const int vtxBefore = dl ? dl->VtxBuffer.Size : 0;
        editor.draw();
        outVtx = dl ? (dl->VtxBuffer.Size - vtxBefore) : 0;
        ImGui::End();
        ImGui::EndFrame();
    };

    // Zoom out to 0.05x (5%) so all 200 nodes and 400 links are visible simultaneously.
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.05f);
    ed::SetCurrentEditor(nullptr);

    int vtxOverview = 0;
    measureFrame(vtxOverview);
    measureFrame(vtxOverview);

    EXPECT_EQ(editor.getDebugInfo().visibleNodes, 200);
    EXPECT_EQ(editor.getDebugInfo().visibleConnections, 400);
    EXPECT_TRUE(editor.isLastFrameSilhouetteLod());
    EXPECT_NEAR(editor.getCurrentZoom(), 0.05f, 1e-4f);

    const size_t recomputesBefore = editor.getNodeRenderCacheRecomputeCount();
    const auto tStart = std::chrono::steady_clock::now();
    for (int f = 0; f < 5; ++f) {
        measureFrame(vtxOverview);
    }
    const double avgMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - tStart).count() / 5.0;

    // 0 per-node eval/layout recomputations across all 5 overview frames!
    EXPECT_EQ(editor.getNodeRenderCacheRecomputeCount(), recomputesBefore);
    LOG(INFO) << "[Overview LOD 200-node / 400-link @ 5%] avgFrame=" << avgMs
              << "ms, vertices=" << vtxOverview;
    EXPECT_LT(avgMs, 500.0); // Generous CI upper bound against catastrophic regression
}

