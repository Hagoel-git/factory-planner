#pragma once
#include "imgui.h"
#include "imgui_node_editor.h"
#include "services/UndoRedoSystem.h"
#include "pvigier/Quadtree.h"
#include "common/IdUtils.h"
#include "core/data/RecipeSearchIndex.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/ProjectMigrator.h"
#include "core/graph/GraphDiagnostics.h"
#include "core/graph/GraphLayout.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ProductionGenerator.h"
#include "core/graph/ScopedTotals.h"
#include "core/graph/SubgraphView.h"
#include "editor/widgets/MathInput.h"
#include "services/BulkEdit.h"
#include "services/GameDataCache.h"
#include <GLFW/glfw3.h>
#include <optional>
#include <span>
#include <string>
#include <vector>

struct CopyBuffer;
namespace ed = ax::NodeEditor;

enum class SaveAsMode {
    KeepCurrentFile,
    SwitchToNewFile,
};

// Structure to hold canvas item data for quadtree (RealNode, SubgraphCard, BoundaryPortal)
struct NodeQuadtreeData {
    IdUtils::NodeIdKind kind = IdUtils::NodeIdKind::RealNode;
    uint64_t nodeId = 0; // RealNode: Node::id, SubgraphCard: Subgraph::id, BoundaryPortal: peer_port_id
    ImVec2 position;
    ImVec2 size;

    NodeQuadtreeData(uint64_t id, const ImVec2& pos, const ImVec2& sz,
                     IdUtils::NodeIdKind k = IdUtils::NodeIdKind::RealNode)
        : kind(k), nodeId(id), position(pos), size(sz) {}

    bool operator==(const NodeQuadtreeData& other) const {
        return kind == other.kind &&
               nodeId == other.nodeId &&
               position.x == other.position.x && position.y == other.position.y &&
               size.x == other.size.x && size.y == other.size.y;
    }
};

// Functor to get bounding box for quadtree
struct GetNodeBox {
    quadtree::Box<float> operator()(const NodeQuadtreeData& nodeData) const {
        return quadtree::Box<float>{
            quadtree::Vector2<float>(nodeData.position.x, nodeData.position.y),
            quadtree::Vector2<float>(nodeData.size.x, nodeData.size.y)
        };
    }
};

struct DebugInfo {
    std::filesystem::path filePath;
    std::filesystem::path gameDataPath;
    int totalNodes = 0;
    int totalConnections = 0;
    int totalPorts = 0;
    int visibleNodes = 0;
    int visibleConnections = 0;
    int selectionSize = 0;
    double lastTotalSolveDurationMs = 0;
    double lastSetupSolveDurationMs = 0;
    double lastSolverDurationMs = 0;
    double lastUpdateFactoryDurationMs = 0;
    FactorySolver::SolverResultStatus lastSolverResult = FactorySolver::SolverResultStatus::ERROR_;
    std::string lastSolverStatus;
    float quadtreeBoundsMin[2] = {0, 0};
    float quadtreeBoundsMax[2] = {0, 0};
    float viewBoundsMin[2] = {0, 0};
    float viewBoundsMax[2] = {0, 0};
    size_t undoStackSize = 0;
    size_t redoStackSize = 0;
};

struct PreparedProject {
    std::filesystem::path project_file_path;
    std::string title;
    bool is_new_project = false; // Brand-new file not yet on disk
    bool add_to_recent = true;
    std::shared_ptr<const LoadedPack> pack;
    std::unique_ptr<FactoryGraph> graph;
    std::unique_ptr<FactorySolver> solver; // Already solved on worker
    FactorySolver::SolverResult initial_solve_result{};
    SubgraphCamera root_camera;
    std::vector<std::string> load_warnings;
};

class FactoryNodeEditor {
    friend class ApplicationLifecycleTest;
public:

    FactoryNodeEditor(std::shared_ptr<const GameData> game_data, const std::filesystem::path& projectFilePath, std::string title);
    FactoryNodeEditor(const GameData& game_data, const std::filesystem::path& projectFilePath, std::string title);
    explicit FactoryNodeEditor(PreparedProject&& prepared);

    ~FactoryNodeEditor();

    void draw();

    bool save();
    bool saveAs(const std::filesystem::path& newFilePath, SaveAsMode mode = SaveAsMode::KeepCurrentFile);
    bool applyMigration(MigrationResult&& result,
                        bool createBackupBeforeFirstSave = true,
                        std::shared_ptr<const LoadedPack> targetPack = nullptr);
    void openReplaceRecipePicker(uint64_t nodeId);

    void cut(CopyBuffer &copyBuffer);
    void copy(CopyBuffer &copy_buffer);
    void paste(const CopyBuffer &copy_buffer, bool mapExternalConnections = false);
    void duplicateSelection();

    void selectAll();

    void toggleMuteSelectedNodes();

    bool autoArrange(bool wholeCanvasOnly = false);

    uint64_t groupSelectedIntoSubgraph();
    bool ungroupSelectedSubgraphs();
    uint64_t createEmptySubgraphAt(const Vec2& canvasPos);
    uint64_t createEmptySubgraphAtViewportCenter();
    bool moveSelectionToSubgraph(uint64_t targetSubgraphId);
    bool moveItemsToSubgraph(uint64_t targetSubgraphId,
                             const std::vector<uint64_t>& nodeIds,
                             const std::vector<uint64_t>& subgraphIds);
    bool promoteSubgraphStubTerminalsToParent(uint64_t subgraphId);
    bool unplugSubgraphStubTerminals(uint64_t subgraphId);
    bool detachPortalToVirtualTerminal(uint64_t peerPortId);
    bool isSubgraphPortChooserOpen() const { return m_portChooser.open; }
    bool isProxyPinPopoverOpen() const { return m_proxyPinPopoverOpen; }

    void showFlow();

    void fitView(bool force = false);
    void fitSelection();
    void resetZoom();
    void focusNode(uint64_t nodeId, bool zoomToFit = false);
    void focusSubgraph(uint64_t subgraphId, bool zoomToFit = false);
    void focusConnection(uint64_t connId);
    void selectNodes(const std::vector<uint64_t>& nodeIds, bool append = false);
    void requestFocusSubgraphNameInput();
    void openRenameSubgraphPopup(uint64_t subgraphId);
    bool isRenameSubgraphPopupOpen() const { return m_renameSubgraphPopupOpen; }
    void commitPendingEdits();
    void commitActiveGlobalParamEdit();

    // Dockable workbench panel renderers (owned by Application shell, following m_activeEditor)
    void drawInspectorPanel();
    void drawTotalsPanel();
    void drawCustomPanel(size_t panelIndex);
    void drawGlobalsPanel();
    void drawProblemsPanel(bool* requestFocusGlobalsOut = nullptr);
    void drawGraphExplorerPanel(bool focusSearch = false);
    void drawGeneratorPanel();

    // Production Generator per-tab APIs (async worker, preview state, blacklist, fix & placement)
    void pumpGeneratorAsync();
    void waitForGenerator();
    void cancelGenerator();
    bool isGeneratorBusy() const;
    bool isGeneratorStampActive() const;
    bool startGeneratorStamp(bool wrapAsSubgraph);
    void cancelGeneratorStamp();
    bool placeGeneratedPreview(std::optional<Vec2> anchorOverride = std::nullopt,
                               std::optional<bool> wrapOverride = std::nullopt);
    GeneratorRequest& generatorRequest();
    const GeneratorRequest& generatorRequest() const;
    const GeneratorResult* generatorLastResult() const;
    void triggerGeneratorRegenerate(bool synchronous = false);
    bool blacklistFromGenerator(GeneratorBlacklistKind kind,
                                const std::string& id,
                                const std::string& displayName = {});
    bool restoreFromGeneratorBlacklist(GeneratorBlacklistKind kind, const std::string& id);
    bool undoLastGeneratorBlacklist();
    void clearGeneratorBlacklist();
    std::vector<std::string> getCurrentGeneratorBlacklistedMachines() const;
    bool saveGeneratorMachineBlacklistPreset(const std::string& presetName, bool persist = true);
    bool applyGeneratorMachineBlacklistPreset(const std::string& presetName, bool merge = false);
    bool deleteGeneratorMachineBlacklistPreset(const std::string& presetName, bool persist = true);
    bool clearGeneratorMachineBlacklist();
    bool applyGeneratorFix(const GeneratorFixAction& fix);
    bool isGeneratorUndoBannerVisible() const;
    bool clickGeneratorUndoBanner();
    bool isGeneratorWrapAsSubgraph() const;
    void setGeneratorWrapAsSubgraph(bool wrap);
    bool isGeneratorStampWithCursor() const;
    void setGeneratorStampWithCursor(bool stamp);
    bool isGeneratorAutoRegenerate() const;
    void setGeneratorAutoRegenerate(bool autoRegen);
    void setGeneratorAsyncEnabled(bool enabled);
    bool isGeneratorAsyncEnabled() const;

    TotalsScope getTotalsScope() const { return m_totalsScope; }
    void setTotalsScope(TotalsScope scope);
    const ScopedTotalsResult& getCachedTotals() const;
    const ScopedTotalsResult& getCachedCustomPanel(size_t panelIndex) const;
    size_t getTotalsRecomputeCount() const { return m_totalsCache.recomputeCount; }
    size_t getCustomPanelRecomputeCount(size_t panelIndex) const;
    size_t getGroupTooltipRecomputeCount() const { return m_groupTooltipRecomputeCount; }
    bool hasAnyGlobalsSectionInTotals() const;
    bool customPanelHasGlobalsSection(size_t panelIndex) const;
    bool isCustomPanelVisible(size_t panelIndex) const;

    bool hasActiveAnimations() const {
        double now = glfwGetTime();
        return now < m_flowAnimationUntil || now < m_navigationAnimationUntil || isGeneratorBusy();
    }
    double getFlowAnimationUntil() const { return m_flowAnimationUntil; }
    double getNavigationAnimationUntil() const { return m_navigationAnimationUntil; }
    void setFlowAnimationUntil(double until) { m_flowAnimationUntil = until; }
    void setNavigationAnimationUntil(double until) { m_navigationAnimationUntil = until; }

    bool isFocused() const { return m_isFocused; }
    bool isRecipePickerOpen() const { return m_recipePickerOpen; }

    bool isDirty() const {
        return m_isDirty || hasPendingParamEdit() || hasPendingPinConstraintEdit() ||
               hasPendingMachineConstraintEdit();
    }
    void setDirty(bool dirty) { m_isDirty = dirty; }

    bool isAutosaveSuspended() const { return m_autosaveSuspended || m_migrationAutosaveSuspended; }
    void setAutosaveSuspended(bool suspended) { m_autosaveSuspended = suspended; }
    bool isMigrationAutosaveSuspended() const { return m_migrationAutosaveSuspended; }
    bool hasPendingMigrationBackup() const { return m_pendingMigrationBackup; }
    std::filesystem::path previewPendingBackupPath() const;

    void undo();
    void redo();
    void executeCommand(std::unique_ptr<Command> command);
    bool canUndo() const { return m_undoRedoManager.canUndo(); }
    bool canRedo() const { return m_undoRedoManager.canRedo(); }

    ed::EditorContext* getContext() { return m_context; }

    const DebugInfo& getDebugInfo() const { return m_debugInfo; }

    const std::string& getName() const { return m_editorName; }
    const std::string& getIconPackageId() const { return m_iconPackageId; }
    const std::shared_ptr<const LoadedPack>& getLoadedPack() const { return m_loadedPack; }
    const std::shared_ptr<const gamedata::RecipeSearchIndex>& getRecipeSearchIndex() const { return m_recipeSearchIndex; }
    const std::filesystem::path& getProjectFilePath() const { return m_projectFilePath; }
    void setName(const std::string& newName) { m_editorName = newName; }
    bool isLoadedSuccessfully() const { return m_loadedSuccessfully; }
    bool getQuadtreeNeedsRebuild() const { return m_quadtreeNeedsRebuild; }
    FactoryGraph* getGraph() { return m_graph.get(); }
    const FactoryGraph* getGraph() const { return m_graph.get(); }
    FactorySolver* getSolver() { return m_solver.get(); }
    const FactorySolver* getSolver() const { return m_solver.get(); }
    float getCurrentZoom() const { return m_lastZoom; }
    uint64_t getActiveSubgraphId() const { return m_activeSubgraphId; }
    bool enterSubgraph(uint64_t targetSubgraphId, bool recordHistory = true);
    bool setActiveSubgraphId(uint64_t subgraphId);
    bool stepOutToParent();
    bool stepInHoveredOrSelected(bool allowHovered = true, bool allowSelected = true);
    bool navigateBack();
    bool navigateForward();
    bool canNavigateBack() const;
    bool canNavigateForward() const;
    const SubgraphNavHistory& getNavHistory() const { return m_navHistory; }
    const SubgraphCamera& getRootCamera() const { return m_rootCamera; }
    uint64_t getScopeGen() const { return m_scopeGen; }
    const std::vector<uint64_t>& getSelectedNodeIds() const { return m_selectedNodeIds; }
    const std::vector<uint64_t>& getSelectedSubgraphIds() const { return m_selectedSubgraphIds; }
    const std::vector<uint64_t>& getSelectedPortalIds() const { return m_selectedPortalIds; }
    const std::vector<uint64_t>& getSelectedLinkIds() const { return m_selectedLinkIds; }
    const std::vector<uint64_t>& getVisibleConnectionIds() const { return m_visibleConnectionIds; }
    const std::vector<size_t>& getVisibleVisualLinkIndices() const { return m_visibleVisualLinkIndices; }
    const SubgraphCanvasView& getCachedCanvasView() const { ensureCanvasViewFresh(); return m_cachedCanvasView; }
    size_t getCanvasViewRebuildCount() const { return m_canvasViewRebuildCount; }
    const SubgraphHandleTable& getSubgraphHandleTable() const { return m_subgraphHandles; }
    size_t getConnectionBoundsRebuildCount() const { return m_connectionBoundsRebuildCount; }
    size_t getNodeRenderCacheRecomputeCount() const { return m_nodeRenderCacheRecomputeCount; }
    size_t getNodeRenderCacheSize() const { return m_nodeRenderCache.size(); }
    bool isLastFrameSilhouetteLod() const { return m_lastFrameSilhouetteLod; }
    size_t getExpandedSelectedNodeCount() const;
    size_t getExpandedSelectionRecomputeCount() const { return m_expandedSelCountRecomputeCount; }
    uint64_t getTopologyGen() const { return m_graph ? m_graph->getTopologyGen() : 0; }
    uint64_t getSolveGen() const { return m_solveGen; }
    uint64_t getSelectionGen() const { return m_selectionGen; }
    ProblemCounts getProblemCounts() const;
    const std::vector<GraphProblem>& getCachedProblems() const;
    const ExplorerTree& getCachedExplorerTree() const;
    size_t getProblemsRecomputeCount() const { return m_problemsRecomputeCount; }
    size_t getExplorerRecomputeCount() const { return m_explorerRecomputeCount; }
    std::chrono::time_point<std::chrono::steady_clock> getNextAutosaveTime() const { return m_nextAutosaveTime; }
    void setNextAutosaveTime(std::chrono::time_point<std::chrono::steady_clock> t) { m_nextAutosaveTime = t; }

    static bool segmentIntersectsAABB(ImVec2 p1, ImVec2 p2, ImVec2 boxMin, ImVec2 boxMax);
    static gamedata::EvaluatedParamUi resolveEffectiveParamUi(
        const GameData& gameData,
        const gamedata::NodeEval* eval,
        const gamedata::ParameterDef& pdef);
    static gamedata::EvaluatedParamUi resolveEffectiveGlobalUi(
        const GameData& gameData,
        const gamedata::ResolvedGlobals& resolvedGlobals,
        const gamedata::ParameterDef& gdef);
    static std::string formatSplitSignRowLabel(
        std::string_view customLabel,
        std::string_view defaultLabel,
        std::string_view signTag);
    static std::string buildEnumComboTooltipText(
        const gamedata::ParameterDef& pdef,
        const gamedata::OptionSet* optionSet,
        const std::optional<std::string>& selectedKey);
    static std::string buildSlotChipTooltipText(
        const gamedata::ParameterDef& pdef,
        const gamedata::OptionSet* optionSet,
        const std::optional<std::string>& slotKey);
    static std::string formatMetricValue(
        const gamedata::MetricDef& mdef,
        double canonicalVal,
        const FactoryGraph& graph);
    static gamedata::RecipePickerTristate cycleGeneratorTristateFilter(
        gamedata::RecipePickerTristate current);
private:
    std::unique_ptr<FactoryGraph> m_graph;
    std::unique_ptr<FactorySolver> m_solver;
    UndoRedoManager m_undoRedoManager;
    ed::EditorContext* m_context = nullptr;

    DebugInfo m_debugInfo;

    bool m_loadedSuccessfully = true;
    bool m_isDirty = false;
    bool m_isFocused = false;
    bool m_recipePickerOpen = false;
    bool m_autosaveSuspended = false;
    bool m_migrationAutosaveSuspended = false;
    bool m_pendingMigrationBackup = false;
    std::string m_pendingMigrationBackupVersion;
    std::optional<uint64_t> m_recipePickerReplaceNodeId;
    bool m_openReplaceRecipePickerDeferred = false;

    std::chrono::time_point<std::chrono::steady_clock> m_nextAutosaveTime;

    ed::NodeId m_contextNodeId;

    ed::PinId m_contextPinId;
    char m_contextPinConstraintBuf[256] = {0}; // Buffer for pin constraint input
    std::string m_contextPinOriginalExpr;
    gamedata::RateUnit m_contextPinOriginalUnit = gamedata::RateUnit::PerSecond;
    std::string m_contextPinInitialEditExpr;
    std::string m_contextPinCurrentExpr;
    bool m_contextPinEdited = false;
    bool m_contextPinCurrentValid = true;
    bool m_isContextMenuInitialized = false;
    MathEditSession m_pinMathSession;

    uint64_t m_machineConstraintNodeId = static_cast<uint64_t>(-1);
    bool m_openMachineConstraintPopover = false;
    ImVec2 m_machineConstraintPopoverPos = ImVec2(0.0f, 0.0f);
    bool m_isMachineConstraintPopoverInitialized = false;
    char m_machineConstraintBuf[256] = {0};
    std::string m_machineConstraintOriginalExpr;
    std::string m_machineConstraintCurrentExpr;
    bool m_machineConstraintEdited = false;
    bool m_machineConstraintCurrentValid = true;
    uint64_t m_rightClickMachineCountNodeId = static_cast<uint64_t>(-1);
    uint64_t m_pendingMachineContextMenuNodeId = static_cast<uint64_t>(-1);
    MathEditSession m_machineMathSession;
    MathEditSession m_inspectorMachineMathSession;
    MathEditSession m_paramMathSession;
    MathEditSession m_bulkParamMathSession;

    // Deferred pin constraint popover open (e.g. after Shift+Drag virtual terminal creation)
    bool m_openPinContextMenuDeferred = false;
    uint64_t m_deferredPinContextPortId = static_cast<uint64_t>(-1);
    ImVec2 m_deferredPinContextPos = ImVec2(0.0f, 0.0f);
    std::optional<ProxyPinHandleKey> m_contextPinProxyOrigin;

    // 1:N Proxy Pin Multi-Port Popover state (Subgraphs spec §5.4, S8)
    bool m_openProxyPinPopoverDeferred = false;
    bool m_proxyPinPopoverOpen = false;
    ProxyPinHandleKey m_contextProxyPinKey;
    ImVec2 m_proxyPinPopoverPos = ImVec2(0.0f, 0.0f);
    std::unordered_map<uint64_t, MathEditSession> m_proxyPinMathSessions;
    std::unordered_map<uint64_t, std::string> m_proxyPinEditBuffers;

    // Proxy-pin Recipe Picker drag context (Subgraphs spec §5.2)
    std::optional<ProxyPinHandleKey> m_recipePickerProxyContext;

    // Subgraph Port Chooser Popup state (Subgraphs spec §5.3, S5)
    enum class PortChooserMode {
        SingleTarget,
        DualSubgraph,
        CreateRecipeNode,
        CreateVirtualTerminal
    };
    struct SubgraphPortChooserState {
        bool open = false;
        bool shouldOpen = false;
        PortChooserMode mode = PortChooserMode::SingleTarget;
        ImVec2 anchorScreenPos = ImVec2(0.0f, 0.0f);
        char searchBuf[128] = "";
        int highlightRow = 0;
        bool focusSearchNextFrame = false;

        uint64_t targetSubgraphId = kRootSubgraphId;
        std::string resourceKey;
        bool wantInput = true;

        uint64_t fixedPortId = static_cast<uint64_t>(-1);
        bool fixedIsInput = false;

        uint64_t outSubgraphId = kRootSubgraphId;
        uint64_t inSubgraphId = kRootSubgraphId;
        int dualStep = 0;
        uint64_t chosenOutPortId = static_cast<uint64_t>(-1);

        Vec2 pendingNodeCanvasPos{0.0f, 0.0f};
        std::string pendingRecipeName;
        std::string pendingRecipeId;
        std::string pendingMachineId;
        NodeKind pendingTerminalKind = NodeKind::ResourceSource;
    };
    SubgraphPortChooserState m_portChooser;

    // Inline Subgraph Rename Popup (F2 / Context Menu -> Rename..., §6.1, §7.4)
    bool m_openRenameSubgraphPopupDeferred = false;
    bool m_renameSubgraphPopupOpen = false;
    uint64_t m_renameSubgraphPopupId = kRootSubgraphId;
    char m_renameSubgraphPopupBuf[128] = "";
    bool m_renameSubgraphPopupFocusNext = false;

    // Subgraph Inspector state (§8.1, S7, S15)
    uint64_t m_inspectedSubgraphNameId = kRootSubgraphId;
    char m_inspectedSubgraphNameBuf[128] = "";
    bool m_focusSubgraphNameInputNextFrame = false;
    char m_subgraphIconSearchBuf[128] = "";
    int m_subgraphIconPickerTab = 0; // 0 = Resources, 1 = Machines
    std::unordered_map<uint64_t, MathEditSession> m_subgraphBoundaryPortMathSessions;

    mutable uint64_t m_subgraphInnerBulkTopoGen = 0;
    mutable uint64_t m_subgraphInnerBulkSolveGen = 0;
    mutable uint64_t m_subgraphInnerBulkSubgraphId = kRootSubgraphId;
    mutable SharedInspectorData m_cachedSubgraphInnerBulk;
    mutable size_t m_subgraphInnerBulkTotalNodes = 0;

    NodeDensity m_lastRenderedDensity = NodeDensity::Default;

    struct RecipePickerUiState {
        bool contextDismissed = false;
        bool railCollapsed = false;
        ImVec2 popupSize = ImVec2(920.0f, 560.0f);

        char searchBuffer[256] = "";
        gamedata::RecipeSearchScope quickScope = gamedata::RecipeSearchScope::Any;
        int activeTabIndex = -1; // -1 = All
        std::unordered_map<std::string, std::string> enumFilters;
        std::unordered_map<std::string, gamedata::RecipePickerTristate> tristateFilters;
        std::unordered_map<std::string, gamedata::RecipePickerRangeValue> rangeFilters;
        std::unordered_map<std::string, std::pair<std::string, std::string>> rangeTextBufs;

        gamedata::RecipePickerSortKind sortKind = gamedata::RecipePickerSortKind::Relevance;
        int customSortIndex = -1;
        bool sortDescending = false;

        // Saved non-context sort restored when closing or dismissing a pin-drag context.
        bool savedSortForPinContext = false;
        gamedata::RecipePickerSortKind savedSortKind = gamedata::RecipePickerSortKind::Relevance;
        int savedCustomSortIndex = -1;
        bool savedSortDescending = false;

        int highlightRow = 0;
        bool scrollToHighlight = false;
        bool scrollToActiveTab = false;
        bool focusSearchNextFrame = false;
        int lastVisibleRowCount = 10;
    };

    RecipePickerUiState m_recipePicker;
    std::string m_iconPackageId;
    std::shared_ptr<const LoadedPack> m_loadedPack;
    std::shared_ptr<const gamedata::RecipeSearchIndex> m_recipeSearchIndex;
    gamedata::RecipeSearchState m_recipeSearchState;
    size_t m_lastRecipePickerDrawnRows = 0;

    const gamedata::RecipeSearchIndex& recipeSearchIndex() const;
    void initializeEditorContextAndStyle();
    void finalizeEditorInitialization(
        const SubgraphCamera& loadedRootCamera,
        bool hasLoadedRootCamera,
        bool applyRootCameraToEditor,
        const FactorySolver::SolverResult* precomputedSolveResult);

    bool m_showFitViewConfirmation = false;

    ed::LinkId m_contextLinkId;
    ImVec2 m_contextLinkCanvasPos = ImVec2(0.0f, 0.0f);
    int m_contextLinkInsertIndex = -1;
    ed::LinkId m_contextWaypointLinkId;
    int m_contextWaypointIndex = -1;
    std::optional<std::pair<ed::LinkId, int>> m_pendingSelectWaypoint;
    std::optional<std::pair<uint64_t, size_t>> m_liveCreatedWaypoint;

    struct LiveCrossingWaypointDrag {
        CrossingWaypointKey key;
        std::optional<CrossingWaypointData> initialData;
        size_t activeIndex = 0;
        bool isNew = false;
    };
    std::optional<LiveCrossingWaypointDrag> m_liveCrossingWaypointDrag;

    std::unordered_map<uint64_t, std::vector<Vec2>> m_dragInitialWaypoints;
    std::unordered_map<CrossingWaypointKey, CrossingWaypointData> m_dragInitialCrossingWaypoints;
    std::unordered_map<uint64_t, std::optional<Vec2>> m_dragInitialPortalSavedPositions;
    std::unordered_map<uint64_t, Vec2> m_dragInitialPortalEffectivePositions;
    bool m_nodeDragTrackingActive = false;

    mutable uint64_t m_staggerCacheTopologyGen = 0;
    mutable uint64_t m_staggerCacheActiveSubgraphId = kRootSubgraphId;
    mutable bool m_staggerDirty = true;
    mutable std::unordered_map<uint64_t, size_t> m_cachedConnectionStagger;
    mutable std::unordered_map<CrossingWaypointKey, size_t> m_cachedVisualLinkStagger;

    // Cached conservative link AABBs (endpoints + waypoints) for viewport culling and showFlow() (REV-8)
    struct CachedConnectionBounds {
        uint64_t connectionId = 0;
        uint64_t fromNodeId = 0;
        uint64_t toNodeId = 0;
        Rect bounds{};
    };
    struct CachedVisualLinkBounds {
        size_t visualLinkIndex = 0;
        CrossingWaypointKey key;
        Rect bounds{};
    };
    mutable std::vector<CachedConnectionBounds> m_cachedConnectionBounds;
    mutable std::vector<CachedVisualLinkBounds> m_cachedVisualLinkBounds;
    mutable uint64_t m_connectionBoundsGeometryGen = 0;
    mutable uint64_t m_connectionBoundsTopologyGen = 0;
    mutable uint64_t m_connectionBoundsActiveSubgraphId = kRootSubgraphId;
    mutable NodeDensity m_connectionBoundsDensity = NodeDensity::Default;
    mutable bool m_connectionBoundsDirty = true;
    mutable size_t m_connectionBoundsRebuildCount = 0;
    std::vector<uint64_t> m_visibleConnectionIds;
    std::vector<size_t> m_visibleVisualLinkIndices;

    // Active subgraph scope, navigation history, per-subgraph cameras & canvas view cache (§6.5, §7.1, §7.2)
    uint64_t m_activeSubgraphId = kRootSubgraphId;
    SubgraphCamera m_rootCamera;
    SubgraphNavHistory m_navHistory;
    std::vector<uint64_t> m_activeSubgraphAncestorFallback{kRootSubgraphId};
    uint64_t m_scopeGen = 1;
    bool m_hasRenderedOnce = false;
    bool m_inEditorBeginEnd = false;
    bool m_pendingAutoFitOnEntry = false;
    Vec2 m_pendingAutoFitBaselineScroll{0.0f, 0.0f};
    float m_pendingAutoFitBaselineZoom = 1.0f;

    struct PendingNavRequest {
        enum class Kind { None, EnterSubgraph, FocusNode, FocusSubgraph, FocusConnection };
        Kind kind = Kind::None;
        uint64_t targetId = 0;
        bool flag = false; // recordHistory for EnterSubgraph, zoomToFit for FocusNode/FocusSubgraph
    };
    PendingNavRequest m_pendingNav;

    mutable SubgraphHandleTable m_subgraphHandles;
    mutable SubgraphCanvasView m_cachedCanvasView;
    mutable std::unordered_map<uint64_t, size_t> m_cardViewIndexBySubgraphId;
    mutable std::unordered_map<uint64_t, size_t> m_portalViewIndexByPeerPortId;
    mutable std::unordered_map<CrossingWaypointKey, size_t> m_visualLinkIndexByKey;
    mutable uint64_t m_canvasViewTopologyGen = 0;
    mutable uint64_t m_canvasViewGeometryGen = 0;
    mutable uint64_t m_canvasViewSolveGen = 0;
    mutable uint64_t m_canvasViewActiveSubgraphId = static_cast<uint64_t>(-1);
    mutable NodeDensity m_canvasViewDensity = NodeDensity::Default;
    mutable bool m_canvasViewValid = false;
    mutable size_t m_canvasViewRebuildCount = 0;
    size_t m_quadtreeBuiltForViewCount = 0;

    ImVec2 m_storedPopupPosition = ImVec2(0.0f, 0.0f);
    ImVec2 m_windowPos;
    ImVec2 m_windowSize;
    std::string m_editorName;
    std::filesystem::path m_projectFilePath;
    uint64_t m_selectedPortId = static_cast<uint64_t>(-1);
    double m_flowAnimationUntil = 0.0;
    double m_navigationAnimationUntil = 0.0;

    // Quadtree for spatial optimization
    std::unique_ptr<quadtree::Quadtree<NodeQuadtreeData, GetNodeBox>> m_nodeQuadtree;
    bool m_quadtreeNeedsRebuild = true;

    void updateDebugInfo();

    struct ActiveParamEdit {
        bool active = false;
        bool isGlobal = false;
        bool isFormulaMode = false;
        uint64_t nodeId = 0;
        std::string paramId;
        std::optional<gamedata::ParamValue> originalStoredValue;
        gamedata::ParamValue currentValue;
        std::optional<std::string> originalFormula;
        std::optional<std::string> currentFormula;
        bool dirty = false;
    };

    struct PendingParamPopup {
        bool shouldOpen = false;
        uint64_t nodeId = 0;
        std::string paramId;
        int slotIndex = -1;
        ImVec2 anchorPos = ImVec2(0, 0);
    };

    ActiveParamEdit m_activeParamEdit;
    PendingParamPopup m_pendingBodyParamPopup;
    PendingParamPopup m_activeBodyParamPopup;
    bool m_isNodeContextMenuInitialized = false;

    // Generation counters and cached derived panel models (§7.1)
    uint64_t m_solveGen = 1;
    uint64_t m_selectionGen = 1;
    uint64_t m_lastInspectedSelectionGen = 0;
    std::vector<uint64_t> m_selectedNodeIds;
    std::vector<uint64_t> m_selectedSubgraphIds;
    std::vector<uint64_t> m_selectedPortalIds;
    std::vector<uint64_t> m_selectedLinkIds;
    std::vector<uint64_t> m_selectedVisualLinkIds;
    float m_lastZoom = 1.0f;

    enum class ProblemFilter {
        All,
        Errors,
        Warnings,
        Bottlenecks
    };
    ProblemFilter m_problemFilter = ProblemFilter::All;
    char m_problemSearchBuf[128] = "";
    char m_explorerSearchBuf[128] = "";

    mutable uint64_t m_problemsCacheTopologyGen = 0;
    mutable uint64_t m_problemsCacheSolveGen = 0;
    mutable std::vector<GraphProblem> m_cachedProblems;
    mutable ProblemCounts m_cachedProblemCounts;
    mutable size_t m_problemsRecomputeCount = 0;

    mutable uint64_t m_explorerCacheTopologyGen = 0;
    mutable uint64_t m_explorerCacheSolveGen = 0;
    mutable std::string m_explorerCacheQuery;
    mutable std::vector<ExplorerNodeEntry> m_cachedExplorerRows;
    mutable ExplorerTree m_cachedExplorerTree;
    mutable size_t m_explorerRecomputeCount = 0;

    mutable uint64_t m_sharedCacheTopologyGen = 0;
    mutable uint64_t m_sharedCacheSolveGen = 0;
    mutable uint64_t m_sharedCacheSelectionGen = 0;
    mutable SharedInspectorData m_cachedSharedInspector;

    mutable uint64_t m_expandedSelCountTopoGen = 0;
    mutable uint64_t m_expandedSelCountSelGen = 0;
    mutable size_t m_cachedExpandedSelCount = 0;
    mutable size_t m_expandedSelCountRecomputeCount = 0;

    // Scoped Totals & Custom Panels generation-cached state (REV-3, ADD-3 §5, §7.1)
    TotalsScope m_totalsScope = TotalsScope::Project;
    std::vector<gamedata::PanelSectionDef> m_resolvedTotalsSectionDefs;

    struct CachedScopedPanel {
        uint64_t topologyGen = 0;
        uint64_t solveGen = 0;
        uint64_t globalsRevision = 0;
        uint64_t selectionGen = 0;
        uint64_t activeSubgraphId = kRootSubgraphId;
        TotalsScope scope = TotalsScope::Project;
        bool valid = false;
        ScopedTotalsResult data;
        size_t recomputeCount = 0;
    };
    mutable CachedScopedPanel m_totalsCache;
    mutable std::vector<CachedScopedPanel> m_customPanelCaches;

    struct CachedGroupTooltip {
        uint64_t topologyGen = 0;
        uint64_t solveGen = 0;
        uint64_t globalsRevision = 0;
        uint64_t selectionGen = 0;
        uint64_t activeSubgraphId = kRootSubgraphId;
        TotalsScope scope = TotalsScope::Project;
        int panelSlot = -1; // -1 = Totals & Balance, >= 0 = pack custom panel index
        size_t sectionIndex = 0;
        std::string bucketKey;
        bool valid = false;
        GroupBreakdownTooltipData data;
    };
    mutable CachedGroupTooltip m_groupTooltipCache;
    mutable size_t m_groupTooltipRecomputeCount = 0;

    // Per-node evaluated view, resolved icon, layout, and pin anchor cache (invalidated on graph/solver/density/pack changes)
    struct CachedNodePinAnchor {
        uint64_t portId = 0;
        PinRowGeometry geom;
    };
    struct CachedNodeRenderData {
        gamedata::EvaluatedNodeView nodeView;
        bool hasNodeView = false;
        gamedata::ResolvedNodeIcon resolvedIcon;
        bool hasResolvedIcon = false;
        bool hasInputGlyph = false;
        bool hasOutputGlyph = false;
        NodeLayout layout;
        std::vector<CachedNodePinAnchor> inputPins;
        std::vector<CachedNodePinAnchor> outputPins;
    };
    mutable std::unordered_map<uint64_t, CachedNodeRenderData> m_nodeRenderCache;
    mutable uint64_t m_nodeRenderCacheTopologyGen = 0;
    mutable uint64_t m_nodeRenderCacheEvalGen = 0;
    mutable uint64_t m_nodeRenderCacheSolveGen = 0;
    mutable uint64_t m_nodeRenderCacheGlobalsRevision = 0;
    mutable NodeDensity m_nodeRenderCacheDensity = NodeDensity::Default;
    mutable const GameData* m_nodeRenderCacheGameDataPtr = nullptr;
    mutable bool m_nodeRenderCacheValid = false;
    mutable size_t m_nodeRenderCacheRecomputeCount = 0;
    bool m_lastFrameSilhouetteLod = false;

    void ensureNodeRenderCacheFresh(NodeDensity density) const;
    const CachedNodeRenderData& getOrComputeNodeRenderData(const Node& node, NodeDensity density) const;

    void runSolve(bool updateDebugTiming = true);
    void syncActiveCameraToState();
    bool enterSubgraphImmediate(uint64_t targetSubgraphId, bool recordHistory);
    void focusNodeImmediate(uint64_t nodeId, bool zoomToFit);
    void focusSubgraphImmediate(uint64_t subgraphId, bool zoomToFit);
    void focusConnectionImmediate(uint64_t connId);
    void flushPendingNavigation();
    void applyPendingAutoFitOnEntry();
    void fitViewWithDuration(bool force, float duration);
    void ensureActiveSubgraphValidAfterMutation();
    void refreshAncestorFallbackChain();
    void syncSelectionCache();
    void pruneDeletedSelectionIds();
    void ensureProblemsCacheFresh() const;
    void ensureExplorerCacheFresh() const;
    void ensureSharedInspectorCacheFresh() const;
    void ensureSubgraphInnerBulkCacheFresh(uint64_t subgraphId) const;
    std::vector<uint64_t> collectExpandedSelectedNodeIds(bool recipeOnlyForSubgraphs = false) const;
    void ensureScopedPanelCacheFresh(
        CachedScopedPanel& cache,
        std::span<const gamedata::PanelSectionDef> sectionDefs) const;
    void ensureTotalsCacheFresh() const;
    void ensureCustomPanelCacheFresh(size_t panelIndex) const;
    const GroupBreakdownTooltipData& getOrComputeGroupTooltip(
        int panelSlot,
        size_t sectionIndex,
        const gamedata::PanelSectionDef& secDef,
        const GroupBreakdownRow& row) const;

    bool hasPendingParamEdit() const;
    bool hasPendingPinConstraintEdit() const;
    bool hasPendingMachineConstraintEdit() const;
    void commitActiveParamEdit();
    void revertActiveParamEdit();
    void commitActivePinConstraintEdit();
    void commitActiveMachineConstraintEdit();
    void applyLiveParamValue(uint64_t nodeId, const std::string& paramId, const gamedata::ParamValue& value);
    void applyLiveGlobalValue(const std::string& paramId, const gamedata::ParamValue& value);
    void applyLiveParamFormula(uint64_t nodeId, const std::string& paramId, const std::optional<std::string>& formula);
    void applyLiveGlobalFormula(const std::string& paramId, const std::optional<std::string>& formula);
    void executeParamChangeCommand(uint64_t nodeId, const std::string& paramId, const gamedata::ParamValue& newValue);
    void executeGlobalChangeCommand(const std::string& paramId, const gamedata::ParamValue& newValue);
    void executeParamFormulaCommand(uint64_t nodeId, const std::string& paramId, const std::optional<std::string>& newFormula);
    void executeGlobalFormulaCommand(const std::string& paramId, const std::optional<std::string>& newFormula);
    void resetProjectGlobals();
    std::string formatNodeMachineCountText(const Node& node) const;
    void openMachineConstraintPopover(uint64_t nodeId, const ImVec2& anchorScreenPos);
    void openPinConstraintPopover(uint64_t portId, const ImVec2& screenPos);
    void createConnectedVirtualTerminal(uint64_t fromPortId, const Vec2& canvasPos);
    void createConnectedVirtualTerminalForPorts(NodeKind kind,
                                                const std::string& resourceKey,
                                                const std::vector<uint64_t>& targetPortIds,
                                                const Vec2& canvasPos,
                                                bool openRatePopover);
    std::optional<uint64_t> hitTestSubgraphCardAtCanvasPos(const ImVec2& canvasPos) const;
    bool hitTestNonSubgraphCardAtCanvasPos(const ImVec2& canvasPos) const;
    void openSubgraphPortChooser(const SubgraphPortChooserState& state);
    void drawSubgraphPortChooserPopup();
    void drawProxyPinMultiPortPopover();
    void drawRenameSubgraphPopup();
    void drawMoveToSubgraphMenuItems(const std::vector<uint64_t>& nodeIds,
                                     const std::vector<uint64_t>& subgraphIds);
    std::unique_ptr<Command> buildDeleteVisualLinkCommand(const CrossingWaypointKey& key,
                                                          const VisualLinkView& vl) const;
    std::unique_ptr<Command> buildDisconnectPortalCommand(uint64_t peerPortId) const;
    void selectCanvasItems(const std::vector<uint64_t>& nodeIds,
                           const std::vector<uint64_t>& subgraphIds,
                           bool append = false);

    void drawNodeParameters(uint64_t nodeId, bool onlyBodyPlacement, bool inNodeBody, float itemWidth, std::string* hoveredTooltipOut);
    void drawParameterWidget(bool isGlobal, uint64_t nodeId, const gamedata::ParameterDef& pdef,
                             const gamedata::EvaluatedParamUi& rawUi, bool inNodeBody,
                             float itemWidth, std::string* hoveredTooltipOut);
    void drawSingleParameterWidget(const Node& node, const gamedata::ParameterDef& pdef,
                                   const gamedata::EvaluatedParamUi& ui, bool inNodeBody,
                                   float itemWidth, std::string* hoveredTooltipOut);
    void drawDeferredBodyParamPopup();
    void drawMachineSelectorRow(const Node& node, float comboWidth, const char* starButtonId);
    void drawTotalsScopeBar(const char* idPrefix);
    void drawScopedPanelSections(
        int panelSlot,
        const std::vector<gamedata::PanelSectionDef>& sectionDefs,
        const ScopedTotalsResult& evaluated);
    void drawMetricsSummaryBlock(
        const std::vector<gamedata::MetricTotal>& metrics,
        const char* tableId);
    void drawResourceBalanceBlock(
        const gamedata::PanelSectionDef& secDef,
        const ResourceBalanceResult& balance,
        int panelSlot,
        size_t sectionIdx);
    void drawGroupBreakdownBlock(
        const gamedata::PanelSectionDef& secDef,
        const std::vector<GroupBreakdownRow>& groups,
        int panelSlot,
        size_t sectionIdx);
    void drawNodeListBlock(
        const gamedata::PanelSectionDef& secDef,
        const std::vector<NodeListRow>& rows,
        int panelSlot,
        size_t sectionIdx);
    void drawGraphTotalsSection();
    void drawProjectGlobalsSection(
        const std::vector<std::string>* filterGlobalIds = nullptr,
        bool showResetButton = true);
    void drawNodePropertiesSection(uint64_t nodeId);
    void drawSubgraphInspectorSection(uint64_t subgraphId);
    void drawPortalInspectorSection(uint64_t peerPortId);
    void drawBulkEditControls(const SharedInspectorData& shared,
                              const char* idPrefix,
                              bool showInnerMuteToggle);
    void drawMultiNodeInspectorSection();
    void drawExplorerSubgraphBranch(const ExplorerSubgraphNode& branch,
                                    const std::unordered_set<uint64_t>& selectedNodes,
                                    const std::unordered_set<uint64_t>& selectedSubgraphs,
                                    int depth);
    std::string buildNodeTooltipText(const Node& node, const gamedata::NodeEval* nodeEval,
                                     const gamedata::NodeMetricsResult* nodeMetrics) const;
    std::string formatPinRateText(const Port& port) const;
    std::string buildPinTooltipText(const Port& port, const Resource& res, bool hasExcess) const;
    std::string formatLinkRateText(const Connection& connection) const;
    std::string formatLinkPillText(const Connection& connection) const;
    std::string buildLinkTooltipText(const Connection& connection, bool hoveringWaypoint, bool hoveringLinkLabel) const;
    std::string formatVisualLinkPillText(const VisualLinkView& vl) const;
    std::string buildVisualLinkTooltipText(const VisualLinkView& vl, bool hoveringWaypoint, bool hoveringLinkLabel) const;
    std::string buildSubgraphCardTooltipText(const Subgraph& sg, const SubgraphCardView& card) const;
    std::string buildProxyPinTooltipText(const Subgraph& sg, const ProxyPinView& pin) const;
    std::string buildPortalTooltipText(const BoundaryPortalView& portal) const;
    void ensureCanvasViewFresh() const;
    const SubgraphCardView* findCachedSubgraphCardView(uint64_t subgraphId) const;
    const BoundaryPortalView* findCachedPortalView(uint64_t peerPortId) const;
    const VisualLinkView* findCachedVisualLinkView(const CrossingWaypointKey& key) const;
    ed::PinId resolveVisualEndpointPinId(const VisualEndpointKey& ep) const;
    std::optional<Rect> resolveVisualEndpointPinEdge(const VisualEndpointKey& ep, NodeDensity density) const;
    void ensureConnectionStaggerFresh() const;
    void ensureConnectionBoundsFresh() const;

    struct GeneratorPanelState;
    struct GeneratorPanelStateDeleter {
        void operator()(GeneratorPanelState* p) const;
    };
    std::unique_ptr<GeneratorPanelState, GeneratorPanelStateDeleter> m_generator;

    GeneratorPanelState& ensureGeneratorState();
    void resetGeneratorStateForNewPack();
    void shutdownGeneratorWorker();
    void drawAndHandleGeneratorStampOverlay();
    void flushPendingGeneratorStampCommit();

    void drawNodes();
    void drawConnections();
    void rebuildQuadtree();
    std::vector<NodeQuadtreeData> getVisibleNodes(const ImVec2& viewMin, const ImVec2& viewMax);

    void handleUserInteractions();
    void handleContextMenus();
    void handlePopups();
    void drawRecipePickerPopup();
    std::string resolveSelectedPickerMachineId(const Recipe& recipe) const;
    void confirmRecipeSelection(const Recipe& recipe, bool hasActiveContext,
                                const std::string& portResourceKey, bool portIsInput);
};