#ifndef APPLICATION_H
#define APPLICATION_H

#include <vector>
#include <memory>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include "common/CopyBuffer.h"
#include "core/data/GameData.h"
#include "core/data/GameDataScanner.h"
#include "core/graph/GridSnap.h"
#include "core/graph/ProjectMigrator.h"
#include "editor/settings_editor/SettingsEditor.h"
#include "services/GameDataCache.h"
#include "services/SettingsManager.h"

class FactoryNodeEditor;
struct PreparedProject;
enum class SaveAsMode;

struct DialogState {
    std::mutex mutex; // Protects the result string
    std::string resultPath;
    std::string errorMessage;
    bool hasError = false;
    bool isRunning = false;
    bool isCancelled = false;
};

class Application {
public:
    Application();
    ~Application();


    void draw();

    void applyThemeToAllEditors();
    void setDpiScale(float scale);
    float getDpiScale() const { return m_dpiScale; }

    void requestQuit();

    bool isQuitConfirmed() const { return m_quitConfirmed;}

    void resetWindowLayout();
    bool validateNewEditor(const std::string& name, const std::filesystem::path& location);
    void createNewEditor(const std::filesystem::path &gameDataFilePath, const std::filesystem::path &location, const std::string &name, bool addToRecent = true);
    void closeEditor(int index);
    void closeEditorByName(const std::string &name);
    void handleCloseEditors(const std::vector<int>& editorsToClose);
    std::string getTabTitle(size_t index) const;
    size_t getEditorCount() const { return m_editors.size(); }
    FactoryNodeEditor* getEditor(size_t index) const { return (index < m_editors.size()) ? m_editors[index].get() : nullptr; }
    FactoryNodeEditor* getActiveEditor() const {
        return (m_activeEditor >= 0 && static_cast<size_t>(m_activeEditor) < m_editors.size())
            ? m_editors[static_cast<size_t>(m_activeEditor)].get()
            : nullptr;
    }
    int getActiveEditorIndex() const { return m_activeEditor; }
    void setActiveEditor(int index);
    std::vector<FactoryNodeEditor*> getEditorsToClose() const { return m_editorsToClose; }
    bool isUnsavedChangesDialogOpen() const { return m_showUnsavedChangesDialog; }
    bool isSaveDialogOpen() const { return m_showSaveDialog; }
    bool isResetLayoutRequested() const { return m_resetLayoutRequested; }
    bool isInspectorOpen() const { return m_showInspector; }
    bool isTotalsOpen() const { return m_showTotals; }
    bool isGlobalsOpen() const { return m_showGlobals; }
    bool isExplorerOpen() const { return m_showExplorer; }
    bool isProblemsOpen() const { return m_showProblems; }
    bool isGeneratorOpen() const { return m_showGenerator; }
    bool isShortcutsModalOpen() const { return m_showShortcutsModal; }
    bool isMigratePackModalOpen() const { return m_showMigratePackModal; }
    bool isNotificationCenterOpen() const { return m_showNotificationCenter; }
    void setNotificationCenterOpen(bool open) { m_showNotificationCenter = open; }
    void openMigratePackModal();
    bool migrateEditorInPlace(FactoryNodeEditor* editor, MigrationResult&& result,
                              bool createBackupBeforeFirstSave = true,
                              std::shared_ptr<const LoadedPack> targetPack = nullptr);
    bool isPackPanelOpen(const std::string& gameId, const gamedata::CustomPanelDef& panel) const;
    void setInspectorOpen(bool open) { m_showInspector = open; }
    void setTotalsOpen(bool open) { m_showTotals = open; }
    void setGlobalsOpen(bool open) { m_showGlobals = open; }
    void setExplorerOpen(bool open) { m_showExplorer = open; }
    void setProblemsOpen(bool open) { m_showProblems = open; }
    void setGeneratorOpen(bool open) {
        m_showGenerator = open;
        if (open) {
            m_focusGeneratorPanelNextFrame = true;
        }
    }
    void setShortcutsModalOpen(bool open) { m_showShortcutsModal = open; }
    void setPackPanelOpen(const std::string& gameId, const std::string& panelId, bool open);
    bool hasGameDataPackages() const { return !m_cachedGameDataPackages.empty(); }
    bool shouldShowNoGameDataNotice() const {
        return m_editors.empty() && m_pendingLoads.empty() && m_cachedGameDataPackages.empty();
    }
    bool hasActiveAnimations() const;
    bool hasRunningDialog() const;
    bool saveActiveEditor();
    void handleUnsavedChangesSave();

    // Asynchronous project loading & migration analysis APIs
    static void setDefaultAsyncLoadingEnabled(bool enabled);
    static bool isDefaultAsyncLoadingEnabled();
    static std::string formatZoomPercentage(float viewScale);
    void setAsyncLoadingEnabled(bool enabled) { m_asyncLoadingEnabled = enabled; }
    bool isAsyncLoadingEnabled() const { return m_asyncLoadingEnabled; }

    size_t getPendingLoadCount() const { return m_pendingLoads.size(); }
    bool hasPendingLoads() const { return !m_pendingLoads.empty(); }
    std::vector<uint64_t> getPendingLoadIds() const;
    bool cancelPendingLoad(uint64_t loadId);
    void cancelAllPendingLoads();
    void pumpAsyncTasks();
    void waitForPendingLoads();

    bool isMigrationAnalyzing() const { return m_migrateAnalyzeJob != nullptr; }
    void cancelMigrationAnalyze();
    void waitForMigrationAnalyze();

    friend class ApplicationLifecycleTest;
    friend class AsyncLoadTest;
private:
    struct PendingLoadSharedState;
    struct PendingProjectLoad;
    struct MigrateAnalyzeSharedState;
    struct MigrateAnalyzeJob;
    std::shared_ptr<DialogState> m_dirDialogState;
    std::shared_ptr<DialogState> m_openDialogState;
    std::shared_ptr<DialogState> m_saveDialogState;
    std::shared_ptr<DialogState> m_migrateCopyDialogState;
    std::shared_ptr<std::atomic<bool>> m_appAlive;
    FactoryNodeEditor* m_saveAsTargetEditor = nullptr;

    std::vector<std::unique_ptr<FactoryNodeEditor>> m_editors;
    std::unordered_map<const FactoryNodeEditor*, uint64_t> m_editorTabOrder;
    std::vector<std::unique_ptr<PendingProjectLoad>> m_pendingLoads;
    std::vector<std::unique_ptr<PendingProjectLoad>> m_cancellingLoads;
    std::vector<std::filesystem::path> m_closedEditorHistory;
    uint64_t m_nextPendingLoadId = 1;
    uint64_t m_nextTabOrderSeq = 1;
    uint64_t m_focusPendingLoadId = 0;
    uint64_t m_lastFocusedPendingLoadId = 0;
    bool m_asyncLoadingEnabled = true;
    SettingsEditor m_settingsEditor;
    std::string m_currentTheme;
    bool m_currentShowGrid = false;
    bool m_currentSnapToGrid = false;
    float m_currentGridSnapSize = grid_snap::kDefaultGridSnapSize;
    SnapModifierMode m_currentSnapModifierMode = SnapModifierMode::TapToggle;
    grid_snap::SnapModifierState m_snapModifierState;
    int m_currentNavButtonIndex = -1;
    float m_currentFontSize = 18.0f;
    NodeDensity m_currentNodeDensity = NodeDensity::Default;
    LinkStyle m_currentLinkStyle = LinkStyle::Bezier;
    float m_dpiScale = 1.0f;
    uint64_t m_frameIndex = 0;
    IconFallbackSettings m_currentIconFallback;
    std::filesystem::path m_currentGameDataPath;

    bool m_showUnsavedChangesDialog = false;
    bool m_applyToAllEditors = false;
    bool m_isQuitting = false;
    bool m_quitConfirmed = false;
    int m_activeEditorIndexBeforeQuit = -1;

    std::vector<FactoryNodeEditor*> m_editorsToClose;
    FactoryNodeEditor* m_currentEditorToClose = nullptr;

    bool m_resetLayoutRequested = false;
    bool m_dockResetThisFrame = false;
    bool m_dockLayoutInitialized = false;
    unsigned int m_dockCenterId = 0;
    unsigned int m_dockRightTopId = 0;
    unsigned int m_dockRightBottomId = 0;
    unsigned int m_dockLeftId = 0;
    unsigned int m_dockBottomId = 0;

    bool m_showInspector = true;
    bool m_showTotals = true;
    bool m_showGlobals = true;
    bool m_showExplorer = false;
    bool m_showProblems = false;
    bool m_showGenerator = false;
    bool m_showShortcutsModal = false;
    std::unordered_map<std::string, bool> m_packPanelOpen; // "<game_id>:<panel_id>" -> open
    bool m_focusExplorerSearchNextFrame = false;
    bool m_focusProblemsPanelNextFrame = false;
    bool m_focusGeneratorPanelNextFrame = false;
    bool m_focusGlobalsPanelNextFrame = false;
    bool m_focusInspectorPanelNextFrame = false;
    std::string m_focusPackPanelKeyNextFrame;

    int m_activeEditor = -1; // No active editor initially
    int m_focusRequested = -1; // No focus request initially

    std::vector<GameDataPackage> m_cachedGameDataPackages;
    CopyBuffer m_copyBuffer;

    bool m_showDebugWindow = false;
    bool m_showNewProjectDialog = false;
    bool m_showOpenProjectDialog = false;
    bool m_showFileAlreadyOpenPopup = false;
    bool m_showSaveDialog = false;
    bool m_isSaveAsCopy = false;
    bool m_showNotificationCenter = false;
    bool m_notificationCenterOpenedThisFrame = false;
    float m_notifToggleRectMinX = 0.0f;
    float m_notifToggleRectMinY = 0.0f;
    float m_notifToggleRectMaxX = 0.0f;
    float m_notifToggleRectMaxY = 0.0f;
    uint64_t m_debugProgressId = 0;
    float m_debugProgressValue = 0.0f;

    struct MigratePackModalState {
        FactoryNodeEditor* targetEditor = nullptr;
        bool showOtherGames = false;
        bool remapReorderedPorts = true;
        bool createBackupBeforeSave = true;
        int selectedPackageIdx = -1;
        std::filesystem::path analyzedManifestPath;
        bool analyzedRemapPorts = true;
        bool analyzedAllowOtherGameId = false;
        std::string loadError;
        std::shared_ptr<const LoadedPack> analyzedTargetPack;
        std::optional<MigrationResult> previewResult;
        std::filesystem::path pendingCopyTargetManifest;
        bool waitingForCopyDialog = false;

        void clearPreview() {
            analyzedManifestPath.clear();
            loadError.clear();
            analyzedTargetPack.reset();
            previewResult.reset();
        }
    };
    MigratePackModalState m_migrateModal;
    std::unique_ptr<MigrateAnalyzeJob> m_migrateAnalyzeJob;
    std::vector<std::unique_ptr<MigrateAnalyzeJob>> m_cancellingMigrateJobs;
    uint64_t m_nextMigrateJobId = 1;
    bool m_showMigratePackModal = false;
    bool m_openMigratePackPopupNextFrame = false;

    bool m_restoringSession = false;
    bool m_firstFrame = true;

    void drawMenuBar();
    float drawStatusBar();
    void buildDefaultDockLayout(unsigned int dockspaceId, float width, float height);
    void drawWorkbenchPanels();
    void drawShortcutsModal();
    void drawMigratePackModal();
    void pollMigrateCopySaveDialog();

    void handleShortcuts();

    void drawNewProjectDialog();
    void drawOpenProjectDialog();
    void drawSaveAsDialog();
    void drawDebugWindow();

    void requestCloseEditor(int index);
    void processUnsavedChangesQueue();
    int getEditorIndex(FactoryNodeEditor* editor) const;

    void restoreSession();
    void saveSession();
    void reopenLastClosedEditor();

    void startProjectLoad(const std::filesystem::path& gameDataFilePath,
                          const std::filesystem::path& location,
                          const std::string& name,
                          bool addToRecent,
                          bool fromSessionRestore,
                          bool focusOnReady,
                          std::shared_ptr<const LoadedPack> preloadedPack = nullptr);
    void startMigrationAnalyze(FactoryNodeEditor* editor,
                               const std::filesystem::path& targetManifestPath,
                               bool remapReorderedPorts,
                               bool allowDifferentGameId);
    void drawPendingLoadTab(PendingProjectLoad& load, unsigned int projectDockId, bool dockingEnabled,
                            std::vector<uint64_t>& loadsToCancel);
    void applyThemeToEditor(FactoryNodeEditor* editor);
    std::string disambiguateTabTitle(const std::string& name, const std::filesystem::path& path,
                                     const void* selfIdentity) const;
    bool isCanonicalPathOpenOrLoading(const std::filesystem::path& path,
                                      uint64_t* matchingPendingLoadIdOut = nullptr) const;
    void shutdownAllAsyncWorkers();

    std::shared_ptr<const GameData> loadGameDataForNewEditor(const std::filesystem::path& path);

    bool saveActiveEditorAs(const std::filesystem::path &newFilePath, SaveAsMode mode);
    bool saveEditorAs(FactoryNodeEditor* editor, const std::filesystem::path &newFilePath, SaveAsMode mode);
    void saveAll();

    void copyActiveEditor();
    void cutActiveEditor();
    void pasteActiveEditor(bool mapExternalConnections);
    void duplicateActiveEditor();

    void undoActiveEditor();
    void redoActiveEditor();

    void selectAllActiveEditor();

    void toggleMuteActiveEditor();
    void autoArrangeActiveEditor(bool wholeCanvasOnly = false);
    void groupSelectedActiveEditor();
    void ungroupSelectedActiveEditor();
    void createNewSubgraphActiveEditor();
    void stepInActiveEditor(bool allowHovered, bool allowSelected);
    void stepOutActiveEditor();
    void navigateBackActiveEditor();
    void navigateForwardActiveEditor();

    void showFlowActiveEditor();

    void fitViewActiveEditor();
    void fitSelectionActiveEditor();
    void resetZoomActiveEditor();

    void closeActiveEditor();

    // Utility
    std::string generateDefaultEditorName();
    void syncIconCacheWithSettings(bool forceRescan, bool invalidatePackCache = false);
};
#endif
