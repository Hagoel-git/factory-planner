#ifndef APPLICATION_TEST_FIXTURE_H
#define APPLICATION_TEST_FIXTURE_H

#ifndef IMGUI_DEFINE_MATH_OPERATORS
#define IMGUI_DEFINE_MATH_OPERATORS
#endif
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

#endif // APPLICATION_TEST_FIXTURE_H
