#include "ApplicationTestFixture.h"

// -----------------------------------------------------------------------------
// GameData v4 Node UI Tests (Step 3f)
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_V4Parameters_WidgetsVisibilityAndUndoRedo) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ui_step3f_test", "name": "UI Step3f Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "machine": {
          "somersloop_slots": { "type": "number", "default": 0 },
          "module_slots": { "type": "number", "default": 2 }
        },
        "port": {
          "required_tag": { "type": "string", "default": "" }
        }
      },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" },
        { "id": "sand", "name": "Sand", "tags": ["filtration"] },
        { "id": "regolith", "name": "Regolith", "tags": ["filtration"] },
        { "id": "water", "name": "Water" }
      ],
      "option_sets": {
        "prolif_levels": {
          "options": [
            { "key": "none", "label": "None" },
            { "key": "mk1", "label": "Mk1" }
          ]
        },
        "prolif_modes": {
          "attrs": {
            "is_prod": { "type": "bool", "default": false }
          },
          "options": [
            { "key": "speed", "label": "Speed", "attrs": { "is_prod": false } },
            { "key": "extra", "label": "Extra", "attrs": { "is_prod": true } }
          ]
        },
        "modules": {
          "attrs": {
            "is_prod": { "type": "bool", "default": false }
          },
          "options": [
            { "key": "speed1", "label": "Speed 1", "attrs": { "is_prod": false } },
            { "key": "prod1", "label": "Prod 1", "attrs": { "is_prod": true } }
          ]
        }
      },
      "parameters": {
        "overclock": {
          "label": "Overclock", "type": "number", "min": "1", "max": "250",
          "default": 100, "step": 5, "unit": "%",
          "ui": { "widget": "slider", "format": "%.1f", "group": "Tuning", "placement": "body" }
        },
        "input_scale": {
          "label": "Input Scale", "type": "number", "min": "0.5", "max": "4.0",
          "default": 1.0, "tooltip": "Scales input speed",
          "ui": { "widget": "input", "format": "%.2f", "group": "Tuning", "placement": "panel" }
        },
        "somersloops": {
          "label": "Somersloops", "type": "int", "min": "0", "max": "machine.somersloop_slots",
          "default": 0,
          "ui": { "widget": "stepper", "group": "Tuning", "placement": "body" }
        },
        "boost_on": {
          "label": "Boost", "type": "bool", "default": false,
          "ui": { "widget": "checkbox", "group": "Boost", "placement": "body" }
        },
        "prolif_level": {
          "label": "Proliferator", "type": "enum", "option_set": "prolif_levels",
          "default": "none",
          "ui": { "widget": "combo", "group": "Boost", "placement": "body" }
        },
        "prolif_mode": {
          "label": "Prolif Mode", "type": "enum", "option_set": "prolif_modes",
          "default": "speed", "visible_if": "param.prolif_level != 'none'",
          "ui": { "widget": "combo", "group": "Boost", "placement": "panel" }
        },
        "filter_medium": {
          "label": "Filter Medium", "type": "resource_choice",
          "resources": ["sand", "regolith", "water"], "default": "sand",
          "allowed_if": "has_tag(option, port.required_tag)",
          "ui": { "widget": "combo", "group": "Medium", "placement": "panel" }
        },
        "modules": {
          "label": "Modules", "type": "slots", "option_set": "modules",
          "count": "machine.module_slots", "allow_empty": true,
          "ui": { "widget": "slot_row", "group": "Modules", "placement": "body" }
        }
      },
      "metrics": {
        "power": {
          "label": "Power", "unit": "MW", "display": ["body", "tooltip", "totals"],
          "aggregate": "sum", "split_sign": true, "format": "%.1f"
        }
      },
      "profiles": {
        "prof": {
          "params": [
            "overclock", "input_scale", "somersloops", "boost_on",
            "prolif_level", "prolif_mode", "filter_medium", "modules"
          ],
          "craft_time": "recipe.time / ((param.overclock / 100) * param.input_scale)",
          "output_amount": "port.amount * if(param.boost_on, 2, 1)",
          "metrics": {
            "power": { "per_machine": "10 * (param.overclock / 100) + param.somersloops * 5" }
          }
        }
      },
      "machines": [
        {
          "id": "assembler", "name": "Assembler", "profile": "prof",
          "categories": ["craft"],
          "attrs": { "somersloop_slots": 2, "module_slots": 2 }
        }
      ],
      "recipes": [
        {
          "id": "smelt", "name": "Smelt", "category": "craft", "time": 1,
          "in": [
            ["iron_ore", 1],
            { "res": "sand", "resource_param": "filter_medium", "amount": 1, "attrs": { "required_tag": "filtration" } }
          ],
          "out": [["iron_plate", 1]]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, tempRoot / "params_ui.fpp", "V4ParamsUI");

    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("Smelt", "smelt", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    auto& graph = getEditorGraph(editor);
    ASSERT_EQ(graph.getNodes().size(), 1u);
    const uint64_t nodeId = graph.getNodes().front().id;

    // Set output target constraint to 10/s so post-solve machine_count and power metrics are non-zero.
    ASSERT_FALSE(graph.getNodes().front().output_ports.empty());
    const uint64_t outPortId = graph.getNodes().front().output_ports.front();
    executeEditorCommand(
        editor, std::make_unique<SetPortConstraintCommand>(outPortId, 0.0, 10.0));
    const double initialMachines = graph.getNode(nodeId)->machine_count;
    EXPECT_NEAR(initialMachines, 10.0, 1e-6);

    // Select node so Inspector displays node properties, then draw initial frames.
    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(inspectorPanel, nullptr);
    EXPECT_TRUE(inspectorPanel->Active);
    EXPECT_GT(inspectorPanel->ContentSize.y, 0.0f);

    const size_t undoBeforeEdits = getEditorUndoStackSize(editor);
    const ImGuiID panelParamsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);

    // 1. Int stepper (`+##inc` / `-##dec`) in side panel + clamping at dynamic max (2) + undo/redo.
    const ImGuiID sloopScope = ImHashStr("somersloops", 0, panelParamsRoot);
    const ImGuiID incId = ImHashStr("+##inc", 0, sloopScope);
    const ImGuiID decId = ImHashStr("-##dec", 0, sloopScope);

    ImGui::ActivateItemByID(incId);
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("somersloops"));
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 1.0);
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeEdits + 1);
    ASSERT_NE(editor.getSolver()->getNodeMetrics(nodeId), nullptr);
    EXPECT_NEAR(editor.getSolver()->getNodeMetrics(nodeId)->findMetric("power")->value, 150.0, 1e-4);

    ImGui::ActivateItemByID(incId);
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 2.0);
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeEdits + 2);

    // Clicking `+` past dynamic max (`machine.somersloop_slots = 2`) clamps and creates no extra undo entry.
    ImGui::ActivateItemByID(incId);
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 2.0);
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeEdits + 2);

    ImGui::ActivateItemByID(decId);
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 1.0);

    editor.undo();
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 2.0);
    editor.redo();
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("somersloops").asNumber(), 1.0);

    // 2. Bool checkbox (`boost_on`, label "Boost") toggles output multiplier & halves machine count + undo/redo.
    const ImGuiID boostScope = ImHashStr("boost_on", 0, panelParamsRoot);
    const ImGuiID boostCheckId = ImHashStr("Boost", 0, boostScope);
    ImGui::ActivateItemByID(boostCheckId);
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("boost_on"));
    EXPECT_TRUE(graph.getNode(nodeId)->params.at("boost_on").asBool());
    EXPECT_NEAR(graph.getNode(nodeId)->machine_count, 5.0, 1e-6);

    editor.undo();
    renderEditorFrame(editor);
    EXPECT_NEAR(graph.getNode(nodeId)->machine_count, 10.0, 1e-6);
    editor.redo();
    renderEditorFrame(editor);
    EXPECT_NEAR(graph.getNode(nodeId)->machine_count, 5.0, 1e-6);

    // 3. Number Input (`input_scale`) via ImGui text entry + Enter -> commits ChangeNodeParamCommand.
    const ImGuiID scaleScope = ImHashStr("input_scale", 0, panelParamsRoot);
    const ImGuiID scaleInputId = ImHashStr("##val", 0, scaleScope);
    ImGui::ActivateItemByID(scaleInputId);
    renderEditorFrame(editor);
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("2.5");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("input_scale"));
    EXPECT_NEAR(graph.getNode(nodeId)->params.at("input_scale").asNumber(), 2.5, 1e-6);
    EXPECT_NEAR(graph.getNode(nodeId)->machine_count, 2.0, 1e-6);

    // 4. Enum combo (`prolif_level`) + `visible_if` cascading parameter reveal (`prolif_mode`).
    EXPECT_FALSE(graph.getNodeEval(nodeId)->param_ui.at("prolif_mode").visible);

    const ImGuiID prolifScope = ImHashStr("prolif_level", 0, panelParamsRoot);
    const ImGuiID prolifComboId = ImHashStr("##val", 0, prolifScope);
    ImGui::ActivateItemByID(prolifComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    selectComboNextItem(editor);

    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("prolif_level"));
    EXPECT_EQ(graph.getNode(nodeId)->params.at("prolif_level").asString(), "mk1");
    EXPECT_TRUE(graph.getNodeEval(nodeId)->param_ui.at("prolif_mode").visible);

    // Now that `prolif_mode` is visible, opening its combo works and changes value to "extra".
    const ImGuiID modeScope = ImHashStr("prolif_mode", 0, panelParamsRoot);
    const ImGuiID modeComboId = ImHashStr("##val", 0, modeScope);
    ImGui::ActivateItemByID(modeComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    selectComboNextItem(editor);
    EXPECT_EQ(graph.getNode(nodeId)->params.at("prolif_mode").asString(), "extra");

    // Undoing twice reverts prolif_mode and hides it again when prolif_level reverts to "none".
    editor.undo();
    editor.undo();
    renderEditorFrame(editor);
    EXPECT_FALSE(graph.getNodeEval(nodeId)->param_ui.at("prolif_mode").visible);

    // 5. Slots parameter (`modules`) via side panel "##slot_picker" popup + undo/redo.
    const ImGuiID modulesScope = ImHashStr("modules", 0, panelParamsRoot);
    const int slotIdx0 = 0;
    const ImGuiID slot0Scope = ImHashData(&slotIdx0, sizeof(slotIdx0), modulesScope);
    const ImGuiID slot0BtnId = ImHashStr("[Empty]##slot", 0, slot0Scope);
    ImGui::ActivateItemByID(slot0BtnId);
    renderEditorFrame(editor);
    ImGuiWindow* slotPopup = findOpenPopupWindow();
    ASSERT_NE(slotPopup, nullptr);
    const ImGuiID prodOptScope = ImHashStr("prod1", 0, slotPopup->ID);
    const ImGuiID prodSelectableId = ImHashStr("Prod 1", 0, prodOptScope);
    ImGui::ActivateItemByID(prodSelectableId);
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("modules"));
    ASSERT_TRUE(graph.getNode(nodeId)->params.at("modules").isSlots());
    ASSERT_FALSE(graph.getNode(nodeId)->params.at("modules").asSlots().empty());
    EXPECT_EQ(graph.getNode(nodeId)->params.at("modules").asSlots()[0], std::optional<std::string>("prod1"));
    editor.undo();
    renderEditorFrame(editor);
    if (graph.getNode(nodeId)->params.contains("modules")) {
        const auto& slotsAfterUndo = graph.getNode(nodeId)->params.at("modules").asSlots();
        EXPECT_TRUE(slotsAfterUndo.empty() || !slotsAfterUndo[0].has_value());
    }

    // 6. Body deferred popup (`##body_param_popup`) triggered from NodeBody "##choice" button.
    ImGuiWindow* hostWin = findEditorWindowContaining("EditorHost");
    ASSERT_NE(hostWin, nullptr);
    const ImGuiID editorScope = ImHashStr(editor.getName().c_str(), 0, hostWin->ID);
    const std::string bodyScopeName = "##nbody_" + std::to_string(nodeId);
    const ImGuiID bodyNodeScope = ImHashStr(bodyScopeName.c_str(), 0, editorScope);
    const ImGuiID bodyProlifScope = ImHashStr("prolif_level", 0, bodyNodeScope);
    const ImGuiID bodyProlifBtnId = ImHashStr("None##choice", 0, bodyProlifScope);
    ImGui::ActivateItemByID(bodyProlifBtnId);
    renderEditorFrame(editor); // triggers button -> schedules m_pendingBodyParamPopup
    renderEditorFrame(editor); // opens "##body_param_popup" inside ed::Suspend()
    ImGuiWindow* bodyPopup = findOpenPopupWindow();
    ASSERT_NE(bodyPopup, nullptr);
    const ImGuiID mk1OptScope = ImHashStr("mk1", 0, bodyPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("Mk1", 0, mk1OptScope));
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getNode(nodeId)->params.at("prolif_level").asString(), "mk1");
    editor.undo();
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getNode(nodeId)->params.at("prolif_level").asString(), "none");

    // 7. Open "Node Context Menu" and edit Slider `overclock` via TempInputText (PreferInput + Enter).
    renderEditorFrame(editor, true, nodeId);
    ImGuiWindow* nodeCtxPopup = findOpenPopupWindow();
    ASSERT_NE(nodeCtxPopup, nullptr);
    const ImGuiID ocPopupScope = ImHashStr("overclock", 0, nodeCtxPopup->ID);
    const ImGuiID ocPopupValId = ImHashStr("##val", 0, ocPopupScope);
    ImGui::GetCurrentContext()->NavNextActivateId = ocPopupValId;
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("200");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("overclock"));
    EXPECT_NEAR(graph.getNode(nodeId)->params.at("overclock").asNumber(), 200.0, 1e-6);

    // Undo overclock change restores default 100.0.
    editor.undo();
    renderEditorFrame(editor);
    if (graph.getNode(nodeId)->params.contains("overclock")) {
        EXPECT_NEAR(graph.getNode(nodeId)->params.at("overclock").asNumber(), 100.0, 1e-6);
    }
    EXPECT_NEAR(graph.getNodeEval(nodeId)->resolved_params.at("overclock").asNumber(), 100.0, 1e-6);

    // 8. ResourceChoice combo (`filter_medium`, placement=panel, allowed_if filtered) + undo/redo.
    const ImGuiID filterScope = ImHashStr("filter_medium", 0, panelParamsRoot);
    const ImGuiID filterComboId = ImHashStr("##val", 0, filterScope);
    EXPECT_EQ(graph.getNodeEval(nodeId)->param_ui.at("filter_medium").allowed_resources,
              (std::vector<std::string>{"sand", "regolith"}));
    ImGui::ActivateItemByID(filterComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    selectComboNextItem(editor);
    ASSERT_TRUE(graph.getNode(nodeId)->params.contains("filter_medium"));
    EXPECT_EQ(graph.getNode(nodeId)->params.at("filter_medium").asString(), "regolith");
    EXPECT_EQ(graph.getPort(graph.getNode(nodeId)->input_ports[1])->resource_key, "regolith");
    editor.undo();
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getPort(graph.getNode(nodeId)->input_ports[1])->resource_key, "sand");
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_V4MetricsAndTotalsPanel_SplitSignRateScalingAndErrors) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "metrics_step3f_test", "name": "Metrics Step3f Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": {
        "machine": {
          "power": { "type": "number", "default": 0 }
        }
      },
      "resources": [
        { "id": "coal", "name": "Coal" },
        { "id": "plate", "name": "Plate" }
      ],
      "metrics": {
        "power": {
          "label": "Power", "unit": "MW",
          "display": ["body", "tooltip", "totals"],
          "aggregate": "sum", "split_sign": true, "format": "%.2f"
        },
        "throughput": {
          "label": "Throughput", "unit": "", "is_rate": true,
          "display": ["body", "totals"],
          "aggregate": "sum", "format": "%.1f"
        },
        "efficiency": {
          "label": "Efficiency", "unit": "%",
          "display": ["tooltip", "totals"],
          "aggregate": "min", "format": "%.1f"
        },
        "peak_only": {
          "label": "Peak", "unit": "",
          "display": ["totals"],
          "aggregate": "max", "format": "%.0f"
        }
      },
      "profiles": {
        "prod": {
          "metrics": {
            "power": { "per_machine": "machine.power" },
            "throughput": { "per_machine": "1" },
            "efficiency": { "value": "100 / node.machines" }
          }
        },
        "gen": {
          "metrics": {
            "power": { "per_machine": "-machine.power" }
          }
        }
      },
      "machines": [
        { "id": "smelter", "name": "Smelter", "profile": "prod", "categories": ["smelt"], "attrs": { "power": 100 } },
        { "id": "burner", "name": "Burner", "profile": "gen", "categories": ["burn"], "attrs": { "power": 40 } }
      ],
      "recipes": [
        {
          "id": "smelt_plate", "name": "Smelt Plate", "category": "smelt", "time": 1,
          "setup": [["coal", 1]],
          "in": [["coal", 1]], "out": [["plate", 1]]
        },
        {
          "id": "burn_coal", "name": "Burn Coal", "category": "burn", "time": 1,
          "in": [["coal", 1]], "out": [["plate", 1]]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, tempRoot / "metrics_ui.fpp", "V4MetricsUI");

    // Node 1: zero-machine producer -> `efficiency` runtime ERROR ("100 / node.machines"), `peak_only` unset.
    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("ZeroSmelt", "smelt_plate", static_cast<uint64_t>(-1), Vec2{50.0f, 50.0f}));
    // Node 2: active smelter at 1.0 machine -> +100 MW, 1/s throughput, 100% eff.
    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("ActiveSmelt", "smelt_plate", static_cast<uint64_t>(-1), Vec2{300.0f, 50.0f}));
    // Node 3: active burner at 1.0 machine -> -40 MW (tests `split_sign`).
    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("ActiveBurn", "burn_coal", static_cast<uint64_t>(-1), Vec2{550.0f, 50.0f}));

    auto& graph = getEditorGraph(editor);
    ASSERT_EQ(graph.getNodes().size(), 3u);
    const uint64_t zeroNodeId = graph.getNodes()[0].id;
    const uint64_t activeSmeltId = graph.getNodes()[1].id;
    const uint64_t activeBurnId = graph.getNodes()[2].id;

    executeEditorCommand(
        editor, std::make_unique<SetPortConstraintCommand>(graph.getNode(activeSmeltId)->output_ports.front(), 0.0, 1.0));
    executeEditorCommand(
        editor, std::make_unique<SetPortConstraintCommand>(graph.getNode(activeBurnId)->output_ports.front(), 0.0, 1.0));

    // Verify solved metrics and totals match expectations prior to rendering.
    ASSERT_NE(editor.getSolver()->getNodeMetrics(zeroNodeId), nullptr);
    EXPECT_EQ(editor.getSolver()->getNodeMetrics(zeroNodeId)->findMetric("efficiency")->status, gamedata::EvalStatus::ERROR);
    EXPECT_EQ(editor.getSolver()->getNodeMetrics(zeroNodeId)->findMetric("power")->status, gamedata::EvalStatus::OK);

    const auto& totals = editor.getSolver()->getTotals();
    ASSERT_EQ(totals.size(), 4u);
    EXPECT_EQ(totals[0].metric_id, "power");
    EXPECT_NEAR(totals[0].positive_sum, 100.0, 1e-6);
    EXPECT_NEAR(totals[0].negative_sum, -40.0, 1e-6);
    EXPECT_NEAR(totals[0].value, 60.0, 1e-6);
    EXPECT_EQ(totals[1].metric_id, "throughput");
    EXPECT_NEAR(totals[1].value, 1.0, 1e-6);
    EXPECT_EQ(totals[2].metric_id, "efficiency");
    EXPECT_TRUE(totals[2].has_value);
    EXPECT_NEAR(totals[2].value, 100.0, 1e-6);
    EXPECT_EQ(totals[3].metric_id, "peak_only");
    EXPECT_FALSE(totals[3].has_value); // renders empty dash cleanly

    // Render full UI with dockable Totals & Inspector panels + hover tooltip on zeroNodeId.
    renderEditorFrame(editor);
    const ImVec2 hoverPos = getNodeCenterScreenPos(editor, zeroNodeId);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(hoverPos.x, hoverPos.y);
    renderEditorFrame(editor);

    ImGuiWindow* totalsPanel = findEditorWindowContaining("###panel_totals");
    ASSERT_NE(totalsPanel, nullptr);
    EXPECT_TRUE(totalsPanel->Active);

    // Switch rate unit via undoable SetRateUnitCommand (PerSecond -> PerMinute).
    EXPECT_EQ(graph.getRateUnit(), gamedata::RateUnit::PerSecond);
    EXPECT_NEAR(graph.toDisplayRate(totals[1].value), 1.0, 1e-6);
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute));
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getRateUnit(), gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(graph.toDisplayRate(totals[1].value), 60.0, 1e-6);

    // Undo / Redo on rate unit change works cleanly.
    editor.undo();
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getRateUnit(), gamedata::RateUnit::PerSecond);
    editor.redo();
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getRateUnit(), gamedata::RateUnit::PerMinute);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_ResourceKindDisplayScaleAndUnit_PinTooltipConstraintAndLink) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "resource_kind_ui_test", "name": "Resource Kind UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item": { "label": "Item", "display_unit": "", "display_scale": 1 },
        "fluid": { "label": "Fluid", "display_unit": "kL", "display_scale": 0.001 },
        "sat_fluid": { "label": "Fluid (m3)", "display_unit": "m³", "display_scale": 1 }
      },
      "resources": [
        { "id": "water", "name": "Water", "kind": "fluid" },
        { "id": "coolant", "name": "Coolant", "kind": "sat_fluid" },
        { "id": "iron_ore", "name": "Iron Ore", "kind": "item" }
      ],
      "machines": [
        { "id": "pump", "name": "Pump", "categories": ["pump"] },
        { "id": "tank", "name": "Tank", "categories": ["tank"] },
        { "id": "sat_pump", "name": "Sat Pump", "categories": ["sat_pump"] },
        { "id": "miner", "name": "Miner", "categories": ["mine"] }
      ],
      "recipes": [
        {
          "id": "pump_water",
          "name": "Pump Water",
          "category": "pump",
          "time": 1.0,
          "in": [],
          "out": [
            { "res": "water", "amount": 1000.0 },
            { "res": "iron_ore", "amount": 5.0 }
          ]
        },
        {
          "id": "store_water",
          "name": "Store Water",
          "category": "tank",
          "time": 1.0,
          "in": [{ "res": "water", "amount": 1000.0 }],
          "out": []
        },
        {
          "id": "pump_coolant",
          "name": "Pump Coolant",
          "category": "sat_pump",
          "time": 1.0,
          "in": [],
          "out": [{ "res": "coolant", "amount": 2.0 }]
        },
        {
          "id": "store_coolant",
          "name": "Store Coolant",
          "category": "tank",
          "time": 1.0,
          "in": [{ "res": "coolant", "amount": 2.0 }],
          "out": []
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "audit13.fpp", "Audit13");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t pumpId = graph->addNode("Pump", "pump_water");
    const uint64_t tankId = graph->addNode("Tank", "store_water");
    const uint64_t satPumpId = graph->addNode("SatPump", "pump_coolant");
    const uint64_t satTankId = graph->addNode("SatTank", "store_coolant");
    ASSERT_NE(graph->getNode(pumpId), nullptr);
    ASSERT_NE(graph->getNode(tankId), nullptr);
    ASSERT_NE(graph->getNode(satPumpId), nullptr);
    ASSERT_NE(graph->getNode(satTankId), nullptr);

    std::optional<uint64_t> outWaterOpt;
    std::optional<uint64_t> outOreOpt;
    for (uint64_t pid : graph->getNode(pumpId)->output_ports) {
        const Port* p = graph->getPort(pid);
        ASSERT_NE(p, nullptr);
        if (p->resource_key == "water") outWaterOpt = pid;
        else if (p->resource_key == "iron_ore") outOreOpt = pid;
    }
    ASSERT_TRUE(outWaterOpt.has_value());
    ASSERT_TRUE(outOreOpt.has_value());
    const uint64_t outWaterId = *outWaterOpt;
    const uint64_t outOreId = *outOreOpt;
    ASSERT_FALSE(graph->getNode(tankId)->input_ports.empty());
    ASSERT_FALSE(graph->getNode(satPumpId)->output_ports.empty());
    ASSERT_FALSE(graph->getNode(satTankId)->input_ports.empty());
    const uint64_t inWaterId = graph->getNode(tankId)->input_ports[0];
    const uint64_t outCoolantId = graph->getNode(satPumpId)->output_ports[0];
    const uint64_t inCoolantId = graph->getNode(satTankId)->input_ports[0];

    const uint64_t waterConnId = graph->addConnection(outWaterId, inWaterId);
    const uint64_t coolantConnId = graph->addConnection(outCoolantId, inCoolantId);
    ASSERT_TRUE(graph->connectionExists(outWaterId, inWaterId));
    ASSERT_TRUE(graph->connectionExists(outCoolantId, inCoolantId));

    // Set explicit Target constraints on water (1000/s = 1.00 kL/s) and coolant (2/s = 2.00 m³/s)
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outWaterId, -1.0, 1000.0, ConstraintMode::AUTO, ConstraintMode::TARGET));
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outCoolantId, -1.0, 2.0, ConstraintMode::AUTO, ConstraintMode::TARGET));

    const Port* outWaterPort = graph->getPort(outWaterId);
    const Port* outOrePort = graph->getPort(outOreId);
    const Port* outCoolantPort = graph->getPort(outCoolantId);
    const Connection* waterConn = graph->getConnection(waterConnId);
    const Connection* coolantConn = graph->getConnection(coolantConnId);
    const Resource* waterRes = graph->getGameData().findResource("water");
    const Resource* coolantRes = graph->getGameData().findResource("coolant");
    ASSERT_NE(outWaterPort, nullptr);
    ASSERT_NE(outOrePort, nullptr);
    ASSERT_NE(outCoolantPort, nullptr);
    ASSERT_NE(waterConn, nullptr);
    ASSERT_NE(coolantConn, nullptr);
    ASSERT_NE(waterRes, nullptr);
    ASSERT_NE(coolantRes, nullptr);

    // 1. PerSecond + display_scale=0.001 + display_unit="kL"
    ASSERT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerSecond);
    EXPECT_DOUBLE_EQ(outWaterPort->user_constraint, 1000.0);
    EXPECT_EQ(formatEditorPinRateText(editor, *outWaterPort), "1 [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *waterConn), "Current Rate: 1 kL/s");

    const std::string waterTip = buildEditorPinTooltipText(editor, *outWaterPort, *waterRes, false);
    EXPECT_NE(waterTip.find("target: 1 kL/s (100.0%)"), std::string::npos) << waterTip;

    // Item resource with empty display_unit continues to use plain scaling and "/s"
    EXPECT_EQ(formatEditorPinRateText(editor, *outOrePort), "5");

    // Pin Context Menu opens with display-scaled "1" and typing "2" stores canonical 2000.0/s
    drawEditorPinPopupFrame(editor, outWaterId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "1");
    drawEditorPinPopupFrame(editor, outWaterId, false);
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("2");
    drawEditorPinPopupFrame(editor, outWaterId, false);
    EXPECT_EQ(getPinConstraintBuffer(editor), "2");
    EXPECT_NEAR(outWaterPort->user_constraint, 2000.0, 1e-6);

    // Dismiss popup by clicking outside to commit 1000 -> 2000
    io.AddMousePosEvent(1200.0f, 700.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, outWaterId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, outWaterId, false);
    EXPECT_NEAR(outWaterPort->user_constraint, 2000.0, 1e-6);
    EXPECT_EQ(formatEditorLinkRateText(editor, *waterConn), "Current Rate: 2 kL/s");

    // Verify Excess tooltip formatting by capping tank input at 1000/s while water target pushes 2000/s
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        inWaterId, -1.0, 1000.0, ConstraintMode::AUTO, ConstraintMode::LIMIT));
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outOreId, -1.0, 10.0, ConstraintMode::AUTO, ConstraintMode::TARGET));
    const std::string waterExcessTip = buildEditorPinTooltipText(editor, *outWaterPort, *waterRes, true);
    EXPECT_NE(waterExcessTip.find("Excess: 1 kL/s"), std::string::npos) << waterExcessTip;

    // 2. PerMinute: m3 fluid (display_scale=1, display_unit="m³") & kL fluid
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute));
    EXPECT_EQ(formatEditorPinRateText(editor, *outWaterPort), "120 [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *waterConn), "Current Rate: 60 kL/min");
    const std::string waterMinTip = buildEditorPinTooltipText(editor, *outWaterPort, *waterRes, true);
    EXPECT_NE(waterMinTip.find("Excess: 60 kL/min"), std::string::npos) << waterMinTip;
    EXPECT_NE(waterMinTip.find("target: 120 kL/min"), std::string::npos) << waterMinTip;

    EXPECT_EQ(formatEditorPinRateText(editor, *outCoolantPort), "120 [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *coolantConn), "Current Rate: 120 m³/min");
    const std::string coolantTip = buildEditorPinTooltipText(editor, *outCoolantPort, *coolantRes, false);
    EXPECT_NE(coolantTip.find("target: 120 m³/min (100.0%)"), std::string::npos) << coolantTip;

    // Also verify Link Context Menu renders cleanly without issues
    drawEditorLinkPopupFrame(editor, waterConnId, true);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorLinkPopupFrame(editor, waterConnId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorLinkPopupFrame(editor, waterConnId, false);

    // Also verify suffix helpers directly on the graph
    EXPECT_EQ(graph->formatResourceRateSuffix("water"), "kL/min");
    EXPECT_EQ(graph->formatResourceRateSuffix("coolant"), "m³/min");
    EXPECT_EQ(graph->formatResourceRateSuffix("iron_ore"), "/min");
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_ClippedRecipePickerOnlyDrawsVisibleRows) {
    struct IconCacheGuard {
        ~IconCacheGuard() { IconCache::instance().shutdown(); }
    } cacheGuard;

    // Build an in-memory GameData with 2,000 recipes (each with a unique resource).
    GameData gd;
    gd.game.id = "clipper_test";
    gd.game.name = "Clipper Test";
    gd.package_root = tempRoot / "clipper_pkg";
    gd.icon_root = gd.package_root / "icons";
    fs::create_directories(gd.package_root);

    Machine m;
    m.id = "assembler";
    m.name = "Assembler";
    m.categories = {"craft"};
    gd.machines.push_back(m);
    gd.machine_index["assembler"] = 0;

    constexpr size_t kRecipeCount = 2000;
    gd.resources.reserve(kRecipeCount);
    gd.recipes.reserve(kRecipeCount);
    for (size_t i = 0; i < kRecipeCount; ++i) {
        Resource r;
        r.id = "res_" + std::to_string(i);
        r.name = "Resource " + std::to_string(i);
        gd.resource_index[r.id] = gd.resources.size();
        gd.resources.push_back(r);

        Recipe rec;
        rec.id = "rec_" + std::to_string(i);
        rec.name = "Recipe " + std::to_string(i);
        rec.time_seconds = 1.0;
        rec.compatible_machine_ids = {"assembler"};
        RecipePort inP;
        inP.dir = "in";
        inP.index = 0;
        inP.slot_key = "in:0";
        inP.res = r.id;
        inP.amount = 1.0;
        rec.in.push_back(inP);
        RecipePort outP;
        outP.dir = "out";
        outP.index = 0;
        outP.slot_key = "out:0";
        outP.res = r.id;
        outP.amount = 1.0;
        rec.out.push_back(outP);
        gd.recipe_index[rec.id] = gd.recipes.size();
        gd.recipes.push_back(std::move(rec));
    }

    FactoryNodeEditor editor(gd, tempRoot / "clipper_proj.fpp", "ClipperProj");
    ASSERT_TRUE(editor.isLoadedSuccessfully());

    IconCache::instance().beginFrame(1);
    drawRecipePickerPopupFrame(editor, /*openPopupThisFrame=*/true);
    IconCache::instance().beginFrame(2);
    drawRecipePickerPopupFrame(editor, /*openPopupThisFrame=*/false);

    // Table viewport is 480 px tall (~25-40 rows visible), NOT all 2,000 rows!
    const size_t drawnRows = getLastRecipePickerDrawnRows(editor);
    EXPECT_GT(drawnRows, 0u);
    EXPECT_LT(drawnRows, 100u);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_ProjectGlobals_WidgetsVisibilityDiagnosticsAndUndoRedo) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "project_globals_ui_test", "name": "Project Globals UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore", "tags": ["raw"] },
        { "id": "iron_plate", "name": "Iron Plate", "tags": ["product"] },
        { "id": "coal", "name": "Coal", "tags": ["fuel"] },
        { "id": "wood", "name": "Wood", "tags": ["fuel"] }
      ],
      "option_sets": {
        "bonus_tiers": {
          "attrs": { "bonus": { "type": "number", "default": 1.0 } },
          "options": [
            { "key": "t1", "label": "Tier 1", "attrs": { "bonus": 1.0 } },
            { "key": "t2", "label": "Tier 2", "attrs": { "bonus": 2.0 } }
          ]
        },
        "global_mods": {
          "attrs": { "boost": { "type": "number", "default": 0.0 } },
          "options": [
            { "key": "m1", "label": "Module 1", "attrs": { "boost": 0.5 } }
          ]
        }
      },
      "parameters": {
        "shared_id": {
          "label": "Node Shared", "type": "int", "min": 1, "max": 5, "default": 1,
          "ui": { "widget": "stepper", "placement": "panel" }
        }
      },
      "globals": {
        "recipe_cost_mult": {
          "label": "Recipe Cost Mult", "type": "number", "min": 0.1, "max": 10.0, "default": 1.0,
          "ui": { "widget": "input", "format": "%.2f", "group": "Difficulty" }
        },
        "power_consumption_mult": {
          "label": "Power Consumption Mult", "type": "number", "min": 0.1, "max": 5.0, "default": 1.0,
          "ui": { "widget": "slider", "format": "%.2f", "group": "Difficulty" }
        },
        "shared_id": {
          "label": "Global Shared", "type": "int", "min": 1, "max": "global.max_shared", "default": 1,
          "ui": { "widget": "stepper", "group": "Progression" }
        },
        "max_shared": {
          "label": "Max Shared", "type": "int", "min": 1, "max": 10, "default": 3,
          "ui": { "widget": "stepper", "group": "Progression" }
        },
        "enable_bonus": {
          "label": "Enable Bonus", "type": "bool", "default": false,
          "ui": { "widget": "checkbox", "group": "Progression" }
        },
        "bonus_tier": {
          "label": "Bonus Tier", "type": "enum", "option_set": "bonus_tiers", "default": "t1",
          "visible_if": "global.enable_bonus",
          "ui": { "widget": "combo", "group": "Progression" }
        },
        "catalyst_res": {
          "label": "Catalyst", "type": "resource_choice", "resources": ["iron_ore", "coal", "wood"], "default": "coal",
          "allowed_if": "has_tag(option, 'fuel')",
          "ui": { "widget": "combo", "group": "Progression" }
        },
        "global_mods": {
          "label": "Global Mods", "type": "slots", "option_set": "global_mods", "count": 1,
          "allow_empty": true,
          "ui": { "widget": "slot_row", "group": "Progression" }
        }
      },
      "metrics": {
        "power": {
          "label": "Power", "unit": "MW", "display": ["body", "tooltip", "totals"],
          "aggregate": "sum", "format": "%.1f"
        }
      },
      "profiles": {
        "prod": {
          "params": ["shared_id"],
          "input_amount": "port.amount * global.recipe_cost_mult",
          "output_amount": "port.amount * global.shared_id * if(global.enable_bonus, global.bonus_tier.bonus, 1.0) * (1.0 + sum(global.global_mods.boost)) * param.shared_id",
          "metrics": {
            "power": { "per_machine": "10.0 * global.power_consumption_mult" }
          }
        }
      },
      "machines": [
        { "id": "smelter", "name": "Smelter", "profile": "prod", "categories": ["smelt"] }
      ],
      "recipes": [
        { "id": "smelt_iron", "name": "Smelt Iron", "category": "smelt", "time": 1, "in": [["iron_ore", 2]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    const fs::path projPath = tempRoot / "globals_ui.fpp";
    FactoryNodeEditor editor(pkg, projPath, "GlobalsUI");

    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("Smelt Iron", "smelt_iron", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    auto& graph = getEditorGraph(editor);
    ASSERT_EQ(graph.getNodes().size(), 1u);
    const uint64_t nodeId = graph.getNodes().front().id;
    const uint64_t inPortId = graph.getNodes().front().input_ports.front();
    const uint64_t outPortId = graph.getNodes().front().output_ports.front();
    executeEditorCommand(
        editor, std::make_unique<SetPortConstraintCommand>(outPortId, -1.0, 10.0, ConstraintMode::AUTO, ConstraintMode::TARGET));
    ASSERT_TRUE(editor.save());
    ASSERT_FALSE(editor.isDirty());

    // Select node so both Project Globals and Node Properties render simultaneously (testing ID isolation on `shared_id`).
    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ImGuiWindow* globalsPanel = findEditorWindowContaining("###panel_globals");
    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(globalsPanel, nullptr);
    ASSERT_NE(inspectorPanel, nullptr);
    const ImGuiID globalsRoot = ImHashStr("##project_globals", 0, globalsPanel->ID);
    const ImGuiID nodePropsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
    ImGuiIO& io = ImGui::GetIO();

    // 1. Live edit on `recipe_cost_mult` marks dirty and updates solved input rate before Enter,
    //    then saving commits the active edit and persists to .fpp.
    const ImGuiID costInputId = ImHashStr("##val", 0, ImHashStr("recipe_cost_mult", 0, globalsRoot));
    const size_t undoBeforeLive = getEditorUndoStackSize(editor);
    ImGui::ActivateItemByID(costInputId);
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("3.0");
    renderEditorFrame(editor);

    EXPECT_TRUE(isActiveParamEdit(editor));
    EXPECT_TRUE(editor.isDirty());
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeLive);
    ASSERT_TRUE(graph.getGlobals().contains("recipe_cost_mult"));
    EXPECT_NEAR(graph.getGlobals().at("recipe_cost_mult").asNumber(), 3.0, 1e-6);
    EXPECT_NEAR(graph.getPort(inPortId)->rate, 60.0, 1e-6);

    ASSERT_TRUE(editor.save());
    EXPECT_FALSE(isActiveParamEdit(editor));
    EXPECT_FALSE(editor.isDirty());
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeLive + 1);

    // 2. Slider `power_consumption_mult` via PreferInput + Enter updates Graph Totals Power (100 MW -> 250 MW) + undo/redo.
    const ImGuiID powerSliderId = ImHashStr("##val", 0, ImHashStr("power_consumption_mult", 0, globalsRoot));
    ImGui::GetCurrentContext()->NavNextActivateId = powerSliderId;
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("2.5");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_TRUE(graph.getGlobals().contains("power_consumption_mult"));
    EXPECT_NEAR(graph.getGlobals().at("power_consumption_mult").asNumber(), 2.5, 1e-6);
    EXPECT_NEAR(editor.getSolver()->getTotals()[0].value, 250.0, 1e-4);

    editor.undo();
    renderEditorFrame(editor);
    EXPECT_NEAR(editor.getSolver()->getTotals()[0].value, 100.0, 1e-4);
    editor.redo();
    renderEditorFrame(editor);
    EXPECT_NEAR(editor.getSolver()->getTotals()[0].value, 250.0, 1e-4);

    // 3. Int stepper `shared_id` in globals clamps to `global.max_shared` (3) and does NOT touch node param `shared_id`.
    const ImGuiID globalSharedIncId = ImHashStr("+##inc", 0, ImHashStr("shared_id", 0, globalsRoot));
    ImGui::ActivateItemByID(globalSharedIncId);
    renderEditorFrame(editor);
    ImGui::ActivateItemByID(globalSharedIncId);
    renderEditorFrame(editor);
    const size_t undoAtMaxShared = getEditorUndoStackSize(editor);
    ImGui::ActivateItemByID(globalSharedIncId); // clamped at 3
    renderEditorFrame(editor);
    EXPECT_EQ(getEditorUndoStackSize(editor), undoAtMaxShared);
    EXPECT_DOUBLE_EQ(graph.getGlobals().at("shared_id").asNumber(), 3.0);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("shared_id").asNumber(), 1.0);

    // Editing node `shared_id` works independently without changing global `shared_id`.
    const ImGuiID nodeSharedIncId = ImHashStr("+##inc", 0, ImHashStr("shared_id", 0, nodePropsRoot));
    ImGui::ActivateItemByID(nodeSharedIncId);
    renderEditorFrame(editor);
    EXPECT_DOUBLE_EQ(graph.getNode(nodeId)->params.at("shared_id").asNumber(), 2.0);
    EXPECT_DOUBLE_EQ(graph.getGlobals().at("shared_id").asNumber(), 3.0);

    // 4. Bool checkbox `enable_bonus` reveals hidden `bonus_tier` combo + updates solved output.
    EXPECT_FALSE(graph.getResolvedGlobals().visible.at("bonus_tier"));
    const ImGuiID bonusCheckId = ImHashStr("Enable Bonus", 0, ImHashStr("enable_bonus", 0, globalsRoot));
    ImGui::ActivateItemByID(bonusCheckId);
    renderEditorFrame(editor);
    EXPECT_TRUE(graph.getGlobals().at("enable_bonus").asBool());
    EXPECT_TRUE(graph.getResolvedGlobals().visible.at("bonus_tier"));

    const ImGuiID bonusTierComboId = ImHashStr("##val", 0, ImHashStr("bonus_tier", 0, globalsRoot));
    ImGui::ActivateItemByID(bonusTierComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    selectComboNextItem(editor);
    EXPECT_EQ(graph.getGlobals().at("bonus_tier").asString(), "t2");

    // 5. ResourceChoice combo `catalyst_res` respects `allowed_if` ("coal", "wood" only).
    EXPECT_EQ(graph.getResolvedGlobals().param_ui.at("catalyst_res").allowed_resources,
              (std::vector<std::string>{"coal", "wood"}));
    const ImGuiID catComboId = ImHashStr("##val", 0, ImHashStr("catalyst_res", 0, globalsRoot));
    ImGui::ActivateItemByID(catComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    selectComboNextItem(editor);
    EXPECT_EQ(graph.getGlobals().at("catalyst_res").asString(), "wood");

    // 6. Slots `global_mods` via "##slot_picker".
    const int slotIdx0 = 0;
    const ImGuiID gSlot0Scope = ImHashData(&slotIdx0, sizeof(slotIdx0), ImHashStr("global_mods", 0, globalsRoot));
    const ImGuiID gSlot0BtnId = ImHashStr("[Empty]##slot", 0, gSlot0Scope);
    ImGui::ActivateItemByID(gSlot0BtnId);
    renderEditorFrame(editor);
    ImGuiWindow* gSlotPopup = findOpenPopupWindow();
    ASSERT_NE(gSlotPopup, nullptr);
    const ImGuiID mod1Scope = ImHashStr("m1", 0, gSlotPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("Module 1", 0, mod1Scope));
    renderEditorFrame(editor);
    ASSERT_TRUE(graph.getGlobals().at("global_mods").isSlots());
    ASSERT_FALSE(graph.getGlobals().at("global_mods").asSlots().empty());
    EXPECT_EQ(graph.getGlobals().at("global_mods").asSlots()[0], std::optional<std::string>("m1"));

    // 7. Save & reload .fpp round-trips globals and solved metrics.
    ASSERT_TRUE(editor.save());
    {
        FactoryNodeEditor reloaded(pkg, projPath, "GlobalsUIReloaded");
        ASSERT_TRUE(reloaded.isLoadedSuccessfully());
        const auto& rg = reloaded.getGraph()->getGlobals();
        EXPECT_NEAR(rg.at("recipe_cost_mult").asNumber(), 3.0, 1e-6);
        EXPECT_NEAR(rg.at("power_consumption_mult").asNumber(), 2.5, 1e-6);
        EXPECT_DOUBLE_EQ(rg.at("shared_id").asNumber(), 3.0);
        EXPECT_TRUE(rg.at("enable_bonus").asBool());
        EXPECT_EQ(rg.at("bonus_tier").asString(), "t2");
        EXPECT_EQ(rg.at("catalyst_res").asString(), "wood");
        EXPECT_EQ(rg.at("global_mods").asSlots()[0], std::optional<std::string>("m1"));
    }

    // 8. "Reset to Defaults##reset_globals" clears all globals in one undoable command + undo/redo.
    const ImGuiID resetBtnId = ImHashStr("Reset to Defaults##reset_globals", 0, globalsRoot);
    ImGui::ActivateItemByID(resetBtnId);
    renderEditorFrame(editor);
    EXPECT_TRUE(graph.getGlobals().empty());
    EXPECT_FALSE(graph.getResolvedGlobals().visible.at("bonus_tier"));

    editor.undo();
    renderEditorFrame(editor);
    EXPECT_FALSE(graph.getGlobals().empty());
    EXPECT_NEAR(graph.getGlobals().at("recipe_cost_mult").asNumber(), 3.0, 1e-6);
    EXPECT_TRUE(graph.getResolvedGlobals().visible.at("bonus_tier"));

    editor.redo();
    renderEditorFrame(editor);
    EXPECT_TRUE(graph.getGlobals().empty());

    // 9. Hiding/closing Project Globals panel commits an active global edit.
    ImGui::ActivateItemByID(costInputId);
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("4.0");
    renderEditorFrame(editor);
    ASSERT_TRUE(isActiveParamEdit(editor));
    renderEditorFrame(editor, false, 0, /*drawGlobalsPanel=*/false);
    EXPECT_FALSE(isActiveParamEdit(editor));
    EXPECT_NEAR(graph.getGlobals().at("recipe_cost_mult").asNumber(), 4.0, 1e-6);
    renderEditorFrame(editor, false, 0, /*drawGlobalsPanel=*/true);

    // 10. Invalid raw global from project JSON renders warning without crash and clears once edited.
    const fs::path badGlobalProj = tempRoot / "bad_global.fpp";
    const nlohmann::json badProjJson = {
        {"format_version", ProjectIO::kFormatVersion},
        {"editor_settings", nlohmann::json::object()},
        {"graph_data", {
            {"game", {{"id", "project_globals_ui_test"}, {"data_version", ""}}},
            {"rate_unit", "s"},
            {"globals", {{"recipe_cost_mult", {{"bad", 1}}}}},
            {"nodes", nlohmann::json::array()},
            {"connections", nlohmann::json::array()},
            {"next_node_id", 0},
            {"next_port_id", 0},
            {"next_connection_id", 0}
        }}
    };
    ASSERT_TRUE(atomicWriteFile(badGlobalProj, badProjJson.dump(2)));

    FactoryNodeEditor badEditor(pkg, badGlobalProj, "BadGlobalUI");
    ASSERT_TRUE(badEditor.isLoadedSuccessfully());
    EXPECT_EQ(badEditor.getGraph()->getResolvedGlobals().status_by_global.at("recipe_cost_mult"),
              gamedata::EvalStatus::WARNING);
    EXPECT_FALSE(badEditor.getGraph()->getResolvedGlobals().messages_by_global.at("recipe_cost_mult").empty());
    renderEditorFrame(badEditor);

    ImGuiWindow* badPanel = findEditorWindowContaining("###panel_globals");
    ASSERT_NE(badPanel, nullptr);
    const ImGuiID badGlobalsRoot = ImHashStr("##project_globals", 0, badPanel->ID);
    const ImGuiID badCostInputId = ImHashStr("##val", 0, ImHashStr("recipe_cost_mult", 0, badGlobalsRoot));
    ImGui::ActivateItemByID(badCostInputId);
    renderEditorFrame(badEditor);
    io.AddInputCharactersUTF8("2.0");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(badEditor);
    renderEditorFrame(badEditor);
    EXPECT_EQ(badEditor.getGraph()->getResolvedGlobals().status_by_global.at("recipe_cost_mult"),
              gamedata::EvalStatus::OK);
    EXPECT_FALSE(badEditor.getGraph()->getResolvedGlobals().messages_by_global.contains("recipe_cost_mult"));

    // 11. Package with no globals renders Project Globals empty state without crash.
    const std::string noGlobalsManifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "no_globals_ui_test", "name": "No Globals UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [{ "id": "ore", "name": "Ore" }],
      "machines": [{ "id": "m", "name": "M", "categories": ["c"] }],
      "recipes": [{ "id": "r", "name": "R", "category": "c", "time": 1, "in": [["ore", 1]], "out": [["ore", 1]] }]
    })JSON";
    gamedata::GamePackage noGlobPkg;
    gamedata::LoadReport noGlobReport;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(noGlobalsManifest, {}, noGlobPkg, noGlobReport));
    FactoryNodeEditor noGlobEditor(noGlobPkg, tempRoot / "no_globals.fpp", "NoGlobalsUI");
    renderEditorFrame(noGlobEditor);
    ImGuiWindow* noGlobPanel = findEditorWindowContaining("###panel_globals");
    ASSERT_NE(noGlobPanel, nullptr);
    EXPECT_TRUE(noGlobPanel->Active);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_OptionIcons_DispatchedForEnumGlobalsAndSlots) {
    struct IconCacheGuard {
        IconCacheGuard() { IconCache::instance().shutdown(); }
        ~IconCacheGuard() { IconCache::instance().shutdown(); }
    } cacheGuard;

    auto writeTestPng1x1 = [](const fs::path& dst, uint8_t r, uint8_t g, uint8_t b) {
        auto appendU32 = [](std::vector<uint8_t>& buf, uint32_t v) {
            buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
            buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
            buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
            buf.push_back(static_cast<uint8_t>(v & 0xFFu));
        };
        auto crc32 = [](const uint8_t* data, size_t len) {
            uint32_t crc = 0xFFFFFFFFu;
            for (size_t i = 0; i < len; ++i) {
                crc ^= static_cast<uint32_t>(data[i]);
                for (int bit = 0; bit < 8; ++bit) {
                    crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
                }
            }
            return crc ^ 0xFFFFFFFFu;
        };
        auto appendChunk = [&](std::vector<uint8_t>& png, const char tag[4], const std::vector<uint8_t>& payload) {
            appendU32(png, static_cast<uint32_t>(payload.size()));
            const size_t start = png.size();
            png.insert(png.end(), tag, tag + 4);
            png.insert(png.end(), payload.begin(), payload.end());
            appendU32(png, crc32(png.data() + start, png.size() - start));
        };
        std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        appendChunk(png, "IHDR", {0, 0, 0, 1, 0, 0, 0, 1, 8, 6, 0, 0, 0});
        const uint8_t raw[5] = {0, r, g, b, 255};
        uint32_t s1 = 1, s2 = 0;
        for (uint8_t byte : raw) {
            s1 = (s1 + byte) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
        std::vector<uint8_t> zlib = {0x78, 0x01, 0x01, 0x05, 0x00, 0xFA, 0xFF};
        zlib.insert(zlib.end(), raw, raw + 5);
        appendU32(zlib, (s2 << 16) | s1);
        appendChunk(png, "IDAT", zlib);
        appendChunk(png, "IEND", {});
        fs::create_directories(dst.parent_path());
        std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.good());
        ofs.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        ASSERT_TRUE(ofs.good());
    };

    const fs::path pkgDir = tempRoot / "option_icons_pkg";
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "option_icons_ui_test", "name": "Option Icons UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "option_sets": {
        "node_purity": {
          "attrs": { "mult": { "type": "number", "default": 1.0 } },
          "options": [
            { "key": "impure", "label": "Impure", "attrs": { "mult": 0.5 } },
            { "key": "normal", "label": "Normal", "attrs": { "mult": 1.0 } },
            { "key": "pure", "label": "Pure", "attrs": { "mult": 2.0 } }
          ]
        },
        "recipe_cost_mults": {
          "attrs": { "mult": { "type": "number", "default": 1.0 } },
          "options": [
            { "key": "x1", "label": "1x Standard", "attrs": { "mult": 1.0 } },
            { "key": "x2", "label": "2x Cost", "attrs": { "mult": 2.0 } }
          ]
        },
        "modules": {
          "attrs": { "boost": { "type": "number", "default": 0.0 } },
          "options": [
            { "key": "mod_a", "label": "Module A", "attrs": { "boost": 0.5 } },
            { "key": "mod_b", "label": "Module B", "attrs": { "boost": 1.0 } }
          ]
        },
        "text_only": {
          "attrs": { "val": { "type": "number", "default": 1.0 } },
          "options": [
            { "key": "alpha", "label": "Alpha", "attrs": { "val": 1.0 } },
            { "key": "beta", "label": "Beta", "attrs": { "val": 2.0 } }
          ]
        }
      },
      "parameters": {
        "purity": {
          "label": "Purity", "type": "enum", "option_set": "node_purity", "default": "pure",
          "ui": { "widget": "combo", "placement": "panel" }
        },
        "slots": {
          "label": "Module Slots", "type": "slots", "option_set": "modules", "count": 2,
          "allow_empty": true,
          "ui": { "widget": "slot_row", "placement": "panel" }
        },
        "text_mode": {
          "label": "Text Mode", "type": "enum", "option_set": "text_only", "default": "alpha",
          "ui": { "widget": "combo", "placement": "panel" }
        }
      },
      "globals": {
        "recipe_cost_mult": {
          "label": "Recipe Cost", "type": "enum", "option_set": "recipe_cost_mults", "default": "x1",
          "ui": { "widget": "combo" }
        }
      },
      "profiles": {
        "prod": {
          "params": ["purity", "slots", "text_mode"],
          "input_amount": "port.amount * global.recipe_cost_mult.mult",
          "output_amount": "port.amount * param.purity.mult * param.text_mode.val * (1.0 + sum(param.slots.boost))"
        }
      },
      "machines": [
        { "id": "miner", "name": "Miner", "profile": "prod", "categories": ["extract"] }
      ],
      "recipes": [
        { "id": "mine_iron", "name": "Mine Iron", "category": "extract", "time": 1, "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    ASSERT_TRUE(atomicWriteFile(pkgDir / "game.json", manifest));
    writeTestPng1x1(pkgDir / "icons" / "options" / "node_purity" / "pure.png", 10, 200, 10);
    writeTestPng1x1(pkgDir / "icons" / "options" / "node_purity" / "normal.png", 200, 200, 10);
    writeTestPng1x1(pkgDir / "icons" / "options" / "recipe_cost_mults" / "x1.png", 10, 10, 200);
    writeTestPng1x1(pkgDir / "icons" / "options" / "recipe_cost_mults" / "x2.png", 200, 10, 200);
    writeTestPng1x1(pkgDir / "icons" / "options" / "modules" / "mod_a.png", 10, 200, 200);

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackage(pkgDir, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, tempRoot / "option_icons.fpp", "OptionIconsUI");
    ASSERT_TRUE(editor.isLoadedSuccessfully());

    executeEditorCommand(
        editor, std::make_unique<AddNodeCommand>("Mine Iron", "mine_iron", static_cast<uint64_t>(-1), Vec2{100.0f, 100.0f}));
    auto& graph = getEditorGraph(editor);
    ASSERT_EQ(graph.getNodes().size(), 1u);
    const uint64_t nodeId = graph.getNodes().front().id;
    executeEditorCommand(
        editor,
        std::make_unique<ChangeNodeParamCommand>(
            nodeId, "slots",
            std::optional<gamedata::ParamValue>(std::nullopt),
            gamedata::ParamValue::slots({std::string("mod_a"), std::nullopt})));

    uint64_t frame = 1;
    auto drainIconCache = [&]() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (IconCache::instance().busy() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            IconCache::instance().beginFrame(frame++);
        }
        EXPECT_FALSE(IconCache::instance().busy());
    };

    // Frame 1: select node so Node Properties & Project Globals render closed previews and slot buttons.
    IconCache::instance().beginFrame(frame++);
    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    IconCache::instance().beginFrame(frame++);
    renderEditorFrame(editor);
    EXPECT_TRUE(IconCache::instance().busy());
    drainIconCache();

    // Closed previews dispatched requests for node Enum ("purity/pure"), text-only Enum ("text_mode/alpha"),
    // slot row ("modules/mod_a"), and Project Global ("recipe_cost_mults/x1"), plus node/machine/port icons.
    const IconLoaderStats afterClosedStats = IconCache::instance().getStats();
    const size_t processedClosed = afterClosedStats.resident_textures + afterClosedStats.missing_entries;
    EXPECT_GE(processedClosed, 4u);

    // Empty optionSet/key is guarded safely; under headless GLFW_PLATFORM_NULL textures cannot upload so IfReady == 0.
    EXPECT_EQ(IconCache::instance().getOptionIconIfReady(editor.getIconPackageId(), "", "pure"), 0);
    EXPECT_EQ(IconCache::instance().getOptionIconIfReady(editor.getIconPackageId(), "node_purity", ""), 0);

    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ImGuiWindow* globalsPanel = findEditorWindowContaining("###panel_globals");
    ASSERT_NE(inspectorPanel, nullptr);
    ASSERT_NE(globalsPanel, nullptr);
    const ImGuiID nodePropsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
    const ImGuiID globalsRoot = ImHashStr("##project_globals", 0, globalsPanel->ID);

    // Open Node Properties "purity" combo, pump IconCache for dropdown items, and select "Normal" ("normal").
    const ImGuiID purityComboId = ImHashStr("##val", 0, ImHashStr("purity", 0, nodePropsRoot));
    ImGui::ActivateItemByID(purityComboId);
    IconCache::instance().beginFrame(frame++);
    renderEditorFrame(editor);
    drainIconCache();

    const IconLoaderStats afterPurityComboStats = IconCache::instance().getStats();
    EXPECT_GT(afterPurityComboStats.resident_textures + afterPurityComboStats.missing_entries, processedClosed);

    ImGuiWindow* purityPopup = findOpenPopupWindow("##Combo");
    ASSERT_NE(purityPopup, nullptr);
    const ImGuiID normalScope = ImHashStr("normal", 0, purityPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("Normal", 0, normalScope));
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getNode(nodeId)->params.at("purity").asString(), "normal");

    // Open Project Globals "recipe_cost_mult" combo and select "2x Cost" ("x2").
    const ImGuiID globalComboId = ImHashStr("##val", 0, ImHashStr("recipe_cost_mult", 0, globalsRoot));
    ImGui::ActivateItemByID(globalComboId);
    IconCache::instance().beginFrame(frame++);
    renderEditorFrame(editor);
    drainIconCache();

    ImGuiWindow* globalPopup = findOpenPopupWindow("##Combo");
    ASSERT_NE(globalPopup, nullptr);
    const ImGuiID x2Scope = ImHashStr("x2", 0, globalPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("2x Cost", 0, x2Scope));
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getGlobals().at("recipe_cost_mult").asString(), "x2");

    // Open slot index 0 "##slot_picker" and choose "Module B" ("mod_b", missing icon) cleanly.
    const int slotIdx0 = 0;
    const ImGuiID slot0Scope = ImHashData(&slotIdx0, sizeof(slotIdx0), ImHashStr("slots", 0, nodePropsRoot));
    const ImGuiID slot0BtnId = ImHashStr("[Module A]##slot", 0, slot0Scope);
    ImGui::ActivateItemByID(slot0BtnId);
    IconCache::instance().beginFrame(frame++);
    renderEditorFrame(editor);
    drainIconCache();

    ImGuiWindow* slotPopup = findOpenPopupWindow();
    ASSERT_NE(slotPopup, nullptr);
    const ImGuiID modBScope = ImHashStr("mod_b", 0, slotPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("Module B", 0, modBScope));
    renderEditorFrame(editor);
    EXPECT_EQ(graph.getNode(nodeId)->params.at("slots").asSlots()[0], std::optional<std::string>("mod_b"));
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_RateInvariantResourcesSplitSignLabelsAndOptionTooltips) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "factorio_ux_test", "name": "Factorio UX Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item":       { "label": "Item",      "display_unit": "",   "display_scale": 1 },
        "heat":       { "label": "Heat",      "display_unit": "MW", "display_scale": 1,     "rate_invariant": true },
        "power_kw":   { "label": "Power kW",  "display_unit": "MW", "display_scale": 0.001, "rate_invariant": true },
        "raw_signal": { "label": "Signal",    "display_unit": "",   "display_scale": 1,     "rate_invariant": true }
      },
      "resources": [
        { "id": "fuel",   "name": "Nuclear Fuel", "kind": "item" },
        { "id": "heat",   "name": "Heat",         "kind": "heat" },
        { "id": "power",  "name": "Power",        "kind": "power_kw" },
        { "id": "signal", "name": "Signal",       "kind": "raw_signal" }
      ],
      "option_sets": {
        "modules": {
          "attrs": { "prod": { "type": "number", "default": 0 } },
          "options": [
            {
              "key": "prod-3",
              "label": "Productivity 3",
              "tooltip": "+10% Productivity\n-15% Speed\n+80% Energy",
              "notes": "Internal provenance line",
              "attrs": { "prod": 0.1 }
            },
            {
              "key": "no-tip",
              "label": "Plain Module",
              "notes": "Should never appear as UI tooltip",
              "attrs": { "prod": 0.0 }
            }
          ]
        }
      },
      "parameters": {
        "mode": {
          "label": "Mode",
          "tooltip": "Select operating mode",
          "type": "enum",
          "option_set": "modules",
          "default": "prod-3",
          "allow_none": true,
          "ui": { "widget": "combo", "placement": "panel" }
        },
        "slots": {
          "label": "Modules",
          "tooltip": "Installed module slots",
          "type": "slots",
          "option_set": "modules",
          "count": 2,
          "default": ["prod-3", null],
          "allow_empty": true,
          "ui": { "widget": "slot_row", "placement": "body" }
        }
      },
      "metrics": {
        "power": {
          "label": "Power",
          "unit": "MW",
          "format": "%.2f",
          "display": ["tooltip", "totals"],
          "aggregate": "sum",
          "split_sign": true
        },
        "pollution": {
          "label": "Pollution",
          "unit": "/m",
          "format": "%.2f",
          "display": ["tooltip", "totals"],
          "aggregate": "sum",
          "split_sign": true,
          "positive_label": "Emitted",
          "negative_label": "Absorbed"
        }
      },
      "profiles": {
        "reactor_prof": {
          "params": ["mode", "slots"],
          "metrics": {
            "power": { "per_machine": "-40" },
            "pollution": { "per_machine": "12" }
          }
        },
        "scrubber_prof": {
          "metrics": {
            "power": { "per_machine": "5" },
            "pollution": { "per_machine": "-4" }
          }
        }
      },
      "machines": [
        { "id": "reactor",  "name": "Nuclear Reactor", "profile": "reactor_prof",  "categories": ["react"] },
        { "id": "exchanger","name": "Heat Exchanger",  "profile": "scrubber_prof", "categories": ["exchange"] }
      ],
      "recipes": [
        {
          "id": "produce_heat",
          "name": "Produce Heat",
          "category": "react",
          "time": 1.0,
          "in": [],
          "out": [["heat", 40.0], ["power", 2000.0], ["fuel", 10.0], ["signal", 3.0]]
        },
        {
          "id": "consume_heat",
          "name": "Consume Heat",
          "category": "exchange",
          "time": 1.0,
          "in": [["heat", 40.0], ["power", 2000.0]],
          "out": []
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "factorio_ux.fpp", "FactorioUX");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t reactorId = graph->addNode("Reactor", "produce_heat");
    const uint64_t exchangerId = graph->addNode("Exchanger", "consume_heat");
    ASSERT_NE(graph->getNode(reactorId), nullptr);
    ASSERT_NE(graph->getNode(exchangerId), nullptr);

    auto findOutPort = [&](uint64_t nid, std::string_view resKey) -> uint64_t {
        for (uint64_t pid : graph->getNode(nid)->output_ports) {
            if (const Port* p = graph->getPort(pid); p && p->resource_key == resKey) {
                return pid;
            }
        }
        return static_cast<uint64_t>(-1);
    };
    auto findInPort = [&](uint64_t nid, std::string_view resKey) -> uint64_t {
        for (uint64_t pid : graph->getNode(nid)->input_ports) {
            if (const Port* p = graph->getPort(pid); p && p->resource_key == resKey) {
                return pid;
            }
        }
        return static_cast<uint64_t>(-1);
    };

    const uint64_t outHeatId = findOutPort(reactorId, "heat");
    const uint64_t outPowerId = findOutPort(reactorId, "power");
    const uint64_t outFuelId = findOutPort(reactorId, "fuel");
    const uint64_t outSignalId = findOutPort(reactorId, "signal");
    const uint64_t inHeatId = findInPort(exchangerId, "heat");
    const uint64_t inPowerId = findInPort(exchangerId, "power");
    ASSERT_NE(outHeatId, static_cast<uint64_t>(-1));
    ASSERT_NE(outPowerId, static_cast<uint64_t>(-1));
    ASSERT_NE(outFuelId, static_cast<uint64_t>(-1));
    ASSERT_NE(outSignalId, static_cast<uint64_t>(-1));
    ASSERT_NE(inHeatId, static_cast<uint64_t>(-1));
    ASSERT_NE(inPowerId, static_cast<uint64_t>(-1));

    const uint64_t heatConnId = graph->addConnection(outHeatId, inHeatId);
    const uint64_t powerConnId = graph->addConnection(outPowerId, inPowerId);

    // Target 40 MW of heat (= 1 reactor -> 2000 kW = 2.00 MW power, 10 fuel/s).
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outHeatId, -1.0, 40.0, ConstraintMode::AUTO, ConstraintMode::TARGET));

    const Port* outHeatPort = graph->getPort(outHeatId);
    const Port* outPowerPort = graph->getPort(outPowerId);
    const Port* outFuelPort = graph->getPort(outFuelId);
    const Connection* heatConn = graph->getConnection(heatConnId);
    const Connection* powerConn = graph->getConnection(powerConnId);
    const Resource* heatRes = graph->getGameData().findResource("heat");
    const Resource* powerRes = graph->getGameData().findResource("power");
    ASSERT_NE(outHeatPort, nullptr);
    ASSERT_NE(outPowerPort, nullptr);
    ASSERT_NE(outFuelPort, nullptr);
    ASSERT_NE(heatConn, nullptr);
    ASSERT_NE(powerConn, nullptr);
    ASSERT_NE(heatRes, nullptr);
    ASSERT_NE(powerRes, nullptr);

    // 1. In PerSecond mode: rate_invariant kinds display MW without "/s".
    EXPECT_EQ(graph->formatResourceRateSuffix("heat"), "MW");
    EXPECT_EQ(graph->formatResourceRateSpacedSuffix("heat"), " MW");
    EXPECT_EQ(graph->formatResourceRateSuffix("power"), "MW");
    EXPECT_EQ(graph->formatResourceRateSuffix("signal"), "");
    EXPECT_EQ(graph->formatResourceRateSpacedSuffix("signal"), "");
    EXPECT_EQ(graph->formatResourceRateSuffix("fuel"), "/s");

    EXPECT_EQ(formatEditorPinRateText(editor, *outHeatPort), "40 MW [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *outPowerPort), "2 MW");
    EXPECT_EQ(formatEditorPinRateText(editor, *outFuelPort), "10");
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 40 MW");
    EXPECT_EQ(formatEditorLinkRateText(editor, *powerConn), "Current Rate: 2 MW");
    const std::string heatTipSec = buildEditorPinTooltipText(editor, *outHeatPort, *heatRes, false);
    EXPECT_NE(heatTipSec.find("target: 40 MW (100.0%)"), std::string::npos) << heatTipSec;
    EXPECT_EQ(heatTipSec.find("MW/s"), std::string::npos) << heatTipSec;

    // 2. Switch to PerMinute: regular item scales x60, rate_invariant heat & power_kw stay unchanged.
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute));
    EXPECT_EQ(graph->formatResourceRateSuffix("heat"), "MW");
    EXPECT_EQ(graph->formatResourceRateSuffix("power"), "MW");
    EXPECT_EQ(graph->formatResourceRateSuffix("fuel"), "/min");

    EXPECT_EQ(formatEditorPinRateText(editor, *outHeatPort), "40 MW [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *outPowerPort), "2 MW");
    EXPECT_EQ(formatEditorPinRateText(editor, *outFuelPort), "600");
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 40 MW");
    EXPECT_EQ(formatEditorLinkRateText(editor, *powerConn), "Current Rate: 2 MW");
    const std::string heatTipMin = buildEditorPinTooltipText(editor, *outHeatPort, *heatRes, false);
    EXPECT_NE(heatTipMin.find("target: 40 MW (100.0%)"), std::string::npos) << heatTipMin;
    EXPECT_EQ(heatTipMin.find("MW/min"), std::string::npos) << heatTipMin;

    // Pin Context Menu in PerMinute mode: rate_invariant heat opens with "40", typing "80" stores 80.0 (not 80/60).
    drawEditorPinPopupFrame(editor, outHeatId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "40");
    drawEditorPinPopupFrame(editor, outHeatId, false);
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("80");
    drawEditorPinPopupFrame(editor, outHeatId, false);
    EXPECT_EQ(getPinConstraintBuffer(editor), "80");
    EXPECT_NEAR(outHeatPort->user_constraint, 80.0, 1e-6);

    // Dismiss popup by clicking outside to commit.
    io.AddMousePosEvent(1200.0f, 700.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    EXPECT_NEAR(outHeatPort->user_constraint, 80.0, 1e-6);
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 80 MW");
    EXPECT_EQ(formatEditorLinkRateText(editor, *powerConn), "Current Rate: 4 MW");

    // Empty-unit rate_invariant pin popup renders cleanly without empty "()".
    drawEditorPinPopupFrame(editor, outSignalId, true);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorPinPopupFrame(editor, outSignalId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorPinPopupFrame(editor, outSignalId, false);

    // 3. Split-sign row label helper: defaults + custom verbs.
    const auto* powerMetric = graph->getGameData().findMetric("power");
    const auto* pollMetric = graph->getGameData().findMetric("pollution");
    ASSERT_NE(powerMetric, nullptr);
    ASSERT_NE(pollMetric, nullptr);
    EXPECT_EQ(FactoryNodeEditor::formatSplitSignRowLabel(powerMetric->positive_label, "Consumed", "+"),
              "Consumed (+)");
    EXPECT_EQ(FactoryNodeEditor::formatSplitSignRowLabel(powerMetric->negative_label, "Generated", "-"),
              "Generated (-)");
    EXPECT_EQ(FactoryNodeEditor::formatSplitSignRowLabel(pollMetric->positive_label, "Consumed", "+"),
              "Emitted (+)");
    EXPECT_EQ(FactoryNodeEditor::formatSplitSignRowLabel(pollMetric->negative_label, "Generated", "-"),
              "Absorbed (-)");

    // 4. Option tooltip helpers for closed enum combos and slot chips (notes never leak).
    const auto* modeParam = graph->getGameData().findParameter("mode");
    const auto* slotsParam = graph->getGameData().findParameter("slots");
    const auto* modSet = graph->getGameData().findOptionSet("modules");
    ASSERT_NE(modeParam, nullptr);
    ASSERT_NE(slotsParam, nullptr);
    ASSERT_NE(modSet, nullptr);

    EXPECT_EQ(FactoryNodeEditor::buildEnumComboTooltipText(*modeParam, modSet, std::string("prod-3")),
              "Select operating mode\n\nProductivity 3\n+10% Productivity\n-15% Speed\n+80% Energy");
    EXPECT_EQ(FactoryNodeEditor::buildEnumComboTooltipText(*modeParam, modSet, std::string("no-tip")),
              "Select operating mode");
    EXPECT_EQ(FactoryNodeEditor::buildEnumComboTooltipText(*modeParam, modSet, std::nullopt),
              "Select operating mode");

    gamedata::ParameterDef noParamTipMode = *modeParam;
    noParamTipMode.tooltip.clear();
    EXPECT_EQ(FactoryNodeEditor::buildEnumComboTooltipText(noParamTipMode, modSet, std::string("prod-3")),
              "Productivity 3\n+10% Productivity\n-15% Speed\n+80% Energy");
    EXPECT_EQ(FactoryNodeEditor::buildEnumComboTooltipText(noParamTipMode, modSet, std::string("no-tip")),
              "");

    EXPECT_EQ(FactoryNodeEditor::buildSlotChipTooltipText(*slotsParam, modSet, std::string("prod-3")),
              "Productivity 3\n+10% Productivity\n-15% Speed\n+80% Energy");
    EXPECT_EQ(FactoryNodeEditor::buildSlotChipTooltipText(*slotsParam, modSet, std::string("no-tip")),
              "Installed module slots");
    EXPECT_EQ(FactoryNodeEditor::buildSlotChipTooltipText(*slotsParam, modSet, std::nullopt),
              "Installed module slots");

    // 5. Render full UI frame with node selected (side panel Totals + Node Properties + body slot row).
    renderEditorFrame(editor);
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(reactorId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    // Open enum dropdown and slot picker popup to exercise dropdown tooltip paths cleanly.
    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(inspectorPanel, nullptr);
    const ImGuiID nodePropsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
    const ImGuiID modeComboId = ImHashStr("##val", 0, ImHashStr("mode", 0, nodePropsRoot));
    ImGui::ActivateItemByID(modeComboId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow("##Combo"), nullptr);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);

    const int slotIdx0 = 0;
    const ImGuiID slot0Scope = ImHashData(&slotIdx0, sizeof(slotIdx0), ImHashStr("slots", 0, nodePropsRoot));
    const ImGuiID slot0BtnId = ImHashStr("[Productivity 3]##slot", 0, slot0Scope);
    ImGui::ActivateItemByID(slot0BtnId);
    renderEditorFrame(editor);
    ASSERT_NE(findOpenPopupWindow(), nullptr);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_DisplayPrecisionAndSiAutoScaling) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "si_precision_ui_test", "name": "SI & Precision UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resource_kinds": {
        "item": { "label": "Item", "display_unit": "",   "display_scale": 1 },
        "heat": { "label": "Heat", "display_unit": "MW", "display_scale": 1, "rate_invariant": true }
      },
      "resources": [
        { "id": "part", "name": "Rocket Part", "kind": "item" },
        { "id": "heat", "name": "Heat",        "kind": "heat" }
      ],
      "metrics": {
        "power": {
          "label": "Power",
          "unit": "MW",
          "format": "%.2f",
          "display": ["tooltip", "totals"],
          "aggregate": "sum",
          "split_sign": true
        },
        "energy_rate": {
          "label": "Fuel Energy",
          "unit": "MJ",
          "format": "%.2f",
          "is_rate": true,
          "display": ["tooltip", "totals"],
          "aggregate": "sum"
        },
        "pollution": {
          "label": "Pollution",
          "unit": "/m",
          "format": "%.2f",
          "display": ["tooltip", "totals"],
          "aggregate": "sum"
        },
        "modules": {
          "label": "Modules",
          "unit": "",
          "format": "%.0f",
          "display": ["tooltip", "totals"],
          "aggregate": "sum"
        }
      },
      "profiles": {
        "silo_prof": {
          "metrics": {
            "power":       { "per_machine": "0.15" },
            "energy_rate": { "per_machine": "0.025" },
            "pollution":   { "per_machine": "1.0" },
            "modules":     { "value": "ceil(max(0, node.machines - 1e-6)) * 2" }
          }
        }
      },
      "machines": [
        { "id": "silo",    "name": "Rocket Silo",     "profile": "silo_prof", "categories": ["launch"] },
        { "id": "reactor", "name": "Nuclear Reactor", "categories": ["react"] },
        { "id": "sink",    "name": "Heat Sink",       "categories": ["sink"] }
      ],
      "recipes": [
        {
          "id": "make_part",
          "name": "Make Part",
          "category": "launch",
          "time": 1.0,
          "in": [],
          "out": [["part", 1.0]]
        },
        {
          "id": "make_heat",
          "name": "Make Heat",
          "category": "react",
          "time": 1.0,
          "in": [],
          "out": [["heat", 40.0]]
        },
        {
          "id": "use_heat",
          "name": "Use Heat",
          "category": "sink",
          "time": 1.0,
          "in": [["heat", 40.0]],
          "out": []
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "si_precision.fpp", "SIPrecision");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t siloId = graph->addNode("Silo", "make_part");
    const uint64_t reactorId = graph->addNode("Reactor", "make_heat");
    const uint64_t sinkId = graph->addNode("Sink", "use_heat");
    ASSERT_NE(graph->getNode(siloId), nullptr);
    ASSERT_NE(graph->getNode(reactorId), nullptr);
    ASSERT_NE(graph->getNode(sinkId), nullptr);

    const uint64_t outPartId = graph->getNode(siloId)->output_ports.front();
    const uint64_t outHeatId = graph->getNode(reactorId)->output_ports.front();
    const uint64_t inHeatId = graph->getNode(sinkId)->input_ports.front();
    const uint64_t heatConnId = graph->addConnection(outHeatId, inHeatId);

    // 1. Active tiny machine (< 0.01): target 1/240 part/s -> ~0.004167 machines on silo.
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outPartId, -1.0, 1.0 / 240.0, ConstraintMode::AUTO, ConstraintMode::TARGET));
    // Also set an initial tiny heat target of 0.16667 MW (= 166.67 kW) on reactor.
    executeEditorCommand(editor, std::make_unique<SetPortConstraintCommand>(
        outHeatId, -1.0, 40.0 / 240.0, ConstraintMode::AUTO, ConstraintMode::TARGET));

    const Node* siloNode = graph->getNode(siloId);
    const Port* outPartPort = graph->getPort(outPartId);
    const Port* outHeatPort = graph->getPort(outHeatId);
    const Connection* heatConn = graph->getConnection(heatConnId);
    const Resource* heatRes = graph->getGameData().findResource("heat");
    ASSERT_NE(siloNode, nullptr);
    ASSERT_NE(outPartPort, nullptr);
    ASSERT_NE(outHeatPort, nullptr);
    ASSERT_NE(heatConn, nullptr);
    ASSERT_NE(heatRes, nullptr);

    // Auto precision shows 0.0042 machines (never 0.00!), 0.0042 pin rate, 166.67 kW heat pin & link!
    EXPECT_EQ(graph->getDisplayPrecision(), numfmt::DisplayPrecision::Auto);
    EXPECT_EQ(formatEditorPinRateText(editor, *outPartPort), "0.0042 [T]");
    EXPECT_EQ(formatEditorPinRateText(editor, *outHeatPort), "166.67 kW [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 166.67 kW");

    const std::string autoNodeTip = buildEditorNodeTooltipText(editor, *siloNode);
    EXPECT_NE(autoNodeTip.find("Machines: 0.0042"), std::string::npos) << autoNodeTip;
    EXPECT_NE(autoNodeTip.find("Power: 625 W"), std::string::npos) << autoNodeTip;
    EXPECT_NE(autoNodeTip.find("Pollution: 0.0042/m"), std::string::npos) << autoNodeTip;
    EXPECT_NE(autoNodeTip.find("Modules: 2"), std::string::npos) << autoNodeTip;

    // 2. Metric formatting helper across SI power, SI energy rate, plain float, and integer metrics
    const auto* powerDef = graph->getGameData().findMetric("power");
    const auto* energyDef = graph->getGameData().findMetric("energy_rate");
    const auto* pollDef = graph->getGameData().findMetric("pollution");
    const auto* modsDef = graph->getGameData().findMetric("modules");
    ASSERT_NE(powerDef, nullptr);
    ASSERT_NE(energyDef, nullptr);
    ASSERT_NE(pollDef, nullptr);
    ASSERT_NE(modsDef, nullptr);

    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*powerDef, 0.0, *graph), "0 MW");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*powerDef, 0.0005, *graph), "500 W");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*powerDef, 0.15, *graph), "150 kW");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*powerDef, -4500.0, *graph), "-4.5 GW");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*energyDef, 0.025, *graph), "25 kJ/s");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*modsDef, 2.0, *graph), "2");

    // Switching RateUnit to /min converts is_rate SI energy metric: 0.025 MJ/s -> 1.5 MJ/min
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerSecond, gamedata::RateUnit::PerMinute));
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*energyDef, 0.025, *graph), "1.5 MJ/min");
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerMinute, gamedata::RateUnit::PerSecond));

    // Fixed precision modes: Fixed3 expands small numbers while keeping "%.0f" integer metric intact
    executeEditorCommand(editor, std::make_unique<SetDisplayPrecisionCommand>(
        numfmt::DisplayPrecision::Auto, numfmt::DisplayPrecision::Fixed3));
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*powerDef, 0.15, *graph), "150.000 kW");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*pollDef, 0.0041666, *graph), "0.004/m");
    EXPECT_EQ(FactoryNodeEditor::formatMetricValue(*modsDef, 2.0, *graph), "2");
    const std::string fixed3NodeTip = buildEditorNodeTooltipText(editor, *siloNode);
    EXPECT_NE(fixed3NodeTip.find("Machines: 0.004"), std::string::npos) << fixed3NodeTip;

    // Return to Auto via undo
    editor.undo();
    EXPECT_EQ(graph->getDisplayPrecision(), numfmt::DisplayPrecision::Auto);

    // 3. Pin Context Menu SI suffix parsing on heat TARGET pin: type "500 kW" (0.5 MW) then "1.2 GW" (1200 MW)
    drawEditorPinPopupFrame(editor, outHeatId, true);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    ImGuiIO& io = ImGui::GetIO();
    io.AddInputCharactersUTF8("500 kW");
    drawEditorPinPopupFrame(editor, outHeatId, false);
    EXPECT_NEAR(outHeatPort->user_constraint, 0.5, 1e-9);
    EXPECT_EQ(formatEditorPinRateText(editor, *outHeatPort), "500 kW [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 500 kW");
    EXPECT_NE(buildEditorPinTooltipText(editor, *outHeatPort, *heatRes, false)
                  .find("target: 500 kW (100.0%)"),
              std::string::npos);

    // Dismiss to commit "500 kW", then re-open and type "1.2 GW" -> 1200 MW
    io.AddMousePosEvent(1200.0f, 700.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    EXPECT_NEAR(outHeatPort->user_constraint, 0.5, 1e-9);

    drawEditorPinPopupFrame(editor, outHeatId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "500 kW");
    drawEditorPinPopupFrame(editor, outHeatId, false);
    io.AddInputCharactersUTF8("1.2 GW");
    drawEditorPinPopupFrame(editor, outHeatId, false);
    EXPECT_NEAR(outHeatPort->user_constraint, 1200.0, 1e-6);
    EXPECT_EQ(formatEditorPinRateText(editor, *outHeatPort), "1.2 GW [T]");
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 1.2 GW");

    io.AddMousePosEvent(1200.0f, 700.0f);
    io.AddMouseButtonEvent(0, true);
    drawEditorPinPopupFrame(editor, outHeatId, false);
    io.AddMouseButtonEvent(0, false);
    drawEditorPinPopupFrame(editor, outHeatId, false);

    // 4. Switch precision via undoable SetDisplayPrecisionCommand (Auto -> Fixed0), then undo/redo
    executeEditorCommand(editor, std::make_unique<SetDisplayPrecisionCommand>(
        numfmt::DisplayPrecision::Auto, numfmt::DisplayPrecision::Fixed0));
    renderEditorFrame(editor);
    EXPECT_EQ(graph->getDisplayPrecision(), numfmt::DisplayPrecision::Fixed0);
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 1 GW");

    editor.undo();
    EXPECT_EQ(graph->getDisplayPrecision(), numfmt::DisplayPrecision::Auto);
    EXPECT_EQ(formatEditorLinkRateText(editor, *heatConn), "Current Rate: 1.2 GW");
    editor.redo();
    EXPECT_EQ(graph->getDisplayPrecision(), numfmt::DisplayPrecision::Fixed0);
}


TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_RecipePicker_KeyboardNavSelectedMachineAndVisibleRowMeta) {
    // Build a 300-recipe GTNH-like package with multiple compatible multiblocks and row_meta to verify:
    // 1. Visible-row-only row_meta evaluations <= drawn rows (never all 300!) and 0 on idle frame,
    // 2. With ImGuiConfigFlags_NavEnableKeyboard enabled (as in main.cpp), Down/Up/Enter move & confirm
    //    recipe selection cleanly without ImGui Nav hijacking arrows or deactivating the search input,
    // 3. Selecting a non-default machine tab (e.g. Mega Blast Furnace via Tab/Shift+Tab) places the
    //    recipe using THAT exact selected machine rather than the default machine, and Tab does not
    //    clobber existing search text,
    // 4. Filtering by explicit `m:` machine token uniquely matching a compatible machine also places
    //    with that machine, and Esc closes cleanly in one press without adding a node.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "picker_ui_test", "name": "Picker UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "attributes": { "recipe": { "eut": { "type": "number", "default": 32 } } },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "steel", "name": "Steel Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "ebf",      "name": "Electric Blast Furnace", "categories": ["blast"] },
        { "id": "mega_ebf", "name": "Mega Blast Furnace",     "categories": ["blast"] },
        { "id": "volcanus", "name": "Volcanus",               "categories": ["blast"] },
        { "id": "press",    "name": "Bending Machine",        "categories": ["press"] }
      ],
      "recipes": [
        { "id": "r0", "name": "Blast Steel", "category": "blast", "time": 2, "attrs": { "eut": 120 }, "in": [["ore", 1]],   "out": [["steel", 1]] },
        { "id": "r1", "name": "Bend Plate",  "category": "press", "time": 3, "attrs": { "eut": 32 },  "in": [["steel", 1]], "out": [["plate", 1]] }
      ],
      "recipe_picker": {
        "tabs": { "by": "machine" },
        "row_meta": [
          { "label": "EU/t", "expr": "recipe.eut", "format": "%.0f EU/t", "visible_if": "recipe.eut > 0" }
        ]
      }
    })JSON";

    gamedata::GamePackage gd;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, gd, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    // Append 298 more recipes so the list far exceeds one viewport.
    for (int i = 2; i < 300; ++i) {
        gamedata::Recipe r = gd.recipes[0];
        r.id = "r" + std::to_string(i);
        r.name = "Extra Blast " + std::to_string(i);
        gd.recipe_index[r.id] = gd.recipes.size();
        gd.recipes.push_back(std::move(r));
    }

    ImGuiIO& io = ImGui::GetIO();
    const ImGuiConfigFlags savedConfigFlags = io.ConfigFlags;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    struct RestoreNavFlags {
        ImGuiIO& ioRef;
        ImGuiConfigFlags flags;
        ~RestoreNavFlags() { ioRef.ConfigFlags = flags; }
    } restoreNav{io, savedConfigFlags};

    auto tapKey = [&](FactoryNodeEditor& ed, ImGuiKey key, bool withShift = false) {
        if (withShift) {
            io.AddKeyEvent(ImGuiMod_Shift, true);
        }
        io.AddKeyEvent(key, true);
        drawRecipePickerPopupFrame(ed, false);
        io.AddKeyEvent(key, false);
        if (withShift) {
            io.AddKeyEvent(ImGuiMod_Shift, false);
        }
        drawRecipePickerPopupFrame(ed, false);
    };

    FactoryNodeEditor editor(gd, dirA / "picker_ui.fpp", "PickerUiTest");
    ASSERT_TRUE(editor.isLoadedSuccessfully());
    // 0 row_meta evaluations at index build time!
    EXPECT_EQ(getRecipePickerRowMetaEvals(editor), 0u);

    // 1. Open popup and verify visible-row-only row_meta invariant.
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());
    EXPECT_TRUE(getRecipePickerSearchBuffer(editor).empty());

    const size_t drawnRows = getLastRecipePickerDrawnRows(editor);
    const size_t metaEvals = getRecipePickerRowMetaEvals(editor);
    EXPECT_GT(drawnRows, 0u);
    EXPECT_LT(drawnRows, 60u);
    EXPECT_LE(metaEvals, drawnRows);

    // Idle frame over same viewport -> 0 additional row_meta evaluations!
    drawRecipePickerPopupFrame(editor, false);
    EXPECT_EQ(getRecipePickerRowMetaEvals(editor), metaEvals);

    // 2. Keyboard Down/Up/Down/Enter with NavEnableKeyboard enabled -> places r1 cleanly!
    EXPECT_EQ(getRecipePickerHighlightRow(editor), 0);
    tapKey(editor, ImGuiKey_DownArrow);
    EXPECT_EQ(getRecipePickerHighlightRow(editor), 1);
    tapKey(editor, ImGuiKey_UpArrow);
    EXPECT_EQ(getRecipePickerHighlightRow(editor), 0);
    tapKey(editor, ImGuiKey_DownArrow);
    EXPECT_EQ(getRecipePickerHighlightRow(editor), 1);
    tapKey(editor, ImGuiKey_Enter);

    EXPECT_FALSE(editor.isRecipePickerOpen());
    ASSERT_EQ(editor.getGraph()->getNodes().size(), 1u);
    EXPECT_EQ(editor.getGraph()->getNodes()[0].selected_recipe_key, "r1");
    EXPECT_EQ(editor.getGraph()->getNodes()[0].machine_key, "press");

    // 3. Re-open, type query, cycle tabs with Tab / Shift+Tab to "Mega Blast Furnace" (tab index 1),
    //    verify typing continues cleanly without clobbering text, then Enter -> spawns with mega_ebf!
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());
    EXPECT_EQ(getRecipePickerActiveTabIndex(editor), -1);

    for (char c : std::string("blast")) {
        io.AddInputCharacter(static_cast<unsigned int>(c));
    }
    drawRecipePickerPopupFrame(editor, false);
    EXPECT_EQ(getRecipePickerSearchBuffer(editor), "blast");

    tapKey(editor, ImGuiKey_Tab); // All (-1) -> ebf (0)
    EXPECT_EQ(getRecipePickerActiveTabIndex(editor), 0);
    tapKey(editor, ImGuiKey_Tab); // ebf (0) -> mega_ebf (1)
    EXPECT_EQ(getRecipePickerActiveTabIndex(editor), 1);
    tapKey(editor, ImGuiKey_Tab, /*withShift=*/true); // mega_ebf (1) -> ebf (0)
    EXPECT_EQ(getRecipePickerActiveTabIndex(editor), 0);
    tapKey(editor, ImGuiKey_Tab); // ebf (0) -> mega_ebf (1)
    EXPECT_EQ(getRecipePickerActiveTabIndex(editor), 1);

    // Appending text after Tab keeps existing text intact (no SelectAll clobber!).
    for (char c : std::string(" steel")) {
        io.AddInputCharacter(static_cast<unsigned int>(c));
    }
    drawRecipePickerPopupFrame(editor, false);
    EXPECT_EQ(getRecipePickerSearchBuffer(editor), "blast steel");

    tapKey(editor, ImGuiKey_Enter);
    EXPECT_FALSE(editor.isRecipePickerOpen());
    ASSERT_EQ(editor.getGraph()->getNodes().size(), 2u);
    EXPECT_EQ(editor.getGraph()->getNodes()[1].selected_recipe_key, "r0");
    EXPECT_EQ(editor.getGraph()->getNodes()[1].machine_key, "mega_ebf");

    // 4. Re-open on "All" tab, filter by `m:volcanus steel` -> Enter places with "volcanus"!
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());
    for (char c : std::string("m:volcanus steel")) {
        io.AddInputCharacter(static_cast<unsigned int>(c));
    }
    drawRecipePickerPopupFrame(editor, false);
    tapKey(editor, ImGuiKey_Enter);
    EXPECT_FALSE(editor.isRecipePickerOpen());
    ASSERT_EQ(editor.getGraph()->getNodes().size(), 3u);
    EXPECT_EQ(editor.getGraph()->getNodes()[2].selected_recipe_key, "r0");
    EXPECT_EQ(editor.getGraph()->getNodes()[2].machine_key, "volcanus");

    // 5. Re-open and press Esc while search box is active -> closes immediately without adding a node!
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawRecipePickerPopupFrame(editor, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawRecipePickerPopupFrame(editor, false);
    EXPECT_FALSE(editor.isRecipePickerOpen());
    EXPECT_EQ(editor.getGraph()->getNodes().size(), 3u);
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_PinDragRecipePicker_DefaultsToQuantityDescendingAndRestoresSort) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "pin_qty_pack", "name": "Pin Qty Pack" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "oil", "name": "Crude Oil" },
        { "id": "naphtha", "name": "Naphtha" },
        { "id": "plastic", "name": "Plastic" }
      ],
      "machines": [ { "id": "chem", "name": "Chemical Reactor", "categories": ["chem"] } ],
      "recipes": [
        { "id": "r_naphtha_low",  "name": "Naphtha Low",          "category": "chem", "time": 2, "in": [["oil", 500]],      "out": [["naphtha", 250]] },
        { "id": "r_naphtha_high", "name": "Distillation Naphtha", "category": "chem", "time": 4, "in": [["oil", 2000]],     "out": [["naphtha", 4000]] },
        { "id": "r_naphtha_mid",  "name": "Cracked Naphtha",      "category": "chem", "time": 3, "in": [["oil", 1000]],     "out": [["naphtha", 1200]] },
        { "id": "r_make_plastic", "name": "Make Plastic",         "category": "chem", "time": 2, "in": [["naphtha", 1000]], "out": [["plastic", 500]] }
      ]
    })JSON";

    gamedata::GamePackage gd;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, gd, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(gd, dirA / "pin_qty.fpp", "PinQtyTest");
    ASSERT_TRUE(editor.isLoadedSuccessfully());

    // Place a consumer node that needs Naphtha on its input port.
    auto* graph = editor.getGraph();
    const uint64_t consumerId = graph->addNode("Plastic Consumer", "r_make_plastic");
    ASSERT_NE(consumerId, static_cast<uint64_t>(-1));
    const Node* consumer = graph->getNode(consumerId);
    ASSERT_NE(consumer, nullptr);
    ASSERT_EQ(consumer->input_ports.size(), 1u);
    const uint64_t naphthaInPort = consumer->input_ports[0];

    // User previously chose Name ascending for normal browsing.
    setRecipePickerSort(editor, gamedata::RecipePickerSortKind::Name, false);

    // Simulate dragging from the Naphtha input pin -> opens picker with pin context.
    setSelectedPortId(editor, naphthaInPort);
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());

    // Picker must auto-select Quantity descending so highest Naphtha producer is row 0!
    EXPECT_EQ(getRecipePickerSortKind(editor), gamedata::RecipePickerSortKind::Quantity);
    EXPECT_TRUE(getRecipePickerSortDescending(editor));
    EXPECT_EQ(getRecipePickerHighlightRow(editor), 0);

    // Press Enter -> places the highest-yield recipe ("r_naphtha_high", 4000L) and connects it!
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiKey_Enter, true);
    drawRecipePickerPopupFrame(editor, false);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    drawRecipePickerPopupFrame(editor, false);

    EXPECT_FALSE(editor.isRecipePickerOpen());
    ASSERT_EQ(graph->getNodes().size(), 2u);
    EXPECT_EQ(graph->getNodes()[1].selected_recipe_key, "r_naphtha_high");
    EXPECT_EQ(graph->getConnections().size(), 1u);

    // Closing the pin-context picker restores the user's previous non-context sort (Name ascending).
    EXPECT_EQ(getRecipePickerSortKind(editor), gamedata::RecipePickerSortKind::Name);
    EXPECT_FALSE(getRecipePickerSortDescending(editor));

    // Re-opening without pin context keeps Name ascending (never stuck in Quantity).
    drawRecipePickerPopupFrame(editor, true);
    drawRecipePickerPopupFrame(editor, false);
    ASSERT_TRUE(editor.isRecipePickerOpen());
    EXPECT_EQ(getRecipePickerSortKind(editor), gamedata::RecipePickerSortKind::Name);
    EXPECT_FALSE(getRecipePickerSortDescending(editor));
}


TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_InlineMathExpressionsAndRateUnitSafety) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "ui_math_test", "name": "UI Math Test" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "iron_plate", "name": "Iron Plate" }
      ],
      "parameters": {
        "clock": {
          "label": "Clock", "type": "number", "min": "1", "max": "250", "default": 100, "unit": "%",
          "ui": { "widget": "slider", "format": "%.2f", "placement": "panel" }
        }
      },
      "profiles": {
        "prof": {
          "params": ["clock"],
          "craft_time": "recipe.time / (param.clock / 100.0)"
        }
      },
      "machines": [{ "id": "smelter", "name": "Smelter", "profile": "prof" }],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["iron_ore", 1]], "out": [["iron_plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    FactoryNodeEditor editor(pkg, dirA / "math_ui.fpp", "MathUI");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);
    ASSERT_EQ(graph->getRateUnit(), gamedata::RateUnit::PerMinute);

    const uint64_t nodeId = graph->addNode("Smelt", "smelt");
    const uint64_t outPortId = graph->getNode(nodeId)->output_ports[0];
    ImGuiIO& io = ImGui::GetIO();

    // 1. Enter math formula "144*16" in Pin Context Menu under /min + press Enter.
    drawEditorPinPopupFrame(editor, outPortId, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddInputCharactersUTF8("144*16");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    drawEditorPinPopupFrame(editor, outPortId, false);

    EXPECT_EQ(GImGui->OpenPopupStack.Size, 0);
    const Port* outPort = graph->getPort(outPortId);
    ASSERT_NE(outPort, nullptr);
    EXPECT_EQ(outPort->constraint_expr, "144*16");
    EXPECT_EQ(outPort->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(outPort->user_constraint, 2304.0 / 60.0, 1e-9);
    EXPECT_EQ(getEditorUndoStackSize(editor), 1u);

    // 2. Switch project rate unit to /s -> reopening Pin Context Menu prefills "(144*16)/60".
    executeEditorCommand(editor, std::make_unique<SetRateUnitCommand>(
        gamedata::RateUnit::PerMinute, gamedata::RateUnit::PerSecond));
    EXPECT_EQ(outPort->constraint_expr, "144*16"); // formula untouched on unit switch!

    drawEditorPinPopupFrame(editor, outPortId, true);
    EXPECT_EQ(getPinConstraintBuffer(editor), "(144*16)/60");

    // Pressing Escape keeps original formula & unit untouched without adding an undo command.
    io.AddKeyEvent(ImGuiKey_Escape, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    EXPECT_EQ(GImGui->OpenPopupStack.Size, 0);
    EXPECT_EQ(outPort->constraint_expr, "144*16");
    EXPECT_EQ(outPort->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_EQ(getEditorUndoStackSize(editor), 2u);

    // Reopening in /s and pressing Enter without editing is a no-op: keeps original formula & unit untouched
    // (same canonical rate, zero spurious /60 conversion appended, no extra undo command).
    drawEditorPinPopupFrame(editor, outPortId, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    EXPECT_EQ(GImGui->OpenPopupStack.Size, 0);
    EXPECT_EQ(outPort->constraint_expr, "144*16");
    EXPECT_EQ(outPort->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(outPort->user_constraint, 2304.0 / 60.0, 1e-9);
    EXPECT_EQ(getEditorUndoStackSize(editor), 2u);

    // Typing a character and backspacing back to the initial converted expression also stays a no-op.
    drawEditorPinPopupFrame(editor, outPortId, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_RightArrow, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_RightArrow, false);
    io.AddInputCharactersUTF8("1");
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Backspace, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    EXPECT_EQ(GImGui->OpenPopupStack.Size, 0);
    EXPECT_EQ(outPort->constraint_expr, "144*16");
    EXPECT_EQ(outPort->constraint_expr_unit, gamedata::RateUnit::PerMinute);
    EXPECT_NEAR(outPort->user_constraint, 2304.0 / 60.0, 1e-9);
    EXPECT_EQ(getEditorUndoStackSize(editor), 2u);

    // Explicitly editing the formula in /s and pressing Enter commits the edited formula in /s.
    drawEditorPinPopupFrame(editor, outPortId, true);
    drawEditorPinPopupFrame(editor, outPortId, false);
    io.AddInputCharactersUTF8("50");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    drawEditorPinPopupFrame(editor, outPortId, false);
    EXPECT_EQ(GImGui->OpenPopupStack.Size, 0);
    EXPECT_EQ(outPort->constraint_expr, "50");
    EXPECT_EQ(outPort->constraint_expr_unit, gamedata::RateUnit::PerSecond);
    EXPECT_NEAR(outPort->user_constraint, 50.0, 1e-9);
    EXPECT_EQ(getEditorUndoStackSize(editor), 3u);

    // 3. Slider parameter `clock` swapped via PreferInput accepts formula "100/4" and stores formula string.
    ax::NodeEditor::SetCurrentEditor(editor.getContext());
    ax::NodeEditor::SelectNode(IdUtils::toNodeId(nodeId));
    ax::NodeEditor::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ImGuiWindow* inspectorPanel = findEditorWindowContaining("###panel_inspector");
    ASSERT_NE(inspectorPanel, nullptr);
    const ImGuiID panelParamsRoot = ImHashStr("##props_node", 0, inspectorPanel->ID);
    const ImGuiID clockValId = ImHashStr("##val", 0, ImHashStr("clock", 0, panelParamsRoot));

    ImGui::GetCurrentContext()->NavNextActivateId = clockValId;
    ImGui::GetCurrentContext()->NavNextActivateFlags = ImGuiActivateFlags_PreferInput;
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("100/4");
    io.AddKeyEvent(ImGuiKey_Enter, true);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    EXPECT_EQ(graph->getNodeParamExpr(nodeId, "clock"), std::optional<std::string>("100/4"));
    ASSERT_TRUE(graph->getNodeParam(nodeId, "clock").has_value());
    EXPECT_NEAR(graph->getNodeParam(nodeId, "clock")->asNumber(), 25.0, 1e-9);
}

