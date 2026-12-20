#define IMGUI_DEFINE_MATH_OPERATORS
#include <gtest/gtest.h>
#include "app/Application.h"
#include "editor/factory_planner/FactoryNodeEditor.h"
#include "editor/settings_editor/SettingsEditor.h"
#include "editor/Theme.h"
#include "core/data/GameDataManager.h"
#include "services/SettingsManager.h"
#include "services/RecentFiles.h"
#include "services/ProjectIo.h"
#include "common/FilesystemUtils.h"
#include "common/FramePacer.h"
#include "common/IdUtils.h"
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_node_editor_internal.h>
#include "services/NotificationManager.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include <GLFW/glfw3.h>
#include <absl/log/log.h>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

class ApplicationLifecycleTest : public ::testing::Test {
protected:
    fs::path tempRoot;
    fs::path dirA;
    fs::path dirB;
    ImGuiContext* m_imguiContext = nullptr;

    static void SetUpTestSuite() {
#if defined(GLFW_PLATFORM) && defined(GLFW_PLATFORM_NULL)
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_NULL);
#endif
        glfwInit();
    }

    static void TearDownTestSuite() {
        glfwTerminate();
    }

    void SetUp() override {
        // Setup temporary directory structure
        tempRoot = fs::temp_directory_path() / ("fp_batch3_test_" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count()));
        dirA = tempRoot / "dirA";
        dirB = tempRoot / "dirB";
        fs::create_directories(dirA);
        fs::create_directories(dirB);

        // Ensure ImGui context is available
        m_imguiContext = ImGui::CreateContext();
        ImGui::SetCurrentContext(m_imguiContext);
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
        io.IniFilename = nullptr;
        io.DisplaySize = ImVec2(1920, 1080);
        io.DeltaTime = 1.0f / 60.0f;
        unsigned char* pixels = nullptr;
        int width = 0, height = 0;
        io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);

        // Prevent session restoration from previous runs and keep existing lifecycle tests synchronous
        Application::setDefaultAsyncLoadingEnabled(false);
        AppSettings s = SettingsManager::instance().getSettings();
        s.restorePreviousSession = false;
        SettingsManager::instance().setSettings(s);

        NotificationManager::instance().clearNotifications();
    }

    void TearDown() override {
        Application::setDefaultAsyncLoadingEnabled(true);
        NotificationManager::instance().clearNotifications();
        if (m_imguiContext) {
            ImGui::DestroyContext(m_imguiContext);
            m_imguiContext = nullptr;
        }
        std::error_code ec;
        fs::remove_all(tempRoot, ec);
    }

    void addEditorDirectly(Application& app, std::unique_ptr<FactoryNodeEditor> editor) {
        app.m_editors.push_back(std::move(editor));
        app.m_activeEditor = static_cast<int>(app.m_editors.size()) - 1;
    }

    void queueEditorsToClose(Application& app, const std::vector<FactoryNodeEditor*>& editors, bool applyToAll, bool isQuitting) {
        app.m_editorsToClose = editors;
        if (!editors.empty()) {
            app.m_currentEditorToClose = editors.front();
        } else {
            app.m_currentEditorToClose = nullptr;
        }
        app.m_applyToAllEditors = applyToAll;
        app.m_isQuitting = isQuitting;
        app.m_showUnsavedChangesDialog = true;
    }

    bool getIsQuitting(const Application& app) const { return app.m_isQuitting; }
    bool getApplyToAll(const Application& app) const { return app.m_applyToAllEditors; }
    FactoryNodeEditor* getCurrentEditorToClose(const Application& app) const { return app.m_currentEditorToClose; }

    void triggerUnsavedChangesSave(Application& app) {
        app.handleUnsavedChangesSave();
    }

    bool seedMigrateModalPreview(Application& app, const std::string& targetDataVersion, MigrationResult&& mig) {
        int foundIdx = -1;
        for (int i = 0; i < static_cast<int>(app.m_cachedGameDataPackages.size()); ++i) {
            if (app.m_cachedGameDataPackages[static_cast<size_t>(i)].dataVersion == targetDataVersion) {
                foundIdx = i;
                break;
            }
        }
        if (foundIdx < 0) return false;
        app.m_migrateModal.selectedPackageIdx = foundIdx;
        app.m_migrateModal.analyzedManifestPath =
            app.m_cachedGameDataPackages[static_cast<size_t>(foundIdx)].dataFilePath;
        app.m_migrateModal.analyzedRemapPorts = true;
        app.m_migrateModal.analyzedAllowOtherGameId = false;
        app.m_migrateModal.createBackupBeforeSave = true;
        app.m_migrateModal.previewResult = std::move(mig);
        return true;
    }

    void editorSelectCanvasItems(FactoryNodeEditor& editor,
                                 const std::vector<uint64_t>& nodeIds,
                                 const std::vector<uint64_t>& sgIds,
                                 bool append = false) {
        editor.selectCanvasItems(nodeIds, sgIds, append);
    }
    void editorSyncSelection(FactoryNodeEditor& editor) { editor.syncSelectionCache(); }
    void editorRunSolve(FactoryNodeEditor& editor) { editor.runSolve(); }
    const SharedInspectorData& editorGetSharedInspector(FactoryNodeEditor& editor) {
        editor.ensureSharedInspectorCacheFresh();
        return editor.m_cachedSharedInspector;
    }
    const SharedInspectorData& editorGetSubgraphInnerBulk(FactoryNodeEditor& editor, uint64_t sgId) {
        editor.ensureSubgraphInnerBulkCacheFresh(sgId);
        return editor.m_cachedSubgraphInnerBulk;
    }

    void drawEditorPinPopupFrame(FactoryNodeEditor& editor, uint64_t portId, bool openPopupThisFrame) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1280, 720));
        ImGui::Begin("EditorHost", nullptr, ImGuiWindowFlags_NoDecoration);
        ax::NodeEditor::SetCurrentEditor(editor.getContext());
        ax::NodeEditor::Begin(editor.getName().c_str());
        if (openPopupThisFrame) {
            editor.m_contextPinId = IdUtils::toPinId(portId);
            editor.m_isContextMenuInitialized = false;
            ax::NodeEditor::Suspend();
            ImGui::OpenPopup("Pin Context Menu");
            ax::NodeEditor::Resume();
        }
        editor.handlePopups();
        ax::NodeEditor::End();
        ax::NodeEditor::SetCurrentEditor(nullptr);
        ImGui::End();
        ImGui::EndFrame();
    }

    void drawEditorLinkPopupFrame(FactoryNodeEditor& editor, uint64_t linkId, bool openPopupThisFrame) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1280, 720));
        ImGui::Begin("EditorHost", nullptr, ImGuiWindowFlags_NoDecoration);
        ax::NodeEditor::SetCurrentEditor(editor.getContext());
        ax::NodeEditor::Begin(editor.getName().c_str());
        if (openPopupThisFrame) {
            editor.m_contextLinkId = IdUtils::toLinkId(linkId);
            ax::NodeEditor::Suspend();
            ImGui::OpenPopup("Link Context Menu");
            ax::NodeEditor::Resume();
        }
        editor.handlePopups();
        ax::NodeEditor::End();
        ax::NodeEditor::SetCurrentEditor(nullptr);
        ImGui::End();
        ImGui::EndFrame();
    }

    size_t getEditorUndoStackSize(const FactoryNodeEditor& editor) const {
        return editor.m_undoRedoManager.getUndoStackSize();
    }

    ImVec2 getStoredPopupPosition(const FactoryNodeEditor& editor) const {
        return editor.m_storedPopupPosition;
    }

    void markQuadtreeDirty(FactoryNodeEditor& editor) {
        editor.m_quadtreeNeedsRebuild = true;
    }

    bool isActiveParamEdit(const FactoryNodeEditor& editor) const {
        return editor.m_activeParamEdit.active;
    }

    void setEditorFocused(FactoryNodeEditor& editor, bool focused) {
        editor.m_isFocused = focused;
    }

    int getRecipePickerActiveTabIndex(const FactoryNodeEditor& editor) const {
        return editor.m_recipePicker.activeTabIndex;
    }

    int getRecipePickerHighlightRow(const FactoryNodeEditor& editor) const {
        return editor.m_recipePicker.highlightRow;
    }

    gamedata::RecipePickerSortKind getRecipePickerSortKind(const FactoryNodeEditor& editor) const {
        return editor.m_recipePicker.sortKind;
    }

    bool getRecipePickerSortDescending(const FactoryNodeEditor& editor) const {
        return editor.m_recipePicker.sortDescending;
    }

    void setRecipePickerSort(FactoryNodeEditor& editor, gamedata::RecipePickerSortKind kind, bool desc) {
        editor.m_recipePicker.sortKind = kind;
        editor.m_recipePicker.sortDescending = desc;
    }

    void setSelectedPortId(FactoryNodeEditor& editor, uint64_t portId) {
        editor.m_selectedPortId = portId;
    }

    bool isMachineConstraintPopoverOpen(const FactoryNodeEditor& editor) const {
        return editor.m_isMachineConstraintPopoverInitialized;
    }

    bool isNodeContextMenuOpen(const FactoryNodeEditor& editor) const {
        return editor.m_isNodeContextMenuInitialized;
    }

    void handleApplicationShortcuts(Application& app) {
        app.handleShortcuts();
    }

    void setSaveDialogCancelled(Application& app, bool cancelled) {
        std::lock_guard<std::mutex> lock(app.m_saveDialogState->mutex);
        app.m_saveDialogState->isCancelled = cancelled;
    }

    void setSaveDialogResultPath(Application& app, const std::string& path) {
        std::lock_guard<std::mutex> lock(app.m_saveDialogState->mutex);
        app.m_saveDialogState->resultPath = path;
    }

    void drawSaveAsDialog(Application& app) {
        app.drawSaveAsDialog();
    }

    void triggerSaveCopy(Application& app) {
        app.m_isSaveAsCopy = true;
        app.m_saveAsTargetEditor = (app.m_activeEditor >= 0 && static_cast<size_t>(app.m_activeEditor) < app.m_editors.size())
                                       ? app.m_editors[app.m_activeEditor].get() : nullptr;
        app.m_showSaveDialog = true;
    }

    void triggerSaveAs(Application& app) {
        app.m_isSaveAsCopy = false;
        app.m_saveAsTargetEditor = (app.m_activeEditor >= 0 && static_cast<size_t>(app.m_activeEditor) < app.m_editors.size())
                                       ? app.m_editors[app.m_activeEditor].get() : nullptr;
        app.m_showSaveDialog = true;
    }

    bool getIsSaveAsCopy(const Application& app) const {
        return app.m_isSaveAsCopy;
    }

    void setActiveEditorIndex(Application& app, int index) {
        app.m_activeEditor = index;
    }

    void requestCloseEditor(Application& app, int index) {
        app.requestCloseEditor(index);
    }

    void setNextAutosaveTime(FactoryNodeEditor& editor, std::chrono::time_point<std::chrono::steady_clock> time) {
        editor.m_nextAutosaveTime = time;
    }

    std::shared_ptr<DialogState> getSaveDialogState(const Application& app) const {
        return app.m_saveDialogState;
    }

    std::shared_ptr<std::atomic<bool>> getAppAlive(const Application& app) const {
        return app.m_appAlive;
    }

    FactoryGraph& getEditorGraph(FactoryNodeEditor& editor) {
        return *editor.m_graph;
    }

    const FactoryGraph& getEditorGraph(const FactoryNodeEditor& editor) const {
        return *editor.m_graph;
    }

    void executeEditorCommand(FactoryNodeEditor& editor, std::unique_ptr<Command> cmd) {
        editor.executeCommand(std::move(cmd));
    }

    void openEditorNodeContextMenu(FactoryNodeEditor& editor, uint64_t nodeId) {
        editor.m_contextNodeId = IdUtils::toNodeId(nodeId);
        editor.m_isNodeContextMenuInitialized = false;
    }

    ImGuiWindow* findEditorWindowContaining(const char* needle) const {
        ImGuiContext* ctx = ImGui::GetCurrentContext();
        if (!ctx) return nullptr;
        for (ImGuiWindow* w : ctx->Windows) {
            if (w && std::string(w->Name).find(needle) != std::string::npos) {
                return w;
            }
        }
        return nullptr;
    }

    ImGuiWindow* findOpenPopupWindow(const char* nameNeedle = nullptr) const {
        ImGuiContext* ctx = ImGui::GetCurrentContext();
        if (!ctx) return nullptr;
        for (int i = ctx->OpenPopupStack.Size - 1; i >= 0; --i) {
            ImGuiWindow* w = ctx->OpenPopupStack[i].Window;
            if (w && (!nameNeedle || std::string(w->Name).find(nameNeedle) != std::string::npos)) {
                return w;
            }
        }
        return nullptr;
    }

    void renderEditorFrame(FactoryNodeEditor& editor,
                           bool openNodeContextMenu = false,
                           uint64_t contextNodeId = 0,
                           bool drawGlobalsPanel = true) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1280, 720));
        ImGui::Begin("EditorHost", nullptr, ImGuiWindowFlags_NoDecoration);
        if (openNodeContextMenu) {
            ImGui::PushID(editor.getName().c_str());
            openEditorNodeContextMenu(editor, contextNodeId);
            ImGui::OpenPopup("Node Context Menu");
            ImGui::PopID();
        }
        editor.draw();
        ImGui::End();

        const ImGuiWindowFlags helperFlags = ImGuiWindowFlags_NoFocusOnAppearing;

        ImGui::SetNextWindowPos(ImVec2(1280, 0));
        ImGui::SetNextWindowSize(ImVec2(320, 720));
        if (ImGui::Begin("Inspector###panel_inspector", nullptr, helperFlags)) {
            editor.drawInspectorPanel();
        }
        ImGui::End();

        ImGui::SetNextWindowPos(ImVec2(1280, 720));
        ImGui::SetNextWindowSize(ImVec2(320, 320));
        if (ImGui::Begin("Totals & Balance###panel_totals", nullptr, helperFlags)) {
            editor.drawTotalsPanel();
        }
        ImGui::End();

        if (drawGlobalsPanel) {
            ImGui::SetNextWindowPos(ImVec2(1600, 0));
            ImGui::SetNextWindowSize(ImVec2(320, 720));
            if (ImGui::Begin("Project Globals###panel_globals", nullptr, helperFlags)) {
                editor.drawGlobalsPanel();
            }
            ImGui::End();
        } else {
            editor.commitActiveGlobalParamEdit();
        }

        ImGui::Render();
    }

    void selectComboNextItem(FactoryNodeEditor& editor) {
        ImGuiIO& io = ImGui::GetIO();
        const ImGuiConfigFlags prevFlags = io.ConfigFlags;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        renderEditorFrame(editor); // settle appearing popup
        io.AddKeyEvent(ImGuiKey_DownArrow, true);
        renderEditorFrame(editor);
        io.AddKeyEvent(ImGuiKey_DownArrow, false);
        renderEditorFrame(editor);
        io.AddKeyEvent(ImGuiKey_Enter, true);
        renderEditorFrame(editor);
        io.AddKeyEvent(ImGuiKey_Enter, false);
        renderEditorFrame(editor);
        io.ConfigFlags = prevFlags;
    }

    ImVec2 getNodeCenterScreenPos(FactoryNodeEditor& editor, uint64_t nodeId) const {
        ax::NodeEditor::SetCurrentEditor(editor.getContext());
        const Node* node = editor.getGraph()->getNode(nodeId);
        const ImVec2 pos = node ? ImVec2(node->position.x, node->position.y) : ImVec2(0.0f, 0.0f);
        const ImVec2 sz = node ? ImVec2(node->size.x, node->size.y) : ImVec2(0.0f, 0.0f);
        return ax::NodeEditor::CanvasToScreen(ImVec2(pos.x + sz.x * 0.5f, pos.y + sz.y * 0.5f));
    }

    std::string formatEditorPinRateText(const FactoryNodeEditor& editor, const Port& port) const {
        return editor.formatPinRateText(port);
    }

    std::string buildEditorPinTooltipText(const FactoryNodeEditor& editor, const Port& port,
                                          const Resource& res, bool hasExcess) const {
        return editor.buildPinTooltipText(port, res, hasExcess);
    }

    std::string formatEditorLinkRateText(const FactoryNodeEditor& editor, const Connection& conn) const {
        return editor.formatLinkRateText(conn);
    }

    std::string buildEditorNodeTooltipText(const FactoryNodeEditor& editor, const Node& node) const {
        const auto* eval = editor.getGraph()->getNodeEval(node.id);
        const auto* metrics = editor.getSolver()->getNodeMetrics(node.id);
        return editor.buildNodeTooltipText(node, eval, metrics);
    }

    std::string getPinConstraintBuffer(const FactoryNodeEditor& editor) const {
        return editor.m_contextPinConstraintBuf;
    }

    void openEditorMachineConstraintPopover(FactoryNodeEditor& editor, uint64_t nodeId, const ImVec2& pos) const {
        editor.openMachineConstraintPopover(nodeId, pos);
    }

    size_t getLastRecipePickerDrawnRows(const FactoryNodeEditor& editor) const {
        return editor.m_lastRecipePickerDrawnRows;
    }

    size_t getRecipePickerRowMetaEvals(const FactoryNodeEditor& editor) const {
        return editor.m_recipeSearchState.stats().row_meta_evaluations;
    }

    std::string getRecipePickerSearchBuffer(const FactoryNodeEditor& editor) const {
        return editor.m_recipePicker.searchBuffer;
    }

    void drawRecipePickerPopupFrame(FactoryNodeEditor& editor, bool openPopupThisFrame) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(1280, 720));
        ImGui::Begin("EditorHost", nullptr, ImGuiWindowFlags_NoDecoration);
        ax::NodeEditor::SetCurrentEditor(editor.getContext());
        ax::NodeEditor::Begin(editor.getName().c_str());
        if (openPopupThisFrame) {
            ax::NodeEditor::Suspend();
            ImGui::OpenPopup("Create new node");
            ax::NodeEditor::Resume();
        }
        editor.handlePopups();
        ax::NodeEditor::End();
        ax::NodeEditor::SetCurrentEditor(nullptr);
        ImGui::End();
        ImGui::Render();
    }
};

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

// -----------------------------------------------------------------------------
// User Issue 1 Tests: Canonical path matching & title disambiguation
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, ValidateNewEditor_AllowsSameStemInDifferentDirectories) {
    Application app;

    fs::path fileA = dirA / "project.fpp";
    fs::path fileB = dirB / "project.fpp";

    // Create fileA
    app.createNewEditor("", fileA, "project", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    // Opening fileB with the identical stem name ("project") in a different folder MUST be allowed
    bool canOpenB = app.validateNewEditor("project", fileB);
    EXPECT_TRUE(canOpenB);

    // Actually create fileB
    app.createNewEditor("", fileB, "project", false);
    EXPECT_EQ(app.getEditorCount(), 2);
}

TEST_F(ApplicationLifecycleTest, ValidateNewEditor_RejectsDuplicateCanonicalPath) {
    Application app;

    fs::path fileA = dirA / "project.fpp";
    app.createNewEditor("", fileA, "project", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    // Attempting to open the exact same file path again MUST be rejected
    bool canOpenSame = app.validateNewEditor("project", fileA);
    EXPECT_FALSE(canOpenSame);

    // Even with a different name argument, the same path must be rejected
    bool canOpenSameDifferentName = app.validateNewEditor("different_name", fileA);
    EXPECT_FALSE(canOpenSameDifferentName);
}

TEST_F(ApplicationLifecycleTest, ValidateNewEditor_RejectsInvalidLocation) {
    Application app;

    // Empty path
    EXPECT_FALSE(app.validateNewEditor("test", ""));

    // Path in a nonexistent parent folder
    fs::path nonExistent = tempRoot / "does_not_exist_xyz" / "test.fpp";
    EXPECT_FALSE(app.validateNewEditor("test", nonExistent));
}

TEST_F(ApplicationLifecycleTest, CloseEditorByName_MatchesCanonicalPathAndDisambiguates) {
    Application app;

    fs::path fileA = dirA / "common.fpp";
    fs::path fileB = dirB / "common.fpp";

    app.createNewEditor("", fileA, "common", false);
    app.createNewEditor("", fileB, "common", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    // Close specifically fileA by passing its path
    app.closeEditorByName(fileA.string());
    EXPECT_EQ(app.getEditorCount(), 1);

    // Remaining editor should be fileB
    auto* remaining = app.getEditor(0);
    ASSERT_NE(remaining, nullptr);
    EXPECT_EQ(fs::weakly_canonical(remaining->getProjectFilePath()), fs::weakly_canonical(fileB));

    // Fallback: close by stem name
    app.closeEditorByName("common");
    EXPECT_EQ(app.getEditorCount(), 0);
}

TEST_F(ApplicationLifecycleTest, TabTitleDisambiguation_IncludesParentFolderWhenStemsMatch) {
    Application app;

    fs::path fileA = dirA / "factory.fpp";
    fs::path fileB = dirB / "factory.fpp";
    fs::path fileC = dirA / "unique.fpp";

    app.createNewEditor("", fileA, "factory", false);
    app.createNewEditor("", fileB, "factory", false);
    app.createNewEditor("", fileC, "unique", false);
    ASSERT_EQ(app.getEditorCount(), 3);

    // Test real Application::getTabTitle
    EXPECT_EQ(app.getTabTitle(0), "factory (dirA)");
    EXPECT_EQ(app.getTabTitle(1), "factory (dirB)");
    EXPECT_EQ(app.getTabTitle(2), "unique");
}

TEST_F(ApplicationLifecycleTest, TabTitleDisambiguation_HandlesIdenticalParentFolderNames) {
    Application app;

    fs::path fileA = tempRoot / "instance1" / "projects" / "myproj" / "1.fpp";
    fs::path fileB = tempRoot / "instance2" / "projects" / "myproj" / "1.fpp";
    fs::create_directories(fileA.parent_path());
    fs::create_directories(fileB.parent_path());

    app.createNewEditor("", fileA, "1", false);
    app.createNewEditor("", fileB, "1", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    EXPECT_EQ(app.getTabTitle(0), "1 (instance1/projects/myproj)");
    EXPECT_EQ(app.getTabTitle(1), "1 (instance2/projects/myproj)");
}

TEST_F(ApplicationLifecycleTest, TabTitleDisambiguation_MultipleCollisionsDifferentDepths) {
    Application app;

    fs::path fileA = tempRoot / "instance1" / "projects" / "myproj" / "1.fpp";
    fs::path fileB = tempRoot / "instance2" / "projects" / "myproj" / "1.fpp";
    fs::path fileC = tempRoot / "instance3" / "other" / "myproj" / "1.fpp";
    fs::create_directories(fileA.parent_path());
    fs::create_directories(fileB.parent_path());
    fs::create_directories(fileC.parent_path());

    app.createNewEditor("", fileA, "1", false);
    app.createNewEditor("", fileB, "1", false);
    app.createNewEditor("", fileC, "1", false);
    ASSERT_EQ(app.getEditorCount(), 3);

    EXPECT_EQ(app.getTabTitle(0), "1 (instance1/projects/myproj)");
    EXPECT_EQ(app.getTabTitle(1), "1 (instance2/projects/myproj)");
    EXPECT_EQ(app.getTabTitle(2), "1 (other/myproj)");
}

TEST_F(ApplicationLifecycleTest, EmptyProjectPath_WindowIdCollisionAvoidance) {
    Application app;

    // Validate that creating an editor with a valid location does not collide with empty paths
    fs::path fileA = dirA / "project.fpp";
    EXPECT_TRUE(app.validateNewEditor("project", fileA));

    app.createNewEditor("", fileA, "project", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    // Verify empty path is rejected by validation
    EXPECT_FALSE(app.validateNewEditor("empty", ""));
}

// -----------------------------------------------------------------------------
// User Issue 3 Tests: Docking persistence & Reset Window Layout
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, ResetWindowLayout_ClearsLayoutFileAndRequestsReset) {
    Application app;

    fs::path iniPath = getExecutableDirectory().value_or(fs::current_path()) / "docking_layout.ini";
    std::string iniStr = iniPath.string();
    ImGui::GetIO().IniFilename = iniStr.c_str();

    // Create a mock docking_layout.ini
    {
        std::ofstream out(iniPath);
        out << "[Window][DockSpace]\nPos=0,0\nSize=1920,1080\n";
    }
    ASSERT_TRUE(fs::exists(iniPath));

    // Execute reset layout
    app.resetWindowLayout();

    // Verify reset was requested and the file on disk was cleared/deleted
    EXPECT_TRUE(app.isResetLayoutRequested());
    EXPECT_FALSE(fs::exists(iniPath));
    ImGui::GetIO().IniFilename = nullptr;
}

// -----------------------------------------------------------------------------
// User Issue 4 Tests: Multi-tab close handling (group 'X')
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, MultiTabClose_ClosesCleanTabsDirectly) {
    Application app;

    fs::path file1 = dirA / "clean1.fpp";
    fs::path file2 = dirA / "clean2.fpp";
    app.createNewEditor("", file1, "clean1", false);
    app.createNewEditor("", file2, "clean2", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    ASSERT_FALSE(app.getEditor(0)->isDirty());
    ASSERT_FALSE(app.getEditor(1)->isDirty());

    // Execute handleCloseEditors for all clean tabs
    app.handleCloseEditors({0, 1});

    EXPECT_EQ(app.getEditorCount(), 0);
    EXPECT_FALSE(app.isUnsavedChangesDialogOpen());
}

TEST_F(ApplicationLifecycleTest, MultiTabClose_QueuesDirtyTabsForConfirmation) {
    Application app;

    fs::path fileClean = dirA / "clean.fpp";
    fs::path fileDirty = dirA / "dirty.fpp";
    app.createNewEditor("", fileClean, "clean", false);
    app.createNewEditor("", fileDirty, "dirty", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    app.getEditor(1)->setDirty(true);
    ASSERT_FALSE(app.getEditor(0)->isDirty());
    ASSERT_TRUE(app.getEditor(1)->isDirty());

    // Execute handleCloseEditors: clean tab closes immediately, dirty tab prompts
    app.handleCloseEditors({0, 1});

    // Clean editor is closed, dirty editor remains and unsaved changes dialog is open
    EXPECT_EQ(app.getEditorCount(), 1);
    EXPECT_EQ(app.getEditor(0)->getName(), "dirty");
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    ASSERT_EQ(app.getEditorsToClose().size(), 1);
    EXPECT_EQ(app.getEditorsToClose()[0]->getName(), "dirty");
}

TEST_F(ApplicationLifecycleTest, MultiTabClose_UnsortedIndicesHandledSafely) {
    Application app;

    fs::path file1 = dirA / "clean1.fpp";
    fs::path file2 = dirA / "clean2.fpp";
    fs::path file3 = dirA / "dirty.fpp";
    app.createNewEditor("", file1, "clean1", false);
    app.createNewEditor("", file2, "clean2", false);
    app.createNewEditor("", file3, "dirty", false);
    ASSERT_EQ(app.getEditorCount(), 3);

    app.getEditor(2)->setDirty(true);

    // Pass indices in reverse/unsorted order: {2, 0, 1}
    app.handleCloseEditors({2, 0, 1});

    EXPECT_EQ(app.getEditorCount(), 1);
    EXPECT_EQ(app.getEditor(0)->getName(), "dirty");
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    ASSERT_EQ(app.getEditorsToClose().size(), 1);
    EXPECT_EQ(app.getEditorsToClose()[0]->getName(), "dirty");
}

// -----------------------------------------------------------------------------
// Fix 1.10 Tests: Native File Dialog Thread Safety in Settings & GameData Editor
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, SettingsEditor_FolderDialogTransferAndConcurrencyGuard) {
    SettingsEditor settingsEditor;

    EXPECT_FALSE(settingsEditor.isFolderDialogRunning());

    // Simulate folder dialog completion on a worker thread
    std::string testPath = (dirA / "custom_projects").string();
    std::thread worker([&settingsEditor, testPath]() {
        settingsEditor.simulateFolderDialogResult("DEFAULT_PROJECT", testPath);
    });
    worker.join();

    // Verify that the background thread updated the dialog state safely
    EXPECT_FALSE(settingsEditor.isFolderDialogRunning());

    // Simulate a frame render to consume the result safely on the main thread
    ImGui::NewFrame();
    settingsEditor.setOpen(true);
    settingsEditor.draw();
    ImGui::EndFrame();

    EXPECT_EQ(settingsEditor.getDefaultProjectPathBuffer(), testPath);
}

// -----------------------------------------------------------------------------
// User Issue 2 Tests: Frame Pacing & Animation Polish (Batch 4)
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, NotificationManager_HasActiveNotifications) {
    NotificationManager& nm = NotificationManager::instance();
    nm.clearNotifications();
    EXPECT_FALSE(nm.hasActiveNotifications());

    nm.addNotification("Test Title", "Test Message", NotificationType::Info, 5.0f);
    EXPECT_TRUE(nm.hasActiveNotifications());

    nm.clearNotifications();
    EXPECT_FALSE(nm.hasActiveNotifications());
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_HasActiveAnimations_FlowAndNavigation) {
    GameData gameData;
    fs::path testFile = dirA / "anim_test.fpp";
    FactoryNodeEditor editor(gameData, testFile, "anim_test");

    // Initially no animations
    EXPECT_FALSE(editor.hasActiveAnimations());

    // showFlow() activates flow animation
    editor.showFlow();
    EXPECT_TRUE(editor.hasActiveAnimations());
    EXPECT_GT(editor.getFlowAnimationUntil(), glfwGetTime());

    // Clear flow animation deadline
    editor.setFlowAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_FALSE(editor.hasActiveAnimations());

    // fitView() activates navigation animation
    editor.fitView();
    EXPECT_TRUE(editor.hasActiveAnimations());
    EXPECT_GT(editor.getNavigationAnimationUntil(), glfwGetTime());

    // Expiring navigation animation returns false
    editor.setNavigationAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_FALSE(editor.hasActiveAnimations());

    // Both timers can be evaluated independently
    editor.setFlowAnimationUntil(glfwGetTime() + 10.0);
    editor.setNavigationAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_TRUE(editor.hasActiveAnimations());

    editor.setFlowAnimationUntil(glfwGetTime() - 1.0);
    editor.setNavigationAnimationUntil(glfwGetTime() + 10.0);
    EXPECT_TRUE(editor.hasActiveAnimations());

    editor.setNavigationAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_FALSE(editor.hasActiveAnimations());
}

TEST_F(ApplicationLifecycleTest, Application_HasActiveAnimations_AggregatesNotificationsAndEditors) {
    Application app;
    NotificationManager& nm = NotificationManager::instance();
    nm.clearNotifications();

    // No notifications and no editors -> false
    EXPECT_FALSE(app.hasActiveAnimations());

    // Notification active -> true
    nm.addNotification("Saved", "Project saved", NotificationType::Success);
    EXPECT_TRUE(app.hasActiveAnimations());

    // Notification cleared -> false
    nm.clearNotifications();
    EXPECT_FALSE(app.hasActiveAnimations());

    // Create an editor (which automatically saves and posts a "Project Saved" notification)
    fs::path fileA = dirA / "project_a.fpp";
    app.createNewEditor("", fileA, "project_a", false);
    ASSERT_EQ(app.getEditorCount(), 1);
    EXPECT_TRUE(app.hasActiveAnimations()); // Active due to save toast
    nm.clearNotifications();
    EXPECT_FALSE(app.hasActiveAnimations());

    // Start animation on editor 0
    auto* editor0 = app.getEditor(0);
    ASSERT_NE(editor0, nullptr);
    editor0->showFlow();
    EXPECT_TRUE(app.hasActiveAnimations());

    // Expire editor 0 animation -> false
    editor0->setFlowAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_FALSE(app.hasActiveAnimations());

    // Create second editor
    fs::path fileB = dirB / "project_b.fpp";
    app.createNewEditor("", fileB, "project_b", false);
    ASSERT_EQ(app.getEditorCount(), 2);
    EXPECT_TRUE(app.hasActiveAnimations()); // Active due to save toast on project_b
    nm.clearNotifications();
    EXPECT_FALSE(app.hasActiveAnimations());

    auto* editor1 = app.getEditor(1);
    ASSERT_NE(editor1, nullptr);
    editor1->fitView();
    EXPECT_TRUE(app.hasActiveAnimations());

    // Both editors active simultaneously
    editor0->setFlowAnimationUntil(glfwGetTime() + 10.0);
    EXPECT_TRUE(app.hasActiveAnimations());

    // Editor 1 expires, but Editor 0 still active -> true
    editor1->setNavigationAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_TRUE(app.hasActiveAnimations());

    // Editor 0 expires -> false
    editor0->setFlowAnimationUntil(glfwGetTime() - 1.0);
    EXPECT_FALSE(app.hasActiveAnimations());
}

TEST_F(ApplicationLifecycleTest, FramePacing_IconifiedWindowSuppressesAnimationAwakeState) {
    Application app;
    NotificationManager& nm = NotificationManager::instance();
    nm.clearNotifications();
    nm.addNotification("Alert", "Something happened", NotificationType::Warning);
    ASSERT_TRUE(app.hasActiveAnimations());

    constexpr double IDLE_THRESHOLD_SECONDS = 0.5;
    double currentTime = 100.0;
    double lastActivityTime = 90.0; // 10s ago

    // Normal un-minimized window: animation keeps awake (not idle)
    bool isIconified = false;
    bool wasIdle = common::FramePacer::shouldBeIdle(isIconified, app.hasActiveAnimations(), currentTime, lastActivityTime, IDLE_THRESHOLD_SECONDS);
    EXPECT_FALSE(wasIdle);

    // Minimized (iconified) window: animation does NOT keep awake (forced idle)
    isIconified = true;
    wasIdle = common::FramePacer::shouldBeIdle(isIconified, app.hasActiveAnimations(), currentTime, lastActivityTime, IDLE_THRESHOLD_SECONDS);
    EXPECT_TRUE(wasIdle);
}

TEST_F(ApplicationLifecycleTest, DebugInfo_PopulatesLastSolverStatus) {
    Application app;
    app.createNewEditor("", dirA / "debug_info_test.fpp", "debug_info_test", false);
    auto* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);

    const auto& debugInfo = editor->getDebugInfo();
    // Verify lastSolverStatus is non-empty and correctly populated from the solver
    EXPECT_FALSE(debugInfo.lastSolverStatus.empty());
    EXPECT_EQ(debugInfo.lastSolverStatus, "SUCCESS");
}

TEST_F(ApplicationLifecycleTest, DirtyTabClose_UnsavedChangesModalPersistsAcrossFrames) {
    Application app;
    fs::path fileDirty = dirA / "dirty.fpp";
    app.createNewEditor("", fileDirty, "dirty", false);
    ASSERT_EQ(app.getEditorCount(), 1);
    app.getEditor(0)->setDirty(true);

    // Initial render frame
    ImGui::NewFrame();
    app.draw();
    ImGui::EndFrame();

    // Trigger tab close for tab 0
    app.handleCloseEditors({0});

    // Frame 1 after close request: modal should open
    ImGui::NewFrame();
    app.draw();
    int stackSize1 = ImGui::GetCurrentContext()->OpenPopupStack.Size;
    ImGui::EndFrame();

    // Frame 2: modal should STILL be open
    ImGui::NewFrame();
    app.draw();
    int stackSize2 = ImGui::GetCurrentContext()->OpenPopupStack.Size;
    bool isOpenAny = ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
    ImGui::EndFrame();

    EXPECT_EQ(stackSize1, 1);
    EXPECT_EQ(stackSize2, 1);
    EXPECT_TRUE(isOpenAny);
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
}

TEST_F(ApplicationLifecycleTest, DirtyTabClose_RequestCloseEditor_ModalPersistsAcrossFrames) {
    Application app;
    fs::path fileDirty = dirA / "dirty_ctrl_w.fpp";
    app.createNewEditor("", fileDirty, "dirty_ctrl_w", false);
    ASSERT_EQ(app.getEditorCount(), 1);
    app.getEditor(0)->setDirty(true);

    // Initial frame
    ImGui::NewFrame();
    app.draw();
    ImGui::EndFrame();

    // Trigger close via requestCloseEditor (equivalent to Ctrl+W / Close Active)
    app.closeEditorByName("dirty_ctrl_w");

    // Frame 1: Modal should open
    ImGui::NewFrame();
    app.draw();
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    ImGui::EndFrame();

    // Frame 2: Modal must remain open and not be dismissed by SetNextWindowFocus
    ImGui::NewFrame();
    app.draw();
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    EXPECT_TRUE(ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup));
    ImGui::EndFrame();
}

TEST_F(ApplicationLifecycleTest, DirtyTabClose_MultipleDirtyTabs_QueueAdvancesSmoothly) {
    Application app;
    fs::path fileDirty1 = dirA / "dirty1.fpp";
    fs::path fileDirty2 = dirA / "dirty2.fpp";
    app.createNewEditor("", fileDirty1, "dirty1", false);
    app.createNewEditor("", fileDirty2, "dirty2", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    app.getEditor(0)->setDirty(true);
    app.getEditor(1)->setDirty(true);

    // Trigger close for both dirty tabs (group 'X' or Close All)
    app.handleCloseEditors({0, 1});
    EXPECT_EQ(app.getEditorsToClose().size(), 2);
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());

    // Frame 1
    ImGui::NewFrame();
    app.draw();
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    EXPECT_EQ(app.getEditorsToClose().front()->getName(), "dirty1");
    ImGui::EndFrame();

    // Simulate user handling first editor (e.g. Discard or Save)
    app.closeEditor(0);
    // Queue should now have dirty2 as the front editor
    ASSERT_EQ(app.getEditorCount(), 1);
    EXPECT_EQ(app.getEditor(0)->getName(), "dirty2");
}

TEST_F(ApplicationLifecycleTest, Issue1_16_CorruptedProjectFile_AbortsLoadAndDoesNotClobberDisk) {
    Application app;
    fs::path corruptedFile = dirA / "bad.fpp";
    std::string badContent = "{ invalid_json: true, trailing ";
    {
        std::ofstream out(corruptedFile);
        out << badContent;
    }

    // Try to open corrupted project file in Application
    app.createNewEditor("", corruptedFile, "bad", false);

    // Tab creation must be aborted
    EXPECT_EQ(app.getEditorCount(), 0);

    // File on disk must NOT be overwritten or corrupted with empty graph
    std::ifstream in(corruptedFile);
    std::string currentContent((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    EXPECT_EQ(currentContent, badContent);

    // Also verify direct FactoryNodeEditor refuses to save when load failed
    GameDataManager gdm;
    FactoryNodeEditor directEditor(gdm.current(), corruptedFile, "bad");
    EXPECT_FALSE(directEditor.isLoadedSuccessfully());
    EXPECT_FALSE(directEditor.save());
    EXPECT_FALSE(directEditor.saveAs(corruptedFile.string(), SaveAsMode::SwitchToNewFile));

    // Still not clobbered
    std::ifstream in2(corruptedFile);
    std::string contentAfterSave((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
    EXPECT_EQ(contentAfterSave, badContent);
}

TEST_F(ApplicationLifecycleTest, ProjectFormatVersion_RejectsNewerAndMissingVersionsWithoutClobberingDisk) {
    Application app;

    auto verifyRejected = [&](const fs::path& filePath, const std::string& content, const std::string& expectedErrorSubstr) {
        {
            std::ofstream out(filePath);
            ASSERT_TRUE(out.is_open());
            out << content;
        }

        NotificationManager::instance().clearNotifications();
        app.createNewEditor("", filePath, filePath.stem().string(), false);
        EXPECT_EQ(app.getEditorCount(), 0);

        const auto& notifications = NotificationManager::instance().getNotifications();
        ASSERT_FALSE(notifications.empty());
        EXPECT_EQ(notifications.back().type, NotificationType::Error);
        EXPECT_EQ(notifications.back().title, "Error Loading Project");
        EXPECT_NE(notifications.back().message.find(expectedErrorSubstr), std::string::npos)
            << "Actual notification: " << notifications.back().message;

        std::ifstream in(filePath);
        std::string currentContent((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        EXPECT_EQ(currentContent, content);
    };

    const int newerVersion = ProjectIO::kFormatVersion + 1;
    const std::string newerContent =
        "{\n  \"format_version\": " + std::to_string(newerVersion) +
        ",\n  \"editor_settings\": {},\n  \"graph_data\": {\"nodes\": [], \"connections\": []}\n}\n";
    verifyRejected(dirA / "newer_format.fpp", newerContent, "newer than supported version");

    const std::string unversionedContent =
        "{\n  \"editor_settings\": {},\n  \"graph_data\": {\"nodes\": [], \"connections\": []}\n}\n";
    verifyRejected(dirA / "unversioned.fpp", unversionedContent, "missing 'format_version'");
}

TEST_F(ApplicationLifecycleTest, Issue1_9_1_20_SaveActiveEditor_EmptyPathOpensSaveDialog) {
    Application app;
    GameDataManager gdm;
    addEditorDirectly(app, std::make_unique<FactoryNodeEditor>(gdm.current(), "", "Untitled"));

    EXPECT_FALSE(app.isSaveDialogOpen());

    // Attempt to save active untitled editor (Ctrl+S behavior)
    bool saved = app.saveActiveEditor();

    // Must return false and trigger save dialog
    EXPECT_FALSE(saved);
    EXPECT_TRUE(app.isSaveDialogOpen());

    // Verify empty path was NOT added to RecentFiles
    const auto& recents = RecentFiles::instance().getFiles();
    for (const auto& f : recents) {
        EXPECT_FALSE(f.empty());
    }
}

TEST_F(ApplicationLifecycleTest, Issue1_9_1_20_SaveActiveEditor_ValidPathSavesSuccessfully) {
    Application app;
    fs::path validFile = dirA / "valid.fpp";
    app.createNewEditor("", validFile, "valid", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    app.getEditor(0)->setDirty(true);
    EXPECT_TRUE(app.getEditor(0)->isDirty());

    bool saved = app.saveActiveEditor();
    EXPECT_TRUE(saved);
    EXPECT_FALSE(app.getEditor(0)->isDirty());
    EXPECT_FALSE(app.isSaveDialogOpen());
}

class DummyNoRebuildCommand : public Command {
public:
    void execute(FactoryGraph&) override {}
    void undo(FactoryGraph&) override {}
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override { return "Dummy"; }
};

TEST_F(ApplicationLifecycleTest, Issue1_12_QuadtreeRebuildFlag_PreservedAcrossCommands) {
    GameDataManager gdm;
    fs::path testFile = dirA / "quad_test.fpp";
    FactoryNodeEditor editor(gdm.current(), testFile, "quad_test");

    // Initially quadtree needs rebuild is true after constructor
    EXPECT_TRUE(editor.getQuadtreeNeedsRebuild());

    // Executing a command that does NOT require rebuild (needsRebuild = false)
    // should NOT reset m_quadtreeNeedsRebuild to false
    editor.executeCommand(std::make_unique<DummyNoRebuildCommand>());
    EXPECT_TRUE(editor.getQuadtreeNeedsRebuild());

    // Undo should also preserve m_quadtreeNeedsRebuild
    editor.undo();
    EXPECT_TRUE(editor.getQuadtreeNeedsRebuild());

    // Redo should also preserve m_quadtreeNeedsRebuild
    editor.redo();
    EXPECT_TRUE(editor.getQuadtreeNeedsRebuild());
}

TEST_F(ApplicationLifecycleTest, Issue1_10_Autosave_OnlyDirtyWithValidPathAndClampedSettings) {
    AppSettings s = SettingsManager::instance().getSettings();
    s.autoSaveIntervalMinutes = -10;
    SettingsManager::instance().setSettings(s);
    EXPECT_GE(SettingsManager::instance().getSettings().autoSaveIntervalMinutes, 1);

    s.autoSaveIntervalMinutes = 0;
    SettingsManager::instance().setSettings(s);
    EXPECT_GE(SettingsManager::instance().getSettings().autoSaveIntervalMinutes, 1);

    s.autoSaveIntervalMinutes = 100;
    SettingsManager::instance().setSettings(s);
    EXPECT_LE(SettingsManager::instance().getSettings().autoSaveIntervalMinutes, 60);

    // Setup for editor autosave tests
    s.autoSaveEnabled = true;
    s.autoSaveIntervalMinutes = 5;
    SettingsManager::instance().setSettings(s);

    GameDataManager gdm;

    // 1. Clean editor with valid path -> does NOT save when timer expired
    fs::path cleanFile = dirA / "autosave_clean.fpp";
    FactoryNodeEditor editorClean(gdm.current(), cleanFile, "autosave_clean");
    editorClean.setDirty(false);
    editorClean.setNextAutosaveTime(std::chrono::steady_clock::now() - std::chrono::seconds(10));
    ImGui::NewFrame();
    editorClean.draw();
    ImGui::EndFrame();
    EXPECT_FALSE(fs::exists(cleanFile));
    EXPECT_GT(editorClean.getNextAutosaveTime(), std::chrono::steady_clock::now());

    // 2. Dirty editor with empty path -> does NOT save to disk
    FactoryNodeEditor editorEmptyPath(gdm.current(), "", "autosave_empty");
    editorEmptyPath.setDirty(true);
    editorEmptyPath.setNextAutosaveTime(std::chrono::steady_clock::now() - std::chrono::seconds(10));
    ImGui::NewFrame();
    editorEmptyPath.draw();
    ImGui::EndFrame();
    EXPECT_TRUE(editorEmptyPath.isDirty());
    EXPECT_GT(editorEmptyPath.getNextAutosaveTime(), std::chrono::steady_clock::now());

    // 3. Dirty editor with valid path -> DOES save to disk, clears dirty flag, advances timer
    fs::path dirtyFile = dirA / "autosave_dirty.fpp";
    FactoryNodeEditor editorDirty(gdm.current(), dirtyFile, "autosave_dirty");
    editorDirty.setDirty(true);
    editorDirty.setNextAutosaveTime(std::chrono::steady_clock::now() - std::chrono::seconds(10));
    ImGui::NewFrame();
    editorDirty.draw();
    ImGui::EndFrame();
    EXPECT_TRUE(fs::exists(dirtyFile));
    EXPECT_FALSE(editorDirty.isDirty());
    EXPECT_GT(editorDirty.getNextAutosaveTime(), std::chrono::steady_clock::now());
}

TEST_F(ApplicationLifecycleTest, Issue1_15_UnsavedChanges_ApplyToAll_SaveFailureRetainsFailingTabs) {
    Application app;
    fs::path fileGood = dirA / "good.fpp";
    app.createNewEditor("", fileGood, "good", false);

    GameDataManager gdm;
    // Push an untitled tab that cannot be saved to disk
    addEditorDirectly(app, std::make_unique<FactoryNodeEditor>(gdm.current(), "", "UntitledBad"));
    ASSERT_EQ(app.getEditorCount(), 2);

    app.getEditor(0)->setDirty(true);
    app.getEditor(1)->setDirty(true);

    queueEditorsToClose(app, {app.getEditor(0), app.getEditor(1)}, true, true);

    // Trigger Save: editor 0 succeeds, editor 1 has empty path and fails save
    triggerUnsavedChangesSave(app);

    // Quitting was aborted to protect user data
    EXPECT_FALSE(getIsQuitting(app));
    EXPECT_FALSE(getApplyToAll(app));
    // Failing editor was retained in m_editorsToClose and is now the current editor to close
    ASSERT_EQ(app.getEditorsToClose().size(), 1);
    EXPECT_EQ(getCurrentEditorToClose(app), app.getEditor(1)); // Note: good was not closed yet because isQuitting was true
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
}

TEST_F(ApplicationLifecycleTest, Issue1_17_UnsavedChanges_EmptyPathEditor_TriggersSaveAsDialog) {
    Application app;
    GameDataManager gdm;
    addEditorDirectly(app, std::make_unique<FactoryNodeEditor>(gdm.current(), "", "UntitledEmpty"));
    app.getEditor(0)->setDirty(true);

    queueEditorsToClose(app, {app.getEditor(0)}, false, true);

    // Trigger Save on untitled project:
    triggerUnsavedChangesSave(app);

    // Modal is closed, save dialog is triggered, quitting is paused
    EXPECT_TRUE(app.isSaveDialogOpen());
    EXPECT_FALSE(app.isUnsavedChangesDialogOpen());
    EXPECT_FALSE(getIsQuitting(app));
    EXPECT_TRUE(app.getEditorsToClose().empty());
}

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

TEST_F(ApplicationLifecycleTest, Issue23_Shortcuts_DoNotModifyGraphWhenWantTextInputIsTrue) {
    Application app;
    fs::path projFile = dirA / "project.fpp";
    app.createNewEditor("", projFile, "project", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    auto* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    setEditorFocused(*editor, true);

    uint64_t nodeId = editor->getGraph()->addNode("Mine Iron Ore", "mine_ore");
    uint64_t portId = editor->getGraph()->addPort("iron_ore", nodeId);

    editor->executeCommand(std::make_unique<SetPortConstraintCommand>(portId, -1.0, 50.0));
    ASSERT_EQ(getEditorUndoStackSize(*editor), 1u);

    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    io.AddKeyEvent(ImGuiKey_Z, true);
    ImGui::NewFrame();
    io.WantTextInput = true;

    handleApplicationShortcuts(app);

    // With io.WantTextInput true, Ctrl+Z should be ignored by the app shell
    EXPECT_EQ(getEditorUndoStackSize(*editor), 1u);
    ImGui::EndFrame();
}

TEST_F(ApplicationLifecycleTest, Issue24_SaveAsCopyCancellationDoesNotLeakIntoSaveAs) {
    Application app;
    fs::path originalFile = dirA / "original.fpp";
    app.createNewEditor("", originalFile, "original", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    // 1. User triggers "Save a Copy"
    triggerSaveCopy(app);
    EXPECT_TRUE(getIsSaveAsCopy(app));

    // 2. User cancels the dialog
    setSaveDialogCancelled(app, true);
    drawSaveAsDialog(app);

    EXPECT_FALSE(app.isSaveDialogOpen());

    // 3. User triggers "Save As..." with a new path "new_file.fpp"
    triggerSaveAs(app);
    fs::path newFile = dirA / "new_file.fpp";
    setSaveDialogResultPath(app, newFile.string());
    drawSaveAsDialog(app);

    // Expected: Editor switches to newFile because Save As was triggered
    // But due to bug 24, m_isSaveAsCopy was still true from previous cancel!
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), newFile);
}

TEST_F(ApplicationLifecycleTest, Issue25_SaveAs_SavesInitiatingEditorEvenIfActiveEditorSwitched) {
    Application app;
    fs::path fileA = dirA / "ProjectA.fpp";
    fs::path fileB = dirB / "ProjectB.fpp";

    app.createNewEditor("", fileA, "ProjectA", false);
    app.createNewEditor("", fileB, "ProjectB", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    // Tab 0 is active initially
    setActiveEditorIndex(app, 0);

    // Tab 0 initiates "Save As..."
    triggerSaveAs(app);

    // User switches active tab to Tab 1 while dialog is running
    setActiveEditorIndex(app, 1);

    // Dialog completes with target file for Tab 0
    fs::path newFileA = dirA / "ProjectA_v2.fpp";
    setSaveDialogResultPath(app, newFileA.string());
    drawSaveAsDialog(app);

    // Tab 0 should have switched to newFileA
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), newFileA);
    // Tab 1 should still be fileB
    EXPECT_EQ(app.getEditor(1)->getProjectFilePath(), fileB);
}

TEST_F(ApplicationLifecycleTest, Issue26_SaveAs_DoesNotSilentlyDestroyDirtyOpenTabOnCollision) {
    Application app;
    fs::path fileA = dirA / "factory_a.fpp";
    fs::path fileB = dirB / "factory_b.fpp";

    app.createNewEditor("", fileA, "factory_a", false);
    app.createNewEditor("", fileB, "factory_b", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    // Tab 0 has unsaved changes
    app.getEditor(0)->setDirty(true);
    ASSERT_TRUE(app.getEditor(0)->isDirty());

    // Switch to Tab 1
    setActiveEditorIndex(app, 1);
    triggerSaveAs(app);

    // Dialog completes with fileA's path (colliding with dirty Tab 0)
    setSaveDialogResultPath(app, fileA.string());
    drawSaveAsDialog(app);

    // Tab 0 must NOT be silently destroyed or lose its unsaved changes!
    ASSERT_EQ(app.getEditorCount(), 2);
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), fileA);
    EXPECT_TRUE(app.getEditor(0)->isDirty());
}

TEST_F(ApplicationLifecycleTest, Issue27_AutosaveDoesNotFireWhileAwaitingUnsavedChangesConfirmation) {
    Application app;
    fs::path projFile = dirA / "project_dirty.fpp";
    app.createNewEditor("", projFile, "project_dirty", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    auto* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);

    // Initial state: not dirty
    EXPECT_FALSE(editor->isDirty());

    // Mark dirty
    editor->setDirty(true);
    EXPECT_TRUE(editor->isDirty());

    // User requests closing the tab -> opens Unsaved Changes dialog
    requestCloseEditor(app, 0);
    EXPECT_TRUE(app.isUnsavedChangesDialogOpen());
    ASSERT_EQ(app.getEditorsToClose().size(), 1u);

    // Enable autosave and rewind next autosave time to past
    AppSettings settings = SettingsManager::instance().getSettings();
    settings.autoSaveEnabled = true;
    settings.autoSaveIntervalMinutes = 1;
    SettingsManager::instance().setSettings(settings);

    setNextAutosaveTime(*editor, std::chrono::steady_clock::now() - std::chrono::seconds(10));

    // Simulate drawing a frame
    ImGui::NewFrame();
    app.draw();
    ImGui::EndFrame();

    // Editor must still be dirty because autosave was suppressed!
    EXPECT_TRUE(editor->isDirty());
}

TEST_F(ApplicationLifecycleTest, Issue22_RunningDialogPreventsQuitAndSurvivesAppDestruction) {
    auto app = std::make_unique<Application>();
    fs::path projFile = dirA / "project.fpp";
    app->createNewEditor("", projFile, "project", false);

    // Simulate an open dialog being in progress on worker thread
    auto saveState = getSaveDialogState(*app);
    {
        std::lock_guard<std::mutex> lock(saveState->mutex);
        saveState->isRunning = true;
    }

    EXPECT_TRUE(app->hasRunningDialog());

    // Request quit while dialog is running -> must be rejected
    app->requestQuit();
    EXPECT_FALSE(app->isQuitConfirmed());

    // Notification was posted
    EXPECT_TRUE(NotificationManager::instance().hasActiveNotifications());

    // Now simulate application destruction while a detached worker thread is still in flight
    auto appAlive = getAppAlive(*app);
    EXPECT_TRUE(appAlive->load());

    std::atomic<bool> threadFinished = false;
    std::thread workerThread([saveState, appAlive, &threadFinished]() {
        // Wait briefly for app to be destroyed
        while (appAlive->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // App has been destroyed. Access state safely:
        std::lock_guard<std::mutex> lock(saveState->mutex);
        saveState->isRunning = false;
        threadFinished = true;
    });

    // Destroy the application
    app.reset();

    // Verify appAlive became false
    EXPECT_FALSE(appAlive->load());

    // Wait for the worker thread to finish safely without crashing
    workerThread.join();
    EXPECT_TRUE(threadFinished.load());
    EXPECT_FALSE(saveState->isRunning);
}

TEST_F(ApplicationLifecycleTest, SaveAs_AppendsFppExtensionIfMissing) {
    Application app;
    fs::path initialFile = dirA / "initial.fpp";
    app.createNewEditor("", initialFile, "initial", false);
    ASSERT_EQ(app.getEditorCount(), 1);

    triggerSaveAs(app);
    fs::path targetNoExt = dirA / "new_project";
    setSaveDialogResultPath(app, targetNoExt.string());
    drawSaveAsDialog(app);

    fs::path expectedFile = dirA / "new_project.fpp";
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), expectedFile);
    EXPECT_EQ(app.getEditor(0)->getName(), "new_project");
    EXPECT_TRUE(fs::exists(expectedFile));
    EXPECT_FALSE(fs::exists(targetNoExt));
}

TEST_F(ApplicationLifecycleTest, SaveAs_NormalizesVariationsOfFppExtension) {
    Application app;
    fs::path initialFile = dirA / "initial.fpp";
    app.createNewEditor("", initialFile, "initial", false);

    // 1. Existing .fpp remains .fpp (not .fpp.fpp)
    triggerSaveAs(app);
    fs::path targetFpp = dirA / "regular.fpp";
    setSaveDialogResultPath(app, targetFpp.string());
    drawSaveAsDialog(app);
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), targetFpp);
    EXPECT_TRUE(fs::exists(targetFpp));

    // 2. Trailing dot becomes .fpp (not ..fpp)
    triggerSaveAs(app);
    fs::path targetTrailingDot = dirA / "trailing_dot.";
    setSaveDialogResultPath(app, targetTrailingDot.string());
    drawSaveAsDialog(app);
    fs::path expectedDot = dirA / "trailing_dot.fpp";
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), expectedDot);
    EXPECT_TRUE(fs::exists(expectedDot));

    // 3. Uppercase .FPP is normalized to lowercase .fpp
    triggerSaveAs(app);
    fs::path targetUpper = dirA / "uppercase.FPP";
    setSaveDialogResultPath(app, targetUpper.string());
    drawSaveAsDialog(app);
    fs::path expectedUpper = dirA / "uppercase.fpp";
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), expectedUpper);
    EXPECT_TRUE(fs::exists(expectedUpper));

    // 4. Dotted filename without .fpp has .fpp appended
    triggerSaveAs(app);
    fs::path targetDotted = dirA / "my.factory.v1";
    setSaveDialogResultPath(app, targetDotted.string());
    drawSaveAsDialog(app);
    fs::path expectedDotted = dirA / "my.factory.v1.fpp";
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), expectedDotted);
    EXPECT_TRUE(fs::exists(expectedDotted));
}

TEST_F(ApplicationLifecycleTest, FactoryNodeEditor_SaveAs_AppendsFppExtension) {
    Application app;
    fs::path initialFile = dirA / "initial.fpp";
    app.createNewEditor("", initialFile, "initial", false);

    auto* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);

    fs::path directSave = dirA / "direct_save";
    bool success = editor->saveAs(directSave, SaveAsMode::SwitchToNewFile);
    EXPECT_TRUE(success);

    fs::path expectedDirect = dirA / "direct_save.fpp";
    EXPECT_EQ(editor->getProjectFilePath(), expectedDirect);
    EXPECT_EQ(editor->getName(), "direct_save");
    EXPECT_TRUE(fs::exists(expectedDirect));
    EXPECT_FALSE(fs::exists(directSave));
}

TEST_F(ApplicationLifecycleTest, SaveAs_DetectsCollisionWhenTargetOmitsExtension) {
    Application app;
    fs::path fileA = dirA / "target.fpp";
    fs::path fileB = dirB / "source.fpp";

    app.createNewEditor("", fileA, "target", false);
    app.createNewEditor("", fileB, "source", false);
    ASSERT_EQ(app.getEditorCount(), 2);

    // Make Tab 0 dirty
    auto* editorA = app.getEditor(0);
    uint64_t nodeId = editorA->getGraph()->addNode("Mine Iron Ore", "mine_ore");
    uint64_t portId = editorA->getGraph()->addPort("iron_ore", nodeId);
    editorA->executeCommand(std::make_unique<SetPortConstraintCommand>(portId, -1.0, 50.0));
    ASSERT_TRUE(editorA->isDirty());

    // Switch to Tab 1
    setActiveEditorIndex(app, 1);

    // User triggers Save As with path "target" (omitting .fpp) which should collide with Tab 0's target.fpp
    triggerSaveAs(app);
    fs::path targetNoExt = dirA / "target";
    setSaveDialogResultPath(app, targetNoExt.string());
    drawSaveAsDialog(app);

    // Overwrite must be blocked because Tab 0 has dirty changes at target.fpp
    EXPECT_EQ(app.getEditorCount(), 2);
    EXPECT_EQ(app.getEditor(0)->getProjectFilePath(), fileA);
    EXPECT_EQ(app.getEditor(1)->getProjectFilePath(), fileB);
    EXPECT_TRUE(NotificationManager::instance().hasActiveNotifications());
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

// -----------------------------------------------------------------------------
// Step 4c Integration Tests: IconCache FramePacer Wakeup, Settings UI & Clipped Picker
// -----------------------------------------------------------------------------

TEST_F(ApplicationLifecycleTest, Application_HasActiveAnimationsReflectsIconCacheBusy) {
    struct IconCacheGuard {
        ~IconCacheGuard() { IconCache::instance().shutdown(); }
    } cacheGuard;

    Application app;
    EXPECT_FALSE(app.hasActiveAnimations());

    // Enqueue a batch of icon lookups in IconCache; while workers/ready queue are non-empty,
    // Application::hasActiveAnimations() must report true so FramePacer stays awake.
    IconCache::instance().beginFrame(1);
    for (int i = 0; i < 64; ++i) {
        IconCache::instance().get({"busy_test_pkg", IconKind::Resource, "item_" + std::to_string(i), "Item"});
    }
    EXPECT_TRUE(IconCache::instance().busy());
    EXPECT_TRUE(app.hasActiveAnimations());

    // Drain ready queue across frames until idle.
    uint64_t frame = 2;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (IconCache::instance().busy() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        IconCache::instance().beginFrame(frame++);
    }
    EXPECT_FALSE(IconCache::instance().busy());
    EXPECT_FALSE(app.hasActiveAnimations());
}

TEST_F(ApplicationLifecycleTest, SettingsEditor_IconFallbackRemovesDeletedPacksAndPersistsOrder) {
    const fs::path gdRoot = tempRoot / "game_data";
    auto writeMinimalManifest = [&](const std::string& dirName, const std::string& gameId, const std::string& gameName) {
        const fs::path p = gdRoot / dirName / "game.json";
        const std::string json =
            "{\"schema_version\":4,\"game\":{\"id\":\"" + gameId + "\",\"name\":\"" + gameName +
            "\"},\"units\":{\"recipe_time\":\"s\",\"default_rate\":\"s\"},"
            "\"resources\":[{\"id\":\"ore\",\"name\":\"Ore\"}],"
            "\"machines\":[{\"id\":\"m\",\"name\":\"M\",\"categories\":[\"c\"]}],"
            "\"recipes\":[{\"id\":\"r\",\"category\":\"c\",\"time\":1,\"in\":[[\"ore\",1]],\"out\":[[\"ore\",1]]}]}";
        ASSERT_TRUE(atomicWriteFile(p, json));
    };

    writeMinimalManifest("alpha", "alpha", "Alpha Game");
    writeMinimalManifest("beta", "beta", "Beta Game");

    const AppSettings orig = SettingsManager::instance().getSettings();
    const fs::path settingsPath =
        getExecutableDirectory().value_or(fs::current_path()) / "app_settings.json";
    std::optional<std::string> origFileContent;
    if (fs::exists(settingsPath)) {
        std::ifstream ifs(settingsPath, std::ios::binary);
        origFileContent = std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    struct Guard {
        AppSettings origSettings;
        fs::path path;
        std::optional<std::string> origContent;
        ~Guard() {
            IconCache::instance().shutdown();
            SettingsManager::instance().setSettings(origSettings);
            std::error_code ec;
            if (origContent.has_value()) {
                atomicWriteFile(path, *origContent);
            } else {
                fs::remove(path, ec);
            }
        }
    } guard{orig, settingsPath, origFileContent};

    // Start with a deleted pack ("deleted_pack") in saved order.
    AppSettings s = orig;
    s.gameDataPath = gdRoot;
    s.iconFallback.enabled = false;
    s.iconFallback.order = {"deleted_pack", "beta", "alpha"};
    SettingsManager::instance().setSettings(s);

    SettingsEditor editor;
    editor.setOpen(true);

    // Deleted pack must be removed from the displayed priority list, preserving beta before alpha.
    EXPECT_EQ(editor.getDisplayFallbackOrder(), (std::vector<std::string>{"beta", "alpha"}));

    // Reorder: move alpha up -> ["alpha", "beta"], enable fallback, and apply.
    editor.setEditIconFallbackEnabled(true);
    EXPECT_TRUE(editor.moveFallbackGame(1, -1));
    EXPECT_EQ(editor.getDisplayFallbackOrder(), (std::vector<std::string>{"alpha", "beta"}));
    editor.applyChangesForTest();

    const auto& applied = SettingsManager::instance().getSettings().iconFallback;
    EXPECT_TRUE(applied.enabled);
    EXPECT_EQ(applied.order, (std::vector<std::string>{"alpha", "beta"}));

    // Delete "beta" from disk and rescan: "beta" is removed from priority list.
    std::error_code ec;
    fs::remove_all(gdRoot / "beta", ec);
    editor.triggerRescanForTest();
    EXPECT_EQ(editor.getDisplayFallbackOrder(), (std::vector<std::string>{"alpha"}));
    editor.applyChangesForTest();
    EXPECT_EQ(SettingsManager::instance().getSettings().iconFallback.order, (std::vector<std::string>{"alpha"}));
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

TEST_F(ApplicationLifecycleTest, SettingsManager_GameDataPathOverrideIsSessionOnly) {
    const fs::path settingsPath =
        getExecutableDirectory().value_or(fs::current_path()) / "app_settings.json";
    std::optional<std::string> origFileContent;
    if (fs::exists(settingsPath)) {
        std::ifstream f(settingsPath, std::ios::binary);
        origFileContent = std::string((std::istreambuf_iterator<char>(f)),
                                      std::istreambuf_iterator<char>());
    }
    const AppSettings orig = SettingsManager::instance().getSettings();
    struct Guard {
        AppSettings origSettings;
        fs::path path;
        std::optional<std::string> origContent;
        ~Guard() {
            SettingsManager::instance().setGameDataPathOverride(std::nullopt);
            SettingsManager::instance().setSettings(origSettings);
            std::error_code ec;
            if (origContent.has_value()) {
                atomicWriteFile(path, *origContent);
            } else {
                fs::remove(path, ec);
            }
        }
    } guard{orig, settingsPath, origFileContent};

    const fs::path persistedDir = tempRoot / "persisted_game_data";
    const fs::path cliOverrideDir = tempRoot / "cli_override_packs";

    AppSettings s = orig;
    s.gameDataPath = persistedDir;
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().save();

    SettingsManager::instance().setGameDataPathOverride(cliOverrideDir);
    EXPECT_TRUE(SettingsManager::instance().hasGameDataPathOverride());
    EXPECT_EQ(SettingsManager::instance().getSettings().gameDataPath, cliOverrideDir);

    // Saving while override is active must preserve the persisted path on disk.
    SettingsManager::instance().save();

    SettingsManager::instance().setGameDataPathOverride(std::nullopt);
    EXPECT_FALSE(SettingsManager::instance().hasGameDataPathOverride());
    EXPECT_EQ(SettingsManager::instance().getSettings().gameDataPath, persistedDir);

    SettingsManager::instance().load();
    EXPECT_EQ(SettingsManager::instance().getSettings().gameDataPath, persistedDir);
}

TEST_F(ApplicationLifecycleTest, Application_ShowsNoGameDataNoticeWhenEmptyAndClearsWithPacks) {
    const fs::path emptyPacksDir = tempRoot / "empty_packs";
    fs::create_directories(emptyPacksDir);

    const AppSettings orig = SettingsManager::instance().getSettings();
    struct Guard {
        AppSettings origSettings;
        ~Guard() {
            SettingsManager::instance().setGameDataPathOverride(std::nullopt);
            SettingsManager::instance().setSettings(origSettings);
        }
    } guard{orig};

    AppSettings s = orig;
    s.restorePreviousSession = false;
    SettingsManager::instance().setSettings(s);
    SettingsManager::instance().setGameDataPathOverride(emptyPacksDir);

    Application app;
    EXPECT_FALSE(app.hasGameDataPackages());
    EXPECT_TRUE(app.shouldShowNoGameDataNotice());

    ImGui::NewFrame();
    app.draw();
    ImGui::EndFrame();
    EXPECT_NE(ImGui::FindWindowByName("No game data found###NoGameDataNotice"), nullptr);

#ifdef FP_TEST_DATA_DIR
    SettingsManager::instance().setGameDataPathOverride(fs::path(FP_TEST_DATA_DIR));
    ImGui::NewFrame();
    app.draw();
    ImGui::EndFrame();
    EXPECT_TRUE(app.hasGameDataPackages());
    EXPECT_FALSE(app.shouldShowNoGameDataNotice());
#endif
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

TEST_F(ApplicationLifecycleTest, FontRegistry_LoadsBundledJetBrainsMonoAndExcludesFromUiFonts) {
    const fs::path fontsDir = fs::path(FP_TEST_DATA_DIR).parent_path().parent_path() / "data" / "assets" / "fonts";
    ASSERT_TRUE(fs::exists(fontsDir / "mono" / "JetBrainsMono-Regular.ttf"));
    ASSERT_TRUE(fs::exists(fontsDir / "mono" / "JetBrainsMono-Italic.ttf"));
    ASSERT_TRUE(fs::exists(fontsDir / "mono" / "JetBrains-OFL.txt"));

    FontRegistry::instance().reset();
    FontRegistry::instance().loadFromFontsDirectory(fontsDir, "NotoSans-Regular.ttf");

    EXPECT_TRUE(FontRegistry::instance().hasBundledMathFont());
    EXPECT_TRUE(FontRegistry::instance().hasBundledMathItalicFont());
    ImFont* ui = FontRegistry::resolveUiFont();
    ImFont* math = FontRegistry::resolveMathFont();
    ImFont* mathItalic = FontRegistry::resolveMathItalicFont();
    ASSERT_NE(ui, nullptr);
    ASSERT_NE(math, nullptr);
    ASSERT_NE(mathItalic, nullptr);
    EXPECT_NE(math, ui);
    EXPECT_NE(mathItalic, math);

    // Bundled mono/ math fonts must NOT pollute the UI prose font dropdown.
    const auto& uiFonts = FontRegistry::instance().uiFonts();
    EXPECT_FALSE(uiFonts.empty());
    for (ImFont* f : uiFonts) {
        ASSERT_NE(f, nullptr);
        EXPECT_NE(f, math);
        EXPECT_NE(f, mathItalic);
        const std::string name = f->GetDebugName();
        EXPECT_EQ(name.find("JetBrainsMono"), std::string::npos) << "Found mono font in uiFonts: " << name;
    }

    FontRegistry::instance().reset();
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

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_ThemeTokensAndAccentPalette) {
    const theme::ThemePalette& dark = theme::getThemePalette("Dark");
    const theme::ThemePalette& light = theme::getThemePalette("Light");

    EXPECT_TRUE(dark.isDark);
    EXPECT_FALSE(light.isDark);

    // Distinct non-transparent subgraph and portal surface tokens in both themes
    EXPECT_GT(dark.subgraphBg.w, 0.5f);
    EXPECT_GT(dark.subgraphHeaderBg.w, 0.5f);
    EXPECT_GT(dark.subgraphBorder.w, 0.5f);
    EXPECT_GT(dark.subgraphStackedBorder.w, 0.5f);
    EXPECT_GT(dark.portalBg.w, 0.5f);
    EXPECT_GT(dark.portalIncomingAccent.w, 0.5f);
    EXPECT_GT(dark.portalOutgoingAccent.w, 0.5f);

    EXPECT_GT(light.subgraphBg.w, 0.5f);
    EXPECT_GT(light.subgraphHeaderBg.w, 0.5f);
    EXPECT_GT(light.portalBg.w, 0.5f);
    EXPECT_NE(dark.subgraphBg.x, light.subgraphBg.x);

    // Curated 8-color accent palette (Default + 7 named colors)
    const auto& presets = theme::getSubgraphAccentPresets();
    ASSERT_EQ(presets.size(), 8u);
    EXPECT_STREQ(presets[0].key, "");
    EXPECT_STREQ(presets[0].label, "Default");

    // Default / empty / invalid fall back to palette.accent
    const ImVec4 darkDef = theme::resolveSubgraphAccentColor(dark, "");
    EXPECT_FLOAT_EQ(darkDef.x, dark.accent.x);
    EXPECT_FLOAT_EQ(darkDef.y, dark.accent.y);
    EXPECT_FLOAT_EQ(darkDef.z, dark.accent.z);

    const ImVec4 lightDef = theme::resolveSubgraphAccentColor(light, "default");
    EXPECT_FLOAT_EQ(lightDef.x, light.accent.x);
    EXPECT_FLOAT_EQ(lightDef.z, light.accent.z);

    const ImVec4 badFallback = theme::resolveSubgraphAccentColor(dark, "not_a_color");
    EXPECT_FLOAT_EQ(badFallback.x, dark.accent.x);

    // Named preset resolves case-insensitively and adapts luminance between Dark+ and Light+
    const ImVec4 darkTeal = theme::resolveSubgraphAccentColor(dark, "teal");
    const ImVec4 darkTealUpper = theme::resolveSubgraphAccentColor(dark, "TEAL");
    const ImVec4 lightTeal = theme::resolveSubgraphAccentColor(light, "teal");
    EXPECT_FLOAT_EQ(darkTeal.x, darkTealUpper.x);
    EXPECT_FLOAT_EQ(darkTeal.y, darkTealUpper.y);
    EXPECT_FLOAT_EQ(darkTeal.z, darkTealUpper.z);
    EXPECT_NE(darkTeal.y, lightTeal.y);

    // Custom hex color parsing
    const ImVec4 custom = theme::resolveSubgraphAccentColor(dark, "#33AAFF");
    EXPECT_NEAR(custom.x, 0x33 / 255.0f, 1e-3f);
    EXPECT_NEAR(custom.y, 0xAA / 255.0f, 1e-3f);
    EXPECT_NEAR(custom.z, 0xFF / 255.0f, 1e-3f);
    EXPECT_FLOAT_EQ(custom.w, 1.0f);
}

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_RenderCardsPortalsBundledLinksCullingAndFlowLod) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_render_test", "name": "Subgraph Render Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "powered": { "metrics": { "power": { "value": "node.machines * 4.0" } } }
      },
      "machines": [
        { "id": "miner", "name": "Miner", "profile": "powered" },
        { "id": "smelter", "name": "Smelter", "profile": "powered" },
        { "id": "press", "name": "Press", "profile": "powered" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_render.fpp", "SubgraphRenderTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner -> Subgraph "Smelting" (containing 2 parallel Smelters -> bundled visual link) -> Root Press
    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));
    const uint64_t sgSmelt = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{320.0f, 100.0f});
    ASSERT_TRUE(graph->setSubgraphAccentColor(sgSmelt, "teal"));
    const uint64_t smelter1 = graph->addNode("Smelter 1", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelter1, Vec2{180.0f, 80.0f}));
    const uint64_t smelter2 = graph->addNode("Smelter 2", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelter2, Vec2{180.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(smelter1, sgSmelt));
    ASSERT_TRUE(graph->setNodeSubgraph(smelter2, sgSmelt));
    const uint64_t pressId = graph->addNode("Press", "make_plate");
    ASSERT_TRUE(graph->setNodePosition(pressId, Vec2{640.0f, 120.0f}));

    // Far-off subgraph & node that must be viewport-culled at 1.0x zoom
    const uint64_t sgFar = graph->addSubgraph("FarOff", kRootSubgraphId, Vec2{8000.0f, 8000.0f});
    const uint64_t farMiner = graph->addNode("Far Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(farMiner, Vec2{7600.0f, 8000.0f}));
    const uint64_t farSmelter = graph->addNode("Far Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(farSmelter, Vec2{0.0f, 0.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(farSmelter, sgFar));

    // Parallel crossing wires: Miner -> Smelter 1 & Miner -> Smelter 2 (bundle into 1 visual link on Root)
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelter1)->input_ports[0]), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelter2)->input_ports[0]), static_cast<uint64_t>(-1));
    // Single crossing wire out: Smelter 1 -> Press (Smelter 2 output stays unwired -> mixed proxy pin!)
    ASSERT_NE(graph->addConnection(graph->getNode(smelter1)->output_ports[0],
                                   graph->getNode(pressId)->input_ports[0]), static_cast<uint64_t>(-1));
    // Far-off crossing wire
    ASSERT_NE(graph->addConnection(graph->getNode(farMiner)->output_ports[0],
                                   graph->getNode(farSmelter)->input_ports[0]), static_cast<uint64_t>(-1));

    // Set target on Press output so solver produces non-zero flows & metrics
    ASSERT_TRUE(graph->setPortConstraint(graph->getNode(pressId)->output_ports[0], 10.0));
    EXPECT_EQ(editor.getSolver()->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);

    ed::SetCurrentEditor(editor.getContext());
    ed::GetStyle().FlowDuration = 1.0f;
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);

    AppSettings settings = SettingsManager::instance().getSettings();
    const NodeDensity origDensity = settings.nodeDensity;

    // Render across Minimal, Default, Detailed densities and verify deterministic Subgraph::size sync
    for (NodeDensity d : {NodeDensity::Minimal, NodeDensity::Default, NodeDensity::Detailed}) {
        settings.nodeDensity = d;
        SettingsManager::instance().setSettings(settings);
        renderEditorFrame(editor);
        renderEditorFrame(editor);

        const SubgraphCanvasView& view = editor.getCachedCanvasView();
        auto cardIt = std::find_if(view.subgraph_cards.begin(), view.subgraph_cards.end(),
                                   [&](const SubgraphCardView& c) { return c.subgraph_id == sgSmelt; });
        ASSERT_NE(cardIt, view.subgraph_cards.end());
        const NodeLayout expectedLayout = computeSubgraphCardLayout(*cardIt, d);
        const Subgraph* sgPtr = graph->getSubgraph(sgSmelt);
        ASSERT_NE(sgPtr, nullptr);
        EXPECT_NEAR(sgPtr->size.x, expectedLayout.size.x, 0.5f);
        EXPECT_NEAR(sgPtr->size.y, expectedLayout.size.y, 0.5f);
    }

    settings.nodeDensity = NodeDensity::Default;
    SettingsManager::instance().setSettings(settings);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Viewport culling: only the 2 near crossing visual links are visible (FarOff is culled!)
    EXPECT_EQ(editor.getVisibleConnectionIds().size(), 0u);
    EXPECT_EQ(editor.getVisibleVisualLinkIndices().size(), 2u);

    // Idle frame must not rebuild SubgraphCanvasView or connection bounds
    const size_t viewRebuildsBefore = editor.getCanvasViewRebuildCount();
    const size_t boundsRebuildsBefore = editor.getConnectionBoundsRebuildCount();
    renderEditorFrame(editor);
    EXPECT_EQ(editor.getCanvasViewRebuildCount(), viewRebuildsBefore);
    EXPECT_EQ(editor.getConnectionBoundsRebuildCount(), boundsRebuildsBefore);

    // showFlow() activates flow on visible visual links with zoom LOD & clean expiry
    auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
    ASSERT_NE(detail, nullptr);
    const auto& flowCtrl = detail->GetFlowAnimationController();
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;

    editor.showFlow();
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 2u);
    renderEditorFrame(editor);
    EXPECT_GT(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_GT(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Simplified silhouette LOD (< 0.15x zoom) renders cleanly and skips flow draw
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 0.10f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetLastFrameGlowDraws(), 0u);
    EXPECT_EQ(flowCtrl.GetLastFrameMarkerDraws(), 0u);

    // Expire flow animations -> 0 leaks
    io.DeltaTime = 1.5f;
    renderEditorFrame(editor);
    EXPECT_EQ(flowCtrl.GetActiveAnimationCount(), 0u);
    EXPECT_EQ(detail->GetLiveAnimationCount(), 0u);

    // Switch into "Smelting" subgraph and verify Boundary Portals & portal visual links render
    io.DeltaTime = 1.0f / 60.0f;
    ASSERT_TRUE(editor.setActiveSubgraphId(sgSmelt));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-200.0f, -100.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const SubgraphCanvasView& innerView = editor.getCachedCanvasView();
    EXPECT_EQ(innerView.active_subgraph_id, sgSmelt);
    EXPECT_EQ(innerView.direct_node_ids.size(), 2u);
    EXPECT_EQ(innerView.portals.size(), 2u); // 1 incoming (Miner), 1 outgoing (Press)
    EXPECT_EQ(innerView.visual_links.size(), 3u); // Miner->Smelter1, Miner->Smelter2, Smelter1->Press
    EXPECT_EQ(editor.getVisibleVisualLinkIndices().size(), 3u);

    // selectAll() inside subgraph selects direct inner nodes + boundary portals cleanly
    ed::SetCurrentEditor(editor.getContext());
    editor.selectAll();
    ed::SetCurrentEditor(nullptr);
    EXPECT_EQ(editor.getSelectedNodeIds().size(), 2u);
    EXPECT_EQ(editor.getSelectedPortalIds().size(), 2u);
    EXPECT_TRUE(editor.getSelectedSubgraphIds().empty());

    settings.nodeDensity = origDensity;
    SettingsManager::instance().setSettings(settings);
}

TEST_F(ApplicationLifecycleTest, SubgraphCanvas_CrossingWaypointsAndMultiDragCoTranslation) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wp_drag_test", "name": "Subgraph Waypoint Drag Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore", "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner", "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_wp_drag.fpp", "SubgraphWpDragTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{60.0f, 120.0f}));
    const uint64_t sgId = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{360.0f, 120.0f});
    const uint64_t smelterId = graph->addNode("Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{220.0f, 120.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgId));
    ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                   graph->getNode(smelterId)->input_ports[0]), static_cast<uint64_t>(-1));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Find the Root crossing visual link key and add a crossing waypoint on Root canvas
    const SubgraphCanvasView& rootView = editor.getCachedCanvasView();
    ASSERT_EQ(rootView.visual_links.size(), 1u);
    const CrossingWaypointKey rootKey = rootView.visual_links[0].key;
    const Vec2 initialWp{240.0f, 200.0f};
    CrossingWaypointData initWpData;
    initWpData.waypoints = {initialWp};
    initWpData.label_waypoint_index = 0u;
    graph->setCrossingWaypoints(rootKey, initWpData);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Multi-select Miner (RealNode) + Smelting (SubgraphCard) and drag them together via mouse
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toNodeId(minerId), /*append=*/false);
    ed::SelectNode(IdUtils::toSubgraphNodeId(sgId), /*append=*/true);
    const ImVec2 minerScreen = ed::CanvasToScreen(ImVec2(
        graph->getNode(minerId)->position.x + graph->getNode(minerId)->size.x * 0.5f,
        graph->getNode(minerId)->position.y + graph->getNode(minerId)->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    const Vec2 minerStart = graph->getNode(minerId)->position;
    const Vec2 sgStart = graph->getSubgraph(sgId)->position;
    const size_t undoBeforeRootDrag = getEditorUndoStackSize(editor);

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    io.AddMousePosEvent(minerScreen.x, minerScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(minerScreen.x + 64.0f, minerScreen.y + 40.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // Live co-translation during drag: node, subgraph card, AND crossing waypoint all moved!
    const Vec2 liveMinerPos = graph->getNode(minerId)->position;
    const Vec2 liveSgPos = graph->getSubgraph(sgId)->position;
    const CrossingWaypointData* liveWp = graph->getCrossingWaypoints(rootKey);
    ASSERT_NE(liveWp, nullptr);
    ASSERT_EQ(liveWp->waypoints.size(), 1u);
    EXPECT_GT(liveMinerPos.x, minerStart.x + 25.0f);
    EXPECT_GT(liveSgPos.x, sgStart.x + 25.0f);
    EXPECT_GT(liveWp->waypoints[0].x, initialWp.x + 25.0f);
    EXPECT_GT(liveWp->waypoints[0].y, initialWp.y + 15.0f);

    // Release -> commits single composite undo command
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    const Vec2 finalMinerPos = graph->getNode(minerId)->position;
    const Vec2 finalSgPos = graph->getSubgraph(sgId)->position;
    const Vec2 finalWp = graph->getCrossingWaypoints(rootKey)->waypoints[0];
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeRootDrag + 1);
    EXPECT_NEAR(finalWp.x - initialWp.x, finalMinerPos.x - minerStart.x, 1.5f);
    EXPECT_NEAR(finalWp.y - initialWp.y, finalMinerPos.y - minerStart.y, 1.5f);

    // Undo restores node, subgraph card, AND crossing waypoint verbatim; redo re-applies all 3
    editor.undo();
    EXPECT_EQ(graph->getNode(minerId)->position, minerStart);
    EXPECT_EQ(graph->getSubgraph(sgId)->position, sgStart);
    ASSERT_NE(graph->getCrossingWaypoints(rootKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], initialWp);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->label_waypoint_index, 0u);

    editor.redo();
    EXPECT_EQ(graph->getNode(minerId)->position, finalMinerPos);
    EXPECT_EQ(graph->getSubgraph(sgId)->position, finalSgPos);
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], finalWp);

    // Part 2: Step into Smelting subgraph, drag auto-placed Boundary Portal + inner Smelter together
    ASSERT_TRUE(editor.setActiveSubgraphId(sgId));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-120.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const SubgraphCanvasView& innerView = editor.getCachedCanvasView();
    ASSERT_EQ(innerView.portals.size(), 1u);
    ASSERT_EQ(innerView.visual_links.size(), 1u);
    const uint64_t peerPortId = innerView.portals[0].peer_port_id;
    EXPECT_FALSE(innerView.portals[0].has_saved_position);
    EXPECT_TRUE(graph->getSubgraph(sgId)->portal_positions.empty());

    const CrossingWaypointKey innerKey = innerView.visual_links[0].key;
    const Vec2 innerInitWp{120.0f, 180.0f};
    graph->setCrossingWaypoints(innerKey, CrossingWaypointData{{innerInitWp}, std::nullopt});
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const Vec2 smelterStart = graph->getNode(smelterId)->position;
    const Vec2 portalStart = innerView.portals[0].position;
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toPortalNodeId(peerPortId), /*append=*/false);
    ed::SelectNode(IdUtils::toNodeId(smelterId), /*append=*/true);
    const ImVec2 smelterScreen = ed::CanvasToScreen(ImVec2(
        smelterStart.x + graph->getNode(smelterId)->size.x * 0.5f,
        smelterStart.y + graph->getNode(smelterId)->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeInnerDrag = getEditorUndoStackSize(editor);
    io.AddMousePosEvent(smelterScreen.x, smelterScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(smelterScreen.x + 50.0f, smelterScreen.y + 30.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    // Portal position is now persisted, Smelter moved, and inner crossing waypoint co-translated
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeInnerDrag + 1);
    const auto& portalPositions = graph->getSubgraph(sgId)->portal_positions;
    ASSERT_TRUE(portalPositions.contains(peerPortId));
    EXPECT_GT(portalPositions.at(peerPortId).x, portalStart.x + 20.0f);
    const CrossingWaypointData* movedInnerWp = graph->getCrossingWaypoints(innerKey);
    ASSERT_NE(movedInnerWp, nullptr);
    EXPECT_GT(movedInnerWp->waypoints[0].x, innerInitWp.x + 20.0f);

    // Undo restores Smelter, inner crossing waypoint, AND clears saved portal position back to auto-placed!
    editor.undo();
    EXPECT_EQ(graph->getNode(smelterId)->position, smelterStart);
    EXPECT_FALSE(graph->getSubgraph(sgId)->portal_positions.contains(peerPortId));
    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], innerInitWp);

    // Verify Root canvas waypoint was completely unaffected by inner subgraph edits
    EXPECT_EQ(graph->getCrossingWaypoints(rootKey)->waypoints[0], finalWp);

    // Part 3: Interactive crossing waypoint drag + Delete on inner visual link
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 wpScreen = ed::CanvasToScreen(ImVec2(innerInitWp.x, innerInitWp.y));
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeWpDrag = getEditorUndoStackSize(editor);
    io.AddMousePosEvent(wpScreen.x, wpScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMousePosEvent(wpScreen.x + 35.0f, wpScreen.y - 25.0f);
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    const Vec2 draggedWpPos = graph->getCrossingWaypoints(innerKey)->waypoints[0];
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeWpDrag + 1);
    EXPECT_GT(draggedWpPos.x, innerInitWp.x + 15.0f);
    EXPECT_LT(draggedWpPos.y, innerInitWp.y - 10.0f);

    // Undo/redo on crossing waypoint drag
    editor.undo();
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], innerInitWp);
    editor.redo();
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], draggedWpPos);

    // Press Delete while crossing waypoint is selected -> removes it with undo/redo
    const size_t undoBeforeWpDel = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeWpDel + 1);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey), nullptr);

    editor.undo();
    ASSERT_NE(graph->getCrossingWaypoints(innerKey), nullptr);
    EXPECT_EQ(graph->getCrossingWaypoints(innerKey)->waypoints[0], draggedWpPos);
}

TEST_F(ApplicationLifecycleTest, SubgraphActions_GroupUngroupNewMoveMuteAndDelete) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_actions_test", "name": "Subgraph Actions Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",   "name": "Mine Ore",   "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",      "name": "Smelt",      "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_actions.fpp", "SubgraphActionsTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    const uint64_t smelter1 = graph->addNode("Smelter 1", "smelt");
    const uint64_t smelter2 = graph->addNode("Smelter 2", "smelt");
    const uint64_t pressId = graph->addNode("Press", "make_plate");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));
    ASSERT_TRUE(graph->setNodePosition(smelter1, Vec2{260.0f, 80.0f}));
    ASSERT_TRUE(graph->setNodePosition(smelter2, Vec2{260.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodePosition(pressId, Vec2{520.0f, 120.0f}));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t s1In = graph->getNode(smelter1)->input_ports[0];
    const uint64_t s2In = graph->getNode(smelter2)->input_ports[0];
    const uint64_t s1Out = graph->getNode(smelter1)->output_ports[0];
    const uint64_t pressIn = graph->getNode(pressId)->input_ports[0];
    const uint64_t pressOut = graph->getNode(pressId)->output_ports[0];

    ASSERT_NE(graph->addConnection(minerOut, s1In), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(minerOut, s2In), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(s1Out, pressIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pressOut, 5.0));
    EXPECT_EQ(editor.getSolver()->solve(*graph).status, FactorySolver::SolverResultStatus::SUCCESS);
    const double basePressRate = graph->getPort(pressOut)->rate;
    EXPECT_NEAR(basePressRate, 5.0, 1e-6);

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // 1. "New Subgraph" creates empty container, selects it, undo/redo works
    const uint64_t emptySgId = editor.createEmptySubgraphAt(Vec2{720.0f, 120.0f});
    ASSERT_NE(emptySgId, kRootSubgraphId);
    ASSERT_NE(graph->getSubgraph(emptySgId), nullptr);
    EXPECT_EQ(graph->getSubgraph(emptySgId)->name, "Subgraph 1");
    EXPECT_EQ(editor.getSelectedSubgraphIds(), std::vector<uint64_t>{emptySgId});
    editor.undo();
    EXPECT_EQ(graph->getSubgraph(emptySgId), nullptr);
    editor.redo();
    ASSERT_NE(graph->getSubgraph(emptySgId), nullptr);

    // 2. Ctrl+G (groupSelectedIntoSubgraph): smart auto-name ("Iron Ingot"), selects new Subgraph Card, solver invariant
    editor.selectNodes({smelter1, smelter2}, /*append=*/false);
    const uint64_t groupedSgId = editor.groupSelectedIntoSubgraph();
    ASSERT_NE(groupedSgId, kRootSubgraphId);
    ASSERT_NE(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getSubgraph(groupedSgId)->name, "Iron Ingot");
    EXPECT_EQ(graph->getNode(smelter1)->subgraph_id, groupedSgId);
    EXPECT_EQ(graph->getNode(smelter2)->subgraph_id, groupedSgId);
    EXPECT_EQ(editor.getSelectedSubgraphIds(), std::vector<uint64_t>{groupedSgId});
    EXPECT_NEAR(graph->getPort(pressOut)->rate, basePressRate, 1e-6);

    renderEditorFrame(editor);
    renderEditorFrame(editor);

    // 3. M (toggleMuteSelectedNodes) on mixed RealNode (Miner) + SubgraphCard (Iron Ingot) selection
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toNodeId(minerId), /*append=*/false);
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/true);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeMute = getEditorUndoStackSize(editor);
    editor.toggleMuteSelectedNodes();
    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeMute + 1);
    EXPECT_TRUE(graph->getNode(minerId)->muted);
    EXPECT_TRUE(graph->getSubgraph(groupedSgId)->muted);
    EXPECT_TRUE(graph->isNodeEffectivelyMuted(smelter1));
    EXPECT_FALSE(graph->getNode(smelter1)->muted); // Inner node's own muted flag preserved!
    EXPECT_NEAR(graph->getNode(minerId)->machine_count, 0.0, 1e-6);
    EXPECT_NEAR(graph->getNode(smelter1)->machine_count, 0.0, 1e-6);
    EXPECT_NEAR(graph->getPort(s1Out)->rate, 0.0, 1e-6);

    // Press M again -> unmutes both in 1 command and restores solved flow
    editor.toggleMuteSelectedNodes();
    EXPECT_FALSE(graph->getNode(minerId)->muted);
    EXPECT_FALSE(graph->getSubgraph(groupedSgId)->muted);
    EXPECT_GT(graph->getPort(s1Out)->rate, 1.0);
    EXPECT_NEAR(graph->getPort(pressOut)->rate, basePressRate, 1e-6);

    // 4. Move to Subgraph & Move to Parent (with cycle prevention)
    EXPECT_FALSE(editor.moveItemsToSubgraph(groupedSgId, {}, {groupedSgId})); // Self-parent rejected
    EXPECT_TRUE(editor.moveItemsToSubgraph(emptySgId, {pressId}, {}));
    EXPECT_EQ(graph->getNode(pressId)->subgraph_id, emptySgId);
    EXPECT_TRUE(graph->connectionExists(s1Out, pressIn)); // Wires preserved!
    EXPECT_TRUE(editor.moveItemsToSubgraph(kRootSubgraphId, {pressId}, {}));
    EXPECT_EQ(graph->getNode(pressId)->subgraph_id, kRootSubgraphId);

    // 5. Delete bundled VisualLink (Miner -> Smelter 1 & 2) + its crossing waypoint via Delete key
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    const SubgraphCanvasView& rootView = editor.getCachedCanvasView();
    const VisualLinkView* bundledVl = nullptr;
    for (const VisualLinkView& vl : rootView.visual_links) {
        if (vl.is_bundled()) {
            bundledVl = &vl;
            break;
        }
    }
    ASSERT_NE(bundledVl, nullptr);
    ASSERT_EQ(bundledVl->connection_ids.size(), 2u);
    const CrossingWaypointKey bundledKey = bundledVl->key;
    graph->setCrossingWaypoints(bundledKey, CrossingWaypointData{{Vec2{160.0f, 150.0f}}, 0u});
    renderEditorFrame(editor);

    // Focus the canvas window once so keyboard Delete is routed to the editor
    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    io.AddMousePosEvent(12.0f, 12.0f);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    const ed::LinkId bundledEdLink = IdUtils::toVisualLinkId(
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internVisualLink(bundledKey));
    ed::SetCurrentEditor(editor.getContext());
    ed::ClearSelection();
    ed::SelectLink(bundledEdLink, /*append=*/false);
    ed::SetCurrentEditor(nullptr);

    const size_t undoBeforeDelLink = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelLink + 1);
    EXPECT_FALSE(graph->connectionExists(minerOut, s1In));
    EXPECT_FALSE(graph->connectionExists(minerOut, s2In));
    EXPECT_EQ(graph->getCrossingWaypoints(bundledKey), nullptr);

    // Undo restores both parallel wires AND crossing waypoint!
    editor.undo();
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(minerOut, s2In));
    ASSERT_NE(graph->getCrossingWaypoints(bundledKey), nullptr);

    // 6. Step inside Iron Ingot and Delete a Boundary Portal Card -> disconnects its wires & clears portal position
    ASSERT_TRUE(editor.setActiveSubgraphId(groupedSgId));
    ASSERT_TRUE(graph->setSubgraphPortalPosition(groupedSgId, minerOut, Vec2{-200.0f, 100.0f}));
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toPortalNodeId(minerOut), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeDelPortal = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelPortal + 1);
    EXPECT_FALSE(graph->connectionExists(minerOut, s1In));
    EXPECT_FALSE(graph->connectionExists(minerOut, s2In));
    EXPECT_FALSE(graph->getSubgraph(groupedSgId)->portal_positions.contains(minerOut));

    editor.undo();
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(minerOut, s2In));
    EXPECT_TRUE(graph->getSubgraph(groupedSgId)->portal_positions.contains(minerOut));

    // 7. Return to Root: Delete Subgraph Card deletes entire subtree & wires (S11), undo restores all!
    ASSERT_TRUE(editor.setActiveSubgraphId(kRootSubgraphId));
    renderEditorFrame(editor);
    renderEditorFrame(editor);
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    const size_t undoBeforeDelSg = getEditorUndoStackSize(editor);
    io.AddKeyEvent(ImGuiKey_Delete, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Delete, false);
    renderEditorFrame(editor);

    EXPECT_EQ(getEditorUndoStackSize(editor), undoBeforeDelSg + 1);
    EXPECT_EQ(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getNode(smelter1), nullptr);
    EXPECT_EQ(graph->getNode(smelter2), nullptr);

    editor.undo();
    ASSERT_NE(graph->getSubgraph(groupedSgId), nullptr);
    ASSERT_NE(graph->getNode(smelter1), nullptr);
    ASSERT_NE(graph->getNode(smelter2), nullptr);
    EXPECT_TRUE(graph->connectionExists(minerOut, s1In));
    EXPECT_TRUE(graph->connectionExists(s1Out, pressIn));

    // 8. Ctrl+Shift+G (ungroupSelectedSubgraphs) on muted subgraph bakes mute onto direct children & selects them
    executeEditorCommand(editor, std::make_unique<ToggleSubgraphMutedCommand>(groupedSgId, false, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(groupedSgId), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    ASSERT_TRUE(editor.ungroupSelectedSubgraphs());
    EXPECT_EQ(graph->getSubgraph(groupedSgId), nullptr);
    EXPECT_EQ(graph->getNode(smelter1)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(graph->getNode(smelter2)->subgraph_id, kRootSubgraphId);
    EXPECT_TRUE(graph->getNode(smelter1)->muted);
    EXPECT_TRUE(graph->getNode(smelter2)->muted);
    EXPECT_EQ(editor.getSelectedNodeIds().size(), 2u);
}

TEST_F(ApplicationLifecycleTest, SubgraphWiring_ProxyPinCardBodyPortalAndPortChooser) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wiring_test", "name": "Subgraph Wiring Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",   "name": "Mine Ore",   "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",      "name": "Smelt",      "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] },
        { "id": "make_plate", "name": "Make Plate", "time": 1.0, "machines": ["press"],
          "in": [["ingot", 10.0]], "out": [["plate", 5.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_wiring.fpp", "SubgraphWiringTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));

    // Subgraph 1: Single Smelter (1:1 auto-connect via proxy pin)
    const uint64_t sgSingle = graph->addSubgraph("Single Smelt", kRootSubgraphId, Vec2{320.0f, 80.0f});
    const uint64_t sSingle = graph->addNode("Single Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(sSingle, Vec2{220.0f, 100.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(sSingle, sgSingle));

    // Subgraph 2: Two Smelters (1:N -> Card-Body Drop opens Port Chooser!)
    const uint64_t sgMulti = graph->addSubgraph("Dual Smelt", kRootSubgraphId, Vec2{320.0f, 260.0f});
    const uint64_t sMultiA = graph->addNode("Smelter A", "smelt");
    const uint64_t sMultiB = graph->addNode("Smelter B", "smelt");
    ASSERT_TRUE(graph->setNodePosition(sMultiA, Vec2{200.0f, 80.0f}));
    ASSERT_TRUE(graph->setNodePosition(sMultiB, Vec2{200.0f, 220.0f}));
    ASSERT_TRUE(graph->setNodeSubgraph(sMultiA, sgMulti));
    ASSERT_TRUE(graph->setNodeSubgraph(sMultiB, sgMulti));
    // Hide unwired pins on sgMulti to prove Card-Body Drop reaches hidden inner ports!
    ASSERT_TRUE(graph->setSubgraphHideUnwiredPins(sgMulti, true));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t sSingleIn = graph->getNode(sSingle)->input_ports[0];
    const uint64_t sSingleOut = graph->getNode(sSingle)->output_ports[0];
    const uint64_t sMultiAIn = graph->getNode(sMultiA)->input_ports[0];
    const uint64_t sMultiBIn = graph->getNode(sMultiB)->input_ports[0];

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto getPinScreenCenter = [&](ed::PinId pid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
        ed::Detail::Pin* pin = detail ? detail->FindPin(pid) : nullptr;
        if (!pin) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor.getContext());
        const ImVec2 sc = ed::CanvasToScreen(pin->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;

    auto dragMouse = [&](const ImVec2& from, const ImVec2& to) {
        // Advance time past ImGui's double-click window so consecutive drags from the same pin aren't treated as double-click
        io.DeltaTime = 0.5f;
        renderEditorFrame(editor);
        io.DeltaTime = 1.0f / 60.0f;

        io.AddMousePosEvent(from.x, from.y);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, true);
        renderEditorFrame(editor);
        io.AddMousePosEvent(to.x, to.y);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        io.AddMouseButtonEvent(0, false);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
        renderEditorFrame(editor);
    };

    // 1. RealPin -> ProxyPin (1 match -> auto-connects immediately!)
    const uint64_t singleOreProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgSingle, /*is_output=*/false, "ore"});
    const ImVec2 minerPinScreen = getPinScreenCenter(IdUtils::toPinId(minerOut));
    const ImVec2 singleProxyScreen = getPinScreenCenter(IdUtils::toProxyPinId(singleOreProxyId));

    dragMouse(minerPinScreen, singleProxyScreen);

    EXPECT_TRUE(graph->connectionExists(minerOut, sSingleIn));
    EXPECT_FALSE(editor.isSubgraphPortChooserOpen());

    // 2. RealPin -> Subgraph Card Body (hidden unwired pins, 2 matches -> opens Port Chooser!)
    const Subgraph* multiSgPtr = graph->getSubgraph(sgMulti);
    ASSERT_NE(multiSgPtr, nullptr);
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 multiBodyScreen = ed::CanvasToScreen(ImVec2(
        multiSgPtr->position.x + multiSgPtr->size.x * 0.5f,
        multiSgPtr->position.y + multiSgPtr->size.y * 0.5f));
    ed::SetCurrentEditor(nullptr);

    dragMouse(minerPinScreen, multiBodyScreen);

    EXPECT_TRUE(editor.isSubgraphPortChooserOpen());

    // Press Enter in Port Chooser -> connects first unwired inner port (Smelter A)
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);

    EXPECT_FALSE(editor.isSubgraphPortChooserOpen());
    EXPECT_TRUE(graph->connectionExists(minerOut, sMultiAIn));
    EXPECT_FALSE(graph->connectionExists(minerOut, sMultiBIn));

    // 3. ProxyPin -> Empty Canvas with Shift+Drag (1 match -> creates ResourceSink in Root & connects!)
    const uint64_t singleIngotProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgSingle, /*is_output=*/true, "ingot"});
    const ImVec2 singleOutProxyScreen = getPinScreenCenter(IdUtils::toProxyPinId(singleIngotProxyId));
    ed::SetCurrentEditor(editor.getContext());
    const ImVec2 emptyDropScreen = ed::CanvasToScreen(ImVec2(680.0f, 100.0f));
    ed::SetCurrentEditor(nullptr);

    const size_t nodesBeforeShiftDrag = graph->getNodes().size();
    io.AddKeyEvent(ImGuiMod_Shift, true);
    dragMouse(singleOutProxyScreen, emptyDropScreen);
    io.AddKeyEvent(ImGuiMod_Shift, false);
    renderEditorFrame(editor);

    EXPECT_EQ(graph->getNodes().size(), nodesBeforeShiftDrag + 1u);
    bool foundConnectedExport = false;
    for (const Node& n : graph->getNodes()) {
        if (n.kind == NodeKind::ResourceSink && n.subgraph_id == kRootSubgraphId &&
            !n.input_ports.empty() && graph->connectionExists(sSingleOut, n.input_ports[0])) {
            foundConnectedExport = true;
            break;
        }
    }
    EXPECT_TRUE(foundConnectedExport);
    // ProxyPin Shift+Drag also opens the newly created terminal's rate popover (§5.2); dismiss with Esc
    EXPECT_NE(findOpenPopupWindow(), nullptr);
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);

    // 4. Inside sgMulti: drag from incoming Boundary Portal Pin (Miner) to Smelter B input pin -> connects unambiguously!
    ASSERT_TRUE(editor.setActiveSubgraphId(sgMulti));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(-120.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    const ImVec2 portalPinScreen = getPinScreenCenter(IdUtils::toPortalPinId(minerOut));
    const ImVec2 smelterBInScreen = getPinScreenCenter(IdUtils::toPinId(sMultiBIn));

    dragMouse(portalPinScreen, smelterBInScreen);

    EXPECT_TRUE(graph->connectionExists(minerOut, sMultiBIn));
}

TEST_F(ApplicationLifecycleTest, SubgraphPopovers_ProxyPinOneToOneOneToManyAndBundledLinkContextMenu) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_popovers_test", "name": "Subgraph Popovers Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";

    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "sg_popovers.fpp", "SubgraphPopoversTest");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{40.0f, 120.0f}));

    const uint64_t sgOne = graph->addSubgraph("One", kRootSubgraphId, Vec2{320.0f, 60.0f});
    const uint64_t s1 = graph->addNode("Smelter 1", "smelt");
    ASSERT_TRUE(graph->setNodeSubgraph(s1, sgOne));

    const uint64_t sgTwo = graph->addSubgraph("Two", kRootSubgraphId, Vec2{320.0f, 240.0f});
    const uint64_t s2a = graph->addNode("Smelter 2A", "smelt");
    const uint64_t s2b = graph->addNode("Smelter 2B", "smelt");
    ASSERT_TRUE(graph->setNodeSubgraph(s2a, sgTwo));
    ASSERT_TRUE(graph->setNodeSubgraph(s2b, sgTwo));

    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t s1Out = graph->getNode(s1)->output_ports[0];
    const uint64_t s2aIn = graph->getNode(s2a)->input_ports[0];
    const uint64_t s2bIn = graph->getNode(s2b)->input_ports[0];
    ASSERT_NE(graph->addConnection(minerOut, s2aIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(minerOut, s2bIn), static_cast<uint64_t>(-1));

    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    auto getPinScreenCenter = [&](ed::PinId pid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor.getContext());
        ed::Detail::Pin* pin = detail ? detail->FindPin(pid) : nullptr;
        if (!pin) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor.getContext());
        const ImVec2 sc = ed::CanvasToScreen(pin->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    // Focus editor window first
    io.AddMousePosEvent(12.0f, 12.0f);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(0, false);
    renderEditorFrame(editor);

    // 1. Right-clicking 1:1 Proxy Pin on sgOne (output ingot) opens standard "Pin Context Menu" targeting s1Out!
    const uint64_t oneOutProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgOne, /*is_output=*/true, "ingot"});
    const ImVec2 oneOutScreen = getPinScreenCenter(IdUtils::toProxyPinId(oneOutProxyId));

    io.AddMousePosEvent(oneOutScreen.x, oneOutScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ASSERT_NE(findOpenPopupWindow(), nullptr);
    // Render one frame so SetKeyboardFocusHere() activates the MathInput before typing
    renderEditorFrame(editor);
    io.AddInputCharactersUTF8("25");
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderEditorFrame(editor);

    EXPECT_NEAR(graph->getPort(s1Out)->user_constraint, 25.0, 1e-6);

    // 2. Right-clicking 1:N Proxy Pin on sgTwo (input ore, 2 underlying ports) opens "##ProxyPinPopover"
    const uint64_t twoInProxyId =
        const_cast<SubgraphHandleTable&>(editor.getSubgraphHandleTable()).internProxyPin(
            ProxyPinHandleKey{sgTwo, /*is_output=*/false, "ore"});
    const ImVec2 twoInScreen = getPinScreenCenter(IdUtils::toProxyPinId(twoInProxyId));

    io.AddMousePosEvent(twoInScreen.x, twoInScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    EXPECT_TRUE(editor.isProxyPinPopoverOpen());
    ASSERT_NE(findOpenPopupWindow(), nullptr);

    // Close 1:N popup cleanly with Escape
    io.AddKeyEvent(ImGuiKey_Escape, true);
    renderEditorFrame(editor);
    io.AddKeyEvent(ImGuiKey_Escape, false);
    renderEditorFrame(editor);
    EXPECT_FALSE(editor.isProxyPinPopoverOpen());

    // 3. Right-click bundled VisualLink (Miner -> Smelter 2A & 2B) -> Link Context Menu shows per-wire Disconnect!
    const SubgraphCanvasView& view = editor.getCachedCanvasView();
    const VisualLinkView* bundled = nullptr;
    for (const VisualLinkView& vl : view.visual_links) {
        if (vl.is_bundled()) {
            bundled = &vl;
            break;
        }
    }
    ASSERT_NE(bundled, nullptr);
    ASSERT_EQ(bundled->connection_ids.size(), 2u);
    const uint64_t firstConnId = bundled->connection_ids[0];
    const ImVec2 minerOutScreen = getPinScreenCenter(IdUtils::toPinId(minerOut));
    const ImVec2 linkMidScreen((minerOutScreen.x + twoInScreen.x) * 0.5f,
                               (minerOutScreen.y + twoInScreen.y) * 0.5f);

    io.AddMousePosEvent(linkMidScreen.x, linkMidScreen.y);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, true);
    renderEditorFrame(editor);
    io.AddMouseButtonEvent(1, false);
    renderEditorFrame(editor);
    renderEditorFrame(editor);

    ImGuiWindow* linkMenu = findOpenPopupWindow();
    ASSERT_NE(linkMenu, nullptr);
    const ImGuiID wireScope = ImHashData(&firstConnId, sizeof(int), linkMenu->ID);
    ImGui::ActivateItemByID(ImHashStr("Disconnect", 0, wireScope));
    renderEditorFrame(editor);

    // Exactly 1 of the 2 parallel wires was disconnected; the other remains intact!
    const size_t remainingWires =
        (graph->connectionExists(minerOut, s2aIn) ? 1u : 0u) +
        (graph->connectionExists(minerOut, s2bIn) ? 1u : 0u);
    EXPECT_EQ(remainingWires, 1u);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_CameraSaveRestoreFirstEntryAutoFitAndProjectIoSync) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_cam_test", "name": "Subgraph Nav Camera Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));
    const auto sharedGd = FactoryGraph::makeSharedGameData(pkg);

    const fs::path projPath = dirA / "nav_cam_sync.fpp";
    uint64_t sgOuter = 0;
    uint64_t sgEmpty = 0;
    {
        FactoryNodeEditor editor(sharedGd, projPath, "NavCam");
        FactoryGraph* graph = editor.getGraph();
        ASSERT_NE(graph, nullptr);

        const uint64_t minerId = graph->addNode("Miner", "mine_ore");
        ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{100.0f, 100.0f}));
        const uint64_t smelterId = graph->addNode("Smelter", "smelt");
        ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{600.0f, 350.0f}));
        sgOuter = graph->addSubgraph("Petrochem", kRootSubgraphId, Vec2{320.0f, 120.0f});
        sgEmpty = graph->addSubgraph("EmptyChild", sgOuter, Vec2{900.0f, 350.0f});
        ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgOuter));
        ASSERT_NE(graph->addConnection(graph->getNode(minerId)->output_ports[0],
                                       graph->getNode(smelterId)->input_ports[0]),
                  static_cast<uint64_t>(-1));
        ASSERT_FALSE(graph->getSubgraph(sgOuter)->camera.initialized);
        ASSERT_FALSE(graph->getSubgraph(sgEmpty)->camera.initialized);

        // Render Root and set a distinct Root camera + selection + flow animation
        renderEditorFrame(editor);
        ed::SetCurrentEditor(editor.getContext());
        ed::SetViewState(ImVec2(150.0f, -90.0f), 1.25f);
        ed::SelectNode(IdUtils::toNodeId(minerId), false);
        ed::SetCurrentEditor(nullptr);
        editor.showFlow();
        renderEditorFrame(editor);
        EXPECT_EQ(editor.getSelectedNodeIds().size(), 1u);

        // 1. First entry into sgOuter: saves Root camera, clears selection/flow, runs first-entry auto-fit!
        const uint64_t scopeBefore = editor.getScopeGen();
        ASSERT_TRUE(editor.enterSubgraph(sgOuter, /*recordHistory=*/true));
        EXPECT_GT(editor.getScopeGen(), scopeBefore);
        EXPECT_EQ(editor.getActiveSubgraphId(), sgOuter);
        EXPECT_TRUE(editor.getSelectedNodeIds().empty());
        EXPECT_EQ(editor.getFlowAnimationUntil(), 0.0);
        EXPECT_TRUE(editor.getRootCamera().initialized);
        EXPECT_NEAR(editor.getRootCamera().scroll.x, 150.0f, 1e-2f);
        EXPECT_NEAR(editor.getRootCamera().scroll.y, -90.0f, 1e-2f);
        EXPECT_NEAR(editor.getRootCamera().zoom, 1.25f, 1e-3f);

        renderEditorFrame(editor);
        // First-entry auto-fit must have marked sgOuter->camera.initialized = true and moved away from Root's camera
        ASSERT_TRUE(graph->getSubgraph(sgOuter)->camera.initialized);
        ImVec2 fittedScroll(0.0f, 0.0f);
        float fittedZoom = 1.0f;
        ed::SetCurrentEditor(editor.getContext());
        ed::GetViewState(&fittedScroll, &fittedZoom);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(fittedScroll.x, graph->getSubgraph(sgOuter)->camera.scroll.x, 1e-2f);
        EXPECT_NEAR(fittedScroll.y, graph->getSubgraph(sgOuter)->camera.scroll.y, 1e-2f);
        EXPECT_NEAR(fittedZoom, graph->getSubgraph(sgOuter)->camera.zoom, 1e-3f);

        // Set a custom camera inside sgOuter
        ed::SetCurrentEditor(editor.getContext());
        ed::SetViewState(ImVec2(-220.0f, 45.0f), 0.8f);
        ed::SetCurrentEditor(nullptr);
        renderEditorFrame(editor);

        // 2. First entry into empty subgraph sgEmpty: saves sgOuter camera, centers empty canvas at (0,0), 1.0f
        ASSERT_TRUE(editor.enterSubgraph(sgEmpty, /*recordHistory=*/true));
        renderEditorFrame(editor);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.scroll.x, -220.0f, 1e-2f);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.scroll.y, 45.0f, 1e-2f);
        EXPECT_NEAR(graph->getSubgraph(sgOuter)->camera.zoom, 0.8f, 1e-3f);

        ASSERT_TRUE(graph->getSubgraph(sgEmpty)->camera.initialized);
        ed::SetCurrentEditor(editor.getContext());
        ImVec2 emptyScroll(99.0f, 99.0f);
        float emptyZoom = 99.0f;
        ed::GetViewState(&emptyScroll, &emptyZoom);
        EXPECT_NEAR(emptyScroll.x, 0.0f, 1e-2f);
        EXPECT_NEAR(emptyScroll.y, 0.0f, 1e-2f);
        EXPECT_NEAR(emptyZoom, 1.0f, 1e-3f);

        // Pan inside sgEmpty and save WHILE INSIDE sgEmpty!
        ed::SetViewState(ImVec2(33.0f, 44.0f), 0.6f);
        ed::SetCurrentEditor(nullptr);
        renderEditorFrame(editor);
        ASSERT_TRUE(editor.save());
    }

    // 3. Verify saved .fpp JSON has Root's camera in top-level "camera" and sgEmpty's active_subgraph_id + camera!
    {
        std::ifstream ifs(projPath);
        ASSERT_TRUE(ifs.good());
        nlohmann::json j;
        ifs >> j;
        ASSERT_TRUE(j.contains("camera") && j["camera"].is_object());
        EXPECT_NEAR(j["camera"]["scroll"][0].get<float>(), 150.0f, 1e-2f);
        EXPECT_NEAR(j["camera"]["scroll"][1].get<float>(), -90.0f, 1e-2f);
        EXPECT_NEAR(j["camera"]["zoom"].get<float>(), 1.25f, 1e-3f);
        EXPECT_EQ(j["graph_data"]["active_subgraph_id"].get<uint64_t>(), sgEmpty);
    }

    // 4. Reopen project in a fresh editor: restores sgEmpty + its camera, and stepping out restores sgOuter + Root!
    {
        FactoryNodeEditor reopened(sharedGd, projPath, "NavCamReopen");
        ASSERT_TRUE(reopened.isLoadedSuccessfully());
        EXPECT_EQ(reopened.getActiveSubgraphId(), sgEmpty);
        EXPECT_TRUE(reopened.getRootCamera().initialized);
        EXPECT_NEAR(reopened.getRootCamera().scroll.x, 150.0f, 1e-2f);
        EXPECT_NEAR(reopened.getRootCamera().scroll.y, -90.0f, 1e-2f);
        EXPECT_NEAR(reopened.getRootCamera().zoom, 1.25f, 1e-3f);

        ImVec2 sc(0.0f, 0.0f);
        float zm = 1.0f;
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, 33.0f, 1e-2f);
        EXPECT_NEAR(sc.y, 44.0f, 1e-2f);
        EXPECT_NEAR(zm, 0.6f, 1e-3f);

        ASSERT_TRUE(reopened.stepOutToParent());
        EXPECT_EQ(reopened.getActiveSubgraphId(), sgOuter);
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, -220.0f, 1e-2f);
        EXPECT_NEAR(sc.y, 45.0f, 1e-2f);
        EXPECT_NEAR(zm, 0.8f, 1e-3f);

        ASSERT_TRUE(reopened.stepOutToParent());
        EXPECT_EQ(reopened.getActiveSubgraphId(), kRootSubgraphId);
        ed::SetCurrentEditor(reopened.getContext());
        ed::GetViewState(&sc, &zm);
        ed::SetCurrentEditor(nullptr);
        EXPECT_NEAR(sc.x, 150.0f, 1e-2f);
        EXPECT_NEAR(sc.y, -90.0f, 1e-2f);
        EXPECT_NEAR(zm, 1.25f, 1e-3f);
    }
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_DoubleClickCardsPortalsAndKeyboardMouseHistoryShortcuts) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_keys_test", "name": "Subgraph Nav Keys Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
          "in": [], "out": [["ore", 10.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"],
          "in": [["ore", 10.0]], "out": [["ingot", 10.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_nav_keys";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    AppSettings savedSettings = SettingsManager::instance().getSettings();
    AppSettings testSettings = savedSettings;
    testSettings.snapToGrid = false;
    testSettings.snapModifierMode = SnapModifierMode::TapToggle;
    SettingsManager::instance().setSettings(testSettings);

    Application app;
    const fs::path projFile = dirA / "nav_keys.fpp";
    app.createNewEditor(gdPath, projFile, "NavKeys", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t minerId = graph->addNode("Miner", "mine_ore");
    ASSERT_TRUE(graph->setNodePosition(minerId, Vec2{60.0f, 140.0f}));
    const uint64_t smelterId = graph->addNode("Smelter", "smelt");
    ASSERT_TRUE(graph->setNodePosition(smelterId, Vec2{280.0f, 140.0f}));
    const uint64_t sgA = graph->addSubgraph("Smelting", kRootSubgraphId, Vec2{380.0f, 140.0f});
    ASSERT_TRUE(graph->setNodeSubgraph(smelterId, sgA));
    ASSERT_TRUE(graph->setSubgraphCamera(sgA, SubgraphCamera{Vec2{-160.0f, 0.0f}, 1.0f, true}));
    const uint64_t minerOut = graph->getNode(minerId)->output_ports[0];
    const uint64_t smelterIn = graph->getNode(smelterId)->input_ports[0];
    ASSERT_NE(graph->addConnection(minerOut, smelterIn), static_cast<uint64_t>(-1));

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    auto getNodeScreenCenter = [&](ed::NodeId nid) -> ImVec2 {
        auto* detail = reinterpret_cast<ed::Detail::EditorContext*>(editor->getContext());
        ed::Detail::Node* n = detail ? detail->FindNode(nid) : nullptr;
        if (!n) return ImVec2(0.0f, 0.0f);
        ed::SetCurrentEditor(editor->getContext());
        const ImVec2 sc = ed::CanvasToScreen(n->m_Bounds.GetCenter());
        ed::SetCurrentEditor(nullptr);
        return sc;
    };

    ImGuiIO& io = ImGui::GetIO();
    io.DeltaTime = 1.0f / 60.0f;
    ed::SetCurrentEditor(editor->getContext());
    ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
    ed::SetCurrentEditor(nullptr);
    renderApp();
    renderApp();

    // Focus canvas window
    const ImVec2 sgCardCenter = getNodeScreenCenter(IdUtils::toSubgraphNodeId(sgA));
    ASSERT_GT(sgCardCenter.x, 1.0f);
    ASSERT_GT(sgCardCenter.y, 1.0f);

    // 1. Double-click Subgraph Card -> steps into sgA!
    io.AddMousePosEvent(sgCardCenter.x, sgCardCenter.y);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 2. Inside sgA: Double-click incoming Boundary Portal Card -> jumps to Miner on Root and selects it!
    renderApp();
    const ImVec2 portalCenter = getNodeScreenCenter(IdUtils::toPortalNodeId(minerOut));
    ASSERT_GT(portalCenter.x, 1.0f);
    io.AddMousePosEvent(portalCenter.x, portalCenter.y);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    io.AddMouseButtonEvent(0, true);
    renderApp();
    io.AddMouseButtonEvent(0, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), std::vector<uint64_t>{minerId});

    // 3. Hover priority for E: Miner is selected, mouse hovers sgA card -> pressing E steps into sgA!
    renderApp();
    const ImVec2 sgCenter2 = getNodeScreenCenter(IdUtils::toSubgraphNodeId(sgA));
    io.AddMousePosEvent(sgCenter2.x, sgCenter2.y);
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_E, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_E, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 4. Inside sgA: hover Portal Card + E -> jumps to Miner on Root!
    renderApp();
    const ImVec2 portalCenter2 = getNodeScreenCenter(IdUtils::toPortalNodeId(minerOut));
    io.AddMousePosEvent(portalCenter2.x, portalCenter2.y);
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_E, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_E, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), std::vector<uint64_t>{minerId});

    // 5. Select single Subgraph Card + Enter -> steps into sgA!
    io.AddMousePosEvent(10.0f, 10.0f); // Move cursor off any card
    renderApp();
    ed::SetCurrentEditor(editor->getContext());
    ed::SelectNode(IdUtils::toSubgraphNodeId(sgA), /*append=*/false);
    ed::SetCurrentEditor(nullptr);
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Enter, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Enter, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    // 6. Step Out via Q, then re-enter, Step Out via Backspace, re-enter, Step Out via Alt+Up (no snap toggle!)
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Q, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Q, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Backspace, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_Backspace, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    renderApp();
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_UpArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_UpArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    // 7. Browser-style Back/Forward via Mouse4/Mouse5 and Alt+Left/Alt+Right (even when canvas NOT focused!)
    // Current history ends with [..., sgA, Root]; Back goes to sgA, Forward returns to Root.
    setEditorFocused(*editor, false);
    io.AddMouseButtonEvent(3, true);
    renderApp();
    io.AddMouseButtonEvent(3, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    io.AddMouseButtonEvent(4, true);
    renderApp();
    io.AddMouseButtonEvent(4, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_LeftArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_LeftArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    io.AddKeyEvent(ImGuiMod_Alt, true);
    io.AddKeyEvent(ImGuiKey_LeftAlt, true);
    io.AddKeyEvent(ImGuiKey_RightArrow, true);
    renderApp();
    io.AddKeyEvent(ImGuiKey_RightArrow, false);
    io.AddKeyEvent(ImGuiKey_LeftAlt, false);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_FALSE(SettingsManager::instance().getSettings().snapToGrid);

    // 8. WantTextInput suppresses Q / Backspace / Alt+Left
    ASSERT_TRUE(editor->enterSubgraph(sgA, true));
    setEditorFocused(*editor, true);
    io.AddKeyEvent(ImGuiKey_Q, true);
    ImGui::NewFrame();
    io.WantTextInput = true;
    handleApplicationShortcuts(app);
    ImGui::EndFrame();
    io.AddKeyEvent(ImGuiKey_Q, false);
    EXPECT_EQ(editor->getActiveSubgraphId(), sgA);

    SettingsManager::instance().setSettings(savedSettings);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_SilentCrossScopeUndoRedoAndNearestAncestorFallback) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_undo_test", "name": "Subgraph Nav Undo Test" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [ { "id": "ore", "name": "Iron Ore" } ],
      "machines":  [ { "id": "miner", "name": "Miner" } ],
      "recipes":   [ { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                       "in": [], "out": [["ore", 10.0]] } ]
    })JSON";
    gamedata::GamePackage pkg;
    gamedata::LoadReport report;
    ASSERT_TRUE(gamedata::loadGamePackageFromMemory(manifest, {}, pkg, report));

    FactoryNodeEditor editor(pkg, dirA / "nav_undo.fpp", "NavUndo");
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Build Root -> sgA -> sgB -> sgC
    const uint64_t sgA = graph->addSubgraph("A", kRootSubgraphId);
    const uint64_t sgB = graph->addSubgraph("B", sgA);
    const uint64_t sgC = graph->addSubgraph("C", sgB);
    renderEditorFrame(editor);

    // Visit A and save distinct camera, then visit B and save distinct camera, then C
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(111.0f, 222.0f), 0.75f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ASSERT_TRUE(editor.enterSubgraph(sgB, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(333.0f, 444.0f), 1.5f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    ed::SetCurrentEditor(editor.getContext());
    ed::SetViewState(ImVec2(555.0f, 666.0f), 0.5f);
    ed::SetCurrentEditor(nullptr);
    renderEditorFrame(editor);

    // 1. Silent cross-scope Undo/Redo (S14): add a node inside sgC, step out to sgA, undo -> stays in sgA!
    editor.executeCommand(std::make_unique<AddNodeCommand>(
        "InnerMiner", "mine_ore", static_cast<uint64_t>(-1), Vec2{0.0f, 0.0f}, "miner", sgC));
    ASSERT_EQ(graph->getNodes().size(), 1u);
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    editor.undo();
    EXPECT_EQ(graph->getNodes().size(), 0u);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA); // Stayed silently in sgA!
    editor.redo();
    EXPECT_EQ(graph->getNodes().size(), 1u);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA); // Stayed silently in sgA!

    // 2. Undo deletes currently active subgraph sgD -> falls back silently to parent sgC and restores sgC's camera!
    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    const uint64_t sgD = editor.createEmptySubgraphAt(Vec2{50.0f, 50.0f});
    ASSERT_NE(sgD, kRootSubgraphId);
    ASSERT_TRUE(editor.enterSubgraph(sgD, true));
    EXPECT_EQ(editor.getActiveSubgraphId(), sgD);

    editor.undo(); // Removes sgD while we are inside sgD!
    EXPECT_EQ(graph->getSubgraph(sgD), nullptr);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgC);
    ImVec2 sc(0.0f, 0.0f);
    float zm = 1.0f;
    ed::SetCurrentEditor(editor.getContext());
    ed::GetViewState(&sc, &zm);
    ed::SetCurrentEditor(nullptr);
    EXPECT_NEAR(sc.x, 555.0f, 1e-2f);
    EXPECT_NEAR(sc.y, 666.0f, 1e-2f);
    EXPECT_NEAR(zm, 0.5f, 1e-3f);

    // 3. Multi-level ancestor deletion: delete sgB (which contains sgC), undo to restore, enter sgC,
    //    then redo deletion -> falls back to nearest surviving ancestor sgA and restores sgA's camera!
    ASSERT_TRUE(editor.enterSubgraph(sgA, true));
    editor.executeCommand(std::make_unique<DeleteSubgraphCommand>(sgB));
    ASSERT_EQ(graph->getSubgraph(sgB), nullptr);
    ASSERT_EQ(graph->getSubgraph(sgC), nullptr);
    editor.undo();
    ASSERT_NE(graph->getSubgraph(sgB), nullptr);
    ASSERT_NE(graph->getSubgraph(sgC), nullptr);

    ASSERT_TRUE(editor.enterSubgraph(sgC, true));
    ASSERT_EQ(editor.getActiveSubgraphId(), sgC);
    editor.redo(); // Deletes sgB AND sgC while inside sgC!
    EXPECT_EQ(graph->getSubgraph(sgC), nullptr);
    EXPECT_EQ(graph->getSubgraph(sgB), nullptr);
    EXPECT_EQ(editor.getActiveSubgraphId(), sgA);
    ed::SetCurrentEditor(editor.getContext());
    ed::GetViewState(&sc, &zm);
    ed::SetCurrentEditor(nullptr);
    EXPECT_NEAR(sc.x, 111.0f, 1e-2f);
    EXPECT_NEAR(sc.y, 222.0f, 1e-2f);
    EXPECT_NEAR(zm, 0.75f, 1e-3f);

    // History navigation skips deleted sgB/sgC cleanly
    EXPECT_TRUE(editor.canNavigateBack());
    EXPECT_TRUE(editor.navigateBack());
    EXPECT_EQ(editor.getActiveSubgraphId(), kRootSubgraphId);
}

TEST_F(ApplicationLifecycleTest, SubgraphNav_StatusBarBreadcrumbsOverflowDropdownAndMutedPill) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_nav_bc_test", "name": "BC" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [ { "id": "ore", "name": "Iron Ore" } ],
      "machines":  [ { "id": "miner", "name": "Miner" } ],
      "recipes":   [ { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],
                       "in": [], "out": [["ore", 10.0]] } ]
    })JSON";
    const fs::path gdDir = dirA / "gd_nav_bc";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.createNewEditor(gdPath, dirA / "nav_bc.fpp", "NavBC", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t l1 = graph->addSubgraph("PetrochemicalPlant", kRootSubgraphId);
    const uint64_t l2 = graph->addSubgraph("NaphthaCrackingUnit", l1);
    const uint64_t l3 = graph->addSubgraph("EthyleneDistillation", l2);
    const uint64_t l4 = graph->addSubgraph("PolyethyleneReactor", l3);
    ASSERT_TRUE(graph->setSubgraphMuted(l2, true)); // l4 inherits mute from l2!

    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 origDisplaySize = io.DisplaySize;
    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Wide window: all segments rendered, clicking ancestor l1 jumps directly to l1!
    io.DisplaySize = ImVec2(1920.0f, 900.0f);
    ASSERT_TRUE(editor->enterSubgraph(l4, true));
    renderApp();
    renderApp();

    ImGuiWindow* sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    EXPECT_TRUE(graph->isSubgraphEffectivelyMuted(l4));

    const std::string l1BtnId = "##sb_bc_" + std::to_string(l1);
    ImGui::ActivateItemByID(ImHashStr(l1BtnId.c_str(), 0, sbWin->ID));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), l1);

    // 2. Narrow window inside l4: middle ancestors collapse into "##sb_bc_ellipsis" dropdown -> clicking l2 jumps to l2!
    ASSERT_TRUE(editor->enterSubgraph(l4, true));
    io.DisplaySize = ImVec2(980.0f, 700.0f);
    renderApp();
    renderApp();

    sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    ImGui::ActivateItemByID(ImHashStr("##sb_bc_ellipsis", 0, sbWin->ID));
    renderApp();
    renderApp();

    ImGuiWindow* overflowPopup = findOpenPopupWindow();
    ASSERT_NE(overflowPopup, nullptr);
    const ImGuiID l2Scope = ImHashData(&l2, sizeof(int), overflowPopup->ID);
    ImGui::ActivateItemByID(ImHashStr("NaphthaCrackingUnit", 0, l2Scope));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), l2);

    // 3. Click Root breadcrumb -> returns to Root
    sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    ImGui::ActivateItemByID(ImHashStr("##sb_bc_0", 0, sbWin->ID));
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);

    io.DisplaySize = origDisplaySize;
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_InspectorTotalsExplorerProblemsAndRename) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_wb_test", "name": "Subgraph WB" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "option_sets": {
        "tiers": {
          "options": [
            { "key": "lv", "label": "LV" },
            { "key": "hv", "label": "HV" }
          ]
        }
      },
      "parameters": {
        "tier": { "type": "enum", "label": "Tier", "option_set": "tiers", "default": "lv" }
      },
      "metrics": {
        "power": { "label": "Power", "unit": "MW", "aggregate": "sum", "display": ["totals", "body"] }
      },
      "profiles": {
        "tiered": {
          "params": ["tier"],
          "metrics": { "power": { "value": "node.machines * 10.0" } }
        }
      },
      "machines": [
        { "id": "miner",   "name": "Miner",   "profile": "tiered" },
        { "id": "smelter", "name": "Smelter", "profile": "tiered" },
        { "id": "press",   "name": "Press",   "profile": "tiered" }
      ],
      "recipes": [
        { "id": "mine_ore",    "name": "Mine Ore",    "time": 1.0, "machines": ["miner"],   "in": [],               "out": [["ore", 2.0]] },
        { "id": "smelt_ingot", "name": "Smelt Ingot", "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]],   "out": [["ingot", 1.0]] },
        { "id": "make_plate",  "name": "Make Plate",  "time": 1.0, "machines": ["press"],   "in": [["ingot", 2.0]], "out": [["plate", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_wb";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.setInspectorOpen(true);
    app.setTotalsOpen(true);
    app.setExplorerOpen(true);
    app.setProblemsOpen(true);
    app.createNewEditor(gdPath, dirA / "sg_wb.fpp", "SubgraphWB", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner (capped 2 ore/s) -> Subgraph Petrochem { Smelter -> Subgraph Poly { Plate Press (target 10 plate/s -> bottlenecked!) } }
    // Plus an empty subgraph EmptyBox.
    const uint64_t nMine = graph->addNode("Root Miner", "mine_ore");
    const uint64_t nSmelt = graph->addNode("Inner Smelter", "smelt_ingot");
    const uint64_t nPress = graph->addNode("Deep Press", "make_plate");
    const uint64_t sgOuter = graph->addSubgraph("Petrochem", kRootSubgraphId, Vec2{300.0f, 0.0f});
    const uint64_t sgInner = graph->addSubgraph("Polyethylene", sgOuter, Vec2{250.0f, 0.0f});
    const uint64_t sgEmpty = graph->addSubgraph("EmptyBox", kRootSubgraphId, Vec2{600.0f, 0.0f});

    ASSERT_TRUE(graph->setNodeSubgraph(nSmelt, sgOuter));
    ASSERT_TRUE(graph->setNodeSubgraph(nPress, sgInner));

    const uint64_t pMineOut = graph->getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = graph->getNode(nPress)->input_ports[0];
    const uint64_t pPressOut = graph->getNode(nPress)->output_ports[0];

    ASSERT_NE(graph->addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pPressIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pMineOut, 2.0, ConstraintMode::LIMIT));
    ASSERT_TRUE(graph->setPortConstraint(pPressOut, 10.0, ConstraintMode::TARGET));
    editorRunSolve(*editor);

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Select single Subgraph Card -> Inspector renders Subgraph Inspector + recursive Selection Totals!
    editorSelectCanvasItems(*editor, {}, {sgOuter}, /*append=*/false);
    editor->setTotalsScope(TotalsScope::Selection);
    renderApp();
    renderApp();

    const ScopedTotalsResult& selTotals = editor->getCachedTotals();
    EXPECT_EQ(selTotals.scope, TotalsScope::Selection);
    EXPECT_EQ(selTotals.scoped_node_count, 2u); // nSmelt + nPress expanded recursively!

    // Inner Nodes Bulk Edit cache covers both recursive recipe nodes (nSmelt & nPress)
    const SharedInspectorData& innerBulk = editorGetSubgraphInnerBulk(*editor, sgOuter);
    EXPECT_EQ(innerBulk.valid_node_ids.size(), 2u);
    auto bulkTierCmd = buildBulkChangeParamCommand(
        *graph, innerBulk.valid_node_ids,
        "tier", gamedata::ParamValue::string("hv"));
    ASSERT_NE(bulkTierCmd, nullptr);
    editor->executeCommand(std::move(bulkTierCmd));
    EXPECT_EQ(graph->getNodeParam(nSmelt, "tier")->asString(), "hv");
    EXPECT_EQ(graph->getNodeParam(nPress, "tier")->asString(), "hv");
    EXPECT_EQ(graph->getNodeParam(nMine, "tier")->asString(), "lv"); // Root miner untouched!
    editor->undo();
    EXPECT_EQ(graph->getNodeParam(nSmelt, "tier")->asString(), "lv");
    EXPECT_EQ(graph->getNodeParam(nPress, "tier")->asString(), "lv");

    // 2. Multi-select mixed Subgraph Card + Root Node -> expands all 3 nodes into BulkEdit & Selection Totals!
    editorSelectCanvasItems(*editor, {nMine}, {sgOuter}, /*append=*/false);
    renderApp();
    EXPECT_EQ(editorGetSharedInspector(*editor).valid_node_ids.size(), 3u);
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 3u);

    // 3. TotalsScope::Subgraph inside populated sgOuter vs empty sgEmpty
    editor->setTotalsScope(TotalsScope::Subgraph);
    ASSERT_TRUE(editor->enterSubgraph(sgOuter, true));
    renderApp();
    const size_t recomputesAtOuter = editor->getTotalsRecomputeCount();
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 2u); // nSmelt + nPress

    ASSERT_TRUE(editor->enterSubgraph(sgInner, true));
    renderApp();
    EXPECT_GT(editor->getTotalsRecomputeCount(), recomputesAtOuter);
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 1u); // nPress only

    ASSERT_TRUE(editor->enterSubgraph(sgEmpty, true));
    renderApp();
    EXPECT_EQ(editor->getCachedTotals().scoped_node_count, 0u); // Empty subgraph -> 0, NOT Project!

    // 4. Inside sgOuter: select Boundary Portal -> Portal Inspector renders cleanly;
    //    mute sgOuter & select nSmelt -> parent-muted banner renders cleanly!
    ASSERT_TRUE(editor->enterSubgraph(sgOuter, true));
    renderApp();
    {
        ed::SetCurrentEditor(editor->getContext());
        ed::ClearSelection();
        ed::SelectNode(IdUtils::toPortalNodeId(pMineOut), false);
        editorSyncSelection(*editor);
        ed::SetCurrentEditor(nullptr);
    }
    EXPECT_EQ(editor->getSelectedPortalIds(), (std::vector<uint64_t>{pMineOut}));
    renderApp();

    ASSERT_TRUE(graph->setSubgraphMuted(sgOuter, true));
    editorSelectCanvasItems(*editor, {nSmelt}, {}, /*append=*/false);
    renderApp();
    ASSERT_TRUE(graph->setSubgraphMuted(sgOuter, false));
    editorRunSolve(*editor);

    // 5. Hierarchical Graph Explorer tree & focusSubgraph cross-scope jump
    const ExplorerTree& tree = editor->getCachedExplorerTree();
    EXPECT_EQ(tree.root.total_node_count, 3u);
    EXPECT_EQ(tree.root.child_subgraphs.size(), 2u); // EmptyBox, Petrochem
    editor->focusSubgraph(sgInner, /*zoomToFit=*/false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), sgOuter);
    EXPECT_EQ(editor->getSelectedSubgraphIds(), (std::vector<uint64_t>{sgInner}));

    // 6. Problems panel subgraph_path & cross-scope Go to Cause jump
    const auto& problems = editor->getCachedProblems();
    uint64_t causeNodeId = static_cast<uint64_t>(-1);
    bool foundInnerBn = false;
    for (const auto& p : problems) {
        if (p.severity == ProblemSeverity::Bottleneck && p.node_id == nPress) {
            foundInnerBn = true;
            EXPECT_EQ(p.subgraph_id, sgInner);
            EXPECT_EQ(p.subgraph_path, "Petrochem / Polyethylene");
            ASSERT_FALSE(p.causes.empty());
            causeNodeId = p.causes[0].node_id;
        }
    }
    ASSERT_TRUE(foundInnerBn);
    EXPECT_EQ(causeNodeId, nMine);
    ASSERT_TRUE(editor->enterSubgraph(sgInner, true));
    editor->focusNode(causeNodeId, /*zoomToFit=*/false);
    renderApp();
    EXPECT_EQ(editor->getActiveSubgraphId(), kRootSubgraphId);
    EXPECT_EQ(editor->getSelectedNodeIds(), (std::vector<uint64_t>{nMine}));

    // 7. Rename Subgraph Popup & Help -> Keyboard Shortcuts modal smoke checks
    editor->openRenameSubgraphPopup(sgOuter);
    renderApp();
    EXPECT_TRUE(editor->isRenameSubgraphPopupOpen());
    app.setShortcutsModalOpen(true);
    renderApp();
    EXPECT_TRUE(app.isShortcutsModalOpen());
    app.setShortcutsModalOpen(false);
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_RecursiveClipboardCopyCutPasteAndDuplicate) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_clip_test", "name": "Subgraph Clip" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" },
        { "id": "plate", "name": "Iron Plate" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" },
        { "id": "press",   "name": "Press" }
      ],
      "recipes": [
        { "id": "mine_ore",    "name": "Mine Ore",    "time": 1.0, "machines": ["miner"],   "in": [],               "out": [["ore", 2.0]] },
        { "id": "smelt_ingot", "name": "Smelt Ingot", "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]],   "out": [["ingot", 1.0]] },
        { "id": "make_plate",  "name": "Make Plate",  "time": 1.0, "machines": ["press"],   "in": [["ingot", 2.0]], "out": [["plate", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_clip";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.createNewEditor(gdPath, dirA / "sg_clip.fpp", "SubgraphClip", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor& editor = *app.getEditor(0);
    FactoryGraph* graph = editor.getGraph();
    ASSERT_NE(graph, nullptr);

    // Root Miner -> Outer { Smelter -> Inner { Plate Press } }, with crossing waypoint inside Outer + Empty Subgraph
    const uint64_t nMine = graph->addNode("Miner", "mine_ore");
    const uint64_t nSmelt = graph->addNode("Smelter", "smelt_ingot");
    const uint64_t nPress = graph->addNode("Press", "make_plate");
    const uint64_t sgOuter = graph->addSubgraph("Outer", kRootSubgraphId, Vec2{200.0f, 100.0f});
    const uint64_t sgInner = graph->addSubgraph("Inner", sgOuter, Vec2{180.0f, 40.0f});
    const uint64_t sgEmpty = graph->addSubgraph("EmptyTarget", kRootSubgraphId, Vec2{600.0f, 100.0f});

    ASSERT_TRUE(graph->setSubgraphAccentColor(sgOuter, "purple"));
    ASSERT_TRUE(graph->setSubgraphIcon(sgOuter, SubgraphIconSpec{SubgraphIconKind::Resource, "plate"}));
    ASSERT_TRUE(graph->setNodeSubgraph(nSmelt, sgOuter));
    ASSERT_TRUE(graph->setNodeSubgraph(nPress, sgInner));

    const uint64_t pMineOut = graph->getNode(nMine)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pPressIn = graph->getNode(nPress)->input_ports[0];
    ASSERT_NE(graph->addConnection(pMineOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pPressIn), static_cast<uint64_t>(-1));

    CrossingWaypointKey cwKey;
    cwKey.canvas_subgraph_id = sgOuter;
    cwKey.from = VisualEndpointKey{VisualEndpointKind::RealPort, pSmeltOut, "", true};
    cwKey.to = VisualEndpointKey{VisualEndpointKind::SubgraphProxyPin, sgInner, "ingot", false};
    graph->setCrossingWaypoints(cwKey, CrossingWaypointData{{Vec2{90.0f, 35.0f}}, std::nullopt});

    // 1. Copy sgOuter -> populates nested subgraphs, nodes, internal wire, and crossing waypoint
    editorSelectCanvasItems(editor, {}, {sgOuter}, /*append=*/false);
    CopyBuffer buf;
    editor.copy(buf);
    EXPECT_EQ(buf.subgraphs.size(), 2u);
    EXPECT_EQ(buf.rootCopiedSubgraphIds, (std::unordered_set<uint64_t>{sgOuter}));
    EXPECT_EQ(buf.nodes.size(), 2u);
    EXPECT_EQ(buf.crossingWaypoints.size(), 1u);

    // 2. Paste into sgEmpty (non-Root target!) -> creates cloned Outer + Inner inside sgEmpty!
    ASSERT_TRUE(editor.enterSubgraph(sgEmpty, false));
    editor.paste(buf, /*mapExternalConnections=*/false);
    EXPECT_EQ(graph->getSubgraphs().size(), 5u);
    EXPECT_EQ(graph->getNodes().size(), 5u);
    EXPECT_EQ(graph->getDirectChildSubgraphs(sgEmpty).size(), 1u);
    const uint64_t pastedOuterId = graph->getDirectChildSubgraphs(sgEmpty)[0];
    const Subgraph* pastedOuter = graph->getSubgraph(pastedOuterId);
    ASSERT_NE(pastedOuter, nullptr);
    EXPECT_EQ(pastedOuter->accent_color, "purple");
    EXPECT_EQ(pastedOuter->icon, (SubgraphIconSpec{SubgraphIconKind::Resource, "plate"}));
    EXPECT_EQ(graph->getDirectChildSubgraphs(pastedOuterId).size(), 1u);
    EXPECT_EQ(graph->collectSubgraphDescendantNodes(pastedOuterId).size(), 2u);
    EXPECT_EQ(graph->getAllCrossingWaypoints().size(), 2u); // Original + remapped clone!

    // Undo removes the pasted subtree cleanly
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);
    EXPECT_EQ(graph->getNodes().size(), 3u);

    // 3. Paste Special (Ctrl+Shift+V) at Root preserves external connection from Root Miner!
    ASSERT_TRUE(editor.enterSubgraph(kRootSubgraphId, false));
    const size_t connsBeforeSpecial = graph->getConnections().size();
    editor.paste(buf, /*mapExternalConnections=*/true);
    // 1 internal (smelter->press) + 1 mapped external (root miner -> pasted smelter) = +2 connections!
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial + 2u);
    editor.undo();
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial);

    // 4. Duplicate selected Subgraph Card (internal connections only, +32 offset)
    editorSelectCanvasItems(editor, {}, {sgOuter}, /*append=*/false);
    editor.duplicateSelection();
    EXPECT_EQ(graph->getSubgraphs().size(), 5u);
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial + 1u); // Only internal wire duplicated
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);

    // 5. Copy & Paste an empty subgraph succeeds (not rejected because nodes.empty())
    editorSelectCanvasItems(editor, {}, {sgEmpty}, /*append=*/false);
    CopyBuffer emptyBuf;
    editor.copy(emptyBuf);
    EXPECT_EQ(emptyBuf.subgraphs.size(), 1u);
    EXPECT_TRUE(emptyBuf.nodes.empty());
    editor.paste(emptyBuf, /*mapExternalConnections=*/false);
    EXPECT_EQ(graph->getSubgraphs().size(), 4u);
    editor.undo();
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);

    // 6. Cut mixed Root Node + Subgraph Card -> single undoable command deletes both & restores cleanly
    editorSelectCanvasItems(editor, {nMine}, {sgOuter}, /*append=*/false);
    CopyBuffer cutBuf;
    editor.cut(cutBuf);
    EXPECT_EQ(graph->getNodes().size(), 0u);
    EXPECT_EQ(graph->getSubgraphs().size(), 1u); // Only sgEmpty survives
    editor.undo();
    EXPECT_EQ(graph->getNodes().size(), 3u);
    EXPECT_EQ(graph->getSubgraphs().size(), 3u);
    EXPECT_EQ(graph->getConnections().size(), connsBeforeSpecial);
}

TEST_F(ApplicationLifecycleTest, SubgraphWorkbench_VirtualTerminalStubsPromoteUnplugAndDetach) {
    const std::string manifest = R"JSON({
      "schema_version": 4,
      "game": { "id": "sg_stub_ui_test", "name": "Stub UI" },
      "units": { "recipe_time": "s", "default_rate": "s" },
      "resources": [
        { "id": "ore",   "name": "Iron Ore" },
        { "id": "ingot", "name": "Iron Ingot" }
      ],
      "machines": [
        { "id": "miner",   "name": "Miner" },
        { "id": "smelter", "name": "Smelter" }
      ],
      "recipes": [
        { "id": "mine_ore", "name": "Mine Ore", "time": 1.0, "machines": ["miner"],   "in": [],             "out": [["ore", 2.0]] },
        { "id": "smelt",    "name": "Smelt",    "time": 1.0, "machines": ["smelter"], "in": [["ore", 1.0]], "out": [["ingot", 1.0]] }
      ]
    })JSON";
    const fs::path gdDir = dirA / "gd_sg_stub_ui";
    fs::create_directories(gdDir);
    const fs::path gdPath = gdDir / "game.json";
    {
        std::ofstream ofs(gdPath);
        ofs << manifest;
    }

    Application app;
    app.setInspectorOpen(true);
    app.createNewEditor(gdPath, dirA / "sg_stub_ui.fpp", "StubUI", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* editor = app.getEditor(0);
    ASSERT_NE(editor, nullptr);
    FactoryGraph* graph = editor->getGraph();
    ASSERT_NE(graph, nullptr);

    const uint64_t sg = graph->addSubgraph("SmeltUnit", kRootSubgraphId, Vec2{300.0f, 100.0f});
    const uint64_t nImp = graph->addVirtualNode(NodeKind::ResourceSource, "ore", "Ore Stub");
    const uint64_t nSmelt = graph->addNode("Smelter", "smelt");
    const uint64_t nExp = graph->addVirtualNode(NodeKind::ResourceSink, "ingot", "Ingot Stub");
    for (uint64_t nid : {nImp, nSmelt, nExp}) {
        ASSERT_TRUE(graph->setNodeSubgraph(nid, sg));
    }
    const uint64_t pImpOut = graph->getNode(nImp)->output_ports[0];
    const uint64_t pSmeltIn = graph->getNode(nSmelt)->input_ports[0];
    const uint64_t pSmeltOut = graph->getNode(nSmelt)->output_ports[0];
    const uint64_t pExpIn = graph->getNode(nExp)->input_ports[0];
    ASSERT_NE(graph->addConnection(pImpOut, pSmeltIn), static_cast<uint64_t>(-1));
    ASSERT_NE(graph->addConnection(pSmeltOut, pExpIn), static_cast<uint64_t>(-1));
    ASSERT_TRUE(graph->setPortConstraint(pExpIn, 10.0, ConstraintMode::TARGET));
    editorRunSolve(*editor);

    auto renderApp = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // 1. Subgraph Card renders with both stub pins; Inspector renders Promote & Unplug actions cleanly
    editorSelectCanvasItems(*editor, {}, {sg}, /*append=*/false);
    renderApp();
    {
        const SubgraphCanvasView& view = editor->getCachedCanvasView();
        ASSERT_EQ(view.subgraph_cards.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].input_pins.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].output_pins.size(), 1u);
        EXPECT_TRUE(view.subgraph_cards[0].input_pins[0].has_stub_terminals);
        EXPECT_TRUE(view.subgraph_cards[0].output_pins[0].has_stub_terminals);
    }

    // 2. Promote Terminals to Parent -> moves nImp & nExp to Root keeping wires & constraints!
    ASSERT_TRUE(editor->promoteSubgraphStubTerminalsToParent(sg));
    EXPECT_EQ(graph->getNode(nImp)->subgraph_id, kRootSubgraphId);
    EXPECT_EQ(graph->getNode(nExp)->subgraph_id, kRootSubgraphId);
    EXPECT_TRUE(graph->connectionExists(pImpOut, pSmeltIn));
    EXPECT_TRUE(graph->connectionExists(pSmeltOut, pExpIn));
    EXPECT_NEAR(graph->getPort(pExpIn)->user_constraint, 10.0, 1e-9);

    // 3. Step inside sg: pImpOut is now an incoming Boundary Portal -> Detach to Local Import!
    ASSERT_TRUE(editor->enterSubgraph(sg, true));
    renderApp();
    ASSERT_TRUE(editor->detachPortalToVirtualTerminal(pImpOut));
    EXPECT_FALSE(graph->connectionExists(pImpOut, pSmeltIn));
    ASSERT_EQ(editor->getSelectedNodeIds().size(), 1u);
    const uint64_t detachedImpId = editor->getSelectedNodeIds()[0];
    ASSERT_NE(graph->getNode(detachedImpId), nullptr);
    EXPECT_EQ(graph->getNode(detachedImpId)->kind, NodeKind::ResourceSource);
    EXPECT_EQ(graph->getNode(detachedImpId)->subgraph_id, sg);
    // Render Virtual Terminal Inspector (shows Local only + Move to Parent)
    renderApp();

    // Undo detach restores portal wire, undo promote puts stubs back inside sg
    editor->undo();
    EXPECT_TRUE(graph->connectionExists(pImpOut, pSmeltIn));
    editor->undo();
    EXPECT_EQ(graph->getNode(nImp)->subgraph_id, sg);
    EXPECT_EQ(graph->getNode(nExp)->subgraph_id, sg);

    // 4. Unplug Internal Terminals -> deletes nImp & nExp leaving unwired recipe ports on Smelter
    ASSERT_TRUE(editor->enterSubgraph(kRootSubgraphId, false));
    ASSERT_TRUE(editor->unplugSubgraphStubTerminals(sg));
    EXPECT_EQ(graph->getNode(nImp), nullptr);
    EXPECT_EQ(graph->getNode(nExp), nullptr);
    renderApp();
    {
        const SubgraphCanvasView& view = editor->getCachedCanvasView();
        ASSERT_EQ(view.subgraph_cards.size(), 1u);
        ASSERT_EQ(view.subgraph_cards[0].input_pins.size(), 1u);
        EXPECT_TRUE(view.subgraph_cards[0].input_pins[0].has_unwired_ports);
        EXPECT_FALSE(view.subgraph_cards[0].input_pins[0].has_stub_terminals);
    }
    editor->undo();
    ASSERT_NE(graph->getNode(nImp), nullptr);
    ASSERT_NE(graph->getNode(nExp), nullptr);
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

TEST_F(ApplicationLifecycleTest, PackMigrationSuspendsAutosaveCreatesBackupOnFirstSaveAndClearsUndo) {
    const fs::path packsDir = tempRoot / "packs";
    const fs::path v1Dir = packsDir / "demo" / "v1";
    const fs::path v2Dir = packsDir / "demo" / "v2";
    fs::create_directories(v1Dir);
    fs::create_directories(v2Dir);

    const std::string v1Json = R"JSON({
        "schema_version": 4,
        "game": { "id": "demo", "name": "Demo Game", "data_version": "1.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "profiles": { "std": { "craft_time": "recipe.time / machine.speed" } },
        "resources": [
            { "id": "iron",  "name": "Iron",  "kind": "item" },
            { "id": "plate", "name": "Plate", "kind": "item" }
        ],
        "machines": [
            { "id": "smelter", "name": "Smelter", "speed": 1.0, "profile": "std" }
        ],
        "recipes": [
            { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
              "in": [["iron", 1.0]], "out": [["plate", 1.0]] },
            { "id": "legacy_rec", "name": "Legacy", "time": 1.0, "machines": ["smelter"],
              "in": [], "out": [["iron", 1.0]] }
        ]
    })JSON";
    const std::string v2Json = R"JSON({
        "schema_version": 4,
        "game": { "id": "demo", "name": "Demo Game", "data_version": "2.0" },
        "units": { "recipe_time": "s", "default_rate": "min" },
        "profiles": { "std": { "craft_time": "recipe.time / machine.speed" } },
        "resources": [
            { "id": "iron",  "name": "Iron",  "kind": "item" },
            { "id": "plate", "name": "Plate", "kind": "item" }
        ],
        "machines": [
            { "id": "smelter", "name": "Smelter", "speed": 1.0, "profile": "std" }
        ],
        "recipes": [
            { "id": "smelt", "name": "Smelt", "time": 1.0, "machines": ["smelter"],
              "in": [["iron", 1.0]], "out": [["plate", 1.0]] }
        ]
    })JSON";

    { std::ofstream ofs(v1Dir / "game.json"); ofs << v1Json; }
    { std::ofstream ofs(v2Dir / "game.json"); ofs << v2Json; }

    Application app;
    const fs::path projPath = dirA / "Factory_14.fpp";
    app.createNewEditor(v1Dir / "game.json", projPath, "Factory_14", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    FactoryNodeEditor* ed = app.getEditor(0);
    ASSERT_NE(ed, nullptr);

    // Add two nodes via commands (so undo stack is non-empty) and save v1 to disk
    ed->executeCommand(std::make_unique<AddNodeCommand>("Smelt", "smelt", static_cast<uint64_t>(-1), Vec2{0, 0}));
    ed->executeCommand(std::make_unique<AddNodeCommand>("Legacy", "legacy_rec", static_cast<uint64_t>(-1), Vec2{200, 0}));
    ASSERT_TRUE(ed->canUndo());
    ASSERT_TRUE(ed->save());
    ASSERT_FALSE(ed->isDirty());

    // Capture exact v1 file bytes on disk
    std::string origBytes;
    {
        std::ifstream ifs(projPath, std::ios::binary);
        origBytes.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    ASSERT_FALSE(origBytes.empty());

    // Load v2 pack and run headless dry-run migration
    GameDataManager v2Loader;
    std::string loadErr;
    ASSERT_TRUE(v2Loader.loadFromFile(v2Dir / "game.json", loadErr)) << loadErr;
    MigrationResult mig = ProjectMigrator::migrate(*ed->getGraph(), v2Loader.currentShared());
    ASSERT_TRUE(mig.ok);
    EXPECT_EQ(mig.report.newly_unresolved_nodes, 1u);

    // Open and drive the actual Migrate modal UI (regression test for balanced BeginDisabled/EndDisabled)
    AppSettings settings = SettingsManager::instance().getSettings();
    settings.gameDataPath = packsDir;
    SettingsManager::instance().setSettings(settings);

    app.openMigratePackModal();
    ASSERT_TRUE(app.isMigratePackModalOpen());

    auto drawAppFrame = [&]() {
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };
    drawAppFrame();

    // Seed the v2 preview state in the modal, then click the modal's "Migrate" button via ImGui mouse events.
    ASSERT_TRUE(seedMigrateModalPreview(app, "2.0", std::move(mig)));

    drawAppFrame();

    // Find the "Migrate" button in the modal window and click it via ImGui mouse events.
    ImGuiWindow* modalWin = ImGui::FindWindowByName("Migrate / Switch Game Data");
    ASSERT_NE(modalWin, nullptr);
    const ImGuiID migrateBtnId = modalWin->GetID("Migrate");
    ASSERT_NE(migrateBtnId, 0u);
    // The "Migrate" button sits in the bottom-left of the modal footer:
    // position cursor over it by scanning its footer row cleanly (or clicking just above bottom padding).
    const float dpi = app.getDpiScale();
    const ImVec2 btnClickPos(modalWin->Pos.x + modalWin->WindowPadding.x + 55.0f * dpi,
                             modalWin->Pos.y + modalWin->Size.y - modalWin->WindowPadding.y - ImGui::GetFrameHeight() * 0.5f);
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(btnClickPos.x, btnClickPos.y);
    drawAppFrame();
    io.AddMouseButtonEvent(0, true);
    drawAppFrame();
    io.AddMouseButtonEvent(0, false);
    drawAppFrame();
    drawAppFrame();

    ASSERT_FALSE(app.isMigratePackModalOpen());

    EXPECT_EQ(ed->getGraph()->getGameData().game.data_version, "2.0");
    EXPECT_TRUE(ed->isDirty());
    EXPECT_FALSE(ed->canUndo()); // Decision M4: undo stack cleared
    EXPECT_TRUE(ed->isAutosaveSuspended()); // Decision M3: autosave paused
    EXPECT_TRUE(ed->isMigrationAutosaveSuspended());
    EXPECT_TRUE(ed->hasPendingMigrationBackup());
    EXPECT_TRUE(app.isProblemsOpen()); // Problems panel auto-opened because legacy_rec is unresolved

    // Even if Application's close-queue clears the close-wait autosave suspension, migration autosave stays suspended!
    ed->setAutosaveSuspended(false);
    EXPECT_TRUE(ed->isAutosaveSuspended());

    // Original file on disk must still be untouched prior to explicit save
    const fs::path expectedBak = dirA / "Factory_14.1.0.fpp.bak";
    EXPECT_FALSE(fs::exists(expectedBak));

    // Explicit save creates backup of original v1 bytes and resumes autosave
    ASSERT_TRUE(ed->save());
    EXPECT_FALSE(ed->isDirty());
    EXPECT_FALSE(ed->isAutosaveSuspended());
    EXPECT_FALSE(ed->hasPendingMigrationBackup());
    ASSERT_TRUE(fs::exists(expectedBak));

    std::string bakBytes;
    {
        std::ifstream ifs(expectedBak, std::ios::binary);
        bakBytes.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    }
    EXPECT_EQ(bakBytes, origBytes);
}

TEST_F(ApplicationLifecycleTest, NotificationCenterAndStatusBarRenderSmoke) {
    Application app;
    NotificationManager& nm = NotificationManager::instance();
    nm.clearNotifications();

    const uint64_t pid = nm.beginProgress("Loading Test Pack", "Validating recipes...", "test_prog");
    nm.updateProgress(pid, 0.65f, "Validating recipes (65%)...");
    nm.addNotification("Warning Notice", "Sample warning message", NotificationType::Warning);
    nm.addNotification("Error Notice", "Sample error message", NotificationType::Error);

    auto drawAppFrame = [&]() {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // Frame 1: Toasts + Status Bar activity spinner & bell with unread badge
    EXPECT_FALSE(app.isNotificationCenterOpen());
    EXPECT_GT(nm.getSummary().unreadCount, 0u);
    EXPECT_TRUE(app.hasActiveAnimations());
    EXPECT_NO_FATAL_FAILURE(drawAppFrame());

    auto clickScreenPoint = [&](ImVec2 pos) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(pos.x, pos.y);
        drawAppFrame();
        io.AddMouseButtonEvent(0, true);
        drawAppFrame();
        io.AddMouseButtonEvent(0, false);
        drawAppFrame();
    };

    // Locate the Status Bar bell button via HoveredId and test real mouse-down + mouse-up toggling
    ImGuiWindow* sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    const ImGuiID bellBtnId = sbWin->GetID("##sb_notif_bell_btn");
    const float midY = sbWin->Pos.y + sbWin->Size.y * 0.5f;
    ImVec2 bellClickPos(0.0f, 0.0f);
    bool foundBell = false;
    {
        ImGuiIO& io = ImGui::GetIO();
        for (float x = sbWin->Pos.x + sbWin->Size.x - 6.0f; x > sbWin->Pos.x; x -= 6.0f) {
            io.AddMousePosEvent(x, midY);
            drawAppFrame();
            if (ImGui::GetCurrentContext()->HoveredId == bellBtnId) {
                bellClickPos = ImVec2(x, midY);
                foundBell = true;
                break;
            }
        }
    }
    ASSERT_TRUE(foundBell) << "Failed to locate Status Bar Notification bell button";

    clickScreenPoint(bellClickPos);
    EXPECT_TRUE(app.isNotificationCenterOpen());
    EXPECT_EQ(nm.getSummary().unreadCount, 0u);

    // Clicking the Status Bar bell a second time must cleanly toggle Notification Center CLOSED
    clickScreenPoint(bellClickPos);
    EXPECT_FALSE(app.isNotificationCenterOpen());

    // Clicking bell again re-opens it, and clicking outside closes it
    clickScreenPoint(bellClickPos);
    EXPECT_TRUE(app.isNotificationCenterOpen());
    clickScreenPoint(ImVec2(100.0f, 100.0f));
    EXPECT_FALSE(app.isNotificationCenterOpen());

    // Frame: Complete progress and clear history -> Notification Center renders empty state cleanly
    app.setNotificationCenterOpen(true);
    nm.completeProgress(pid, "Loaded", "Ready", NotificationType::Success, 0.0f);
    nm.clearHistory();
    EXPECT_NO_FATAL_FAILURE(drawAppFrame());
    EXPECT_FALSE(nm.hasActiveNotifications());

    app.setNotificationCenterOpen(false);
    EXPECT_NO_FATAL_FAILURE(drawAppFrame());
}

TEST_F(ApplicationLifecycleTest, StatusBarProblemsButtonTogglesPanel) {
    Application app;
    app.createNewEditor("", dirA / "sb_problems_toggle.fpp", "sb_problems_toggle", false);
    ASSERT_EQ(app.getEditorCount(), 1u);
    app.setProblemsOpen(false);

    ImVec2 problemsBtnCenter(0.0f, 0.0f);
    auto drawAppFrame = [&]() {
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        app.draw();
        ImGui::Render();
    };

    // Warm up layout
    drawAppFrame();
    drawAppFrame();

    ImGuiWindow* sbWin = ImGui::FindWindowByName("##WorkbenchStatusBar");
    ASSERT_NE(sbWin, nullptr);
    const ImGuiID problemsBtnId = sbWin->GetID("##sb_problems_btn");
    const float midY = sbWin->Pos.y + sbWin->Size.y * 0.5f;
    ImGuiIO& io = ImGui::GetIO();
    bool found = false;
    for (float x = sbWin->Pos.x + 8.0f; x < sbWin->Pos.x + sbWin->Size.x * 0.7f; x += 8.0f) {
        io.AddMousePosEvent(x, midY);
        drawAppFrame();
        if (ImGui::GetCurrentContext()->HoveredId == problemsBtnId) {
            problemsBtnCenter = ImVec2(x, midY);
            found = true;
            break;
        }
    }
    ASSERT_TRUE(found) << "Failed to locate Status Bar Problems button";

    // First click opens Problems panel
    io.AddMousePosEvent(problemsBtnCenter.x, problemsBtnCenter.y);
    drawAppFrame();
    io.AddMouseButtonEvent(0, true);
    drawAppFrame();
    io.AddMouseButtonEvent(0, false);
    drawAppFrame();
    EXPECT_TRUE(app.isProblemsOpen());

    // Second click on the same Problems button toggles it CLOSED
    io.AddMousePosEvent(problemsBtnCenter.x, problemsBtnCenter.y);
    drawAppFrame();
    io.AddMouseButtonEvent(0, true);
    drawAppFrame();
    io.AddMouseButtonEvent(0, false);
    drawAppFrame();
    EXPECT_FALSE(app.isProblemsOpen());
}

TEST_F(ApplicationLifecycleTest, PreparedProjectEditorSharesPackAndReleasesOnDestroy) {
    GameDataCache cache;
    const fs::path manifest = fs::path(FP_TEST_DATA_DIR) / "satisfactory" / "game.json";
    auto acquired = cache.acquire(manifest);
    ASSERT_TRUE(acquired.ok) << acquired.error;
    ASSERT_NE(acquired.pack, nullptr);
    const gamedata::RecipeSearchIndex* expectedIdxPtr = acquired.pack->recipe_search_index.get();
    ASSERT_NE(expectedIdxPtr, nullptr);

    auto graph = std::make_unique<FactoryGraph>(acquired.pack->game_data);
    auto solver = std::make_unique<FactorySolver>();
    const auto solveRes = solver->solve(*graph);

    NotificationManager::instance().clearNotifications();

    PreparedProject prepared;
    prepared.project_file_path = dirA / "prepared_test.fpp";
    prepared.title = "PreparedTest";
    prepared.pack = std::move(acquired.pack);
    prepared.graph = std::move(graph);
    prepared.solver = std::move(solver);
    prepared.initial_solve_result = solveRes;
    prepared.root_camera = SubgraphCamera{Vec2{250.0f, -125.0f}, 0.8f, /*initialized=*/true};
    prepared.load_warnings = {"Synthetic migration warning"};

    {
        FactoryNodeEditor editor(std::move(prepared));
        EXPECT_TRUE(editor.isLoadedSuccessfully());
        EXPECT_EQ(editor.getRecipeSearchIndex().get(), expectedIdxPtr);
        EXPECT_NE(editor.getLoadedPack(), nullptr);
        EXPECT_EQ(cache.residentCount(), 1u);
        EXPECT_FLOAT_EQ(editor.getRootCamera().scroll.x, 250.0f);
        EXPECT_FLOAT_EQ(editor.getRootCamera().scroll.y, -125.0f);
        EXPECT_FLOAT_EQ(editor.getRootCamera().zoom, 0.8f);
        EXPECT_FLOAT_EQ(editor.getCurrentZoom(), 0.8f);

        const auto notifs = NotificationManager::instance().getNotificationsSnapshot();
        ASSERT_EQ(notifs.size(), 1u);
        EXPECT_EQ(notifs[0].type, NotificationType::Warning);
        EXPECT_EQ(notifs[0].message, "Synthetic migration warning");
    }

    // Editor was the sole remaining holder of the LoadedPack -> weak_ptr must expire immediately.
    EXPECT_EQ(cache.residentCount(), 0u);
}

TEST_F(ApplicationLifecycleTest, SyncIconCacheRescanInvalidatesGameDataCacheEpoch) {
    const uint64_t epochBefore = GameDataCache::instance().epoch();
    Application app; // Constructor calls syncIconCacheWithSettings(/*forceRescan=*/true)
    EXPECT_GT(GameDataCache::instance().epoch(), epochBefore);
}












