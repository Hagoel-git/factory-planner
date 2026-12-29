#include "ApplicationTestFixture.h"
#include "services/SessionManager.h"

namespace {

gamedata::GamePackage makeGeneratorUiTestPackage() {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gen_ui_test", "name": "Generator UI Test" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "attributes": {
        "machine": {
          "base_power": { "type": "number", "default": 10.0 }
        },
        "recipe": {
          "alternate": { "type": "bool", "default": false }
        }
      },
      "option_sets": {
        "tier": {
          "options": [
            { "key": "lv", "label": "LV", "badge_color": "#AAAAAA" },
            { "key": "hv", "label": "HV", "badge_color": "#FFD700" }
          ]
        }
      },
      "parameters": {
        "clock": {
          "label": "Clock",
          "type": "number",
          "default": 100.0,
          "min": 10.0,
          "max": 250.0,
          "unit": "%"
        },
        "voltage": {
          "label": "Voltage",
          "type": "enum",
          "option_set": "tier",
          "default": "lv"
        }
      },
      "metrics": {
        "power": {
          "label": "Power",
          "unit": "W",
          "display": ["tooltip", "totals"],
          "aggregate": "sum"
        }
      },
      "profiles": {
        "powered": {
          "params": ["clock", "voltage"],
          "craft_time": "recipe.time / (param.clock / 100.0)",
          "metrics": {
            "power": {
              "per_machine": "machine.base_power * (param.clock / 100.0)"
            }
          }
        }
      },
      "resources": [
        { "id": "iron_ore", "name": "Iron Ore" },
        { "id": "coal", "name": "Coal" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" },
        { "id": "slag", "name": "Slag" }
      ],
      "machines": [
        { "id": "smelter_eco", "name": "Eco Smelter", "profile": "powered", "attrs": { "base_power": 10.0 } },
        { "id": "smelter_fast", "name": "Fast Smelter", "profile": "powered", "attrs": { "base_power": 50.0 } },
        { "id": "press", "name": "Plate Press", "profile": "powered", "attrs": { "base_power": 20.0 } },
        { "id": "void_bin", "name": "Void Bin" }
      ],
      "recipes": [
        {
          "id": "smelt_basic",
          "name": "Smelt Iron",
          "time": 2.0,
          "machines": ["smelter_eco", "smelter_fast"],
          "in": [["iron_ore", 2.0]],
          "out": [["ingot", 2.0]]
        },
        {
          "id": "smelt_alt_coal",
          "name": "Blast Smelt Iron",
          "time": 1.0,
          "machines": ["smelter_eco", "smelter_fast"],
          "attrs": { "alternate": true },
          "in": [["iron_ore", 1.0], ["coal", 1.0]],
          "out": [["ingot", 2.0], ["slag", 1.0]]
        },
        {
          "id": "press_plate",
          "name": "Press Plate",
          "time": 1.0,
          "machines": ["press"],
          "in": [["ingot", 2.0]],
          "out": [["plate", 1.0]]
        },
        {
          "id": "void_slag",
          "name": "Void Slag",
          "time": 1.0,
          "machines": ["void_bin"],
          "in": [["slag", 5.0]],
          "out": []
        }
      ],
      "recipe_picker": {
        "filters": [
          {
            "id": "alternate_only",
            "label": "Alternate",
            "type": "tristate",
            "match": "recipe.alternate"
          }
        ]
      }
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    const bool ok = gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report);
    EXPECT_TRUE(ok) << (report.errors.empty() ? "" : report.errors.front().formatted);
    return pkg;
}

void addPlateTarget(FactoryNodeEditor& editor, double perMinute = 60.0) {
    GeneratorTargetSpec t;
    t.resource_id = "plate";
    t.rate_unit = gamedata::RateUnit::PerMinute;
    t.rate_expr = expr::formatNumberAsFormula(perMinute);
    t.canonical_rate_per_s = perMinute / 60.0;
    editor.generatorRequest().targets.push_back(std::move(t));
}

} // namespace

TEST_F(ApplicationLifecycleTest, GeneratorPanel_OpenCloseSessionPersistenceAndResetLayout) {
    // Ensure a clean default session before instantiating Application
    const SessionState savedPrevSession = SessionManager::instance().getSessionState();
    {
        SessionState cleanSession;
        SessionManager::instance().setSessionState(cleanSession);
        SessionManager::instance().save();
    }

    Application app;
    const auto pkg = makeGeneratorUiTestPackage();
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_panel_sess.fpp", "GenPanelSess");
    addEditorDirectly(app, std::move(ed));

    // Default closed on fresh layout
    EXPECT_FALSE(app.isGeneratorOpen());

    auto runFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };
    runFrame();
    EXPECT_EQ(findEditorWindowContaining("panel_generator"), nullptr);

    // Open via Application API (mirrors View > Generator)
    app.setGeneratorOpen(true);
    EXPECT_TRUE(app.isGeneratorOpen());
    runFrame();
    runFrame();
    EXPECT_NE(findEditorWindowContaining("panel_generator"), nullptr);

    // Reset Window Layout restores default closed state
    app.resetWindowLayout();
    EXPECT_FALSE(app.isGeneratorOpen());

    // SessionManager round-trip persists showGenerator
    SessionState testSession;
    testSession.showGenerator = true;
    SessionManager::instance().setSessionState(testSession);
    SessionManager::instance().save();

    SessionState cleared;
    cleared.showGenerator = false;
    SessionManager::instance().setSessionState(cleared);
    SessionManager::instance().load();
    EXPECT_TRUE(SessionManager::instance().getSessionState().showGenerator);

    // Restore clean session state
    SessionManager::instance().setSessionState(savedPrevSession);
    SessionManager::instance().save();
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_IndependentPerTabStateAcrossProjects) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();

    auto edA = std::make_unique<FactoryNodeEditor>(pkg, dirA / "tab_a.fpp", "TabA");
    auto edB = std::make_unique<FactoryNodeEditor>(pkg, dirB / "tab_b.fpp", "TabB");
    FactoryNodeEditor* ptrA = edA.get();
    FactoryNodeEditor* ptrB = edB.get();
    addEditorDirectly(app, std::move(edA));
    addEditorDirectly(app, std::move(edB));

    // Configure Tab A: target 60/min plate, MinimizeRawInputs, Wrap=ON
    addPlateTarget(*ptrA, 60.0);
    ptrA->setGeneratorWrapAsSubgraph(true);
    ptrA->generatorRequest().objective = GeneratorObjectiveKind::MinimizeRawInputs;
    ptrA->triggerGeneratorRegenerate(/*synchronous=*/true);

    // Configure Tab B: target 120/min plate, MinimizeMachines, Wrap=OFF, blacklist smelt_basic
    addPlateTarget(*ptrB, 120.0);
    ptrB->setGeneratorWrapAsSubgraph(false);
    ptrB->generatorRequest().objective = GeneratorObjectiveKind::MinimizeMachines;
    ptrB->setGeneratorAsyncEnabled(false);
    ASSERT_TRUE(ptrB->blacklistFromGenerator(GeneratorBlacklistKind::Recipe, "smelt_basic", "Smelt Iron"));

    app.setGeneratorOpen(true);

    // Switch between tabs and render full frames
    setActiveEditorIndex(app, 0);
    ImGui::NewFrame();
    app.draw();
    ImGui::Render();

    setActiveEditorIndex(app, 1);
    ImGui::NewFrame();
    app.draw();
    ImGui::Render();

    // Assert zero cross-tab state bleed
    ASSERT_NE(ptrA->generatorLastResult(), nullptr);
    ASSERT_NE(ptrB->generatorLastResult(), nullptr);
    EXPECT_EQ(ptrA->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_EQ(ptrB->generatorLastResult()->status, GeneratorStatus::Success);

    EXPECT_TRUE(ptrA->isGeneratorWrapAsSubgraph());
    EXPECT_FALSE(ptrB->isGeneratorWrapAsSubgraph());
    EXPECT_TRUE(ptrA->generatorRequest().blacklist.empty());
    EXPECT_EQ(ptrB->generatorRequest().blacklist.size(), 1u);
    EXPECT_DOUBLE_EQ(ptrA->generatorRequest().targets[0].canonical_rate_per_s, 1.0);
    EXPECT_DOUBLE_EQ(ptrB->generatorRequest().targets[0].canonical_rate_per_s, 2.0);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_AsyncGenerateBlacklistUndoBannerRestoreAndRender) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();

    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_workflow.fpp", "GenWorkflow");
    FactoryNodeEditor* edPtr = ed.get();
    addEditorDirectly(app, std::move(ed));

    // 1. Add target and generate asynchronously (explicit MinimizeRawInputs to test Stage 2 byproduct tie-break)
    EXPECT_EQ(edPtr->generatorRequest().objective, GeneratorObjectiveKind::Balanced);
    edPtr->generatorRequest().objective = GeneratorObjectiveKind::MinimizeRawInputs;
    edPtr->setGeneratorAsyncEnabled(true);
    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/false);
    edPtr->waitForGenerator();

    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_TRUE(edPtr->generatorLastResult()->wysiwyg_verified);
    ASSERT_NE(edPtr->generatorLastResult()->preview_graph, nullptr);

    // Main canvas must remain completely untouched prior to placement!
    EXPECT_TRUE(edPtr->getGraph()->getNodes().empty());

    // Find which smelt recipe was selected initially (with auto_raw_inputs + MinimizeRawInputs:
    // smelt_alt_coal uses 1 iron_ore + 1 coal for 2 ingots = 2 raw inputs/2 ingots;
    // smelt_basic uses 2 iron_ore for 2 ingots = 2 raw inputs/2 ingots, but smelt_alt_coal has slag byproduct
    // so Stage 2 byproduct cleanup picks smelt_basic!)
    auto hasActiveRecipe = [&](std::string_view rid) {
        const auto* r = edPtr->generatorLastResult();
        if (!r) return false;
        for (const auto& ar : r->active_recipes) {
            if (ar.recipe_id == rid) return true;
        }
        return false;
    };
    EXPECT_TRUE(hasActiveRecipe("smelt_basic"));
    EXPECT_FALSE(hasActiveRecipe("smelt_alt_coal"));

    // Render panel frames across all 3 LinkStyles to exercise preview ImDrawList paths
    app.setGeneratorOpen(true);
    const AppSettings savedSettings = SettingsManager::instance().getSettings();
    for (LinkStyle style : {LinkStyle::Bezier, LinkStyle::Straight, LinkStyle::RightAngle}) {
        AppSettings s = savedSettings;
        s.linkStyle = style;
        SettingsManager::instance().setSettings(s);
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    }
    SettingsManager::instance().setSettings(savedSettings);

    // 2. Blacklist smelt_basic -> Undo banner appears, auto-regenerates using smelt_alt_coal
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Recipe, "smelt_basic", "Smelt Iron"));
    EXPECT_TRUE(edPtr->isGeneratorUndoBannerVisible());
    edPtr->waitForGenerator();
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_TRUE(hasActiveRecipe("smelt_alt_coal"));
    EXPECT_FALSE(hasActiveRecipe("smelt_basic"));

    // 3. Blacklist a second entry (smelter_eco machine) -> reverse-chronological order puts it first
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "smelter_eco", "Eco Smelter"));
    edPtr->waitForGenerator();
    const auto ordered = orderedBlacklistNewestFirst(edPtr->generatorRequest());
    ASSERT_EQ(ordered.size(), 2u);
    EXPECT_EQ(ordered[0].kind, GeneratorBlacklistKind::Machine);
    EXPECT_EQ(ordered[0].id, "smelter_eco");
    EXPECT_EQ(ordered[1].kind, GeneratorBlacklistKind::Recipe);
    EXPECT_EQ(ordered[1].id, "smelt_basic");

    // 4. Undo banner restores the banner's entry (smelter_eco) and hides banner
    EXPECT_TRUE(edPtr->clickGeneratorUndoBanner());
    EXPECT_FALSE(edPtr->isGeneratorUndoBannerVisible());
    edPtr->waitForGenerator();
    EXPECT_EQ(edPtr->generatorRequest().blacklist.size(), 1u);
    EXPECT_EQ(edPtr->generatorRequest().blacklist[0].id, "smelt_basic");

    // 5. Undo Last restores smelt_basic and recovers original optimum
    EXPECT_TRUE(edPtr->undoLastGeneratorBlacklist());
    edPtr->waitForGenerator();
    EXPECT_TRUE(edPtr->generatorRequest().blacklist.empty());
    EXPECT_TRUE(hasActiveRecipe("smelt_basic"));

    // 6. Clear All clears multiple entries including 0-disabled input
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, "coal", "Coal"));
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Recipe, "smelt_basic", "Smelt Iron"));
    edPtr->waitForGenerator();
    EXPECT_EQ(edPtr->generatorRequest().blacklist.size(), 2u);
    edPtr->clearGeneratorBlacklist();
    edPtr->waitForGenerator();
    EXPECT_TRUE(edPtr->generatorRequest().blacklist.empty());
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_InfeasibilityOneClickFixesRecoverFeasiblePlan) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();

    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_infeas.fpp", "GenInfeas");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    addPlateTarget(*edPtr, 60.0);

    // Tier 1: blacklist the only recipe producing plate
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Recipe, "press_plate", "Press Plate"));
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Infeasible);
    EXPECT_EQ(edPtr->generatorLastResult()->infeasibility.tier, 1);

    // Render infeasibility panel cleanly
    app.setGeneratorOpen(true);
    ImGui::NewFrame();
    app.draw();
    ImGui::Render();

    // Find ReenableRecipe fix and apply it
    std::optional<GeneratorFixAction> reenableFix;
    for (const auto& d : edPtr->generatorLastResult()->infeasibility.diagnostics) {
        for (const auto& f : d.fixes) {
            if (f.kind == GeneratorFixKind::ReenableRecipe && f.target_id == "press_plate") {
                reenableFix = f;
                break;
            }
        }
    }
    ASSERT_TRUE(reenableFix.has_value());
    ASSERT_TRUE(edPtr->applyGeneratorFix(*reenableFix));
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);

    // Tier 2: cap iron_ore below required 120/min (e.g. cap at 30/min, disable coal)
    GeneratorInputSpec oreCap;
    oreCap.resource_id = "iron_ore";
    oreCap.enabled = true;
    oreCap.unlimited = false;
    oreCap.limit_unit = gamedata::RateUnit::PerMinute;
    oreCap.limit_expr = "30";
    oreCap.canonical_limit_per_s = 0.5;
    edPtr->generatorRequest().inputs.push_back(oreCap);
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, "coal", "Coal"));

    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Infeasible);
    EXPECT_EQ(edPtr->generatorLastResult()->infeasibility.tier, 2);

    ImGui::NewFrame();
    app.draw();
    ImGui::Render();

    std::optional<GeneratorFixAction> raiseFix;
    for (const auto& d : edPtr->generatorLastResult()->infeasibility.diagnostics) {
        for (const auto& f : d.fixes) {
            if (f.kind == GeneratorFixKind::RaiseInputLimit && f.target_id == "iron_ore") {
                raiseFix = f;
                break;
            }
        }
    }
    ASSERT_TRUE(raiseFix.has_value());
    ASSERT_TRUE(edPtr->applyGeneratorFix(*raiseFix));
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    EXPECT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_PlacementWrapAsSubgraphFlatAndUndoRedoSymmetry) {
    const auto pkg = makeGeneratorUiTestPackage();
    FactoryNodeEditor editor(pkg, dirA / "gen_place.fpp", "GenPlace");
    editor.setGeneratorAsyncEnabled(false);

    addPlateTarget(editor, 60.0);
    editor.triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(editor.generatorLastResult(), nullptr);
    ASSERT_EQ(editor.generatorLastResult()->status, GeneratorStatus::Success);
    const size_t previewNodes = editor.generatorLastResult()->preview_graph->getNodes().size();
    ASSERT_GT(previewNodes, 0u);

    FactoryGraph* g = editor.getGraph();
    ASSERT_NE(g, nullptr);

    // 1. Place with Wrap as Subgraph = ON
    editor.setGeneratorWrapAsSubgraph(true);
    ASSERT_TRUE(editor.placeGeneratedPreview());
    EXPECT_EQ(g->getSubgraphs().size(), 1u);
    EXPECT_EQ(g->getNodes().size(), previewNodes);
    const uint64_t createdSgId = g->getSubgraphs()[0].id;
    EXPECT_EQ(editor.getSelectedSubgraphIds().size(), 1u);
    EXPECT_EQ(editor.getSelectedSubgraphIds()[0], createdSgId);

    // Subgraph Card exposes derived proxy pins (iron_ore input, plate output)
    const SubgraphCanvasView view = editor.getCachedCanvasView();
    ASSERT_EQ(view.subgraph_cards.size(), 1u);
    EXPECT_FALSE(view.subgraph_cards[0].input_pins.empty());
    EXPECT_FALSE(view.subgraph_cards[0].output_pins.empty());

    // Single Undo completely removes the wrapped subgraph & all inner nodes
    ASSERT_TRUE(editor.canUndo());
    editor.undo();
    EXPECT_TRUE(g->getSubgraphs().empty());
    EXPECT_TRUE(g->getNodes().empty());

    // Single Redo restores exact subgraph & nodes
    ASSERT_TRUE(editor.canRedo());
    editor.redo();
    ASSERT_EQ(g->getSubgraphs().size(), 1u);
    EXPECT_EQ(g->getSubgraphs()[0].id, createdSgId);
    EXPECT_EQ(g->getNodes().size(), previewNodes);

    // 2. Place with Wrap as Subgraph = OFF (flat placement beside existing Subgraph Card)
    editor.setGeneratorWrapAsSubgraph(false);
    ASSERT_TRUE(editor.placeGeneratedPreview());
    EXPECT_EQ(g->getSubgraphs().size(), 1u);
    EXPECT_EQ(g->getNodes().size(), previewNodes * 2);
    EXPECT_EQ(editor.getSelectedNodeIds().size(), previewNodes);

    // Single Undo removes only the flat placement, leaving wrapped subgraph intact
    editor.undo();
    EXPECT_EQ(g->getSubgraphs().size(), 1u);
    EXPECT_EQ(g->getNodes().size(), previewNodes);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_StampWithCursorEscCancelClickAndShiftMultiStamp) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();

    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_stamp.fpp", "GenStamp");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    const size_t previewNodeCount = edPtr->generatorLastResult()->preview_graph->getNodes().size();

    auto runFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // Warm up canvas window bounds
    runFrame();
    runFrame();

    // 1. Enter Stamp mode (Wrap as Subgraph = ON) and verify Escape cancels cleanly with 0 mutation
    ASSERT_TRUE(edPtr->startGeneratorStamp(/*wrapAsSubgraph=*/true));
    EXPECT_TRUE(edPtr->isGeneratorStampActive());

    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(600.0f, 400.0f);
    runFrame();
    EXPECT_TRUE(edPtr->isGeneratorStampActive());

    io.AddKeyEvent(ImGuiKey_Escape, true);
    runFrame();
    io.AddKeyEvent(ImGuiKey_Escape, false);
    runFrame();

    EXPECT_FALSE(edPtr->isGeneratorStampActive());
    EXPECT_TRUE(edPtr->getGraph()->getNodes().empty());
    EXPECT_TRUE(edPtr->getGraph()->getSubgraphs().empty());

    // 2. Enter Stamp mode (Flat) -> Shift+Click stamps copy #1 and stays active -> plain Click stamps copy #2 and exits!
    ASSERT_TRUE(edPtr->startGeneratorStamp(/*wrapAsSubgraph=*/false));
    EXPECT_TRUE(edPtr->isGeneratorStampActive());

    // Move mouse over central canvas area
    io.AddMousePosEvent(550.0f, 360.0f);
    runFrame();

    // Shift + Left Click -> stamps first copy and remains in stamp mode
    io.AddKeyEvent(ImGuiMod_Shift, true);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    runFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    runFrame();

    EXPECT_EQ(edPtr->getGraph()->getNodes().size(), previewNodeCount);
    EXPECT_TRUE(edPtr->isGeneratorStampActive());

    // Plain Left Click at another position -> stamps second copy and exits stamp mode
    io.AddMousePosEvent(750.0f, 460.0f);
    runFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    runFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    runFrame();

    EXPECT_EQ(edPtr->getGraph()->getNodes().size(), previewNodeCount * 2);
    EXPECT_FALSE(edPtr->isGeneratorStampActive());

    // Two undos revert both stamps cleanly
    edPtr->undo();
    EXPECT_EQ(edPtr->getGraph()->getNodes().size(), previewNodeCount);
    edPtr->undo();
    EXPECT_TRUE(edPtr->getGraph()->getNodes().empty());
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_RapidAsyncRegenerateAndSafeDestruction) {
    const auto pkg = makeGeneratorUiTestPackage();
    {
        FactoryNodeEditor editor(pkg, dirA / "gen_async_cancel.fpp", "GenAsyncCancel");
        editor.setGeneratorAsyncEnabled(true);
        addPlateTarget(editor, 60.0);
        for (int i = 0; i < 6; ++i) {
            editor.generatorRequest().targets[0].canonical_rate_per_s = 1.0 + i * 0.5;
            editor.triggerGeneratorRegenerate(/*synchronous=*/false);
        }
        // Destroy immediately without waiting — destructor must cancel & join cleanly with zero crash/hang
    }

    // Now test rapid regenerations followed by waitForGenerator() -> final rate wins
    FactoryNodeEditor editor2(pkg, dirA / "gen_async_final.fpp", "GenAsyncFinal");
    editor2.setGeneratorAsyncEnabled(true);
    addPlateTarget(editor2, 60.0);
    for (int i = 1; i <= 5; ++i) {
        editor2.generatorRequest().targets[0].rate_expr = std::to_string(i * 60);
        editor2.generatorRequest().targets[0].canonical_rate_per_s = static_cast<double>(i);
        editor2.triggerGeneratorRegenerate(/*synchronous=*/false);
    }
    editor2.waitForGenerator();
    ASSERT_NE(editor2.generatorLastResult(), nullptr);
    EXPECT_EQ(editor2.generatorLastResult()->status, GeneratorStatus::Success);
    ASSERT_EQ(editor2.generatorLastResult()->produced_targets.size(), 1u);
    EXPECT_NEAR(editor2.generatorLastResult()->produced_targets[0].rate_per_s, 5.0, 1e-5);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_NestedSubgraphPlacementScopeSwitchCancelsStampAndRightClickCancel) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();

    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_nested.fpp", "GenNested");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    const size_t previewNodeCount = edPtr->generatorLastResult()->preview_graph->getNodes().size();

    auto runFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };
    runFrame();
    runFrame();

    // 1. Clean Right-Click on canvas cancels Stamp mode
    ASSERT_TRUE(edPtr->startGeneratorStamp(/*wrapAsSubgraph=*/true));
    EXPECT_TRUE(edPtr->isGeneratorStampActive());
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(560.0f, 380.0f);
    runFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, true);
    runFrame();
    io.AddMouseButtonEvent(ImGuiMouseButton_Right, false);
    runFrame();
    EXPECT_FALSE(edPtr->isGeneratorStampActive());
    EXPECT_TRUE(edPtr->getGraph()->getSubgraphs().empty());

    // 2. Entering a nested Subgraph cancels active Stamp mode, and placing inside it nests cleanly
    const uint64_t outerSgId = edPtr->createEmptySubgraphAt(Vec2{0.0f, 0.0f});
    ASSERT_NE(outerSgId, kRootSubgraphId);
    ASSERT_TRUE(edPtr->startGeneratorStamp(/*wrapAsSubgraph=*/false));
    EXPECT_TRUE(edPtr->isGeneratorStampActive());
    ASSERT_TRUE(edPtr->enterSubgraph(outerSgId, /*recordHistory=*/true));
    EXPECT_FALSE(edPtr->isGeneratorStampActive());

    // Place wrapped subgraph inside outerSgId
    ASSERT_TRUE(edPtr->placeGeneratedPreview(/*anchorOverride=*/std::nullopt, /*wrapOverride=*/true));
    ASSERT_EQ(edPtr->getGraph()->getSubgraphs().size(), 2u);
    const Subgraph* innerSg = nullptr;
    for (const auto& sg : edPtr->getGraph()->getSubgraphs()) {
        if (sg.id != outerSgId) {
            innerSg = &sg;
            break;
        }
    }
    ASSERT_NE(innerSg, nullptr);
    EXPECT_EQ(innerSg->parent_id, outerSgId);
    EXPECT_EQ(edPtr->getGraph()->collectSubgraphDescendantNodes(innerSg->id).size(), previewNodeCount);

    // 3. Narrow-width panel render exercises stacked responsive layout cleanly
    app.setGeneratorOpen(true);
    ImGui::NewFrame();
    ImGui::SetNextWindowSize(ImVec2(420.0f, 520.0f), ImGuiCond_Always);
    if (ImGui::Begin("NarrowGeneratorHost")) {
        edPtr->drawGeneratorPanel();
    }
    ImGui::End();
    ImGui::Render();

    // 4. Pack migration clears stale Generator state safely
    MigrationResult mig;
    mig.ok = true;
    mig.migrated_graph = std::make_unique<FactoryGraph>(pkg);
    ASSERT_TRUE(edPtr->applyMigration(std::move(mig), /*createBackupBeforeFirstSave=*/false));
    EXPECT_EQ(edPtr->generatorLastResult(), nullptr);
    EXPECT_TRUE(edPtr->generatorRequest().targets.empty());
    EXPECT_FALSE(edPtr->isGeneratorStampActive());
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_LeftDockDefaultStablePickerPopupAndWireHoverTooltipNoFontLeak) {
    const SessionState savedPrevSession = SessionManager::instance().getSessionState();
    {
        SessionState cleanSession;
        SessionManager::instance().setSessionState(cleanSession);
        SessionManager::instance().save();
    }

    Application app;
    const auto pkg = makeGeneratorUiTestPackage();
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_regressions.fpp", "GenRegressions");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    auto runFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Default docking places Generator in the exact same left dock node as Graph Explorer
    app.resetWindowLayout();
    app.setExplorerOpen(true);
    app.setGeneratorOpen(true);
    runFrame();
    runFrame();

    ImGuiWindow* explorerWin = findEditorWindowContaining("###panel_explorer");
    ImGuiWindow* generatorWin = findEditorWindowContaining("###panel_generator");
    ASSERT_NE(explorerWin, nullptr);
    ASSERT_NE(generatorWin, nullptr);
    EXPECT_NE(explorerWin->DockId, 0u);
    EXPECT_EQ(generatorWin->DockId, explorerWin->DockId);

    // 2. Resource Picker popup does NOT shrink across 20 consecutive frames
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(400, 720));
    if (ImGui::Begin("PickerTestHost")) {
        ImGui::OpenPopup("##gen_resource_picker_popup");
        edPtr->drawGeneratorPanel();
    }
    ImGui::End();
    ImGui::Render();

    float settledHeight = 0.0f;
    for (int f = 0; f < 20; ++f) {
        bool popupOpenInHost = false;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(400, 720));
        if (ImGui::Begin("PickerTestHost")) {
            popupOpenInHost = ImGui::IsPopupOpen("##gen_resource_picker_popup");
            edPtr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();

        ASSERT_TRUE(popupOpenInHost) << "Resource picker popup closed unexpectedly on frame " << f;
        ImGuiWindow* popupWin = findOpenPopupWindow(nullptr);
        ASSERT_NE(popupWin, nullptr) << "Resource picker popup window missing on frame " << f;
        if (f == 2) {
            settledHeight = popupWin->Size.y;
            EXPECT_GT(settledHeight, 250.0f);
        } else if (f > 2) {
            EXPECT_NEAR(popupWin->Size.y, settledHeight, 0.5f)
                << "Resource picker popup shrank on frame " << f;
        }
    }

    // 3. Sweeping mouse across preview canvas (covering nodes AND wires) must never trigger Missing PopFont()
    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    ASSERT_FALSE(edPtr->generatorLastResult()->preview_graph->getConnections().empty());

    // Render in a dedicated wide host so Preview Graph canvas occupies a known screen rect
    auto runPreviewHost = [&](ImVec2 mousePos) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(mousePos.x, mousePos.y);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(960, 560), ImGuiCond_Always);
        if (ImGui::Begin("WidePreviewHost", nullptr, ImGuiWindowFlags_NoDecoration)) {
            edPtr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    };

    runPreviewHost(ImVec2(10, 10)); // settle layout & tab bar
    runPreviewHost(ImVec2(10, 10)); // settle preview canvas child & fit camera
    ImGuiWindow* previewCanvasWin = findEditorWindowContaining("gen_preview_canvas");
    ASSERT_NE(previewCanvasWin, nullptr);
    const ImVec2 pMin = previewCanvasWin->Pos;
    const ImVec2 pSize = previewCanvasWin->Size;

    // Sweep a dense grid across the entire preview canvas (guaranteed to hit wires & nodes)
    for (int gy = 1; gy <= 8; ++gy) {
        for (int gx = 1; gx <= 12; ++gx) {
            const float mx = pMin.x + pSize.x * (static_cast<float>(gx) / 13.0f);
            const float my = pMin.y + pSize.y * (static_cast<float>(gy) / 9.0f);
            runPreviewHost(ImVec2(mx, my));
        }
    }

    SessionManager::instance().setSessionState(savedPrevSession);
    SessionManager::instance().save();
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_DisabledRawResourcesRemovedFromInputsAndOnlyInBlacklist) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_raw_disable.fpp", "GenRawDisable");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    // Generate a plan so cached_index is populated and auto raw inputs are discovered
    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);

    // 1. Disable an auto raw resource ("coal"): must move to blacklist only, and restoring must
    //    NOT leave behind a sticky unlimited auto_added_raw entry in req.inputs.
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, "coal", "Coal"));
    EXPECT_EQ(edPtr->generatorRequest().blacklist.size(), 1u);
    EXPECT_EQ(edPtr->generatorRequest().blacklist[0].kind, GeneratorBlacklistKind::ResourceInput);
    EXPECT_EQ(edPtr->generatorRequest().blacklist[0].id, "coal");

    // Render Generator panel cleanly while disabled raw resource is hidden from Available Inputs
    auto drawPanel = [&]() {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(900, 600), ImGuiCond_Always);
        if (ImGui::Begin("RawDisableHost")) {
            edPtr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    };
    drawPanel();
    drawPanel();

    // Restore from blacklist -> redundant auto_added_raw entry is pruned from req.inputs
    ASSERT_TRUE(edPtr->restoreFromGeneratorBlacklist(GeneratorBlacklistKind::ResourceInput, "coal"));
    EXPECT_TRUE(edPtr->generatorRequest().blacklist.empty());
    EXPECT_TRUE(edPtr->generatorRequest().inputs.empty());

    // 2. Cap a raw resource ("iron_ore" <= 120/min), disable it, then restore it -> cap is preserved!
    GeneratorInputSpec cappedOre;
    cappedOre.resource_id = "iron_ore";
    cappedOre.enabled = true;
    cappedOre.unlimited = false;
    cappedOre.limit_unit = gamedata::RateUnit::PerMinute;
    cappedOre.limit_expr = "120";
    cappedOre.canonical_limit_per_s = 2.0;
    cappedOre.auto_added_raw = true;
    edPtr->generatorRequest().inputs.push_back(cappedOre);

    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, "iron_ore", "Iron Ore"));
    EXPECT_EQ(edPtr->generatorRequest().blacklist.size(), 1u);
    drawPanel();

    ASSERT_TRUE(edPtr->restoreFromGeneratorBlacklist(GeneratorBlacklistKind::ResourceInput, "iron_ore"));
    EXPECT_TRUE(edPtr->generatorRequest().blacklist.empty());
    ASSERT_EQ(edPtr->generatorRequest().inputs.size(), 1u);
    EXPECT_EQ(edPtr->generatorRequest().inputs[0].resource_id, "iron_ore");
    EXPECT_TRUE(edPtr->generatorRequest().inputs[0].enabled);
    EXPECT_FALSE(edPtr->generatorRequest().inputs[0].unlimited);
    EXPECT_NEAR(edPtr->generatorRequest().inputs[0].canonical_limit_per_s, 2.0, 1e-6);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_ProjectGlobalChangeInvalidatesIndexAndRefreshesPreview) {
    // Regression test for Task 7d.2: changing a Project Global (e.g. max_unlocked_tier) must
    // invalidate the Generator's cached CatalogIncidenceIndex and auto-regenerate the preview
    // cleanly without accepting stale results under the new globals revision.
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gen_globals_sync", "name": "Generator Globals Sync" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "attributes": {
        "machine": {
          "tier": { "type": "number", "default": 1 }
        }
      },
      "globals": {
        "max_tier": { "label": "Max Unlocked Tier", "type": "int", "default": 1, "min": 1, "max": 2 }
      },
      "profiles": {
        "tiered_prof": {
          "visible_if": "machine.tier <= global.max_tier",
          "craft_time": "recipe.time / machine.speed"
        }
      },
      "resources": [
        { "id": "ore",   "name": "Ore" },
        { "id": "plate", "name": "Plate" }
      ],
      "machines": [
        { "id": "m_t1", "name": "Smelter T1", "profile": "tiered_prof", "speed": 1.0, "attrs": { "tier": 1 } },
        { "id": "m_t2", "name": "Smelter T2", "profile": "tiered_prof", "speed": 4.0, "attrs": { "tier": 2 } }
      ],
      "recipes": [
        { "id": "smelt_t1", "name": "Smelt T1", "time": 2.0, "machines": ["m_t1"],
          "in": [["ore", 2]], "out": [["plate", 1]] },
        { "id": "smelt_t2", "name": "Smelt T2", "time": 2.0, "machines": ["m_t2"],
          "in": [["ore", 1]], "out": [["plate", 1]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_globals_sync.fpp", "GenGlobalsSync");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    edPtr->setGeneratorAutoRegenerate(true);
    addEditorDirectly(app, std::move(ed));

    GeneratorTargetSpec target;
    target.resource_id = "plate";
    target.rate_expr = "60";
    target.rate_unit = gamedata::RateUnit::PerMinute;
    target.canonical_rate_per_s = 1.0;
    edPtr->generatorRequest().targets.push_back(target);

    // At max_tier = 1: only smelt_t1 (2 ore -> 1 plate) is visible
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    ASSERT_EQ(edPtr->generatorLastResult()->active_recipes.size(), 1u);
    EXPECT_EQ(edPtr->generatorLastResult()->active_recipes[0].recipe_id, "smelt_t1");

    // Raise Project Global max_tier -> 2; drawing the Generator panel must invalidate the
    // cached index and auto-regenerate to the cheaper smelt_t2 (1 ore -> 1 plate).
    ASSERT_TRUE(edPtr->getGraph()->setGlobalParam("max_tier", gamedata::ParamValue::number(2.0)));

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(900, 600), ImGuiCond_Always);
    if (ImGui::Begin("GlobalsSyncHost")) {
        edPtr->drawGeneratorPanel();
    }
    ImGui::End();
    ImGui::Render();

    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    ASSERT_EQ(edPtr->generatorLastResult()->active_recipes.size(), 1u);
    EXPECT_EQ(edPtr->generatorLastResult()->active_recipes[0].recipe_id, "smelt_t2");
}

TEST_F(ApplicationLifecycleTest, GeneratorPanelG11MinimizeNodesAndMilpControlsRenderCleanly) {
    auto pkg = std::make_shared<gamedata::GamePackage>(makeGeneratorUiTestPackage());

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_g11_ui.fpp", "GenG11Ui");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    GeneratorTargetSpec target;
    target.resource_id = "ingot";
    target.rate_expr = "60";
    target.rate_unit = gamedata::RateUnit::PerMinute;
    target.canonical_rate_per_s = 1.0;
    edPtr->generatorRequest().targets.push_back(target);

    // 1. Default MinimizeRawInputs with Simplicity Tolerance = 5%
    EXPECT_NEAR(edPtr->generatorRequest().simplicity_tolerance,
                GeneratorRequest::kDefaultSimplicityTolerance, 1e-9);
    EXPECT_TRUE(edPtr->generatorRequest().enable_milp);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_GE(edPtr->generatorLastResult()->total_built_machines, 1.0);

    // Render panel frame with continuous objective (Simplicity Tolerance slider visible)
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(920, 620), ImGuiCond_Always);
    if (ImGui::Begin("GenG11RawHost")) {
        edPtr->drawGeneratorPanel();
    }
    ImGui::End();
    ImGui::Render();

    // 2. Switch to MinimizeNodes and render again (slider hidden, MILP active)
    edPtr->generatorRequest().objective = GeneratorObjectiveKind::MinimizeNodes;
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_EQ(edPtr->generatorLastResult()->stats.milp_status, GeneratorMilpStatus::Optimal);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(920, 620), ImGuiCond_Always);
    if (ImGui::Begin("GenG11NodesHost")) {
        edPtr->drawGeneratorPanel();
    }
    ImGui::End();
    ImGui::Render();
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_MachineBlacklistCoalescedAsyncAndAliasedInputSafety) {
    // Regression test covering:
    //  1) Aliased const std::string& passed into blacklistFromGenerator / restoreFromGeneratorBlacklist
    //     when mutating st.req.inputs (must never UAF on reallocation/erase).
    //  2) Rapid consecutive async machine blacklists coalescing cleanly via pending_regen into the
    //     final blacklisted state without spawning overlapping worker storms.
    //  3) Summary BOM Disable Machine button & Blacklist tab "+ Disable Machine..." popup rendering cleanly.
    const auto pkg = makeGeneratorUiTestPackage();
    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_bl_safety.fpp", "GenBlSafety");
    FactoryNodeEditor* edPtr = ed.get();
    edPtr->setGeneratorAsyncEnabled(true);
    edPtr->setGeneratorAutoRegenerate(true);
    addEditorDirectly(app, std::move(ed));

    addPlateTarget(*edPtr, 60.0);
    edPtr->triggerGeneratorRegenerate(/*synchronous=*/false);
    edPtr->waitForGenerator();
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);

    // 1) Pass an aliased reference directly into st.req.inputs across blacklist + restore
    GeneratorInputSpec spec;
    spec.resource_id = "coal";
    spec.enabled = true;
    spec.unlimited = true;
    spec.auto_added_raw = true;
    edPtr->generatorRequest().inputs.push_back(spec);
    const std::string& aliasedRef = edPtr->generatorRequest().inputs.back().resource_id;
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::ResourceInput, aliasedRef, "Coal"));
    ASSERT_TRUE(edPtr->restoreFromGeneratorBlacklist(
        GeneratorBlacklistKind::ResourceInput, edPtr->generatorRequest().blacklist.front().id));
    edPtr->waitForGenerator();
    EXPECT_TRUE(edPtr->generatorRequest().blacklist.empty());

    // 2) Rapid async machine blacklists coalesce cleanly; final result respects disabled machine
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "smelter_eco", "Eco Smelter"));
    ASSERT_TRUE(edPtr->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "void_bin", "Void Bin"));
    edPtr->waitForGenerator();
    ASSERT_NE(edPtr->generatorLastResult(), nullptr);
    ASSERT_EQ(edPtr->generatorLastResult()->status, GeneratorStatus::Success);
    for (const auto& ar : edPtr->generatorLastResult()->active_recipes) {
        EXPECT_NE(ar.machine_id, "smelter_eco");
        EXPECT_NE(ar.machine_id, "void_bin");
    }

    // 3) Render panel frames exercising Summary & Blacklist popups cleanly
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(960, 640), ImGuiCond_Always);
        if (ImGui::Begin("GenBlUiHost")) {
            if (f == 1) ImGui::OpenPopup("##gen_machine_blacklist_popup");
            edPtr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    }
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_SavedMachineBlacklistPresetsPerPackPersistenceAndApplyMerge) {
    // Save & restore app settings cleanly so this test never mutates user settings on disk.
    const AppSettings savedSettings = SettingsManager::instance().getSettings();
    struct SettingsRestorer {
        AppSettings prev;
        ~SettingsRestorer() {
            SettingsManager::instance().setSettings(prev);
            SettingsManager::instance().save();
        }
    } restoreGuard{savedSettings};

    {
        AppSettings clean = savedSettings;
        clean.generatorBlacklistPresets.clear();
        SettingsManager::instance().setSettings(clean);
        SettingsManager::instance().save();
    }

    auto pkgAlpha = makeGeneratorUiTestPackage();
    pkgAlpha.game.id = "gen_preset_alpha";
    auto pkgBeta = makeGeneratorUiTestPackage();
    pkgBeta.game.id = "gen_preset_beta";

    Application app;
    auto edA = std::make_unique<FactoryNodeEditor>(pkgAlpha, dirA / "preset_a.fpp", "PresetA");
    auto edB = std::make_unique<FactoryNodeEditor>(pkgBeta, dirB / "preset_b.fpp", "PresetB");
    FactoryNodeEditor* ptrA = edA.get();
    FactoryNodeEditor* ptrB = edB.get();
    ptrA->setGeneratorAsyncEnabled(false);
    ptrB->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(edA));
    addEditorDirectly(app, std::move(edB));

    addPlateTarget(*ptrA, 60.0);
    ptrA->triggerGeneratorRegenerate(/*synchronous=*/true);

    // 1) Cannot save empty preset
    EXPECT_FALSE(ptrA->saveGeneratorMachineBlacklistPreset("Empty", /*persist=*/true));

    // 2) Disable Eco Smelter and save "EV Standard" for pack alpha
    ASSERT_TRUE(ptrA->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "smelter_eco", "Eco Smelter"));
    ASSERT_TRUE(ptrA->saveGeneratorMachineBlacklistPreset("EV Standard", /*persist=*/true));

    // Strict per-pack isolation: pack beta sees 0 presets
    EXPECT_EQ(SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_alpha").size(), 1u);
    EXPECT_TRUE(SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_beta").empty());

    // 3) Disable Void Bin too and save "No Eco/Void"
    ASSERT_TRUE(ptrA->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "void_bin", "Void Bin"));
    ASSERT_TRUE(ptrA->saveGeneratorMachineBlacklistPreset("No Eco/Void", /*persist=*/true));
    ASSERT_EQ(SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_alpha").size(), 2u);

    // 4) Disk round-trip via SettingsManager::load()
    {
        AppSettings wiped = SettingsManager::instance().getSettings();
        wiped.generatorBlacklistPresets.clear();
        SettingsManager::instance().setSettings(wiped);
        ASSERT_TRUE(SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_alpha").empty());

        SettingsManager::instance().load();
        const auto& reloaded = SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_alpha");
        ASSERT_EQ(reloaded.size(), 2u);
        EXPECT_EQ(reloaded[0].name, "EV Standard");
        EXPECT_EQ(reloaded[0].machine_ids, (std::vector<std::string>{"smelter_eco"}));
        EXPECT_EQ(reloaded[1].name, "No Eco/Void");
        EXPECT_EQ(reloaded[1].machine_ids, (std::vector<std::string>{"smelter_eco", "void_bin"}));
    }

    // 5) Apply (replace) preserves non-machine blacklist entries (e.g. Recipe) and replaces only machines
    ASSERT_TRUE(ptrA->blacklistFromGenerator(GeneratorBlacklistKind::Recipe, "smelt_alt_coal", "Blast Smelt Iron"));
    ASSERT_TRUE(ptrA->applyGeneratorMachineBlacklistPreset("EV Standard", /*merge=*/false));
    EXPECT_EQ(ptrA->getCurrentGeneratorBlacklistedMachines(), (std::vector<std::string>{"smelter_eco"}));
    bool hasRecipeBl = false;
    for (const auto& e : ptrA->generatorRequest().blacklist) {
        if (e.kind == GeneratorBlacklistKind::Recipe && e.id == "smelt_alt_coal") {
            hasRecipeBl = true;
        }
    }
    EXPECT_TRUE(hasRecipeBl);
    ASSERT_NE(ptrA->generatorLastResult(), nullptr);
    ASSERT_EQ(ptrA->generatorLastResult()->status, GeneratorStatus::Success);
    for (const auto& ar : ptrA->generatorLastResult()->active_recipes) {
        EXPECT_NE(ar.machine_id, "smelter_eco");
    }

    // 6) Merge (+Add) keeps existing disabled machines and adds the preset's machines
    ASSERT_TRUE(ptrA->clearGeneratorMachineBlacklist());
    EXPECT_TRUE(ptrA->getCurrentGeneratorBlacklistedMachines().empty());
    ASSERT_TRUE(ptrA->blacklistFromGenerator(GeneratorBlacklistKind::Machine, "press", "Plate Press"));
    ASSERT_TRUE(ptrA->applyGeneratorMachineBlacklistPreset("No Eco/Void", /*merge=*/true));
    EXPECT_EQ(ptrA->getCurrentGeneratorBlacklistedMachines(),
              (std::vector<std::string>{"press", "smelter_eco", "void_bin"}));

    // 7) Render Generator panel frames with Preset combo + Presets popup cleanly
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(960, 640), ImGuiCond_Always);
        if (ImGui::Begin("GenPresetUiHost")) {
            if (f == 1) ImGui::OpenPopup("##gen_blacklist_presets_popup");
            ptrA->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    }

    // 8) Delete preset removes it cleanly
    ASSERT_TRUE(ptrA->deleteGeneratorMachineBlacklistPreset("EV Standard", /*persist=*/true));
    const auto& afterDel = SettingsManager::instance().getGeneratorBlacklistPresets("gen_preset_alpha");
    ASSERT_EQ(afterDel.size(), 1u);
    EXPECT_EQ(afterDel[0].name, "No Eco/Void");
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_EnumAutoParetoAndPackDefaultParamStatesRenderCleanly) {
    Application app;
    const auto pkg = makeGeneratorUiTestPackage();
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_enum_auto.fpp", "GenEnumAuto");
    FactoryNodeEditor* ptr = ed.get();
    ptr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    addPlateTarget(*ptr, 60.0);

    // 1. Explicit (Auto) enum param state renders and generates cleanly
    ptr->generatorRequest().auto_enum_params.insert("voltage");
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    EXPECT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);

    for (int f = 0; f < 2; ++f) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(960, 640), ImGuiCond_Always);
        if (ImGui::Begin("GenEnumAutoHost")) {
            ptr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    }

    // 2. Switching to explicit (Pack Default) opt-out renders and generates cleanly
    ptr->generatorRequest().auto_enum_params.clear();
    ptr->generatorRequest().fixed_default_enum_params.insert("voltage");
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    EXPECT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_PreviewBadgesExplicitRawAndNarrowLayoutRenderCleanly) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gen_ui_polish_test", "name": "Generator UI Polish Test" },
      "units": { "recipe_time": "s", "default_rate": "min" },
      "option_sets": {
        "tier": {
          "options": [
            { "key": "lv", "label": "Low Voltage", "badge_label": "LV", "badge_color": "#AAAAAA" },
            { "key": "hv", "label": "High Voltage", "badge_label": "HV", "badge_color": "#FFD700" }
          ]
        }
      },
      "parameters": {
        "voltage": {
          "label": "Voltage Tier",
          "type": "enum",
          "option_set": "tier",
          "default": "hv"
        }
      },
      "profiles": {
        "badged": {
          "params": ["voltage"],
          "icon_badge": [
            { "param": "voltage", "position": "top_right" }
          ]
        }
      },
      "resources": [
        { "id": "ambient_water", "name": "Ambient Infinite Spring Water Supply", "raw": true },
        { "id": "refined_steam", "name": "Superheated High-Pressure Industrial Steam" },
        { "id": "locked_relic",  "name": "Locked Quest Relic", "raw": false }
      ],
      "machines": [
        { "id": "big_boiler", "name": "Superheated Industrial High-Pressure Boiler Mk II", "profile": "badged" }
      ],
      "recipes": [
        {
          "id": "boil_ambient",
          "name": "Superheated High-Pressure Steam Generation Recipe",
          "time": 1.0,
          "machines": ["big_boiler"],
          "in": [["ambient_water", 2.0]],
          "out": [["refined_steam", 1.0]]
        }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);
    ASSERT_EQ(pkg.findResource("ambient_water")->raw, std::optional<bool>(true));
    ASSERT_EQ(pkg.findResource("locked_relic")->raw, std::optional<bool>(false));

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_polish.fpp", "GenPolish");
    FactoryNodeEditor* ptr = ed.get();
    ptr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    GeneratorTargetSpec t;
    t.resource_id = "refined_steam";
    t.rate_unit = gamedata::RateUnit::PerMinute;
    t.rate_expr = "60";
    t.canonical_rate_per_s = 1.0;
    ptr->generatorRequest().targets.push_back(t);
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);

    const GeneratorResult* res = ptr->generatorLastResult();
    ASSERT_NE(res, nullptr);
    ASSERT_EQ(res->status, GeneratorStatus::Success);
    ASSERT_NE(res->preview_graph, nullptr);

    // Verify preview graph has our badged machine node with resolved HV icon badge
    bool foundBadgedNode = false;
    for (const Node& n : res->preview_graph->getNodes()) {
        if (n.isVirtualTerminal()) continue;
        const gamedata::NodeEval* ev = res->preview_graph->getNodeEval(n.id);
        ASSERT_NE(ev, nullptr);
        const auto resolved = gamedata::resolveNodeIcon(
            pkg, n.machine_key, *ev, n.selected_recipe_key, &res->preview_graph->getResolvedGlobals());
        ASSERT_EQ(resolved.badges.size(), 1u);
        EXPECT_EQ(resolved.badges[0].label, "HV");
        foundBadgedNode = true;
    }
    EXPECT_TRUE(foundBadgedNode);

    // Render across wide (2-column) and narrow (stacked) viewport sizes + Resource Picker popup
    const ImVec2 sizes[] = { ImVec2(960, 640), ImVec2(480, 620) };
    for (const ImVec2& sz : sizes) {
        for (int f = 0; f < 3; ++f) {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
            ImGui::SetNextWindowSize(sz, ImGuiCond_Always);
            if (ImGui::Begin("GenPolishHost")) {
                if (f == 1) ImGui::OpenPopup("##gen_resource_picker_popup");
                ptr->drawGeneratorPanel();
            }
            ImGui::End();
            ImGui::Render();
        }
    }
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_PackFilterTristateCycleAndRender) {
    // 1. Verify tristate cycle order: Any -> No (Exclude) -> Yes (Only) -> Any
    using gamedata::RecipePickerTristate;
    EXPECT_EQ(FactoryNodeEditor::cycleGeneratorTristateFilter(RecipePickerTristate::Any),
              RecipePickerTristate::No);
    EXPECT_EQ(FactoryNodeEditor::cycleGeneratorTristateFilter(RecipePickerTristate::No),
              RecipePickerTristate::Yes);
    EXPECT_EQ(FactoryNodeEditor::cycleGeneratorTristateFilter(RecipePickerTristate::Yes),
              RecipePickerTristate::Any);

    Application app;
    const auto pkg = makeGeneratorUiTestPackage();
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_pack_filter.fpp", "GenPackFilter");
    FactoryNodeEditor* ptr = ed.get();
    ptr->setGeneratorAsyncEnabled(false);
    addEditorDirectly(app, std::move(ed));

    // Target ingot (produced by both smelt_basic [alternate=false] and smelt_alt_coal [alternate=true]).
    // With MinimizeMachines + AllowWithPenalty, smelt_alt_coal (1 machine for 120/min) is preferred over
    // smelt_basic (2 machines) when unfiltered, so Exclude (No) actively forces smelt_basic.
    GeneratorTargetSpec t;
    t.resource_id = "ingot";
    t.rate_unit = gamedata::RateUnit::PerMinute;
    t.rate_expr = "120";
    t.canonical_rate_per_s = 2.0;
    ptr->generatorRequest().targets.push_back(t);
    ptr->generatorRequest().objective = GeneratorObjectiveKind::MinimizeMachines;
    ptr->generatorRequest().byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;

    auto hasActiveRecipe = [&](std::string_view rid) {
        const auto* r = ptr->generatorLastResult();
        if (!r) return false;
        for (const auto& ar : r->active_recipes) {
            if (ar.recipe_id == rid) return true;
        }
        return false;
    };

    auto renderPanelFrames = [&]() {
        for (int f = 0; f < 3; ++f) {
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
            ImGui::SetNextWindowSize(ImVec2(960, 640), ImGuiCond_Always);
            if (ImGui::Begin("GenPackFilterHost")) {
                ptr->drawGeneratorPanel();
            }
            ImGui::End();
            if (f == 0 && GImGui) {
                for (ImGuiWindow* w : GImGui->Windows) {
                    if (w && w->Name &&
                        std::string_view(w->Name).find("##gen_config_scroll") != std::string_view::npos) {
                        w->StateStorage.SetInt(w->GetID("Pack Filters###gen_pack_filters"), 1);
                    }
                }
            }
            ImGui::Render();
        }
    };

    // 2. Any (unfiltered): renders cleanly and succeeds
    ptr->generatorRequest().picker_filters.tristate_filters.erase("alternate_only");
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    EXPECT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_TRUE(hasActiveRecipe("smelt_alt_coal"));
    renderPanelFrames();

    // 3. No (Exclude): excludes smelt_alt_coal and falls back to smelt_basic
    ptr->generatorRequest().picker_filters.tristate_filters["alternate_only"] =
        FactoryNodeEditor::cycleGeneratorTristateFilter(RecipePickerTristate::Any);
    ASSERT_EQ(ptr->generatorRequest().picker_filters.tristate_filters["alternate_only"],
              RecipePickerTristate::No);
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    EXPECT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_FALSE(hasActiveRecipe("smelt_alt_coal"));
    EXPECT_TRUE(hasActiveRecipe("smelt_basic"));
    renderPanelFrames();

    // 4. Yes (Only): requires smelt_alt_coal and excludes smelt_basic (even under MinimizeRawInputs)
    ptr->generatorRequest().objective = GeneratorObjectiveKind::MinimizeRawInputs;
    ptr->generatorRequest().byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    ptr->generatorRequest().picker_filters.tristate_filters["alternate_only"] =
        FactoryNodeEditor::cycleGeneratorTristateFilter(RecipePickerTristate::No);
    ASSERT_EQ(ptr->generatorRequest().picker_filters.tristate_filters["alternate_only"],
              RecipePickerTristate::Yes);
    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    EXPECT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);
    EXPECT_TRUE(hasActiveRecipe("smelt_alt_coal"));
    EXPECT_FALSE(hasActiveRecipe("smelt_basic"));
    renderPanelFrames();
}

TEST_F(ApplicationLifecycleTest, GeneratorPanel_CoProductAutoTargetToggleAndGeneration) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "gen_coprod_ui_test", "name": "Generator Co-product UI Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",     "name": "Ore",     "raw": true },
        { "id": "acid",    "name": "Acid",    "raw": true },
        { "id": "primary", "name": "Primary" },
        { "id": "salt",    "name": "Salt" },
        { "id": "coprod",  "name": "Co-product" }
      ],
      "machines": [
        { "id": "m", "name": "Machine" }
      ],
      "recipes": [
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["m"],
          "in": [["ore", 1.0]], "out": [["primary", 1.0], ["salt", 1.0]] },
        { "id": "refine", "name": "Refine", "time": 1.0, "machines": ["m"],
          "in": [["salt", 1.0], ["acid", 0.2]], "out": [["coprod", 1.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report))
        << (report.errors.empty() ? "" : report.errors.front().formatted);

    Application app;
    auto ed = std::make_unique<FactoryNodeEditor>(pkg, dirA / "gen_coprod_ui.fpp", "GenCoProdUI");
    FactoryNodeEditor* ptr = ed.get();
    ptr->setGeneratorAsyncEnabled(false);
    ptr->setGeneratorAutoRegenerate(true);
    addEditorDirectly(app, std::move(ed));

    // Auto-only without finite input cap is invalid
    GeneratorTargetSpec autoOnly;
    autoOnly.resource_id = "coprod";
    autoOnly.mode = GeneratorTargetMode::CoProduct;
    ptr->generatorRequest().targets.push_back(autoOnly);
    EXPECT_FALSE(hasValidGeneratorTargetsAndAnchors(ptr->generatorRequest()));

    // Adding a Fixed primary target makes it valid and synthesizes a wired co-product sink
    GeneratorTargetSpec fixedPrim;
    fixedPrim.resource_id = "primary";
    fixedPrim.rate_expr = "1";
    fixedPrim.rate_unit = gamedata::RateUnit::PerSecond;
    fixedPrim.canonical_rate_per_s = 1.0;
    fixedPrim.mode = GeneratorTargetMode::Fixed;
    ptr->generatorRequest().targets.insert(ptr->generatorRequest().targets.begin(), fixedPrim);
    EXPECT_TRUE(hasValidGeneratorTargetsAndAnchors(ptr->generatorRequest()));

    ptr->triggerGeneratorRegenerate(/*synchronous=*/true);
    ASSERT_NE(ptr->generatorLastResult(), nullptr);
    ASSERT_EQ(ptr->generatorLastResult()->status, GeneratorStatus::Success);
    ASSERT_NE(ptr->generatorLastResult()->preview_graph, nullptr);

    bool foundCoProdSink = false;
    for (const Node& n : ptr->generatorLastResult()->preview_graph->getNodes()) {
        if (n.kind == NodeKind::ResourceSink && n.virtual_resource_key == "coprod") {
            foundCoProdSink = true;
        }
    }
    EXPECT_TRUE(foundCoProdSink);

    // Render Generator panel cleanly with both Fixed and Auto targets
    for (int f = 0; f < 3; ++f) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(960, 640), ImGuiCond_Always);
        if (ImGui::Begin("CoProdHost")) {
            ptr->drawGeneratorPanel();
        }
        ImGui::End();
        ImGui::Render();
    }
}


