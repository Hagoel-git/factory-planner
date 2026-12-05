#ifndef APPLICATION_H
#define APPLICATION_H

#include <vector>
#include <memory>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <string>
#include "common/CopyBuffer.h"
#include "core/data/GameData.h"
#include "core/data/GameDataScanner.h"
#include "editor/settings_editor/SettingsEditor.h"
#include "services/SettingsManager.h"

class FactoryNodeEditor;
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
    std::vector<FactoryNodeEditor*> getEditorsToClose() const { return m_editorsToClose; }
    bool isUnsavedChangesDialogOpen() const { return m_showUnsavedChangesDialog; }
    bool isSaveDialogOpen() const { return m_showSaveDialog; }
    bool isResetLayoutRequested() const { return m_resetLayoutRequested; }
    bool hasGameDataPackages() const { return !m_cachedGameDataPackages.empty(); }
    bool shouldShowNoGameDataNotice() const { return m_editors.empty() && m_cachedGameDataPackages.empty(); }
    bool hasActiveAnimations() const;
    bool hasRunningDialog() const;
    bool saveActiveEditor();
    void handleUnsavedChangesSave();

    friend class ApplicationLifecycleTest;
private:
    std::shared_ptr<DialogState> m_dirDialogState;
    std::shared_ptr<DialogState> m_openDialogState;
    std::shared_ptr<DialogState> m_saveDialogState;
    std::shared_ptr<std::atomic<bool>> m_appAlive;
    FactoryNodeEditor* m_saveAsTargetEditor = nullptr;

    std::vector<std::unique_ptr<FactoryNodeEditor>> m_editors;
    std::vector<std::filesystem::path> m_closedEditorHistory;
    SettingsEditor m_settingsEditor;
    std::string m_currentTheme;
    bool m_currentShowGrid = false;
    int m_currentNavButtonIndex = -1;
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

    bool m_restoringSession = false;
    bool m_firstFrame = true;

    void drawMenuBar();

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

    std::shared_ptr<const GameData> loadGameDataForNewEditor(const std::filesystem::path& path);

    bool saveActiveEditorAs(const std::filesystem::path &newFilePath, SaveAsMode mode);
    bool saveEditorAs(FactoryNodeEditor* editor, const std::filesystem::path &newFilePath, SaveAsMode mode);
    void saveAll();

    void copyActiveEditor();
    void cutActiveEditor();
    void pasteActiveEditor(bool mapExternalConnections);

    void undoActiveEditor();
    void redoActiveEditor();

    void selectAllActiveEditor();

    void showFlowActiveEditor();

    void fitViewActiveEditor();

    void openRecipePickerActiveEditor(bool fromKeyboard = true);

    void closeActiveEditor();

    // Utility
    std::string generateDefaultEditorName();
    void syncIconCacheWithSettings(bool forceRescan);
};
#endif
